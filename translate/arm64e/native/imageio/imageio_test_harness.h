#ifndef SWITCH_IMAGEIO_TEST_HARNESS_H_
#define SWITCH_IMAGEIO_TEST_HARNESS_H_

#include <gtest/gtest.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

extern "C" {
#include "translate/arm64e/a64x/a64x.h"
#include "translate/arm64e/macho/splice.h"
}

namespace switch_imageio_test {

constexpr const char *kBundlePath = "translate/arm64e/native/imageio/imageio_24B119.a64xsplice";

inline std::vector<uint8_t> slurp(const char *path)
{
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

inline int openBundle(const std::vector<uint8_t> &raw, a64x_splice_bundle *b)
{
    char err[256]{};
    return a64x_splice_open(raw.data(), raw.size(), b, err, sizeof(err));
}

inline uint32_t readU32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

inline void writeU32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, sizeof(v));
}

struct LoadedUnit {
    uint8_t *mem = nullptr;
    size_t map_size = 0;
    const a64x_splice_bundle *bundle = nullptr;
    uint32_t unit_idx = 0;
    std::map<std::string, uint64_t> tramp_vas;

    ~LoadedUnit()
    {
        if (mem)
            munmap(mem, map_size);
    }

    bool load(const a64x_splice_bundle &b, const char *unit_name,
              const std::map<std::string, const void *> &import_mocks = {})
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
        const size_t tramp_bytes = static_cast<size_t>(u.nimports) * 20u + 64u;
        const size_t need = ((u.total_size + 15u) & ~15u) + tramp_bytes;
        map_size = (need + 16383u) & ~16383u;
        void *p = mmap(nullptr, map_size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED)
            return false;
        mem = static_cast<uint8_t *>(p);
        pthread_jit_write_protect_np(0);
        memcpy(mem, b.code + u.code_off, u.total_size);
        const uint64_t base = reinterpret_cast<uint64_t>(mem);
        for (uint32_t i = 0; i < u.nrelocs; i++) {
            const a64x_splice_reloc &r = b.relocs[u.first_reloc + i];
            uint32_t orig = readU32(mem + r.insn_off), out = 0;
            bool ok = false;
            if (r.kind == A64X_SPLICE_RELOC_PAGE21)
                ok = a64x_splice_patch_adrp(orig, base + r.insn_off, base + r.target_off, &out);
            else if (r.kind == A64X_SPLICE_RELOC_PAGEOFF12)
                ok = a64x_splice_patch_pageoff12(orig, base + r.target_off, &out);
            else if (r.kind == A64X_SPLICE_RELOC_ADR21)
                ok = a64x_splice_patch_adr(orig, base + r.insn_off, base + r.target_off, &out);
            if (!ok) {
                pthread_jit_write_protect_np(1);
                return false;
            }
            writeU32(mem + r.insn_off, out);
        }
        size_t tramp_off = (u.total_size + 15u) & ~15u;
        for (uint32_t i = 0; i < u.nimports; i++) {
            const a64x_splice_import &im = b.imports[u.first_import + i];
            const char *sym = a64x_splice_str(&b, im.sym_off);
            char key[128];
            if (sym[0])
                snprintf(key, sizeof(key), "%s+%lld", sym, static_cast<long long>(im.addend));
            else
                snprintf(key, sizeof(key), "0x%llx+%lld", static_cast<unsigned long long>(im.target_va),
                         static_cast<long long>(im.addend));
            auto it = import_mocks.find(key);
            if (it == import_mocks.end()) {
                pthread_jit_write_protect_np(1);
                return false;
            }
            uint64_t tramp_va = 0;
            auto tit = tramp_vas.find(key);
            if (tit != tramp_vas.end()) {
                tramp_va = tit->second;
            } else {
                const uint64_t target = reinterpret_cast<uint64_t>(it->second);
                tramp_va = base + tramp_off;
                writeU32(mem + tramp_off + 0, 0xD2800010u | (static_cast<uint32_t>((target >> 0) & 0xFFFFu) << 5));
                writeU32(mem + tramp_off + 4, 0xF2A00010u | (static_cast<uint32_t>((target >> 16) & 0xFFFFu) << 5));
                writeU32(mem + tramp_off + 8, 0xF2C00010u | (static_cast<uint32_t>((target >> 32) & 0xFFFFu) << 5));
                writeU32(mem + tramp_off + 12, 0xF2E00010u | (static_cast<uint32_t>((target >> 48) & 0xFFFFu) << 5));
                writeU32(mem + tramp_off + 16, 0xD61F0200u);
                tramp_off += 20;
                tramp_vas[key] = tramp_va;
            }
            uint32_t out_w = 0;
            bool ok = false;
            if (im.is_call == A64X_SPLICE_IMP_B || im.is_call == A64X_SPLICE_IMP_BL)
                ok = a64x_splice_patch_branch26(base + im.insn_off, tramp_va, im.is_call == A64X_SPLICE_IMP_BL, &out_w);
            else if (im.is_call == A64X_SPLICE_IMP_PAGE21)
                ok = a64x_splice_patch_adrp(readU32(mem + im.insn_off), base + im.insn_off, tramp_va, &out_w);
            else if (im.is_call == A64X_SPLICE_IMP_PAGEOFF12)
                ok = a64x_splice_patch_pageoff12(readU32(mem + im.insn_off), tramp_va, &out_w);
            if (!ok) {
                pthread_jit_write_protect_np(1);
                return false;
            }
            writeU32(mem + im.insn_off, out_w);
        }
        sys_icache_invalidate(mem, map_size);
        pthread_jit_write_protect_np(1);
        return true;
    }

    template <typename Fn> Fn entryByVa(uint64_t va) const
    {
        const a64x_splice_unit &u = bundle->units[unit_idx];
        for (uint32_t i = 0; i < u.nentries; i++) {
            const a64x_splice_entry &e = bundle->entries[u.first_entry + i];
            if (e.target_va == va)
                return reinterpret_cast<Fn>(mem + e.code_off);
        }
        return nullptr;
    }
};

}  // namespace switch_imageio_test

#endif
