// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dispatch/dispatch.h>
#include <mach/vm_page_size.h>
#include <os/lock.h>

#include <algorithm>
#include <atomic>
#include <cstring>

#include "switch_amx_abi.h"
#include "switch_amx_metal.h"

#if defined(SWITCH_AMX_HOST_METALLIB)
#include "drivers/TegraGM20BMetal/compute_offload/switch_amx_kernels_macos.h"
#else
#include "drivers/TegraGM20BMetal/compute_offload/switch_amx_kernels_ios.h"
#endif

namespace {

struct alignas(16) SwitchGemmParams {
    uint32_t M, N, K;
    uint32_t lda, ldb, ldc;
    float alpha, beta;
    uint32_t flags, pad0, pad1, pad2;
};

struct alignas(16) SwitchBlurParams {
    uint32_t src_w, src_h, src_stride;
    uint32_t dst_w, dst_h, dst_stride;
    uint32_t off_x, off_y;
    uint32_t kw, kh, y_min, inter_h;
    uint32_t mode, edge_mode, flags, bg_pixel;
};

constexpr size_t kMaxPooledBytes = 16ull << 20;
constexpr size_t kMaxPooledBuffers = 4;

struct PooledBuffer {
    id<MTLBuffer> buf = nil;
    size_t capacity = 0;
    bool inUse = false;
};

struct SwitchAmxRuntime {
    std::atomic<int> state{0};  // 0 = uninit, 1 = ready, -1 = unavailable/sandbox-refused
    std::atomic<bool> forceDisabled{false};
    os_unfair_lock initLock = OS_UNFAIR_LOCK_INIT;
    os_unfair_lock poolLock = OS_UNFAIR_LOCK_INIT;

    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLLibrary> library = nil;
    id<MTLComputePipelineState> psoSgemm = nil;
    id<MTLComputePipelineState> psoHgemm = nil;
    id<MTLComputePipelineState> psoHgemmF32Out = nil;
    id<MTLComputePipelineState> psoBlurH = nil;
    id<MTLComputePipelineState> psoBlurV = nil;
    id<MTLBuffer> dummyBias = nil;
    size_t maxBufLen = 0;
    PooledBuffer pool[kMaxPooledBuffers];

    std::atomic<uint64_t> gpuDispatches{0};
    std::atomic<uint64_t> cpuFallbacks{0};
    std::atomic<uint64_t> zeroCopyBinds{0};
    std::atomic<uint64_t> stagingBinds{0};

