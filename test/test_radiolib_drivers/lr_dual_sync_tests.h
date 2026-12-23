#pragma once

// Unit tests for src/mesh/LrDualSync.h: timing derivation, rounding, profile guards,
// 32-bit microsecond rollover, duplicate preambles, simultaneous IRQ ordering, valid-header
// deferral, generation-based cancellation, and write-failure handling.

#include "mesh/LrDualSync.h"
#include <cmath>
#include <limits>
#include <unity.h>

static void test_lr_dual_sync_timing_and_guards()
{
    using namespace LrDualSync;

    const Config sf7_62 = computeConfig(true, false, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 16, 7, bwKhzToHz(62.5f));
    TEST_ASSERT_TRUE(sf7_62.enabled);
    TEST_ASSERT_EQUAL_UINT8(0x2B, sf7_62.baseSyncWord);
    TEST_ASSERT_EQUAL_UINT8(0x12, sf7_62.altSyncWord);
    TEST_ASSERT_EQUAL_UINT32(40000, sf7_62.switchUs);
    TEST_ASSERT_EQUAL_UINT32(62000, sf7_62.holdUs);

    const Config sf7_125 = computeConfig(true, false, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 16, 7, bwKhzToHz(125.0f));
    TEST_ASSERT_TRUE(sf7_125.enabled);
    TEST_ASSERT_EQUAL_UINT32(20000, sf7_125.switchUs);
    TEST_ASSERT_EQUAL_UINT32(31000, sf7_125.holdUs);

    const Config sf8_62 = computeConfig(true, false, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 16, 8, bwKhzToHz(62.5f));
    TEST_ASSERT_TRUE(sf8_62.enabled);
    TEST_ASSERT_EQUAL_UINT32(80000, sf8_62.switchUs);
    TEST_ASSERT_EQUAL_UINT32(124000, sf8_62.holdUs);

    const Config sf6_62 = computeConfig(true, false, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 16, 6, bwKhzToHz(62.5f));
    TEST_ASSERT_TRUE(sf6_62.enabled);
    TEST_ASSERT_EQUAL_UINT32(20000, sf6_62.switchUs);
    TEST_ASSERT_EQUAL_UINT32(31000, sf6_62.holdUs);

    const Config sf7_31 = computeConfig(true, false, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 16, 7, bwKhzToHz(31.25f));
    TEST_ASSERT_TRUE(sf7_31.enabled);
    TEST_ASSERT_EQUAL_UINT32(80000, sf7_31.switchUs);
    TEST_ASSERT_EQUAL_UINT32(124000, sf7_31.holdUs);

    // Rounding boundary: 62000 * 64 / 2048 = 1937.5 -> 1938 us.
    const Config sf5_500 = computeConfig(true, false, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 16, 5, bwKhzToHz(500.0f));
    TEST_ASSERT_TRUE(sf5_500.enabled);
    TEST_ASSERT_EQUAL_UINT32(1250, sf5_500.switchUs);
    TEST_ASSERT_EQUAL_UINT32(1938, sf5_500.holdUs);

    // Incompatible profiles must fall back to static RX sync word.
    TEST_ASSERT_FALSE(computeConfig(false, false, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 16, 7, 62500).enabled);
    TEST_ASSERT_FALSE(computeConfig(true, true, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 16, 7, 62500).enabled);
    TEST_ASSERT_FALSE(computeConfig(true, false, 0x42, DEFAULT_MC_SYNC, 16, 7, 62500).enabled);
    TEST_ASSERT_FALSE(computeConfig(true, false, DEFAULT_MT_SYNC, 0x14, 16, 7, 62500).enabled);
    TEST_ASSERT_FALSE(computeConfig(true, false, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 32, 7, 62500).enabled);
    TEST_ASSERT_FALSE(computeConfig(true, false, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 8, 7, 62500).enabled);
    TEST_ASSERT_FALSE(computeConfig(true, false, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 16, 9, 62500).enabled);
    TEST_ASSERT_FALSE(computeConfig(true, false, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 16, 12, 62500).enabled);
    TEST_ASSERT_FALSE(computeConfig(true, false, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 16, 4, 62500).enabled);
    TEST_ASSERT_FALSE(computeConfig(true, false, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 16, 7, 0).enabled);
    TEST_ASSERT_EQUAL_UINT32(0, bwKhzToHz(0.0f));
    TEST_ASSERT_EQUAL_UINT32(0, bwKhzToHz(-62.5f));
    TEST_ASSERT_EQUAL_UINT32(0, bwKhzToHz(std::numeric_limits<float>::quiet_NaN()));
    TEST_ASSERT_EQUAL_UINT32(0, bwKhzToHz(std::numeric_limits<float>::infinity()));
    TEST_ASSERT_EQUAL_UINT32(0, bwKhzToHz(2500.0f));
}

