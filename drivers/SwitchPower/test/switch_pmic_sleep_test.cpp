// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include "drivers/SwitchPower/SwitchPmicSleep.h"

namespace {
using namespace switch_pmic_sleep;

TEST(SwitchPmicSleep, RegisterMapsMatchHardware)
{
    EXPECT_EQ(kMax77620SdCfgRegs[0], 0x1du);
    EXPECT_EQ(kMax77620SdCfgRegs[1], 0x1eu);
    EXPECT_EQ(kMax77620SdCfgRegs[2], 0x1fu);
    EXPECT_EQ(kMax77620SdCfgRegs[3], 0x20u);
    EXPECT_EQ(kMax77620SleepSdCfgRegs[0], 0x1eu);
    EXPECT_EQ(kMax77620SleepSdCfgRegs[1], 0x1fu);
    EXPECT_EQ(kMax77620SleepSdCfgRegs[2], 0x20u);
    EXPECT_EQ(kMax77620SdFpwmMask, 0x04u);

    EXPECT_EQ(kMax77620FpsSdRegs[0], 0x4fu);
    EXPECT_EQ(kMax77620FpsSdRegs[3], 0x52u);
    EXPECT_EQ(kMax77620FpsLdoRegs[0], 0x46u);
    EXPECT_EQ(kMax77620FpsLdoRegs[8], 0x4eu);
    EXPECT_EQ(kMax77620GpioCfgRegs[0], 0x36u);
    EXPECT_EQ(kMax77620GpioCfgRegs[7], 0x3du);

    EXPECT_EQ(kMax77812Phase211, 0x33u);
    EXPECT_EQ(kMax77812CfgRegs[0], 0x2fu);
    EXPECT_EQ(kMax77812CfgRegs[2], kMax77812M3Cfg);
    EXPECT_EQ(kMax77812M3Cfg, 0x31u);
    EXPECT_EQ(kMax77812CfgRegs[3], 0x32u);
    EXPECT_EQ(kMax77812FpwmMask, 0x08u);
}

TEST(SwitchPmicSleep, ClearMaskPreservesOtherBitsAndNoOpsWhenClear)
{
    uint8_t next = 0xffu;
    EXPECT_FALSE(clearMaskIfSet(0x78u, kMax77620SdFpwmMask, &next));
    EXPECT_EQ(next, 0xffu);

    EXPECT_TRUE(clearMaskIfSet(0xfdu, kMax77620SdFpwmMask, &next));
    EXPECT_EQ(next, 0xf9u);

    EXPECT_FALSE(clearMaskIfSet(0xf7u, kMax77812FpwmMask, &next));
    EXPECT_TRUE(clearMaskIfSet(0xffu, kMax77812FpwmMask, &next));
    EXPECT_EQ(next, 0xf7u);
}

TEST(SwitchPmicSleep, RestoreRequiresValidSavedBit)
{
    EXPECT_FALSE(shouldRestoreMask(false, 0xffu, kMax77620SdFpwmMask));
    EXPECT_FALSE(shouldRestoreMask(true, 0xfbu, kMax77620SdFpwmMask));
    EXPECT_TRUE(shouldRestoreMask(true, 0x04u, kMax77620SdFpwmMask));

    EXPECT_FALSE(shouldRestoreMask(false, 0xffu, kMax77812FpwmMask));
    EXPECT_FALSE(shouldRestoreMask(true, 0xf7u, kMax77812FpwmMask));
    EXPECT_TRUE(shouldRestoreMask(true, 0x08u, kMax77812FpwmMask));
}
}  // namespace
