/*
 * a64kext: translate the kexts of a prelinked kernel (kernel mode, PAC as the identity, LSE/FP stubs, corecrypto's
 * MSR DIT/SSBS/PAN), each kext's stubs in its own block of one stub region after the kexts' text.
 *
 *   a64kext BLOB BLOB_VA JOBS STUBS_VA OUT_BLOB OUT_STUBS
 *
 * BLOB: the kexts' coalesced __TEXT_EXEC bytes as laid out at BLOB_VA (other bytes are not touched).
 * JOBS: per kext "K <id>", then "R <va> <size>" per instruction section, "F <va>" per function start, "E".
 * Prints one line per kext: "S <id> <words> <changed> <stub_first_word> <stub_end_word> <class>=<rw>/<stub>/<left> ..."
 */
#include "../a64x/a64x.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KEXT_NOP      0xD503201Fu
#define KEXT_SH_BUCKS 4096u
#define KEXT_WIDE     2000

struct job {
    char id[160];
    uint64_t r[64][2];
    int nr;
    uint64_t *f;
    size_t nf, capf;
};

struct khole {
    uint64_t idx;
    uint8_t size;
    uint8_t used;
};

struct ksite {
    uint64_t idx;
    uint32_t w, dead, vdead;
    uint8_t cls, lr_dead;
};

struct kshared {
    uint32_t w;
    uint8_t var;
    uint64_t va;
    struct kshared *next;
};

struct kunit {
    uint64_t idx;
    uint32_t len;
    int64_t hole_idx;
};

static const struct job *cur;
static uint8_t *island;
static uint64_t island_lo, island_words;

static inline bool bit_get(const uint8_t *b, uint64_t k)
{
    return (b[k >> 3] & (1u << (k & 7))) != 0;
}

static inline void bit_set(uint8_t *b, uint64_t k)
{
    b[k >> 3] |= (uint8_t)(1u << (k & 7));
}

static inline uint32_t enc_bl(uint64_t from, uint64_t to)
{
    int64_t d = (int64_t)(to - from);
    if (d < -(1LL << 27) || d >= (1LL << 27) || (d & 3))
        return 0;
    return 0x94000000u | ((uint32_t)(d >> 2) & 0x3FFFFFFu);
}

static bool is_code(void *ctx, uint64_t va)
{
    (void)ctx;
    if (island && va >= island_lo && (va - island_lo) / 4 < island_words) {
        uint64_t w = (va - island_lo) / 4;
        if (bit_get(island, w))
            return false;
    }
    for (int i = 0; i < cur->nr; i++)
        if (va >= cur->r[i][0] && va < cur->r[i][0] + cur->r[i][1])
            return true;
    return false;
}

