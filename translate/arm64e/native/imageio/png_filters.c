#include "pngpriv.h"

#include <arm_neon.h>

/* ImageIO compiles libpng with -fbounds-safety (__bidi_indexable), so every
 * row-filter function receives (row_info, row, row_end, prev_row, prev_row_end).
 * Upstream filter_neon_intrinsics.c reads/writes full vector chunks past
 * rowbytes, so we restrict NEON passes to strictly in-bounds prefixes and
 * finish the tail in scalar. */

static inline void check_row_bounds(const uint8_t *ptr, const uint8_t *end, size_t n)
{
    if (ptr > end || n > (size_t)(end - ptr)) {
        __builtin_trap();
    }
}

static inline uint8_t paeth_pred(int a, int b, int c)
{
    int p = b - c;
    int pc = a - c;
    int pa = p < 0 ? -p : p;
    int pb = pc < 0 ? -pc : pc;
    pc = p + pc;
    if (pc < 0)
        pc = -pc;
    if (pb < pa) {
        pa = pb;
        a = b;
    }
    if (pc < pa)
        a = c;
    return (uint8_t)a;
}

static void filter_up_impl(size_t n, uint8_t *row, const uint8_t *prev)
{
    size_t vec_n = n & ~(size_t)15;
    if (vec_n != 0) {
        png_row_info ri = {.rowbytes = vec_n};
        png_read_filter_row_up_neon(&ri, row, prev);
    }
    for (size_t i = vec_n; i < n; i++) {
        row[i] = (uint8_t)(row[i] + prev[i]);
    }
}

static void filter_sub4_impl(size_t n, uint8_t *row)
{
    size_t vec_n = n & ~(size_t)15;
    if (vec_n != 0) {
        png_row_info ri = {.rowbytes = vec_n};
        png_read_filter_row_sub4_neon(&ri, row, row);
    }
    for (size_t i = (vec_n < 4 ? 4 : vec_n); i < n; i++) {
        row[i] = (uint8_t)(row[i] + row[i - 4]);
    }
}

static void filter_sub3_impl(size_t n, uint8_t *row)
{
    size_t vec_n = 0;
    /* sub3_neon prefetches rp + 12 (16 bytes) and writes 4 bytes on the final
   * 3-byte pixel, so keep vec_n + 16 <= n and preserve the 1-byte overwrite. */
    if (n >= 28) {
        vec_n = ((n - 16) / 12) * 12;
        uint8_t saved = row[vec_n];
        png_row_info ri = {.rowbytes = vec_n};
        png_read_filter_row_sub3_neon(&ri, row, row);
        row[vec_n] = saved;
    }
    for (size_t i = (vec_n < 3 ? 3 : vec_n); i < n; i++) {
        row[i] = (uint8_t)(row[i] + row[i - 3]);
    }
}

static void filter_avg4_impl(size_t n, uint8_t *row, const uint8_t *prev)
{
    size_t vec_n = n & ~(size_t)15;
    if (vec_n != 0) {
        png_row_info ri = {.rowbytes = vec_n};
        png_read_filter_row_avg4_neon(&ri, row, prev);
    }
    size_t i = vec_n;
    if (i == 0) {
        size_t first = n < 4 ? n : 4;
        for (; i < first; i++) {
            row[i] = (uint8_t)(row[i] + (prev[i] >> 1));
        }
    }
    for (; i < n; i++) {
        row[i] = (uint8_t)(row[i] + (((int)row[i - 4] + (int)prev[i]) >> 1));
    }
}

static void filter_avg3_impl(size_t n, uint8_t *row, const uint8_t *prev)
{
    size_t vec_n = 0;
    if (n >= 28) {
        vec_n = ((n - 16) / 12) * 12;
        uint8_t saved = row[vec_n];
        png_row_info ri = {.rowbytes = vec_n};
        png_read_filter_row_avg3_neon(&ri, row, prev);
        row[vec_n] = saved;
    }
    size_t i = vec_n;
    if (i == 0) {
        size_t first = n < 3 ? n : 3;
        for (; i < first; i++) {
            row[i] = (uint8_t)(row[i] + (prev[i] >> 1));
        }
    }
    for (; i < n; i++) {
        row[i] = (uint8_t)(row[i] + (((int)row[i - 3] + (int)prev[i]) >> 1));
    }
}

