// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_PMIC_SLEEP_H
#define SWITCH_PMIC_SLEEP_H

#include <stddef.h>
#include <stdint.h>

namespace switch_pmic_sleep {

// MAX77620 SDx_CFG (0x1D..0x20): bit 2 is FPWM (Linux include/linux/mfd/max77620.h MAX77620_SD_FPWM_MASK).
// SD0 (VDD_CORE) turns off on FPS1 during SC7; SD1 (VDD_DDR), SD2 (1.325 V) and SD3 (VDD_1V8) can stay live.
constexpr uint8_t kMax77620SdCfgRegs[4] = {0x1d, 0x1e, 0x1f, 0x20};
constexpr uint8_t kMax77620SleepSdCfgRegs[3] = {0x1e, 0x1f, 0x20};
constexpr uint8_t kMax77620SdFpwmMask = 1u << 2;

constexpr uint8_t kMax77620FpsSdRegs[4] = {0x4f, 0x50, 0x51, 0x52};
constexpr uint8_t kMax77620FpsLdoRegs[9] = {0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e};
constexpr uint8_t kMax77620GpioCfgRegs[8] = {0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d};

// MAX77812 (0x33, phase 2+1+1): M3 is vddio-ddr (0.60 V, held on by MAX77620 GPIO2 during SC7).
// Mx_CFG (0x2F..0x32): bit 3 is Mx_FPWM (bit 2 is Mx_FSREN; bits 6:4 are Mx_ILIM).
constexpr uint8_t kMax77812Phase211 = 0x33;
constexpr uint8_t kMax77812CfgRegs[4] = {0x2f, 0x30, 0x31, 0x32};
constexpr uint8_t kMax77812M3Cfg = 0x31;
constexpr uint8_t kMax77812FpwmMask = 1u << 3;

constexpr uint8_t kMax77801Config1 = 0x02;
constexpr uint8_t kMax77801FpwmMask = 1u << 0;

constexpr bool clearMaskIfSet(uint8_t value, uint8_t mask, uint8_t *next)
{
    if ((value & mask) == 0u)
        return false;
    if (next)
        *next = static_cast<uint8_t>(value & ~static_cast<unsigned>(mask));
    return true;
}

constexpr bool shouldRestoreMask(bool valid, uint8_t saved, uint8_t mask)
{
    return valid && (saved & mask) != 0u;
}

}  // namespace switch_pmic_sleep

#endif