    bool ensureReady()
    {
        if (forceDisabled.load(std::memory_order_acquire))
            return false;
        const int s = state.load(std::memory_order_acquire);
        if (s != 0)
            return s == 1;

        os_unfair_lock_lock(&initLock);
        const int lockedState = state.load(std::memory_order_relaxed);
        if (lockedState != 0) {
            os_unfair_lock_unlock(&initLock);
            return lockedState == 1;
        }

        bool ok = false;
        @autoreleasepool {
            id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
            id<MTLCommandQueue> q = dev ? [dev newCommandQueue] : nil;
            dispatch_data_t data = dispatch_data_create(kSwitchAmxMetallib, sizeof(kSwitchAmxMetallib), nullptr,
                                                        DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            NSError *err = nil;
            id<MTLLibrary> lib = (dev && q && data) ? [dev newLibraryWithData:data error:&err] : nil;
            if (lib) {
                auto makePso = [&](NSString *name) -> id<MTLComputePipelineState> {
                    id<MTLFunction> fn = [lib newFunctionWithName:name];
                    NSError *perr = nil;
                    return fn ? [dev newComputePipelineStateWithFunction:fn error:&perr] : nil;
                };
                id<MTLComputePipelineState> sgemm = makePso(@"switch_sgemm_tiled");
                id<MTLComputePipelineState> hgemm = makePso(@"switch_hgemm_tiled");
                id<MTLComputePipelineState> hgemmF32 = makePso(@"switch_hgemm_f32out_tiled");
                id<MTLComputePipelineState> blurH = makePso(@"switch_blur_h_argb8888");
                id<MTLComputePipelineState> blurV = makePso(@"switch_blur_v_argb8888");
                id<MTLBuffer> dummy = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
                if (sgemm && hgemm && hgemmF32 && blurH && blurV && dummy) {
                    device = dev;
                    queue = q;
                    library = lib;
                    psoSgemm = sgemm;
                    psoHgemm = hgemm;
                    psoHgemmF32Out = hgemmF32;
                    psoBlurH = blurH;
                    psoBlurV = blurV;
                    dummyBias = dummy;
                    maxBufLen = static_cast<size_t>([dev maxBufferLength]);
                    ok = true;
                }
            }
        }
        state.store(ok ? 1 : -1, std::memory_order_release);
        os_unfair_lock_unlock(&initLock);
        return ok;
    }

    id<MTLBuffer> acquireStaging(size_t bytes, int &slotOut)
    {
        slotOut = -1;
        if (bytes == 0)
            bytes = 64;
        if (maxBufLen && bytes > maxBufLen)
            return nil;

        const size_t rounded = (bytes + 4095u) & ~size_t(4095u);
        if (rounded <= kMaxPooledBytes) {
            os_unfair_lock_lock(&poolLock);
            int freeEmpty = -1;
            int bestFit = -1;
            for (int i = 0; i < static_cast<int>(kMaxPooledBuffers); ++i) {
                if (pool[i].inUse)
                    continue;
                if (pool[i].buf && pool[i].capacity >= rounded) {
                    if (bestFit < 0 || pool[i].capacity < pool[bestFit].capacity)
                        bestFit = i;
                } else if (freeEmpty < 0) {
                    freeEmpty = i;
                }
            }
            if (bestFit >= 0) {
                pool[bestFit].inUse = true;
                id<MTLBuffer> b = pool[bestFit].buf;
                os_unfair_lock_unlock(&poolLock);
                slotOut = bestFit;
                stagingBinds.fetch_add(1, std::memory_order_relaxed);
                return b;
            }
            if (freeEmpty >= 0) {
                pool[freeEmpty].inUse = true;
                os_unfair_lock_unlock(&poolLock);
                id<MTLBuffer> b = [device newBufferWithLength:rounded options:MTLResourceStorageModeShared];
                if (!b) {
                    os_unfair_lock_lock(&poolLock);
                    pool[freeEmpty].inUse = false;
                    os_unfair_lock_unlock(&poolLock);
                    return nil;
                }
                os_unfair_lock_lock(&poolLock);
                pool[freeEmpty].buf = b;
                pool[freeEmpty].capacity = rounded;
                os_unfair_lock_unlock(&poolLock);
                slotOut = freeEmpty;
                stagingBinds.fetch_add(1, std::memory_order_relaxed);
                return b;
            }
            os_unfair_lock_unlock(&poolLock);
        }

        id<MTLBuffer> b = [device newBufferWithLength:rounded options:MTLResourceStorageModeShared];
        if (b)
            stagingBinds.fetch_add(1, std::memory_order_relaxed);
        return b;
    }

    void releaseStaging(int slot)
    {
        if (slot < 0 || slot >= static_cast<int>(kMaxPooledBuffers))
            return;
        os_unfair_lock_lock(&poolLock);
        pool[slot].inUse = false;
        os_unfair_lock_unlock(&poolLock);
    }

    id<MTLBuffer> tryZeroCopy(const void *ptr, size_t bytes)
    {
        const size_t page = vm_page_size;
        if (!ptr || !bytes || (reinterpret_cast<uintptr_t>(ptr) & (page - 1)) != 0 || bytes > SIZE_MAX - (page - 1))
            return nil;
        const size_t alignedLen = (bytes + page - 1) & ~(page - 1);
        if (maxBufLen && alignedLen > maxBufLen)
            return nil;
        id<MTLBuffer> buf = [device newBufferWithBytesNoCopy:const_cast<void *>(ptr)
                                                      length:alignedLen
                                                     options:MTLResourceStorageModeShared
                                                 deallocator:nil];
        if (buf)
            zeroCopyBinds.fetch_add(1, std::memory_order_relaxed);
        return buf;
    }
};

SwitchAmxRuntime &runtime()
{
    static SwitchAmxRuntime *rt = new SwitchAmxRuntime();
    return *rt;
}

struct ScopedStaging {
    SwitchAmxRuntime *rt = nullptr;
    id<MTLBuffer> buf = nil;
    int slot = -1;
    bool zeroCopy = false;