static bool is_stub_class(enum a64x_class c, uint32_t w)
{
    uint32_t one;
    return c == A64X_LSE_CAS || c == A64X_LSE_CASP || c == A64X_LSE_LDOP || c == A64X_LSE_SWP || c == A64X_JSCVT ||
           c == A64X_FCMA || c == A64X_RDM || c == A64X_SB ||
           ((c == A64X_PAC_LDRA || c == A64X_FP16) && !a64x_rewrite1(w, &one));
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static uint8_t *slurp(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    if (!f) {
        perror(p);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    *n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(*n + 8);
    if (fread(b, 1, *n, f) != *n) {
        perror(p);
        exit(1);
    }
    fclose(f);
    return b;
}

static uint32_t kext_shared_dead_mask(uint8_t var)
{
    if (var & 1)
        return (1u << 16) | (1u << 17);
    if (var & 4)
        return 1u << 16;
    if (var & 8)
        return 1u << 17;
    return 0;
}

static uint8_t kext_shared_gvar(uint32_t w, uint32_t dead)
{
    if ((dead & ((1u << 16) | (1u << 17))) == ((1u << 16) | (1u << 17)))
        return 1;
    uint32_t st[A64X_STUB_MAX];
    int n0 = a64x_stub_ex(w, 0x100000, 0x200000, 0, 0, A64X_STUB_SHARED | A64X_STUB_NO_REDZONE, st, A64X_STUB_MAX);
    if (n0 <= 0 || !a64x_stub_spills(st, n0))
        return 0;
    if (dead & (1u << 16)) {
        int n1 = a64x_stub_ex(w, 0x100000, 0x200000, 1u << 16, 0, A64X_STUB_SHARED | A64X_STUB_NO_REDZONE, st,
                              A64X_STUB_MAX);
        if (n1 > 0 && !a64x_stub_spills(st, n1))
            return 4;
    }
    if (dead & (1u << 17)) {
        int n1 = a64x_stub_ex(w, 0x100000, 0x200000, 1u << 17, 0, A64X_STUB_SHARED | A64X_STUB_NO_REDZONE, st,
                              A64X_STUB_MAX);
        if (n1 > 0 && !a64x_stub_spills(st, n1))
            return 8;
    }
    return 0;
}

static uint32_t kext_vtemps_of(uint32_t w)
{
    uint32_t st[A64X_STUB_MAX], m = 0, r, wr;
    int n = a64x_stub_ex(w, 0x100000, 0x200000, (1u << 16) | (1u << 17), 0xFFFF0000u,
                         A64X_STUB_SHARED | A64X_STUB_NO_REDZONE, st, A64X_STUB_MAX);
    for (int k = 0; k < n && k < A64X_STUB_MAX; k++) {
        a64x_vregs_public(st[k], &r, &wr);
        m |= r | wr;
    }
    uint32_t ops = (1u << (w & 31)) | (1u << ((w >> 5) & 31)) | (1u << ((w >> 16) & 31)) | (1u << ((w >> 16) & 15)) |
                   (1u << ((w >> 10) & 31));
    return m & 0xFFFF0000u & ~ops;
}

static bool dead_check_skip_ok(const uint32_t *inbuf, uint64_t nw, uint64_t k, uint64_t lo, uint64_t *first_out)
{
    if (k >= nw || !a64x_is_dead_check_skip(inbuf, (uint32_t)nw, (uint32_t)k, lo))
        return false;
    uint64_t first = (inbuf[k] & ~1u) == 0xB6F00050u ? k - 2 : k - 4;
    for (uint64_t q = first; q <= k + 1; q++)
        if (!is_code(NULL, lo + 4 * q))
            return false;
    *first_out = first;
    return true;
}

static int64_t find_hole_at(const struct khole *holes, size_t nholes, uint64_t idx)
{
    size_t lo = 0, hi = nholes;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (holes[mid].idx < idx)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < nholes && holes[lo].idx == idx && !holes[lo].used)
        return (int64_t)lo;
    return -1;
}

static uint32_t chk_len_of(uint32_t head)
{
    return (head == 0xD50323FFu || head == 0xD50323BFu) ? 4u : 6u;
}

static bool find_kext_inline_window(uint64_t sidx, uint32_t need, uint32_t max_win, bool allow_checks,
                                    const uint32_t *inbuf, uint64_t nw, uint64_t lo, const uint8_t *refbits,
                                    const uint8_t *chk_head, const uint8_t *chk_body, const uint8_t *inlined,
                                    const struct khole *holes, size_t nholes, uint64_t *win_lo_out, uint32_t *win_w_out,
                                    int64_t hole_out[A64X_STUB_MAX], int *nhole_out)
{
    if (bit_get(inlined, sidx))
        return false;
    struct kunit left[A64X_STUB_MAX], right[A64X_STUB_MAX];
    int nl = 0, nr = 0;
    uint32_t lw = 0, rw = 0;
    uint64_t cur_i = sidx + 1;
    while (rw < need - 1 && nr < A64X_STUB_MAX && cur_i < nw) {
        if (bit_get(refbits, cur_i) || !is_code(NULL, lo + 4 * cur_i) || bit_get(inlined, cur_i))
            break;
        if (bit_get(chk_head, cur_i)) {
            if (!allow_checks)
                break;
            uint32_t clen = chk_len_of(inbuf[cur_i]);
            int64_t hi = find_hole_at(holes, nholes, cur_i + 1);
            if (hi < 0 || cur_i + clen > nw)
                break;
            bool ok = true;
            for (uint32_t j = 0; j < clen && ok; j++)
                if (!is_code(NULL, lo + 4 * (cur_i + j)) || bit_get(inlined, cur_i + j) || bit_get(refbits, cur_i + j))
                    ok = false;
            if (!ok)
                break;
            right[nr++] = (struct kunit){cur_i, clen, hi};
            rw += clen;
            cur_i += clen;
            continue;
        }
        if (bit_get(chk_body, cur_i) || !a64x_is_pac_nop(inbuf[cur_i]))
            break;
        right[nr++] = (struct kunit){cur_i, 1, -1};
        rw++;
        cur_i++;
    }
    if (!bit_get(refbits, sidx)) {
        cur_i = sidx;
        while (lw < need - 1 && nl < A64X_STUB_MAX && cur_i > 0) {
            uint64_t prev = cur_i - 1;
            if (!is_code(NULL, lo + 4 * prev) || bit_get(inlined, prev))
                break;
            if (bit_get(chk_body, prev)) {
                if (!allow_checks)
                    break;
                uint64_t head = 0;
                uint32_t clen = 0;
                if (prev >= 3 && bit_get(chk_head, prev - 3) && chk_len_of(inbuf[prev - 3]) == 4) {
                    head = prev - 3;
                    clen = 4;
                } else if (prev >= 5 && bit_get(chk_head, prev - 5) && chk_len_of(inbuf[prev - 5]) == 6) {
                    head = prev - 5;
                    clen = 6;
                } else {
                    break;
                }
                int64_t hi = find_hole_at(holes, nholes, head + 1);
                if (hi < 0)
                    break;
                bool ok = true;
                for (uint32_t j = 0; j < clen && ok; j++) {
                    if (!is_code(NULL, lo + 4 * (head + j)) || bit_get(inlined, head + j))
                        ok = false;
                    if (j > 0 && bit_get(refbits, head + j))
                        ok = false;
                }
                if (!ok)
                    break;
                left[nl++] = (struct kunit){head, clen, hi};
                lw += clen;
                cur_i = head;
                if (bit_get(refbits, head))
                    break;
                continue;
            }
            if (!a64x_is_pac_nop(inbuf[prev]))
                break;
            left[nl++] = (struct kunit){prev, 1, -1};
            lw++;
            cur_i = prev;
            if (bit_get(refbits, prev))
                break;
        }
    }
    if (lw + 1u + rw < need)
        return false;
    int best_li = -1, best_ri = -1;
    uint32_t best_chks = UINT32_MAX, best_w = UINT32_MAX;
    uint32_t lsum = 0, lchk = 0;
    for (int li = 0; li <= nl; li++) {
        if (li > 0) {
            lsum += left[li - 1].len;
            lchk += left[li - 1].hole_idx >= 0 ? 1u : 0u;
        }
        uint32_t rsum = 0, rchk = 0;
        for (int ri = 0; ri <= nr; ri++) {
            if (ri > 0) {
                rsum += right[ri - 1].len;
                rchk += right[ri - 1].hole_idx >= 0 ? 1u : 0u;
            }
            uint32_t tot = lsum + 1u + rsum;
            if (tot < need || tot > max_win)
                continue;
            uint32_t chks = lchk + rchk;
            if (chks < best_chks || (chks == best_chks && tot < best_w) ||
                (chks == best_chks && tot == best_w && li < best_li)) {
                best_chks = chks;
                best_w = tot;
                best_li = li;
                best_ri = ri;
            }
        }
    }
    if (best_li < 0)
        return false;
    int nh = 0;
    for (int i = 0; i < best_li; i++)
        if (left[i].hole_idx >= 0)
            hole_out[nh++] = left[i].hole_idx;
    for (int i = 0; i < best_ri; i++)
        if (right[i].hole_idx >= 0)
            hole_out[nh++] = right[i].hole_idx;
    *win_lo_out = best_li ? left[best_li - 1].idx : sidx;
    *win_w_out = best_w;
    *nhole_out = nh;
    return true;
}

static int64_t find_near_hole(const struct khole *holes, size_t nholes, uint64_t near_idx, uint32_t need,
                              uint64_t max_words)
{
    size_t lo = 0, hi = nholes;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (holes[mid].idx < near_idx)
            lo = mid + 1;
        else
            hi = mid;
    }
    int64_t best = -1;
    uint64_t best_d = UINT64_MAX;
    for (int dir = 0; dir < 2; dir++) {
        int64_t i = dir == 0 ? (int64_t)lo - 1 : (int64_t)lo;
        while (i >= 0 && i < (int64_t)nholes) {
            uint64_t d = holes[i].idx >= near_idx ? holes[i].idx - near_idx : near_idx - holes[i].idx;
            if (d > max_words || d >= best_d)
                break;
            if (!holes[i].used && holes[i].size >= need) {
                best = i;
                best_d = d;
                break;
            }
            i += dir == 0 ? -1 : 1;
        }
    }
    return best;
}

