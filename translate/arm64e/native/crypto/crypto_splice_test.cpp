// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>

#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

extern "C" {
#include "translate/arm64e/a64x/a64x.h"
#include "translate/arm64e/macho/fips.h"
#include "translate/arm64e/macho/splice.h"
}

namespace {

constexpr const char *kBundlePath = "translate/arm64e/native/crypto/crypto_24b119.a64xsplice";

std::vector<uint8_t> slurp(const char *path)
{
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

uint32_t readU32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

struct LoadedUnit {
    uint8_t *mem = nullptr;
    size_t map_size = 0;
    const a64x_splice_bundle *bundle = nullptr;
    uint32_t unit_idx = 0;

    LoadedUnit() = default;
    LoadedUnit(const LoadedUnit &) = delete;
    LoadedUnit &operator=(const LoadedUnit &) = delete;

    ~LoadedUnit()
    {
        if (mem)
            munmap(mem, map_size);
    }

    bool load(const a64x_splice_bundle &b, const char *unit_name)
    {
        bundle = &b;
        unit_idx = UINT32_MAX;
        for (uint32_t i = 0; i < b.nunits; i++) {
            if (strcmp(a64x_splice_str(&b, b.units[i].name_off), unit_name) == 0) {
                unit_idx = i;
                break;
            }
        }
        if (unit_idx == UINT32_MAX)
            return false;
        const a64x_splice_unit &u = b.units[unit_idx];
        map_size = (u.total_size + 16383u) & ~16383u;
        void *p = mmap(nullptr, map_size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED)
            return false;
        mem = static_cast<uint8_t *>(p);
        pthread_jit_write_protect_np(0);
        memcpy(mem, b.code + u.code_off, u.total_size);
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(mem, map_size);
        return true;
    }

    void *entryByVa(uint64_t target_va) const
    {
        const a64x_splice_unit &u = bundle->units[unit_idx];
        for (uint32_t i = 0; i < u.nentries; i++) {
            const a64x_splice_entry &e = bundle->entries[u.first_entry + i];
            if (e.target_va == target_va)
                return mem + e.code_off;
        }
        return nullptr;
    }
};

uint32_t refCrc32(uint32_t crc, const uint8_t *buf, size_t len)
{
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; i++) {
        c ^= buf[i];
        for (int b = 0; b < 8; b++) {
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
    }
    return ~c;
}

TEST(CryptoSplice24B119, BundleLayoutArmv80OnlyAndInplacePatches)
{
    auto raw = slurp(kBundlePath);
    ASSERT_FALSE(raw.empty());
    a64x_splice_bundle b{};
    char err[256] = {};
    ASSERT_EQ(a64x_splice_open(raw.data(), raw.size(), &b, err, sizeof(err)), 0) << err;
    ASSERT_EQ(b.nunits, 2u);
    ASSERT_EQ(b.ninplace, 4u);

    // Every word in every unit must be ARMv8.0+CRC32 (A64X_OK), and each unit must stay within one dylib's +-124 MiB.
    for (uint32_t ui = 0; ui < b.nunits; ui++) {
        const a64x_splice_unit &u = b.units[ui];
        uint64_t lo = UINT64_MAX, hi = 0;
        for (uint32_t i = 0; i < u.nentries; i++) {
            const uint64_t va = b.entries[u.first_entry + i].target_va;
            if (va < lo)
                lo = va;
            if (va > hi)
                hi = va;
        }
        EXPECT_LE(hi - lo, 124ull << 20);
        for (uint32_t off = 0; off < u.text_size; off += 4) {
            const uint32_t w = readU32(b.code + u.code_off + off);
            EXPECT_EQ(a64x_classify(w), A64X_OK) << "non-ARMv8.0 word in unit " << ui << " +0x" << std::hex << off;
        }
    }

    // Verify all 4 libcorecrypto inplace patch words are valid ARMv8.0 and match expected VAs.
    uint32_t matched = 0;
    for (uint32_t i = 0; i < b.ninplace; i++) {
        const a64x_splice_inplace &ip = b.inplace[i];
        EXPECT_STREQ(a64x_splice_str(&b, ip.dylib_off), "/usr/lib/system/libcorecrypto.dylib");
        for (uint32_t k = 0; k < ip.nwords; k++) {
            EXPECT_EQ(a64x_classify(readU32(b.code + ip.patch_off + 4u * k)), A64X_OK);
        }
        if (ip.target_va == 0x1d3cee70cULL) {
            ASSERT_EQ(ip.nwords, 4u);
            EXPECT_EQ(readU32(b.code + ip.stock_off + 0), 0xd503237fu);
            EXPECT_EQ(readU32(b.code + ip.patch_off + 0), 0xd503379fu);   // dsb nsh
            EXPECT_EQ(readU32(b.code + ip.patch_off + 4), 0xd5033fdfu);   // isb
            EXPECT_EQ(readU32(b.code + ip.patch_off + 8), 0x52800000u);   // mov w0, #0
            EXPECT_EQ(readU32(b.code + ip.patch_off + 12), 0xd65f03c0u);  // ret
            matched |= 1u;
        } else if (ip.target_va == 0x1d3ceec3cULL) {
            ASSERT_EQ(ip.nwords, 1u);
            EXPECT_EQ(readU32(b.code + ip.stock_off), 0xb9400000u);
            EXPECT_EQ(readU32(b.code + ip.patch_off), 0xd65f03c0u);
            matched |= 2u;
        } else if (ip.target_va == 0x1d3ceec60ULL) {
            ASSERT_EQ(ip.nwords, 1u);
            EXPECT_EQ(readU32(b.code + ip.stock_off), 0xb2704fe8u);
            EXPECT_EQ(readU32(b.code + ip.patch_off), 0xd65f03c0u);
            matched |= 4u;
        } else if (ip.target_va == 0x1d3d085a4ULL) {
            ASSERT_EQ(ip.nwords, 1u);
            EXPECT_EQ(readU32(b.code + ip.stock_off), 0xb2704fe8u);
            EXPECT_EQ(readU32(b.code + ip.patch_off), 0xd65f03c0u);
            matched |= 8u;
        }
    }
    EXPECT_EQ(matched, 0xFu);
}

TEST(CryptoSplice24B119, CorecryptoRngAtomicFlagReadMatchesSwpSemantics)
{
    auto raw = slurp(kBundlePath);
    ASSERT_FALSE(raw.empty());
    a64x_splice_bundle b{};
    char err[256] = {};
    ASSERT_EQ(a64x_splice_open(raw.data(), raw.size(), &b, err, sizeof(err)), 0) << err;

    LoadedUnit unit;
    ASSERT_TRUE(unit.load(b, "corecrypto_24b119"));
    using FlagReadFn = uint32_t (*)(void *);
    auto fn = reinterpret_cast<FlagReadFn>(unit.entryByVa(0x1d3cee774ULL));
    ASSERT_NE(fn, nullptr);

    struct alignas(8) RngSched {
        uint64_t pad[2];
        uint32_t flag;
        uint32_t guard;
    } st{{0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL}, 0u, 0xCAFEBABEu};

    EXPECT_EQ(fn(&st), 0u);
    EXPECT_EQ(st.flag, 1u);
    EXPECT_EQ(fn(&st), 1u);
    EXPECT_EQ(st.flag, 1u);

    st.flag = 0x12345678u;
    EXPECT_EQ(fn(&st), 0x12345678u);
    EXPECT_EQ(st.flag, 1u);
    EXPECT_EQ(st.guard, 0xCAFEBABEu);
}

TEST(CryptoSplice24B119, CompressionHardwareCrc32MatchesReferenceAcrossAllAlignmentsAndSizes)
{
    auto raw = slurp(kBundlePath);
    ASSERT_FALSE(raw.empty());
    a64x_splice_bundle b{};
    char err[256] = {};
    ASSERT_EQ(a64x_splice_open(raw.data(), raw.size(), &b, err, sizeof(err)), 0) << err;

    LoadedUnit unit;
    ASSERT_TRUE(unit.load(b, "compression_crc32_24b119"));
    using ZlibCrcFn = uint32_t (*)(uint32_t, const uint8_t *, uint32_t);
    using XzCrcFn = uint32_t (*)(const uint8_t *, size_t);
    auto crc32_fn = reinterpret_cast<ZlibCrcFn>(unit.entryByVa(0x2c77c4e54ULL));
    auto xz_fn = reinterpret_cast<XzCrcFn>(unit.entryByVa(0x2c777f0c4ULL));
    ASSERT_NE(crc32_fn, nullptr);
    ASSERT_NE(xz_fn, nullptr);

    // Standard IEEE 802.3 check value: "123456789" -> 0xCBF43926.
    const uint8_t check[9] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    EXPECT_EQ(crc32_fn(0u, check, sizeof(check)), 0xCBF43926u);
    EXPECT_EQ(xz_fn(check, sizeof(check)), 0xCBF43926u);

    // NULL buffer and zero-length edge cases match stock libcompression semantics.
    EXPECT_EQ(crc32_fn(0x12345678u, nullptr, 100u), 0u);
    EXPECT_EQ(crc32_fn(0x12345678u, check, 0u), 0x12345678u);
    EXPECT_EQ(xz_fn(check, 0u), 0u);
    EXPECT_EQ(xz_fn(nullptr, 0u), 0u);

    std::vector<uint8_t> buf(2048);
    for (size_t i = 0; i < buf.size(); i++)
        buf[i] = static_cast<uint8_t>((i * 131u + 17u) ^ (i >> 3));

    // Exhaustive alignment offsets 0..7 x lengths 0..95 plus larger unrolled sizes.
    for (size_t align = 0; align < 8; align++) {
        for (size_t len = 0; len <= 95; len++) {
            const uint32_t seed = static_cast<uint32_t>(0xA5A50000u ^ (align * 0x101u) ^ len);
            const uint32_t want_z = refCrc32(seed, buf.data() + align, len);
            const uint32_t want_xz = len ? refCrc32(0u, buf.data() + align, len) : 0u;
            EXPECT_EQ(crc32_fn(seed, buf.data() + align, static_cast<uint32_t>(len)), want_z)
                << "align=" << align << " len=" << len;
            EXPECT_EQ(xz_fn(buf.data() + align, len), want_xz) << "align=" << align << " len=" << len;
        }
        for (size_t len : {128u, 255u, 256u, 513u, 1024u, 1537u, 2000u}) {
            const uint32_t want_z = refCrc32(0x13579BDFu, buf.data() + align, len);
            const uint32_t want_xz = refCrc32(0u, buf.data() + align, len);
            EXPECT_EQ(crc32_fn(0x13579BDFu, buf.data() + align, static_cast<uint32_t>(len)), want_z);
            EXPECT_EQ(xz_fn(buf.data() + align, len), want_xz);
        }
    }

    // Incremental chunked CRC-32 chaining matches single-shot.
    uint32_t chained = crc32_fn(0u, nullptr, 0u);
    chained = crc32_fn(chained, buf.data() + 1, 37u);
    chained = crc32_fn(chained, buf.data() + 38, 129u);
    chained = crc32_fn(chained, buf.data() + 167, 515u);
    EXPECT_EQ(chained, refCrc32(0u, buf.data() + 1, 37u + 129u + 515u));
}

TEST(CryptoSplice24B119, CorecryptoPatchesRemainFipsHmacCompatible)
{
    // Verify a64x_fips_rewrite / a64x_fips_kept recompute corecrypto's __TEXT.__fips_hmacs
    // cleanly after splicing both inplace patches and entry trampolines into __text.
    std::vector<uint8_t> orig_text(256, 0);
    std::vector<uint8_t> patched_text(256, 0);
    const uint32_t stock_words[8] = {
        0xd503237fu, 0xa9be4ff4u, 0xa9017bfdu, 0x910043fdu, 0xb9400000u, 0xb2704fe8u, 0xb2704fe8u, 0x91004008u,
    };
    const uint32_t patch_words[8] = {
        0xd503379fu, 0xd5033fdfu, 0x52800000u, 0xd65f03c0u, 0xd65f03c0u, 0xd65f03c0u, 0xd65f03c0u, 0x14000040u,
    };
    memcpy(orig_text.data(), stock_words, sizeof(stock_words));
    memcpy(patched_text.data(), patch_words, sizeof(patch_words));

    uint8_t mac_orig[A64X_FIPS_MAC_SIZE];
    uint8_t mac_now[A64X_FIPS_MAC_SIZE];
    a64x_fips_mac(orig_text.data(), orig_text.size(), mac_orig);
    memcpy(mac_now, mac_orig, sizeof(mac_now));

    ASSERT_EQ(a64x_fips_rewrite(orig_text.data(), patched_text.data(), orig_text.size(), mac_now), 1);
    EXPECT_NE(memcmp(mac_orig, mac_now, sizeof(mac_orig)), 0);
    EXPECT_EQ(a64x_fips_kept(orig_text.data(), patched_text.data(), orig_text.size(), mac_orig, mac_now), 1);
}

}  // namespace
