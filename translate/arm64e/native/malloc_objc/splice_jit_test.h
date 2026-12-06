#ifndef SWITCH_TRANSLATE_ARM64E_NATIVE_MALLOC_OBJC_SPLICE_JIT_TEST_H
#define SWITCH_TRANSLATE_ARM64E_NATIVE_MALLOC_OBJC_SPLICE_JIT_TEST_H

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

namespace switch_test {

inline std::vector<uint8_t> slurp(const char *path)
{
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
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

inline uint64_t absDiff(uint64_t a, uint64_t b)
{
    return a >= b ? a - b : b - a;
}

struct MockImport {
    const void *ptr = nullptr;
    bool is_code = true;
};

struct LoadedUnit {
    uint8_t *mem = nullptr;
    size_t map_size = 0;
    uint8_t *rw_arena = nullptr;
    size_t rw_size = 0;
    size_t rw_used = 0;
    const a64x_splice_bundle *bundle = nullptr;
    uint32_t unit_idx = 0;

    LoadedUnit() = default;
    LoadedUnit(const LoadedUnit &) = delete;
    LoadedUnit &operator=(const LoadedUnit &) = delete;

    ~LoadedUnit()
    {
        if (mem)
            munmap(mem, map_size);
        if (rw_arena)
            munmap(rw_arena, rw_size);
    }

    // Allocate mock data within +-4 GiB of the JIT mapping so ADRP relocations always fit.
    template <typename T> T *allocNear(size_t count = 1)
    {
        if (!rw_arena) {
            rw_size = 256u * 1024u;
            void *hint = mem ? static_cast<void *>(mem + map_size) : nullptr;
            void *p = mmap(hint, rw_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (p == MAP_FAILED)
                return nullptr;
            rw_arena = static_cast<uint8_t *>(p);
            rw_used = 0;
        }
        size_t align = alignof(T) < 16 ? 16 : alignof(T);
        size_t off = (rw_used + align - 1u) & ~(align - 1u);
        size_t bytes = sizeof(T) * count;
        if (off + bytes > rw_size)
            return nullptr;
        rw_used = off + bytes;
        memset(rw_arena + off, 0, bytes);
        return reinterpret_cast<T *>(rw_arena + off);
    }

    bool reserve(const a64x_splice_bundle &b, const char *unit_name)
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
        const size_t tramp_bytes = static_cast<size_t>(u.nimports) * 20u;
        const size_t need = ((u.total_size + 15u) & ~15u) + tramp_bytes;
        map_size = (need + 16383u) & ~16383u;
        void *p = mmap(nullptr, map_size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED)
            return false;
        mem = static_cast<uint8_t *>(p);
        return true;
    }

    bool load(const a64x_splice_bundle &b, const char *unit_name,
              const std::map<std::string, MockImport> &import_mocks = {})
    {
        if (!mem && !reserve(b, unit_name))
            return false;
        const a64x_splice_unit &u = b.units[unit_idx];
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
        std::map<std::string, uint64_t> code_tramps;
        for (uint32_t i = 0; i < u.nimports; i++) {
            const a64x_splice_import &im = b.imports[u.first_import + i];
            const char *sym = a64x_splice_str(&b, im.sym_off);
            char key[160];
            if (sym[0])
                snprintf(key, sizeof(key), "%s+%lld", sym, static_cast<long long>(im.addend));
            else
                snprintf(key, sizeof(key), "0x%llx",
                         static_cast<unsigned long long>(static_cast<int64_t>(im.target_va) + im.addend));
            auto it = import_mocks.find(key);
            if (it == import_mocks.end()) {
                fprintf(stderr, "LoadedUnit(%s): missing mock for import '%s'\n", unit_name, key);
                pthread_jit_write_protect_np(1);
                return false;
            }
            const uint64_t raw_target = reinterpret_cast<uint64_t>(it->second.ptr);
            uint64_t resolved = raw_target;
            if (it->second.is_code) {
                auto ct = code_tramps.find(key);
                if (ct != code_tramps.end()) {
                    resolved = ct->second;
                } else {
                    const uint64_t tramp_va = base + tramp_off;
                    writeU32(mem + tramp_off + 0,
                             0xD2800010u | (static_cast<uint32_t>((raw_target >> 0) & 0xFFFFu) << 5));
                    writeU32(mem + tramp_off + 4,
                             0xF2A00010u | (static_cast<uint32_t>((raw_target >> 16) & 0xFFFFu) << 5));
                    writeU32(mem + tramp_off + 8,
                             0xF2C00010u | (static_cast<uint32_t>((raw_target >> 32) & 0xFFFFu) << 5));
                    writeU32(mem + tramp_off + 12,
                             0xF2E00010u | (static_cast<uint32_t>((raw_target >> 48) & 0xFFFFu) << 5));
                    writeU32(mem + tramp_off + 16, 0xD61F0200u);
                    tramp_off += 20;
                    code_tramps[key] = tramp_va;
                    resolved = tramp_va;
                }
            }
            uint32_t orig = readU32(mem + im.insn_off), out = 0;
            bool ok = false;
            if (im.is_call <= A64X_SPLICE_IMP_BL) {
                ok = a64x_splice_patch_branch26(base + im.insn_off, resolved, im.is_call == A64X_SPLICE_IMP_BL, &out);
            } else if (im.is_call == A64X_SPLICE_IMP_PAGE21) {
                ok = a64x_splice_patch_adrp(orig, base + im.insn_off, resolved, &out);
            } else if (im.is_call == A64X_SPLICE_IMP_PAGEOFF12) {
                ok = a64x_splice_patch_pageoff12(orig, resolved, &out);
            }
            if (!ok) {
                fprintf(stderr, "LoadedUnit(%s): failed to patch import '%s' kind=%u pc=0x%llx tgt=0x%llx\n", unit_name,
                        key, im.is_call, static_cast<unsigned long long>(base + im.insn_off),
                        static_cast<unsigned long long>(resolved));
                pthread_jit_write_protect_np(1);
                return false;
            }
            writeU32(mem + im.insn_off, out);
        }
        sys_icache_invalidate(mem, map_size);
        pthread_jit_write_protect_np(1);
        return true;
    }

    template <typename Fn> Fn entry(const char *sym) const
    {
        const a64x_splice_unit &u = bundle->units[unit_idx];
        for (uint32_t i = 0; i < u.nentries; i++) {
            const a64x_splice_entry &e = bundle->entries[u.first_entry + i];
            if (strcmp(a64x_splice_str(bundle, e.sym_off), sym) == 0)
                return reinterpret_cast<Fn>(mem + e.code_off);
        }
        return nullptr;
    }

    template <typename Fn> Fn entryVa(uint64_t va) const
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

struct JitSnippet {
    uint8_t *mem = nullptr;
    size_t map_size = 16384;

    ~JitSnippet()
    {
        if (mem)
            munmap(mem, map_size);
    }

    bool emit(const std::vector<uint32_t> &words)
    {
        void *p = mmap(nullptr, map_size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED)
            return false;
        mem = static_cast<uint8_t *>(p);
        pthread_jit_write_protect_np(0);
        for (size_t i = 0; i < words.size(); i++)
            writeU32(mem + i * 4, words[i]);
        sys_icache_invalidate(mem, map_size);
        pthread_jit_write_protect_np(1);
        return true;
    }

    template <typename Fn> Fn fn(size_t word_off = 0) const
    {
        return reinterpret_cast<Fn>(mem + word_off * 4);
    }
};

inline const a64x_splice_inplace *findInplace(const a64x_splice_bundle &b, const char *dylib, const char *sym,
                                              uint64_t va, uint32_t off)
{
    for (uint32_t i = 0; i < b.ninplace; i++) {
        const a64x_splice_inplace &ip = b.inplace[i];
        if (strcmp(a64x_splice_str(&b, ip.dylib_off), dylib) != 0)
            continue;
        if (strcmp(a64x_splice_str(&b, ip.sym_off), sym) != 0)
            continue;
        if (ip.target_va == va && ip.offset == off)
            return &ip;
    }
    return nullptr;
}

inline std::vector<uint32_t> inplacePatchWords(const a64x_splice_bundle &b, const a64x_splice_inplace *ip)
{
    std::vector<uint32_t> out(ip->nwords);
    for (uint32_t i = 0; i < ip->nwords; i++)
        out[i] = readU32(b.code + ip->patch_off + i * 4);
    return out;
}

}  // namespace switch_test

#endif