static void fn_bounds(const struct job *j, uint64_t va, uint64_t lo, uint64_t hi, uint64_t *fstart, uint64_t *fend)
{
    uint64_t slo = lo, shi = hi;
    for (int i = 0; i < j->nr; i++) {
        if (va >= j->r[i][0] && va < j->r[i][0] + j->r[i][1]) {
            slo = j->r[i][0];
            shi = j->r[i][0] + j->r[i][1];
            break;
        }
    }
    if (j->nf == 0) {
        *fstart = 0;
        *fend = 0;
        return;
    }
    size_t l = 0, h = j->nf;
    while (l < h) {
        size_t m = (l + h) / 2;
        if (j->f[m] <= va)
            l = m + 1;
        else
            h = m;
    }
    if (l == 0 || j->f[l - 1] < slo || j->f[l - 1] > va) {
        *fstart = 0;
        *fend = 0;
        return;
    }
    *fstart = j->f[l - 1];
    *fend = (l < j->nf && j->f[l] <= shi) ? j->f[l] : shi;
}

static bool kext_append_stub(uint32_t *stubs, uint32_t cap, uint32_t *cursor, const uint32_t *st, int n)
{
    if (n <= 0 || *cursor + (uint32_t)n > cap)
        return false;
    memcpy(stubs + *cursor, st, (size_t)n * 4);
    *cursor += (uint32_t)n;
    return true;
}

