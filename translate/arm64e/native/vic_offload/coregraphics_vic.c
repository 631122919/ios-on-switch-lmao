// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "vic_offload_common.h"

static inline uint8_t vic_read_cf_initialized(void)
{
    uint64_t tmp;
    uint32_t val;
    __asm__ volatile("adrp %0, _dsc_cf_initialized@PAGE\n\t"
                     "ldrb %w1, [%0, _dsc_cf_initialized@PAGEOFF]"
                     : "=&r"(tmp), "=r"(val));
    return (uint8_t)val;
}

static inline uint32_t vic_read_mach_task_self(void)
{
    uint64_t tmp;
    uint32_t val;
    __asm__ volatile("adrp %0, _dsc_mach_task_self@PAGE\n\t"
                     "ldr %w1, [%0, _dsc_mach_task_self@PAGEOFF]"
                     : "=&r"(tmp), "=r"(val));
    return val;
}

extern void *dsc_io_service_matching(const char *name);
extern uint32_t dsc_io_service_get_matching_service(uint32_t mainPort, void *matching);
extern int32_t dsc_io_service_open(uint32_t service, uint32_t owningTask, uint32_t type, uint32_t *connect);
extern int32_t dsc_io_object_release(uint32_t object);
extern int32_t dsc_io_service_close(uint32_t connect);
extern int32_t dsc_io_connect_call_method(uint32_t connection, uint32_t selector, const uint64_t *input,
                                          uint32_t inputCnt, const void *inputStruct, size_t inputStructCnt,
                                          uint64_t *output, uint32_t *outputCnt, void *outputStruct,
                                          size_t *outputStructCnt);

extern void dsc_cgblt_copy_bytes_orig(int widthBytes, int height, const void *src, void *dst, int srcRowBytes,
                                      int dstRowBytes);
extern void dsc_cgblt_fill_bytes_orig(int widthBytes, int height, uint32_t value, void *dst, int dstRowBytes);

static int vic_submit_transform(const SwitchVICUserTransformRequest *req)
{
    if (!vic_read_cf_initialized())
        return -1;
    void *match = dsc_io_service_matching("AppleM2ScalerCSCDriver");
    if (!match)
        return -1;
    // IOServiceGetMatchingService consumes one reference to `match` even when it returns 0.
    const uint32_t svc = dsc_io_service_get_matching_service(0u, match);
    if (!svc)
        return -1;
    uint32_t conn = 0;
    int32_t kr = dsc_io_service_open(svc, vic_read_mach_task_self(), 0u, &conn);
    dsc_io_object_release(svc);
    if (kr != 0 || !conn)
        return -1;
    kr = dsc_io_connect_call_method(conn, SWITCH_VIC_SEL_USER_TRANSFORM, NULL, 0u, req, sizeof(*req), NULL, NULL, NULL,
                                    NULL);
    dsc_io_service_close(conn);
    return kr == 0 ? 0 : -1;
}

void switch_cgblt_copy_bytes(int widthBytes, int height, const void *src, void *dst, int srcRowBytes, int dstRowBytes)
{
    SwitchVICUserTransformRequest req;
    if (switch_vic_prep_cgblt_copy(widthBytes, height, src, dst, srcRowBytes, dstRowBytes, &req) &&
        vic_submit_transform(&req) == 0)
        return;
    dsc_cgblt_copy_bytes_orig(widthBytes, height, src, dst, srcRowBytes, dstRowBytes);
}

void switch_cgblt_fill_bytes(int widthBytes, int height, uint32_t value, void *dst, int dstRowBytes)
{
    SwitchVICUserTransformRequest req;
    if (switch_vic_prep_cgblt_fill(widthBytes, height, value, dst, dstRowBytes, &req) &&
        vic_submit_transform(&req) == 0)
        return;
    dsc_cgblt_fill_bytes_orig(widthBytes, height, value, dst, dstRowBytes);
}