static void test_lr_dual_sync_rollover_and_ordering()
{
    using namespace LrDualSync;
    const Config cfg = computeConfig(true, false, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, 16, 7, 62500);
    State state;
    state.configure(cfg);
    state.noteChipSyncWord(0x2B, true);

    // Start just before uint32_t micros() wraparound.
    const uint32_t t0 = 0xFFFFE000u;
    TEST_ASSERT_TRUE(state.onIrq({true, false, false}, t0));
    TEST_ASSERT_TRUE(state.isWaitingSwitch());
    // Duplicate preamble must not reset the window.
    TEST_ASSERT_FALSE(state.onIrq({true, false, false}, t0 + 15000u));
    TEST_ASSERT_EQUAL_UINT32(25000u, state.remainingUs(t0 + 15000u));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ActionType::None), static_cast<int>(state.takeDueAction(t0 + 39999u, {}).type));

    const Action toAlt = state.takeDueAction(t0 + 40000u, {});
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ActionType::WriteAlt), static_cast<int>(toAlt.type));
    TEST_ASSERT_EQUAL_UINT8(0x12, toAlt.syncWord);
    state.completeAction(toAlt, true, t0 + 40000u);
    TEST_ASSERT_TRUE(state.isHoldingAlt());
    TEST_ASSERT_EQUAL_UINT8(0x12, state.chipSyncWord());

    // HoldAlt expires cleanly across another relative step.
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ActionType::None), static_cast<int>(state.takeDueAction(t0 + 101999u, {}).type));
    const Action toBase = state.takeDueAction(t0 + 102000u, {});
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ActionType::WriteBase), static_cast<int>(toBase.type));
    TEST_ASSERT_EQUAL_UINT8(0x2B, toBase.syncWord);
    state.completeAction(toBase, true, t0 + 102000u);
    TEST_ASSERT_FALSE(state.isActive());
    TEST_ASSERT_EQUAL_UINT8(0x2B, state.chipSyncWord());
    TEST_ASSERT_TRUE(state.chipSyncWordValid());

    // Simultaneous preamble + headerValid or preamble + terminal must not arm a switch.
    TEST_ASSERT_FALSE(state.onIrq({true, true, false}, 1000u));
    TEST_ASSERT_FALSE(state.onIrq({true, false, true}, 1000u));
    TEST_ASSERT_FALSE(state.isActive());

    // Valid header during WaitSwitch cancels before switching.
    TEST_ASSERT_TRUE(state.onIrq({true, false, false}, 2000u));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ActionType::None),
                          static_cast<int>(state.takeDueAction(42000u, {false, true, false}).type));
    TEST_ASSERT_FALSE(state.isActive());

    // Valid header during HoldAlt defers restore until frame end.
    TEST_ASSERT_TRUE(state.onIrq({true, false, false}, 5000u));
    const Action alt2 = state.takeDueAction(45000u, {});
    state.completeAction(alt2, true, 45000u);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ActionType::None),
                          static_cast<int>(state.takeDueAction(107000u, {false, true, false}).type));
    TEST_ASSERT_TRUE(state.isRestorePending());
    const Action restoreAtEnd = state.beginRxEnd(true);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ActionType::WriteBase), static_cast<int>(restoreAtEnd.type));
    state.completeAction(restoreAtEnd, true, 150000u);
    TEST_ASSERT_FALSE(state.isActive());
    TEST_ASSERT_EQUAL_UINT8(0x2B, state.chipSyncWord());

    // Cancelled acquisition invalidates stale completions.
    TEST_ASSERT_TRUE(state.onIrq({true, false, false}, 200000u));
    const Action stale = state.takeDueAction(240000u, {});
    state.cancel();
    state.completeAction(stale, true, 240000u);
    TEST_ASSERT_FALSE(state.isActive());

    // Failed WriteAlt clears validity and returns to Idle; beginRxEnd(false) skips SPI write.
    TEST_ASSERT_TRUE(state.onIrq({true, false, false}, 300000u));
    const Action failedAlt = state.takeDueAction(340000u, {});
    state.completeAction(failedAlt, false, 340000u);
    TEST_ASSERT_FALSE(state.isActive());
    TEST_ASSERT_FALSE(state.chipSyncWordValid());

    TEST_ASSERT_TRUE(state.onIrq({true, false, false}, 400000u));
    const Action alt3 = state.takeDueAction(440000u, {});
    state.completeAction(alt3, true, 440000u);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ActionType::None), static_cast<int>(state.beginRxEnd(false).type));
    TEST_ASSERT_FALSE(state.isActive());
}

static void runLrDualSyncTests()
{
    RUN_TEST(test_lr_dual_sync_timing_and_guards);
    RUN_TEST(test_lr_dual_sync_rollover_and_ordering);
}