int a64x_cmd_kext(int argc, char **argv)
{
    if (argc != 7) {
        fprintf(stderr, "usage: a64kext BLOB BLOB_VA JOBS STUBS_VA OUT_BLOB OUT_STUBS\n");
        return 2;
    }
    size_t n;
    uint8_t *blob = slurp(argv[1], &n);
    uint64_t base = strtoull(argv[2], NULL, 0), stubs_va = strtoull(argv[4], NULL, 0);
    uint8_t *orig = malloc(n);
    memcpy(orig, blob, n);
    FILE *jf = fopen(argv[3], "r");
    if (!jf) {
        perror(argv[3]);
        return 1;
    }
    uint32_t cap = 1u << 22, *stubs = calloc(cap, 4), cursor = 0;
    void *walk_buf = malloc(A64X_WALK_BYTES(65536));
    struct a64x_walk walk = a64x_walk_in(walk_buf, 65536);
    char line[512];
    struct job j;
    memset(&j, 0, sizeof(j));
    while (fgets(line, sizeof(line), jf)) {
        if (line[0] == 'K') {
            memset(&j, 0, sizeof(j));
            sscanf(line + 2, "%159s", j.id);
            continue;
        }
        if (line[0] == 'R') {
            sscanf(line + 2, "%" SCNx64 " %" SCNx64, &j.r[j.nr][0], &j.r[j.nr][1]);
            j.nr++;
            continue;
        }
        if (line[0] == 'F') {
            if (j.nf == j.capf) {
                j.capf = j.capf ? 2 * j.capf : 1024;
                j.f = realloc(j.f, j.capf * 8);
            }
            sscanf(line + 2, "%" SCNx64, &j.f[j.nf++]);
            continue;
        }
        if (line[0] != 'E')
            continue;
        cur = &j;
        if (j.nf > 1) {
            qsort(j.f, j.nf, sizeof(uint64_t), cmp_u64);
            size_t u = 1;
            for (size_t k = 1; k < j.nf; k++)
                if (j.f[k] != j.f[u - 1])
                    j.f[u++] = j.f[k];
            j.nf = u;
        }
        uint64_t lo = UINT64_MAX, hi = 0;
        for (int i = 0; i < j.nr; i++) {
            if (j.r[i][0] < lo)
                lo = j.r[i][0];
            if (j.r[i][0] + j.r[i][1] > hi)
                hi = j.r[i][0] + j.r[i][1];
        }
        lo &= ~4095ull;
        hi = (hi + 4095) & ~4095ull;
        struct a64x_code_map cm = {NULL, is_code, A64X_MAP_KERNEL, NULL};
        island_lo = lo;
        island_words = (hi - lo) / 4;
        uint8_t *fsb = calloc(island_words / 8 + 1, 1);
        island = NULL;
        uint8_t *isl = calloc(island_words / 8 + 1, 1);
        for (size_t k = 0; k < j.nf; k++)
            if (j.f[k] >= lo && j.f[k] < hi)
                bit_set(fsb, (j.f[k] - lo) / 4);
        for (int i = 0; i < j.nr; i++) {
            uint64_t rlo = j.r[i][0], rhi = rlo + j.r[i][1];
            for (uint64_t va = rlo; va + 4 <= rhi; va += 4) {
                if (va < base || va - base + 4 > n)
                    continue;
                uint32_t insn;
                memcpy(&insn, orig + (va - base), 4);
                if (insn == 0xD503245Fu || insn == 0xD503249Fu || insn == 0xD50324DFu)
                    bit_set(fsb, (va - lo) / 4);
            }
        }
        uint32_t *inbuf = calloc(island_words + 1, 4);
        uint32_t *outbuf = calloc(island_words + 1, 4);
        for (uint64_t va = lo; va < hi; va += 4096) {
            if (va >= base && va - base < n) {
                size_t take = (va - base) + 4096 <= n ? 4096 : n - (va - base);
                memcpy(inbuf + (va - lo) / 4, orig + (va - base), take);
            }
        }
        struct a64x_islands is = {isl, fsb, 0, 0, false, false, 0, 0, 0, 0};
        for (uint64_t va = lo; va < hi; va += 4096)
            a64x_islands_page(&is, inbuf + (va - lo) / 4, 1024, (va - lo) / 4, va, &cm);
        a64x_islands_end(&is, island_words);
        island = isl;

        uint8_t *refbits = calloc(island_words / 8 + 1, 1);
        memcpy(refbits, fsb, island_words / 8 + 1);
        for (uint64_t k = 0; k < island_words; k++) {
            if (!is_code(NULL, lo + 4 * k))
                continue;
            uint64_t first_skip = 0;
            if (inbuf[k] == 0xD61F0200u && k >= 8) {
                uint64_t table, jbase, count;
                if (a64x_jump_table(&inbuf[k - 8], lo + 4 * k, &table, &jbase, &count)) {
                    for (uint64_t ti = 0; ti < count; ti++) {
                        uint64_t ea = table + 4 * ti;
                        if (ea < base || ea - base + 4 > n)
                            break;
                        int32_t rel;
                        memcpy(&rel, orig + (ea - base), 4);
                        uint64_t dst = jbase + (uint64_t)(int64_t)rel;
                        if (dst >= lo && dst < hi)
                            bit_set(refbits, (dst - lo) / 4);
                    }
                }
            }
            if (dead_check_skip_ok(inbuf, island_words, k, lo, &first_skip))
                continue;
            uint64_t to[1];
            if (a64x_code_refs(inbuf, (uint32_t)island_words, (uint32_t)k, lo, to) && to[0] >= lo && to[0] < hi)
                bit_set(refbits, (to[0] - lo) / 4);
        }
        for (uint64_t k = 0; k < island_words; k++) {
            uint64_t first_skip = 0;
            if (!dead_check_skip_ok(inbuf, island_words, k, lo, &first_skip))
                continue;
            bool entered = false;
            for (uint64_t q = first_skip + 1; q <= k + 1 && !entered; q++)
                entered = bit_get(refbits, q);
            if (entered && k + 2 < island_words)
                bit_set(refbits, k + 2);
        }

        struct a64x_stats st;
        memset(&st, 0, sizeof(st));
        uint8_t *chk_head = calloc(island_words / 8 + 1, 1);
        uint8_t *chk_body = calloc(island_words / 8 + 1, 1);
        uint8_t *inlined = calloc(island_words / 8 + 1, 1);
        struct khole *holes = NULL;
        size_t nholes = 0, capholes = 0;

        for (uint64_t pg = 0; pg < island_words; pg += 1024) {
            uint32_t chk_tmp[1024];
            a64x_translate_page(inbuf + pg, outbuf + pg, 1024, lo + 4 * pg, &cm, NULL, 0, &st);
            memcpy(chk_tmp, inbuf + pg, sizeof(chk_tmp));
            a64x_dead_checks(inbuf + pg, chk_tmp, 1024, lo + 4 * pg, &cm, NULL, NULL);
            for (uint32_t q = 0; q < 1024; q++) {
                if (chk_tmp[q] == inbuf[pg + q] || (chk_tmp[q] != 0x14000004u && chk_tmp[q] != 0x14000006u))
                    continue;
                uint32_t clen = chk_tmp[q] & 0xFu;
                uint64_t hx = pg + q;
                bool entered = false;
                for (uint32_t m = 1; m < clen && !entered; m++)
                    entered = bit_get(refbits, hx + m);
                if (entered)
                    continue;
                outbuf[hx] = chk_tmp[q];
                bit_set(chk_head, hx);
                for (uint32_t m = 0; m < clen; m++)
                    bit_set(chk_body, hx + m);
                if (nholes == capholes) {
                    capholes = capholes ? capholes * 2 : 256;
                    holes = realloc(holes, capholes * sizeof(*holes));
                }
                holes[nholes++] = (struct khole){hx + 1, (uint8_t)(clen - 1), 0};
            }
        }

        struct ksite *sites = NULL;
        size_t nsites = 0, capsites = 0;
        uint32_t cand = (1u << 16) | (1u << 17) | (1u << 30) | (0x7Fu << 9) | 0x1FFu | (0x3FFu << 19);
        for (uint64_t k = 0; k < island_words; k++) {
            uint64_t va = lo + 4 * k;
            if (!is_code(NULL, va))
                continue;
            uint32_t w = inbuf[k];
            enum a64x_class c = a64x_classify(w);
            if (!is_stub_class(c, w))
                continue;
            uint64_t fstart = 0, fend = 0;
            fn_bounds(&j, va, lo, hi, &fstart, &fend);
            uint32_t lr = 0, vd = 0;
            if (fstart && fend > fstart && fend <= hi && fend - fstart <= 4u * 65536) {
                uint64_t fi = (fstart - lo) / 4;
                int fn = (int)((fend - fstart) / 4);
                int at = (int)(k - fi);
                lr = a64x_dead_regs_flow_fn(inbuf + fi, fn, at, cand, KEXT_WIDE, &walk);
                if (a64x_class_uses_vtemps(c))
                    vd = a64x_dead_vregs_flow(inbuf + fi, fn, at, 0xFFFFFFFFu, KEXT_WIDE, true, &walk);
            } else {
                uint64_t avail = island_words - k;
                int wn = (int)(avail < 16384 ? avail : 16384);
                lr = a64x_dead_regs_flow(inbuf + k, wn, 0, cand, KEXT_WIDE, &walk);
                if (a64x_class_uses_vtemps(c))
                    vd = a64x_dead_vregs_flow(inbuf + k, wn, 0, 0xFFFFFFFFu, KEXT_WIDE, false, &walk);
            }
            if (nsites == capsites) {
                capsites = capsites ? capsites * 2 : 512;
                sites = realloc(sites, capsites * sizeof(*sites));
            }
            sites[nsites++] =
                (struct ksite){k,  w,          lr & ~(1u << 30),
                               vd, (uint8_t)c, (uint8_t)(((lr >> 30) & 1) && !(a64x_stub_gprs(w) & (1u << 30)))};
        }

        uint8_t *done = calloc(nsites + 1, 1);
        uint32_t first = cursor;

        for (int allow_chk = 0; allow_chk < 2; allow_chk++) {
            for (size_t si = 0; si < nsites; si++) {
                if (done[si])
                    continue;
                const struct ksite *s = &sites[si];
                uint32_t buf[A64X_STUB_MAX];
                int nb = a64x_class_is_lse((enum a64x_class)s->cls)
                             ? a64x_inline_lse(s->w, s->dead, buf, A64X_STUB_MAX)
                             : a64x_inline_tiny(s->w, s->dead, s->vdead, buf, A64X_STUB_MAX);
                uint32_t max_win = a64x_class_is_lse((enum a64x_class)s->cls) ? A64X_STUB_MAX : 7u;
                if (nb <= 0 || nb > A64X_STUB_MAX)
                    continue;
                uint64_t win_lo = 0;
                uint32_t win_w = 0;
                int64_t hlist[A64X_STUB_MAX];
                int nh = 0;
                if (!find_kext_inline_window(s->idx, (uint32_t)nb, max_win, allow_chk != 0, inbuf, island_words, lo,
                                             refbits, chk_head, chk_body, inlined, holes, nholes, &win_lo, &win_w,
                                             hlist, &nh))
                    continue;
                for (int h = 0; h < nh; h++)
                    holes[hlist[h]].used = 1;
                for (uint32_t m = 0; m < win_w; m++) {
                    bit_set(inlined, win_lo + m);
                    outbuf[win_lo + m] = m < (uint32_t)nb ? buf[m] : KEXT_NOP;
                }
                done[si] = 1;
                st.stubs[s->cls]++;
                if (st.left[s->cls])
                    st.left[s->cls]--;
            }
        }

        for (int allow_chk = 0; allow_chk < 2; allow_chk++) {
            for (size_t si = 0; si < nsites; si++) {
                if (done[si] || (enum a64x_class)sites[si].cls != A64X_LSE_CAS)
                    continue;
                const struct ksite *s = &sites[si];
                int fln = 0;
                int fn = a64x_inline_cas_split(s->w, s->dead, lo + 4 * s->idx, lo + 4 * s->idx + 0x100,
                                               lo + 4 * s->idx + 0x100, NULL, 8, NULL, 8, &fln);
                if (fn <= 0 || fln <= 0)
                    continue;
                uint64_t win_lo = 0;
                uint32_t win_w = 0;
                int64_t hlist[A64X_STUB_MAX];
                int nh = 0;
                if (!find_kext_inline_window(s->idx, (uint32_t)fn, A64X_STUB_MAX, allow_chk != 0, inbuf, island_words,
                                             lo, refbits, chk_head, chk_body, inlined, holes, nholes, &win_lo, &win_w,
                                             hlist, &nh))
                    continue;
                for (int h = 0; h < nh; h++)
                    holes[hlist[h]].used = 1;
                uint64_t wlo_va = lo + 4 * win_lo, whi_va = lo + 4 * (win_lo + win_w);
                uint32_t fast[8], fail[8];
                int64_t fhole = find_near_hole(holes, nholes, win_lo, (uint32_t)fln, 240u << 10);
                bool placed = false;
                if (fhole >= 0) {
                    uint64_t fail_va = lo + 4 * holes[fhole].idx;
                    if (a64x_inline_cas_split(s->w, s->dead, wlo_va, whi_va, fail_va, fast, 8, fail, 8, &fln) > 0) {
                        holes[fhole].used = 1;
                        for (int m = 0; m < fln; m++)
                            outbuf[holes[fhole].idx + (uint64_t)m] = fail[m];
                        placed = true;
                    }
                }
                if (!placed) {
                    uint64_t fail_va = stubs_va + 4ull * cursor;
                    if (a64x_inline_cas_split(s->w, s->dead, wlo_va, whi_va, fail_va, fast, 8, fail, 8, &fln) > 0 &&
                        kext_append_stub(stubs, cap, &cursor, fail, fln))
                        placed = true;
                }
                if (!placed) {
                    for (int h = 0; h < nh; h++)
                        holes[hlist[h]].used = 0;
                    continue;
                }
                for (uint32_t m = 0; m < win_w; m++) {
                    bit_set(inlined, win_lo + m);
                    outbuf[win_lo + m] = m < (uint32_t)fn ? fast[m] : KEXT_NOP;
                }
                done[si] = 1;
                st.stubs[s->cls]++;
                if (st.left[s->cls])
                    st.left[s->cls]--;
            }
        }

        for (size_t i = 0; i < nholes; i++) {
            if (holes[i].used || (holes[i].size != 3 && holes[i].size != 5))
                continue;
            uint64_t hx = holes[i].idx - 1;
            uint64_t tx = holes[i].idx + holes[i].size;
            if (tx >= island_words || !is_code(NULL, lo + 4 * tx) || bit_get(refbits, tx) || bit_get(inlined, tx) ||
                bit_get(chk_head, tx) || bit_get(chk_body, tx))
                continue;
            uint32_t hoisted = 0;
            if (!a64x_hoist_terminator(inbuf[hx], inbuf[tx], lo + 4 * tx, lo + 4 * hx, &hoisted))
                continue;
            outbuf[hx] = hoisted;
            outbuf[tx] = KEXT_NOP;
            holes[i].size++;
        }

        struct kshared **shtab = calloc(KEXT_SH_BUCKS, sizeof(*shtab));
        for (size_t si = 0; si < nsites; si++) {
            if (done[si])
                continue;
            const struct ksite *s = &sites[si];
            uint64_t va = lo + 4 * s->idx;
            bool ok = false;
            if (s->lr_dead && (enum a64x_class)s->cls != A64X_PAC_LDRA) {
                uint8_t gvar = kext_shared_gvar(s->w, s->dead);
                uint32_t sh_dead = kext_shared_dead_mask(gvar);
                bool prefer_local = false;
                if (a64x_class_is_lse((enum a64x_class)s->cls) && (s->dead & ~sh_dead)) {
                    uint32_t st_sh[A64X_STUB_MAX], st_loc[A64X_STUB_MAX];
                    int n_sh = a64x_stub_ex(s->w, va, va + 8, sh_dead, 0, A64X_STUB_SHARED | A64X_STUB_NO_REDZONE,
                                            st_sh, A64X_STUB_MAX);
                    int n_loc = a64x_stub_ex(s->w, va, va + 8, s->dead, 0, A64X_STUB_NO_REDZONE, st_loc, A64X_STUB_MAX);
                    if (n_sh > 0 && a64x_stub_spills(st_sh, n_sh) && n_loc > 0 && !a64x_stub_spills(st_loc, n_loc))
                        prefer_local = true;
                }
                if (!prefer_local) {
                    uint32_t vt = a64x_class_uses_vtemps((enum a64x_class)s->cls) ? kext_vtemps_of(s->w) : 0;
                    bool vfree = vt && (s->vdead & vt) == vt;
                    uint8_t var = (uint8_t)(gvar | (vfree ? 2 : 0));
                    uint32_t key = (s->w * 2654435761u ^ var) & (KEXT_SH_BUCKS - 1);
                    uint64_t sva = 0;
                    for (struct kshared *e = shtab[key]; e; e = e->next) {
                        if (e->w == s->w && e->var == var && enc_bl(va, e->va)) {
                            sva = e->va;
                            break;
                        }
                    }
                    if (!sva) {
                        uint32_t sbuf[A64X_STUB_MAX];
                        uint64_t cand_va = stubs_va + 4ull * cursor;
                        int sn = a64x_stub_ex(s->w, va, cand_va, sh_dead, vfree ? 0xFFFF0000u : 0,
                                              A64X_STUB_SHARED | A64X_STUB_NO_REDZONE, sbuf, A64X_STUB_MAX);
                        if (sn > 0 && sn <= A64X_STUB_MAX && enc_bl(va, cand_va) &&
                            kext_append_stub(stubs, cap, &cursor, sbuf, sn)) {
                            sva = cand_va;
                            struct kshared *e = malloc(sizeof(*e));
                            *e = (struct kshared){s->w, var, sva, shtab[key]};
                            shtab[key] = e;
                        }
                    }
                    if (sva) {
                        outbuf[s->idx] = enc_bl(va, sva);
                        ok = true;
                    }
                }
            }
            if (!ok) {
                uint32_t sbuf[A64X_STUB_MAX];
                int sn = a64x_stub_ex(s->w, va, va + 8, s->dead, s->vdead, A64X_STUB_NO_REDZONE, sbuf, A64X_STUB_MAX);
                if (sn > 0 && sn <= A64X_STUB_MAX) {
                    int64_t h = sn <= 6 ? find_near_hole(holes, nholes, s->idx, (uint32_t)sn, 4096) : -1;
                    if (h >= 0) {
                        uint64_t hva = lo + 4 * holes[h].idx;
                        uint32_t br = a64x_branch(va, hva);
                        if (br && a64x_stub_ex(s->w, va, hva, s->dead, s->vdead, A64X_STUB_NO_REDZONE, sbuf,
                                               A64X_STUB_MAX) == sn) {
                            holes[h].used = 1;
                            for (int m = 0; m < sn; m++)
                                outbuf[holes[h].idx + (uint64_t)m] = sbuf[m];
                            outbuf[s->idx] = br;
                            ok = true;
                        }
                    }
                    if (!ok) {
                        uint64_t sva = stubs_va + 4ull * cursor;
                        uint32_t br = a64x_branch(va, sva);
                        if (br &&
                            a64x_stub_ex(s->w, va, sva, s->dead, s->vdead, A64X_STUB_NO_REDZONE, sbuf, A64X_STUB_MAX) ==
                                sn &&
                            kext_append_stub(stubs, cap, &cursor, sbuf, sn)) {
                            outbuf[s->idx] = br;
                            ok = true;
                        }
                    }
                }
            }
            if (ok) {
                st.stubs[s->cls]++;
                if (st.left[s->cls])
                    st.left[s->cls]--;
            }
        }
        for (uint32_t bi = 0; bi < KEXT_SH_BUCKS; bi++) {
            struct kshared *e = shtab[bi];
            while (e) {
                struct kshared *nx = e->next;
                free(e);
                e = nx;
            }
        }
        free(shtab);

        uint64_t words = 0, changed = 0;
        for (uint64_t k = 0; k < island_words; k++) {
            uint64_t va = lo + 4 * k;
            if (va < base || va - base + 4 > n)
                continue;
            bool mine = false;
            for (int i = 0; i < j.nr; i++)
                if (va >= j.r[i][0] && va < j.r[i][0] + j.r[i][1])
                    mine = true;
            if (!mine)
                continue;
            words++;
            if (inbuf[k] != outbuf[k]) {
                changed++;
                memcpy(blob + (va - base), &outbuf[k], 4);
            }
        }
        for (uint64_t w = 0; w < island_words; w++) {
            if (!bit_get(isl, w))
                continue;
            uint64_t e = w;
            while (e + 1 < island_words && bit_get(isl, e + 1))
                e++;
            printf("I %" PRIx64 " %" PRIu64 "\n", lo + 4 * w, e - w + 1);
            w = e;
        }
        printf("S %s %" PRIu64 " %" PRIu64 " %u %u islands=%" PRIu64, j.id, words, changed, first, cursor, is.words);
        for (int c = 1; c < A64X_NCLASSES; c++)
            if (st.rewrite1[c] || st.stubs[c] || st.left[c])
                printf(" %s=%" PRIu64 "/%" PRIu64 "/%" PRIu64, a64x_class_name(c), st.rewrite1[c], st.stubs[c],
                       st.left[c]);
        printf("\n");

        free(done);
        free(sites);
        free(holes);
        free(inlined);
        free(chk_body);
        free(chk_head);
        free(refbits);
        free(outbuf);
        free(inbuf);
        free(fsb);
        free(isl);
        island = NULL;
        free(j.f);
        j.f = NULL;
    }
    free(walk_buf);
    fclose(jf);
    FILE *o = fopen(argv[5], "wb");
    fwrite(blob, 1, n, o);
    fclose(o);
    o = fopen(argv[6], "wb");
    fwrite(stubs, 4, cursor, o);
    fclose(o);
    free(stubs);
    free(orig);
    free(blob);
    return 0;
}
