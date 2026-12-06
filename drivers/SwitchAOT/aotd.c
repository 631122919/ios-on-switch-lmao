// SPDX-License-Identifier: GPL-2.0-only
#include "aot_index.h"

#include <errno.h>
#include <fcntl.h>
#include <os/log.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "macho.h"
#include "pretranslate.h"
#include "switch/a64x_aot.h"

#define AOT_ROOT_DIR    "/private/var/Switch"
#define AOT_CACHE_DIR   "/private/var/Switch/aot-cache"
#define AOT_INDEX_PATH  "/private/var/Switch/aot-cache/.index"
#define AOT_DISK_CAP    (512ull * 1024ull * 1024ull)
#define AOT_MAX_FILE_SZ (256ull * 1024ull * 1024ull)

static volatile sig_atomic_t g_stop;

static void handle_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static bool ensure_dir(const char *path)
{
    if (mkdir(path, 0755) == 0) {
        return true;
    }
    if (errno != EEXIST) {
        return false;
    }
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void cache_path_for(const uint8_t cdhash[SWITCH_AOT_CDHASH_LEN], char *out, size_t out_len)
{
    char hex[SWITCH_AOT_HEX_LEN + 1];
    switch_aot_cdhash_hex(cdhash, hex);
    snprintf(out, out_len, "%s/%s", AOT_CACHE_DIR, hex);
}

static int kernel_register(const uint8_t cdhash[SWITCH_AOT_CDHASH_LEN], uint64_t file_id, uint64_t text_size,
                           uint32_t flags)
{
    struct a64x_aot_reg_req req;
    memset(&req, 0, sizeof(req));
    memcpy(req.orig_cdhash, cdhash, A64X_AOT_CDHASH_LEN);
    req.flags = flags;
    req.data_file_id = file_id;
    req.text_size = text_size;
    return sysctlbyname("kern.a64x.aot_register", NULL, NULL, &req, sizeof(req));
}

static bool write_atomic_file(const char *dst_path, const uint8_t *bytes, size_t len, uint64_t *ino_out)
{
    char tmp_path[1024];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", dst_path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
        return false;
    }
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        return false;
    }
    size_t written = 0;
    while (written < len) {
        ssize_t w = write(fd, bytes + written, len - written);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            unlink(tmp_path);
            return false;
        }
        written += (size_t)w;
    }
    if (fsync(fd) != 0) {
        close(fd);
        unlink(tmp_path);
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        unlink(tmp_path);
        return false;
    }
    if (close(fd) != 0) {
        unlink(tmp_path);
        return false;
    }
    if (rename(tmp_path, dst_path) != 0) {
        unlink(tmp_path);
        return false;
    }
    *ino_out = (uint64_t)st.st_ino;
    return true;
}

static uint8_t *read_binary_file(const char *path, size_t *size_out)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uint64_t)st.st_size > AOT_MAX_FILE_SZ) {
        close(fd);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = malloc(sz);
    if (buf == NULL) {
        close(fd);
        return NULL;
    }
    size_t got = 0;
    while (got < sz) {
        ssize_t r = read(fd, buf + got, sz - got);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            close(fd);
            return NULL;
        }
        if (r == 0) {
            break;
        }
        got += (size_t)r;
    }
    close(fd);
    if (got != sz) {
        free(buf);
        return NULL;
    }
    *size_out = sz;
    return buf;
}

static void enforce_disk_cap(struct switch_aot_index *idx)
{
    struct switch_aot_item evicted[32];
    for (;;) {
        size_t n = switch_aot_index_evict_lru(idx, AOT_DISK_CAP, evicted, 32);
        if (n == 0) {
            break;
        }
        for (size_t i = 0; i < n; i++) {
            (void)kernel_register(evicted[i].orig_cdhash, 0, 0, A64X_AOT_REG_UNREGISTER);
            char p[1024];
            cache_path_for(evicted[i].orig_cdhash, p, sizeof(p));
            unlink(p);
        }
    }
}

