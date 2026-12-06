// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include "backdrop_memo.h"
#include "push.h"
#include "resources.h"

namespace gm20b {

constexpr uint32_t kGlassMinDimension = 256;
constexpr uint32_t kGlassMaxDimension = 16384;
constexpr uint32_t kGlassScalePushWords = 64u;

enum class GlassScaleFallback : uint8_t {
    None = 0,
    Disabled,
    UnsupportedShader,
    TooSmall,
    SrgbFormat,
    UnsupportedFormat,
    UnsupportedLayout,
    InvalidCrop,
};

struct GlassScalePolicy {
    uint32_t minDimension = kGlassMinDimension;
    bool requireHalfRatio = false;
};

struct GlassScaleRequest {
    const Texture *src = nullptr;
    const Texture *dst = nullptr;
    BackdropRect srcCrop = {};
    BackdropRect dstRect = {};
    BackdropPassKind passKind = BackdropPassKind::BackdropCapture;
    bool hasEdgeClear = false;
    bool hasDebugMagenta = false;
    bool hasAuxiliaryWrites = false;
};

struct GlassScaleDecision {
    bool eligible = false;
    GlassScaleFallback fallback = GlassScaleFallback::None;
    uint32_t twodFormat = 0;
    BackdropRect srcCrop = {};
    BackdropRect dstRect = {};
    uint64_t du = 0;
    uint64_t dv = 0;
    uint64_t srcX = 0;
    uint64_t srcY = 0;
};

uint32_t glassScaleTwodFormat(uint32_t mtlPixelFormat);
bool glassHalfResEnabled();
void setGlassHalfResEnabledForTest(bool enabled);
void resetGlassHalfResEnabledForTest();

GlassScaleDecision planGlassDownsample(const GlassScaleRequest &req, const GlassScalePolicy &policy = {});

bool emitGlassDownsample(Push &p, const Texture &src, const Texture &dst, const GlassScaleDecision &decision,
                         bool emitBrackets = true);

}  // namespace gm20b
