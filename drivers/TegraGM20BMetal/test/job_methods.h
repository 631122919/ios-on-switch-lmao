// SPDX-License-Identifier: MIT
// The kernel model's check of every job it holds whole: each method against the class of its subchannel
// (kits/SwitchGM20BEmit/test/method_checks.h), so a test over the model fails where the GPU would kill the channel.
#pragma once
#include "kernel_model.h"
#include "kits/SwitchGM20BEmit/test/method_checks.h"
#include <vector>

namespace kernel_model {

inline void checkJobMethods(const uint32_t *words, const TegraGM20BAbiPush *pushes, uint32_t count)
{
    std::vector<uint32_t> segments(count);
    for (uint32_t i = 0; i < count; i++)
        segments[i] = pushes[i].dwords;
    EXPECT_TRUE(switch_gm20b_test::expectSegmentMethods(words, segments.data(), segments.size()))
        << "a job's words decode as methods";
}

inline const bool jobMethodsChecked = (checkJob = checkJobMethods, true);

template <typename Emit>
inline bool expandBindMacro(uint32_t method, const uint32_t *args, uint32_t count, Emit &&emit, uint32_t rootHi = 0,
                            uint32_t rootLo = 0)
{
    constexpr uint32_t kCbSelA = 0x2380, kCbSelB = 0x2384, kCbSelC = 0x2388, kLoadOff = 0x238c, kLoadCb0 = 0x2390,
                       kBindGroup0 = 0x2410, kMacro0 = 0x3800;
    if (count != 3 || method < kMacro0 || ((method - kMacro0) & 7u) != 0)
        return false;
    const uint32_t slot = (method - kMacro0) / 8;
    const uint32_t lo = args[0], hi = args[1], packed = args[2];
    const uint32_t bytes = (packed & ((1u << SWITCH_GM20B_BIND_BLOCKS_BITS) - 1u)) << 8;
    if (slot == SWITCH_GM20B_MACRO_BIND_SET0) {
        static constexpr uint32_t kGroups[4] = {0, 4, 1, 2};
        emit(kLoadOff, 0x38u);
        emit(kLoadCb0, lo);
        emit(kLoadCb0, hi);
        emit(kLoadCb0, bytes);
        emit(kLoadCb0, 0u);
        uint32_t slots[4];
        bool any = false;
        for (uint32_t k = 0; k < 4; ++k) {
            slots[k] = (packed >> (SWITCH_GM20B_BIND_SET0_SLOT0_SHIFT + k * SWITCH_GM20B_BIND_SLOT_BITS)) & 0x1fu;
            any |= slots[k] != 0;
        }
        if (any) {
            emit(kCbSelA, bytes);
            emit(kCbSelB, hi);
            emit(kCbSelC, lo);
            for (uint32_t k = 0; k < 4; ++k)
                if (slots[k])
                    emit(kBindGroup0 + 0x20u * kGroups[k], 1u | (slots[k] << 4));
        }
        if ((packed >> SWITCH_GM20B_BIND_SET0_RESELECT_BIT) & 1u) {
            emit(kCbSelA, SWITCH_GM20B_ICB_ROOT_BYTES);
            emit(kCbSelB, rootHi);
            emit(kCbSelC, rootLo);
        }
        return true;
    }
    if (slot == SWITCH_GM20B_MACRO_BIND_CBUF) {
        const uint32_t cbSlot = (packed >> SWITCH_GM20B_BIND_CBUF_SLOT_SHIFT) & 0x1fu;
        const uint32_t group = (packed >> SWITCH_GM20B_BIND_CBUF_GROUP_SHIFT) & 0x7u;
        if (bytes) {
            emit(kCbSelA, bytes);
            emit(kCbSelB, hi);
            emit(kCbSelC, lo);
            emit(kBindGroup0 + 0x20u * group, 1u | (cbSlot << 4));
        } else {
            emit(kBindGroup0 + 0x20u * group, cbSlot << 4);
        }
        if ((packed >> SWITCH_GM20B_BIND_CBUF_RESELECT_BIT) & 1u) {
            emit(kCbSelA, SWITCH_GM20B_ICB_ROOT_BYTES);
            emit(kCbSelB, rootHi);
            emit(kCbSelC, rootLo);
        }
        return true;
    }
    return false;
}

}  // namespace kernel_model