static void filter_paeth4_impl(size_t n, uint8_t *row, const uint8_t *prev)
{
    size_t vec_n = n & ~(size_t)15;
    if (vec_n != 0) {
        png_row_info ri = {.rowbytes = vec_n};
        png_read_filter_row_paeth4_neon(&ri, row, prev);
    }
    size_t i = vec_n;
    if (i == 0) {
        size_t first = n < 4 ? n : 4;
        for (; i < first; i++) {
            row[i] = (uint8_t)(row[i] + prev[i]);
        }
    }
    for (; i < n; i++) {
        row[i] = (uint8_t)(row[i] + paeth_pred(row[i - 4], prev[i], prev[i - 4]));
    }
}

static void filter_paeth3_impl(size_t n, uint8_t *row, const uint8_t *prev)
{
    size_t vec_n = 0;
    if (n >= 28) {
        vec_n = ((n - 16) / 12) * 12;
        uint8_t saved = row[vec_n];
        png_row_info ri = {.rowbytes = vec_n};
        png_read_filter_row_paeth3_neon(&ri, row, prev);
        row[vec_n] = saved;
    }
    size_t i = vec_n;
    if (i == 0) {
        size_t first = n < 3 ? n : 3;
        for (; i < first; i++) {
            row[i] = (uint8_t)(row[i] + prev[i]);
        }
    }
    for (; i < n; i++) {
        row[i] = (uint8_t)(row[i] + paeth_pred(row[i - 3], prev[i], prev[i - 3]));
    }
}

void switch_png_filter_up(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                          const uint8_t *prev_end)
{
    size_t n = ri->rowbytes;
    if (n == 0)
        return;
    check_row_bounds(row, row_end, n);
    check_row_bounds(prev, prev_end, n);
    filter_up_impl(n, row, prev);
}

void switch_png_filter_up_32(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                             const uint8_t *prev_end)
{
    size_t n = (uint32_t)ri->rowbytes;
    if (n == 0)
        return;
    check_row_bounds(row, row_end, n);
    check_row_bounds(prev, prev_end, n);
    filter_up_impl(n, row, prev);
}

void switch_png_filter_sub4(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                            const uint8_t *prev_end)
{
    (void)prev;
    (void)prev_end;
    size_t n = ri->rowbytes;
    if (n == 0)
        return;
    check_row_bounds(row, row_end, n);
    filter_sub4_impl(n, row);
}

void switch_png_filter_avg4(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                            const uint8_t *prev_end)
{
    size_t n = ri->rowbytes;
    if (n == 0)
        return;
    check_row_bounds(row, row_end, n);
    check_row_bounds(prev, prev_end, n);
    filter_avg4_impl(n, row, prev);
}

void switch_png_filter_paeth4(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                              const uint8_t *prev_end)
{
    size_t n = ri->rowbytes;
    if (n == 0)
        return;
    check_row_bounds(row, row_end, n);
    check_row_bounds(prev, prev_end, n);
    filter_paeth4_impl(n, row, prev);
}

void switch_png_filter_paeth4_32(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                                 const uint8_t *prev_end)
{
    size_t n = (uint32_t)ri->rowbytes;
    if (n == 0)
        return;
    check_row_bounds(row, row_end, n);
    check_row_bounds(prev, prev_end, n);
    filter_paeth4_impl(n, row, prev);
}

void switch_png_filter_avg3(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                            const uint8_t *prev_end)
{
    size_t n = ri->rowbytes;
    if (n == 0)
        return;
    check_row_bounds(row, row_end, n);
    check_row_bounds(prev, prev_end, n);
    size_t bpp = ((size_t)ri->pixel_depth + 7) >> 3;
    if (bpp == 3) {
        filter_avg3_impl(n, row, prev);
        return;
    }
    size_t first = n < bpp ? n : bpp;
    for (size_t i = 0; i < first; i++)
        row[i] = (uint8_t)(row[i] + (prev[i] >> 1));
    for (size_t i = bpp; i < n; i++) {
        row[i] = (uint8_t)(row[i] + (((int)row[i - bpp] + (int)prev[i]) >> 1));
    }
}

void switch_png_filter_paeth3_32(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                                 const uint8_t *prev_end)
{
    size_t n = (uint32_t)ri->rowbytes;
    if (n == 0)
        return;
    check_row_bounds(row, row_end, n);
    check_row_bounds(prev, prev_end, n);
    filter_paeth3_impl(n, row, prev);
}