    ~ScopedStaging()
    {
        if (rt && slot >= 0)
            rt->releaseStaging(slot);
    }
};

void copyRows(uint8_t *dst, size_t dstStride, const uint8_t *src, size_t srcStride, uint32_t rows, size_t rowBytes)
{
    if (dstStride == rowBytes && srcStride == rowBytes) {
        std::memcpy(dst, src, static_cast<size_t>(rows) * rowBytes);
        return;
    }
    for (uint32_t r = 0; r < rows; ++r)
        std::memcpy(dst + static_cast<size_t>(r) * dstStride, src + static_cast<size_t>(r) * srcStride, rowBytes);
}

bool bindMatrix(SwitchAmxRuntime &rt, const void *ptr, uint32_t rows, uint32_t cols, uint32_t ld, size_t elemBytes,
                bool allowZeroCopy, bool copyIn, ScopedStaging &out, uint32_t &effectiveLd)
{
    if (!ptr || rows == 0 || cols == 0 || ld < cols)
        return false;
    const size_t fullSpanBytes = (static_cast<size_t>(rows - 1) * ld + cols) * elemBytes;
    if (allowZeroCopy) {
        if (id<MTLBuffer> zc = rt.tryZeroCopy(ptr, fullSpanBytes)) {
            out.rt = &rt;
            out.buf = zc;
            out.zeroCopy = true;
            effectiveLd = ld;
            return true;
        }
    }

    const size_t rowBytes = static_cast<size_t>(cols) * elemBytes;
    const size_t packedBytes = static_cast<size_t>(rows) * rowBytes;
    out.rt = &rt;
    out.buf = rt.acquireStaging(packedBytes, out.slot);
    if (!out.buf)
        return false;
    uint8_t *dst = static_cast<uint8_t *>([out.buf contents]);
    if (!dst)
        return false;
    if (copyIn)
        copyRows(dst, rowBytes, static_cast<const uint8_t *>(ptr), static_cast<size_t>(ld) * elemBytes, rows, rowBytes);
    effectiveLd = cols;
    return true;
}

void finishOutputMatrix(const ScopedStaging &out, void *ptr, uint32_t rows, uint32_t cols, uint32_t ld,
                        size_t elemBytes)
{
    // Reading [buf contents] after GPU completion invalidates CPU dcache on Tegra X1's non-coherent SMMU path.
    const uint8_t *src = static_cast<const uint8_t *>([out.buf contents]);
    if (out.zeroCopy || !src)
        return;
    const size_t rowBytes = static_cast<size_t>(cols) * elemBytes;
    copyRows(static_cast<uint8_t *>(ptr), static_cast<size_t>(ld) * elemBytes, src, rowBytes, rows, rowBytes);
}

bool runGemm(id<MTLComputePipelineState> pso, uint32_t M, uint32_t N, uint32_t K, float alpha, const void *A,
             uint32_t lda, size_t aElemBytes, const void *B, uint32_t ldb, size_t bElemBytes, float beta, void *C,
             uint32_t ldc, size_t cElemBytes, const void *bias, size_t biasElemBytes, uint32_t flags)
{
    SwitchAmxRuntime &rt = runtime();
    if (!rt.ensureReady() || !pso)
        return false;

    const bool transA = (flags & SWITCH_AMX_GEMM_TRANS_A) != 0u;
    const bool transB = (flags & SWITCH_AMX_GEMM_TRANS_B) != 0u;
    const uint32_t aRows = transA ? K : M;
    const uint32_t aCols = transA ? M : K;
    const uint32_t bRows = transB ? N : K;
    const uint32_t bCols = transB ? K : N;

    @autoreleasepool {
        ScopedStaging bufA, bufB, bufC, bufBias;
        uint32_t effLda = 0, effLdb = 0, effLdc = 0;
        if (!bindMatrix(rt, A, aRows, aCols, lda, aElemBytes, true, true, bufA, effLda) ||
            !bindMatrix(rt, B, bRows, bCols, ldb, bElemBytes, true, true, bufB, effLdb) ||
            !bindMatrix(rt, C, M, N, ldc, cElemBytes, true, beta != 0.0f, bufC, effLdc))
            return false;

        id<MTLBuffer> biasMetal = rt.dummyBias;
        if ((flags & SWITCH_AMX_GEMM_HAS_BIAS) != 0u && bias != nullptr) {
            uint32_t biasLd = 0;
            if (!bindMatrix(rt, bias, 1, N, N, biasElemBytes, true, true, bufBias, biasLd))
                return false;
            biasMetal = bufBias.buf;
        }

        const SwitchGemmParams params{M, N, K, effLda, effLdb, effLdc, alpha, beta, flags, 0, 0, 0};
        id<MTLCommandBuffer> cb = [rt.queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = cb ? [cb computeCommandEncoder] : nil;
        if (!enc)
            return false;

        [enc setComputePipelineState:pso];
        [enc setBuffer:bufA.buf offset:0 atIndex:0];
        [enc setBuffer:bufB.buf offset:0 atIndex:1];
        [enc setBuffer:bufC.buf offset:0 atIndex:2];
        [enc setBytes:&params length:sizeof(params) atIndex:3];
        [enc setBuffer:biasMetal offset:0 atIndex:4];
        [enc dispatchThreadgroups:MTLSizeMake((N + 31u) / 32u, (M + 31u) / 32u, 1)
            threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil)
            return false;

        finishOutputMatrix(bufC, C, M, N, ldc, cElemBytes);
        rt.gpuDispatches.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
}

}  // namespace

extern "C" {

bool switch_amx_metal_sgemm(uint32_t M, uint32_t N, uint32_t K, float alpha, const float *A, uint32_t lda,
                            const float *B, uint32_t ldb, float beta, float *C, uint32_t ldc, const float *bias,
                            uint32_t flags)
{
    SwitchAmxRuntime &rt = runtime();
    if (!rt.ensureReady())
        return false;
    return runGemm(rt.psoSgemm, M, N, K, alpha, A, lda, sizeof(float), B, ldb, sizeof(float), beta, C, ldc,
                   sizeof(float), bias, sizeof(float), flags);
}

bool switch_amx_metal_hgemm(uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A, uint32_t lda,
                            const uint16_t *B, uint32_t ldb, float beta, uint16_t *C, uint32_t ldc,
                            const uint16_t *bias, uint32_t flags)
{
    SwitchAmxRuntime &rt = runtime();
    if (!rt.ensureReady())
        return false;
    return runGemm(rt.psoHgemm, M, N, K, alpha, A, lda, sizeof(uint16_t), B, ldb, sizeof(uint16_t), beta, C, ldc,
                   sizeof(uint16_t), bias, sizeof(uint16_t), flags);
}

bool switch_amx_metal_hgemm_f32out(uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A, uint32_t lda,
                                   const uint16_t *B, uint32_t ldb, float beta, float *C, uint32_t ldc,
                                   const float *bias, uint32_t flags)
{
    SwitchAmxRuntime &rt = runtime();
    if (!rt.ensureReady())
        return false;
    return runGemm(rt.psoHgemmF32Out, M, N, K, alpha, A, lda, sizeof(uint16_t), B, ldb, sizeof(uint16_t), beta, C, ldc,
                   sizeof(float), bias, sizeof(float), flags);
}

bool switch_amx_metal_blur_argb8888(const uint32_t *src, uint32_t src_w, uint32_t src_h, uint32_t src_stride,
                                    uint32_t *dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride, uint32_t off_x,
                                    uint32_t off_y, uint32_t kw, uint32_t kh, uint32_t mode, uint32_t edge_mode,
                                    uint32_t flags, uint32_t bg_pixel)
{
    SwitchAmxRuntime &rt = runtime();
    if (!rt.ensureReady() || !src || !dst || !src_w || !src_h || !dst_w || !dst_h || (kw & 1u) == 0u || (kh & 1u) == 0u)
        return false;

    const int ry = static_cast<int>(kh >> 1u);
    const int y_min = std::max(0, static_cast<int>(off_y) - ry);
    const int y_max = std::min(static_cast<int>(src_h) - 1, static_cast<int>(off_y) + static_cast<int>(dst_h) - 1 + ry);
    if (y_max < y_min)
        return false;
    const uint32_t inter_h = static_cast<uint32_t>(y_max - y_min + 1);
    const size_t interBytes = static_cast<size_t>(inter_h) * dst_w * 4u * sizeof(float);

    @autoreleasepool {
        ScopedStaging bufSrc, bufDst, bufInter;
        uint32_t effSrcStride = 0;
        uint32_t effDstStride = 0;

        // Avoid pass-2 alpha read racing with pass-2 output writes when src and dst alias with non-zero ROI offset.
        const bool aliased = (static_cast<const void *>(src) == static_cast<const void *>(dst));
        const bool allowSrcZc =
            !(aliased && ((flags & SWITCH_VIMAGE_LEAVE_ALPHA) != 0u) && (off_x != 0u || off_y != 0u));

        if (!bindMatrix(rt, src, src_h, src_w, src_stride, sizeof(uint32_t), allowSrcZc, true, bufSrc, effSrcStride) ||
            !bindMatrix(rt, dst, dst_h, dst_w, dst_stride, sizeof(uint32_t), true, false, bufDst, effDstStride))
            return false;

        bufInter.rt = &rt;
        bufInter.buf = rt.acquireStaging(interBytes, bufInter.slot);
        if (!bufInter.buf)
            return false;

        const SwitchBlurParams params{src_w,
                                      src_h,
                                      effSrcStride,
                                      dst_w,
                                      dst_h,
                                      effDstStride,
                                      off_x,
                                      off_y,
                                      kw,
                                      kh,
                                      static_cast<uint32_t>(y_min),
                                      inter_h,
                                      mode,
                                      edge_mode,
                                      flags,
                                      bg_pixel};
        id<MTLCommandBuffer> cb = [rt.queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = cb ? [cb computeCommandEncoder] : nil;
        if (!enc)
            return false;

        [enc setComputePipelineState:rt.psoBlurH];
        [enc setBuffer:bufSrc.buf offset:0 atIndex:0];
        [enc setBuffer:bufInter.buf offset:0 atIndex:1];
        [enc setBytes:&params length:sizeof(params) atIndex:2];
        [enc dispatchThreadgroups:MTLSizeMake((dst_w + 127u) / 128u, inter_h, 1)
            threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];

        [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];

        [enc setComputePipelineState:rt.psoBlurV];
        [enc setBuffer:bufInter.buf offset:0 atIndex:0];
        [enc setBuffer:bufSrc.buf offset:0 atIndex:1];
        [enc setBuffer:bufDst.buf offset:0 atIndex:2];
        [enc setBytes:&params length:sizeof(params) atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake((dst_w + 15u) / 16u, (dst_h + 15u) / 16u, 1)
            threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil)
            return false;

        finishOutputMatrix(bufDst, dst, dst_h, dst_w, dst_stride, sizeof(uint32_t));
        rt.gpuDispatches.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
}

void switch_amx_metal_record_cpu_fallback(void)
{
    runtime().cpuFallbacks.fetch_add(1, std::memory_order_relaxed);
}

void switch_amx_set_gpu_disabled(bool disabled)
{
    runtime().forceDisabled.store(disabled, std::memory_order_release);
}

bool switch_amx_gpu_available(void)
{
    return runtime().ensureReady();
}

void switch_amx_get_stats(struct SwitchAmxStats *out)
{
    if (!out)
        return;
    SwitchAmxRuntime &rt = runtime();
    out->gpu_dispatches = rt.gpuDispatches.load(std::memory_order_relaxed);
    out->cpu_fallbacks = rt.cpuFallbacks.load(std::memory_order_relaxed);
    out->zero_copy_binds = rt.zeroCopyBinds.load(std::memory_order_relaxed);
    out->staging_binds = rt.stagingBinds.load(std::memory_order_relaxed);
}

void switch_amx_reset_stats(void)
{
    SwitchAmxRuntime &rt = runtime();
    rt.gpuDispatches.store(0, std::memory_order_relaxed);
    rt.cpuFallbacks.store(0, std::memory_order_relaxed);
    rt.zeroCopyBinds.store(0, std::memory_order_relaxed);
    rt.stagingBinds.store(0, std::memory_order_relaxed);
}

}  // extern "C"
