// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_BOLT_ARENA_H
#define SWITCH_BOLT_ARENA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Must match translate/arm64e/opt/bolt_pack.h exactly. */
#define SWITCH_BOLT_ARENA_MAGIC   0x544C4F4231415357ULL /* "WSA1BOLT" little-endian */
#define SWITCH_BOLT_ARENA_VERSION 1u
#define SWITCH_BOLT_ARENA_MAX     64u

#define SWITCH_BOLT_ARENA_FLAG_L2_2M  (1u << 0)
#define SWITCH_BOLT_ARENA_FLAG_HINT64 (1u << 1)

#define SWITCH_BOLT_L2_BLOCK_BYTES  (2ULL << 20)
#define SWITCH_BOLT_HINT64_BYTES    (64ULL << 10)
#define SWITCH_BOLT_WIRED_CAP_BYTES (16ULL << 20)

struct switch_bolt_arena_entry {
    uint64_t unslid_va;
    uint64_t size;
    uint32_t flags;
    uint32_t clone_count;
    uint64_t hot_bytes;
};

struct switch_bolt_arena_table {
    uint64_t magic;
    uint32_t version;
    uint32_t count;
    uint64_t hdr_unslid_va;
    uint64_t total_hot_bytes;
    uint64_t total_cold_bytes;
    uint32_t total_hot_funcs;
    uint32_t total_cold_sunk;
    struct switch_bolt_arena_entry entries[SWITCH_BOLT_ARENA_MAX];
};

static inline bool switch_bolt_arena_table_valid(const struct switch_bolt_arena_table *tbl, uint64_t expected_hdr_va)
{
    if (tbl == NULL || tbl->magic != SWITCH_BOLT_ARENA_MAGIC || tbl->version != SWITCH_BOLT_ARENA_VERSION ||
        tbl->count == 0u || tbl->count > SWITCH_BOLT_ARENA_MAX || tbl->hdr_unslid_va != expected_hdr_va) {
        return false;
    }
    uint64_t prev_end = 0;
    for (uint32_t i = 0; i < tbl->count; ++i) {
        const struct switch_bolt_arena_entry *e = &tbl->entries[i];
        if (e->size == 0 || e->unslid_va == 0 || e->unslid_va + e->size < e->unslid_va || e->hot_bytes > e->size) {
            return false;
        }
        if ((e->flags & ~(SWITCH_BOLT_ARENA_FLAG_L2_2M | SWITCH_BOLT_ARENA_FLAG_HINT64)) != 0u || e->flags == 0u) {
            return false;
        }
        const uint64_t align =
            (e->flags & SWITCH_BOLT_ARENA_FLAG_L2_2M) ? SWITCH_BOLT_L2_BLOCK_BYTES : SWITCH_BOLT_HINT64_BYTES;
        if ((e->unslid_va & (align - 1ULL)) != 0ULL || (e->size & (align - 1ULL)) != 0ULL) {
            return false;
        }
        if (i > 0u && prev_end > e->unslid_va) {
            return false;
        }
        prev_end = e->unslid_va + e->size;
    }
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_BOLT_ARENA_H */