void switch_png_filter_sub_general(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                                   const uint8_t *prev_end)
{
    (void)prev;
    (void)prev_end;
    size_t n = ri->rowbytes;
    size_t bpp = ((size_t)ri->pixel_depth + 7) >> 3;
    if (n <= bpp)
        return;
    check_row_bounds(row, row_end, n);
    if (bpp == 4) {
        filter_sub4_impl(n, row);
        return;
    }
    if (bpp == 3) {
        filter_sub3_impl(n, row);
        return;
    }
    for (size_t i = bpp; i < n; i++) {
        row[i] = (uint8_t)(row[i] + row[i - bpp]);
    }
}

void switch_png_filter_sub_apple(const png_row_info *ri, uint8_t *row, uint8_t *row_end, uint8_t *out_row,
                                 uint8_t *out_end)
{
    size_t n = ri->rowbytes;
    size_t bpp = ((size_t)ri->pixel_depth + 7) >> 3;
    if (n == 0)
        return;
    check_row_bounds(row, row_end, n);
    if (bpp == 3 && n >= 32) {
        filter_sub3_impl(n, row);
        return;
    }
    if (ri->apple_out_of_place == 0) {
        if (n <= bpp)
            return;
        if (bpp == 4) {
            filter_sub4_impl(n, row);
        } else if (bpp == 3) {
            filter_sub3_impl(n, row);
        } else {
            for (size_t i = bpp; i < n; i++)
                row[i] = (uint8_t)(row[i] + row[i - bpp]);
        }
        return;
    }
    check_row_bounds(out_row, out_end, n);
    size_t first = n < bpp ? n : bpp;
    for (size_t i = 0; i < first; i++)
        out_row[i] = row[i];
    for (size_t i = bpp; i < n; i++) {
        out_row[i] = (uint8_t)(row[i] + out_row[i - bpp]);
    }
}

void switch_png_filter_avg_general(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                                   const uint8_t *prev_end)
{
    size_t n = ri->rowbytes;
    if (n == 0)
        return;
    check_row_bounds(row, row_end, n);
    check_row_bounds(prev, prev_end, n);
    size_t bpp = ((size_t)ri->pixel_depth + 7) >> 3;
    if (bpp == 4) {
        filter_avg4_impl(n, row, prev);
        return;
    }
    if (bpp == 3) {
        filter_avg3_impl(n, row, prev);
        return;
    }
    size_t first = n < bpp ? n : bpp;
    for (size_t i = 0; i < first; i++)
        row[i] = (uint8_t)(row[i] + (prev[i] >> 1));
    for (size_t i = bpp; i < n; i++) {
        row[i] = (uint8_t)(row[i] + (((int)row[i - bpp] + (int)prev[i]) >> 1));
    }
}

void switch_png_filter_paeth1(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                              const uint8_t *prev_end)
{
    size_t n = ri->rowbytes;
    if (n == 0)
        return;
    check_row_bounds(row, row_end, n);
    check_row_bounds(prev, prev_end, n);
    int a = (uint8_t)(row[0] + prev[0]);
    int c = prev[0];
    row[0] = (uint8_t)a;
    for (size_t i = 1; i < n; i++) {
        int b = prev[i];
        a = (uint8_t)(row[i] + paeth_pred(a, b, c));
        row[i] = (uint8_t)a;
        c = b;
    }
}

void switch_png_filter_paeth_multi(const png_row_info *ri, uint8_t *row, uint8_t *row_end, const uint8_t *prev,
                                   const uint8_t *prev_end)
{
    size_t n = ri->rowbytes;
    if (n == 0)
        return;
    check_row_bounds(row, row_end, n);
    check_row_bounds(prev, prev_end, n);
    size_t bpp = ((size_t)ri->pixel_depth + 7) >> 3;
    if (bpp == 4) {
        filter_paeth4_impl(n, row, prev);
        return;
    }
    if (bpp == 3) {
        filter_paeth3_impl(n, row, prev);
        return;
    }
    size_t first = n < bpp ? n : bpp;
    for (size_t i = 0; i < first; i++)
        row[i] = (uint8_t)(row[i] + prev[i]);
    for (size_t i = bpp; i < n; i++) {
        row[i] = (uint8_t)(row[i] + paeth_pred(row[i - bpp], prev[i], prev[i - bpp]));
    }
}