static size_t bootstrap_index(struct switch_aot_index *idx)
{
    (void)switch_aot_index_load(idx, AOT_INDEX_PATH);
    size_t registered = 0;
    bool dirty = false;
    for (size_t i = 0; i < idx->count;) {
        char p[1024];
        cache_path_for(idx->items[i].orig_cdhash, p, sizeof(p));
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0022) != 0 ||
            (uint64_t)st.st_size != idx->items[i].text_size) {
            (void)switch_aot_index_remove(idx, idx->items[i].orig_cdhash);
            dirty = true;
            continue;
        }
        uint64_t ino = (uint64_t)st.st_ino;
        if (ino != idx->items[i].data_file_id) {
            idx->items[i].data_file_id = ino;
            dirty = true;
        }
        if (kernel_register(idx->items[i].orig_cdhash, ino, idx->items[i].text_size, 0) == 0) {
            registered++;
        }
        i++;
    }
    enforce_disk_cap(idx);
    if (dirty) {
        (void)switch_aot_index_save(idx, AOT_INDEX_PATH);
    }
    return registered;
}

static void process_miss(struct switch_aot_index *idx, const struct a64x_aot_miss *miss, os_log_t log)
{
    size_t file_sz = 0;
    uint8_t *file_buf = read_binary_file(miss->path, &file_sz);
    if (file_buf == NULL) {
        return;
    }

    struct a64x_slice slices[8];
    int nslices = a64x_macho_slices(file_buf, file_sz, slices, 8);
    uint64_t slice_size = 0;
    for (int i = 0; i < nslices; i++) {
        if (slices[i].offset == miss->slice_off && slices[i].offset + slices[i].size <= file_sz) {
            slice_size = slices[i].size;
            break;
        }
    }
    if (slice_size == 0) {
        free(file_buf);
        return;
    }

    struct a64x_macho m;
    char err[256] = {0};
    if (a64x_macho_parse(file_buf + miss->slice_off, (size_t)slice_size, &m, err, sizeof(err)) != 0 ||
        m.exec_filesize == 0 || m.exec_fileoff + m.exec_filesize > m.size) {
        free(file_buf);
        return;
    }

    uint8_t *out_buf = malloc(m.size);
    if (out_buf == NULL) {
        free(file_buf);
        return;
    }
    struct a64x_pt_result res;
    if (a64x_pretranslate_aot(&m, out_buf, &res, err, sizeof(err)) != 0 || res.status != A64X_PT_TRANSLATED) {
        free(out_buf);
        free(file_buf);
        return;
    }

    struct a64x_pt_check chk;
    if (a64x_pt_verify_aot(&m, out_buf, &chk, err, sizeof(err)) < 0) {
        os_log_error(log, "verify failed for %{public}s: %{public}s", miss->path, err);
        free(out_buf);
        free(file_buf);
        return;
    }

    char dst_path[1024];
    cache_path_for(miss->orig_cdhash, dst_path, sizeof(dst_path));
    uint64_t file_id = 0;
    if (write_atomic_file(dst_path, out_buf + m.exec_fileoff, (size_t)m.exec_filesize, &file_id)) {
        if (kernel_register(miss->orig_cdhash, file_id, m.exec_filesize, 0) == 0) {
            (void)switch_aot_index_upsert(idx, miss->orig_cdhash, file_id, m.exec_filesize, (uint64_t)time(NULL));
            enforce_disk_cap(idx);
            (void)switch_aot_index_save(idx, AOT_INDEX_PATH);
        } else {
            unlink(dst_path);
        }
    }

    free(out_buf);
    free(file_buf);
}

int main(void)
{
    os_log_t log = os_log_create("com.brunostjohn.switch.aotd", "aot");

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    (void)setpriority(PRIO_DARWIN_BG, 0, 1);
    (void)setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS, IOPOL_THROTTLE);

    if (!ensure_dir(AOT_ROOT_DIR) || !ensure_dir(AOT_CACHE_DIR)) {
        os_log_error(log, "failed to create %{public}s (errno %d)", AOT_CACHE_DIR, errno);
        return 1;
    }

    struct switch_aot_index *idx = calloc(1, sizeof(*idx));
    if (idx == NULL) {
        return 1;
    }
    size_t primed = bootstrap_index(idx);
    os_log(log, "ready: primed %zu cached AOT images (%llu bytes)", primed, (unsigned long long)idx->total_bytes);

    while (!g_stop) {
        struct a64x_aot_miss miss;
        size_t sz = sizeof(miss);
        if (sysctlbyname("kern.a64x.aot_dequeue", &miss, &sz, NULL, 0) != 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == ENOENT) {
                break;
            }
            os_log_error(log, "aot_dequeue failed (errno %d)", errno);
            break;
        }
        if (sz == sizeof(miss)) {
            process_miss(idx, &miss, log);
        }
    }

    free(idx);
    return 0;
}
