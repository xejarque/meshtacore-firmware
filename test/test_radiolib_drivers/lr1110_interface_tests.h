#pragma once

#include "LR1110Interface.h"
#include "lr20x0_interface_tests.h" // RecordingLockingHal

#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
class TestLr1110Interface : public LR1110Interface
{
  public:
    explicit TestLr1110Interface(RecordingLockingHal *hal) : LR1110Interface(hal, 1, 7, RADIOLIB_NC, 2)
    {
        sf = 7;
        preambleLength = 16;
    }

    bool pending() const { return isRawSending() || rawTxLen != 0; }
    void setRadioIsr(void (*)()) override { ++arms; }
    unsigned arms = 0;
    bool hostDualSync = false;
    uint32_t simNowUs = 0;

    bool dualSyncSupportedByHost() const override { return hostDualSync; }
    uint32_t dualSyncNowUs() const override { return simNowUs; }

    using LR11x0Interface<LR1110>::dualSync;
    using LR11x0Interface<LR1110>::dualSyncRestoreFailed;
    using LR11x0Interface<LR1110>::handleDualSyncIrqLocked;
    using LR11x0Interface<LR1110>::dualSyncFrameReadyLocked;
    using LR11x0Interface<LR1110>::onDualSyncRxEndedLocked;
    using LR11x0Interface<LR1110>::serviceDualSyncLocked;
    using LR11x0Interface<LR1110>::startReceive;
    using LR11x0Interface<LR1110>::isActivelyReceiving;
    using LR11x0Interface<LR1110>::rearmReceive;
    using LR11x0Interface<LR1110>::checkRxDoneIrqFlag;

    bool restartRequested() const { return pendingNotification() == ISR_RX; }
    bool tryResume() { return static_cast<RadioLibInterface *>(this)->resumeRunningReceive(); }

    void setModem(uint8_t newSf, float newBw, uint16_t newPreamble = 16, uint8_t newSync = 0x2B, bool hybrid = true,
                  bool mcFirst = false)
    {
        sf = newSf;
        bw = newBw;
        preambleLength = newPreamble;
        syncWord = newSync;
        const bool wasDisabled = disabled;
        disabled = true;
        setMeshCoreSyncFirst(mcFirst);
        disabled = wasDisabled;
        meshCoreHybridSync = hybrid;
    }

    void resetStateForTest()
    {
        rawSending = false;
        rawTxLen = 0;
        rxOffline = false;
        isReceiving = false;
        chipRecoveryFailures = 0;
        lastChipRecoveryMs = 0;
        dualSync.cancel();
        dualSyncRestoreFailed = false;
        arms = 0;
    }
};

static TestLr1110Interface &lr1110TestInstance(RecordingHal &hal)
{
    static RecordingLockingHal locking(hal);
    static auto *iface = new TestLr1110Interface(&locking);
    return *iface;
}

static void lr1110AnswerIrq(RecordingHal &hal, uint32_t irq, uint8_t mode = 0x04)
{
    hal.replies.erase(std::remove_if(hal.replies.begin(), hal.replies.end(),
                                     [](const RecordingHal::Reply &r) {
                                         return r.prefix.size() == 6 &&
                                                std::all_of(r.prefix.begin(), r.prefix.end(), [](uint8_t b) { return b == 0; });
                                     }),
                      hal.replies.end());
    hal.reply({0, 0, 0, 0, 0, 0}, 0x04,
              {0x04, mode, static_cast<uint8_t>(irq >> 24), static_cast<uint8_t>(irq >> 16), static_cast<uint8_t>(irq >> 8),
               static_cast<uint8_t>(irq)},
              0);
}

static uint32_t lr1110Dio1IrqMask(const RecordingHal &hal)
{
    const auto *t = hal.last(op16(RADIOLIB_LR11X0_CMD_SET_DIO_IRQ_PARAMS));
    if (!t || t->size() < 6)
        return 0;
    return (static_cast<uint32_t>((*t)[2]) << 24) | (static_cast<uint32_t>((*t)[3]) << 16) |
           (static_cast<uint32_t>((*t)[4]) << 8) | static_cast<uint32_t>((*t)[5]);
}

static std::vector<uint8_t> lr1110SyncWrites(const RecordingHal &hal)
{
    std::vector<uint8_t> out;
    const auto op = op16(RADIOLIB_LR11X0_CMD_SET_LORA_SYNC_WORD);
    for (const auto &t : hal.transactions) {
        if (t.size() == 3 && t[0] == op[0] && t[1] == op[1])
            out.push_back(t[2]);
    }
    return out;
}

// A refused setup must leave the same interface ready for the next channel attempt.
static void test_lr1110_raw_setup_failure_then_resend()
{
    auto &hal = freshHal();
    auto &iface = lr1110TestInstance(hal);
    iface.resetStateForTest();
    iface.hostDualSync = false;
    iface.setModem(7, 62.5f);
    static PowerMon monitor;
    auto *saved = powerMon;
    const bool enabled = config.lora.tx_enabled;
    powerMon = &monitor;
    config.lora.tx_enabled = true;
    const uint8_t frame[] = {0x15, 0, 1, 2, 3};
    for (uint16_t refused :
         {RADIOLIB_LR11X0_CMD_SET_LORA_SYNC_WORD, RADIOLIB_LR11X0_CMD_SET_PACKET_PARAMS, RADIOLIB_LR11X0_CMD_SET_TX, 0}) {
        freshHal();
        hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR11X0_PACKET_TYPE_LORA}, 1);
        if (refused)
            hal.rejectUnless(op16(refused), [](const std::vector<uint8_t> &) { return false; }, 0x02);
        const bool sent = static_cast<RadioInterface *>(&iface)->sendRawFrame(frame, sizeof(frame));
        TEST_ASSERT_EQUAL_INT(refused == 0, sent);
        TEST_ASSERT_EQUAL_INT(sent, iface.pending());
        TEST_ASSERT_EQUAL_UINT32(sent, iface.arms);
        TEST_ASSERT_EQUAL_UINT32(sent || refused == RADIOLIB_LR11X0_CMD_SET_TX, hal.count(op16(RADIOLIB_LR11X0_CMD_SET_TX)));
        const auto *sync = hal.first(op16(RADIOLIB_LR11X0_CMD_SET_LORA_SYNC_WORD));
        TEST_ASSERT_NOT_NULL(sync);
        TEST_ASSERT_EQUAL_UINT8(0x12, sync->back());
        if (refused != RADIOLIB_LR11X0_CMD_SET_LORA_SYNC_WORD) {
            const auto *pkt = hal.first(op16(RADIOLIB_LR11X0_CMD_SET_PACKET_PARAMS));
            TEST_ASSERT_NOT_NULL(pkt);
            TEST_ASSERT_TRUE(pkt->size() >= 4);
            TEST_ASSERT_EQUAL_UINT8(32, (*pkt)[3]);
        }
    }
    config.lora.tx_enabled = enabled;
    powerMon = saved;
}

// Re-arming RX after TX must program the expected sync word and fail closed if the chip refuses it.
static void test_lr1110_rearm_after_tx_programs_rx_word_and_rejects_failure()
{
    auto &hal = freshHal();
    auto &iface = lr1110TestInstance(hal);
    static PowerMon monitor;
    auto *saved = powerMon;
    powerMon = &monitor;

    // Dynamic dual RX enabled at SF7/BW62.5 starts at 0x2B and routes PREAMBLE_DETECTED to DIO1.
    iface.resetStateForTest();
    iface.hostDualSync = true;
    iface.setModem(7, 62.5f, 16, 0x2B, true, false);
    hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR11X0_PACKET_TYPE_LORA}, 1);
    lr1110AnswerIrq(hal, 0);
    iface.startReceive();
    TEST_ASSERT_FALSE(iface.rxOffline);
    TEST_ASSERT_TRUE(iface.isLrDualSyncActive());
    const auto dynWrites = lr1110SyncWrites(hal);
    TEST_ASSERT_EQUAL_UINT32(1, dynWrites.size());
    TEST_ASSERT_EQUAL_UINT8(0x2B, dynWrites[0]);
    TEST_ASSERT_TRUE((lr1110Dio1IrqMask(hal) & RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED) != 0);

    // Equal preambles (SF9) preserve static priority fallback (0x1B MT-first, 0x22 MC-first) without preamble IRQ.
    for (bool mcFirst : {false, true}) {
        freshHal();
        hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR11X0_PACKET_TYPE_LORA}, 1);
        lr1110AnswerIrq(hal, 0);
        iface.resetStateForTest();
        iface.hostDualSync = true;
        iface.setModem(9, 62.5f, 16, 0x2B, true, mcFirst);
        iface.startReceive();
        TEST_ASSERT_FALSE(iface.rxOffline);
        TEST_ASSERT_FALSE(iface.isLrDualSyncActive());
        const auto w = lr1110SyncWrites(hal);
        TEST_ASSERT_EQUAL_UINT32(1, w.size());
        TEST_ASSERT_EQUAL_UINT8(mcFirst ? 0x22 : 0x1B, w[0]);
        TEST_ASSERT_EQUAL_UINT32(0, lr1110Dio1IrqMask(hal) & RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED);
    }

    // Refusing SetLoRaSyncWord during startReceive() must leave RX marked offline, never armed on TX's word.
    freshHal();
    hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR11X0_PACKET_TYPE_LORA}, 1);
    hal.rejectUnless(op16(RADIOLIB_LR11X0_CMD_SET_LORA_SYNC_WORD), [](const std::vector<uint8_t> &) { return false; }, 0x02);
    iface.resetStateForTest();
    iface.hostDualSync = true;
    iface.lastChipRecoveryMs = Time::skipZero(Time::getMillis());
    iface.setModem(7, 62.5f, 16, 0x2B, true, false);
    iface.startReceive();
    TEST_ASSERT_TRUE(iface.rxOffline);
    TEST_ASSERT_FALSE(iface.isLrDualSyncActive());
    TEST_ASSERT_EQUAL_UINT32(0, hal.count(op16(RADIOLIB_LR11X0_CMD_SET_RX)));
    TEST_ASSERT_FALSE(iface.dualSync.chipSyncWordValid());

    powerMon = saved;
}

// Reproduces the SF7/BW62.5 dynamic dual-RX preamble timeline (0x2B -> +40 ms 0x12 -> +62 ms 0x2B).
static void test_lr1110_dynamic_dual_rx_preamble_timeline()
{
    auto &hal = freshHal();
    auto &iface = lr1110TestInstance(hal);
    static PowerMon monitor;
    auto *saved = powerMon;
    powerMon = &monitor;

    hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR11X0_PACKET_TYPE_LORA}, 1);
    lr1110AnswerIrq(hal, 0);
    iface.resetStateForTest();
    iface.hostDualSync = true;
    iface.simNowUs = 1000;
    iface.setModem(7, 62.5f, 16, 0x2B, true, false);
    iface.startReceive();
    hal.transactions.clear();

    // Preamble detected at t=1000 us clears PREAMBLE_DETECTED and waits 40 ms.
    // RX_DONE joined PREAMBLE after the readout task's first negative check. Consume it on the same wake.
    lr1110AnswerIrq(hal, RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED | RADIOLIB_LR11X0_IRQ_RX_DONE);
    TEST_ASSERT_TRUE(iface.dualSyncFrameReadyLocked());
    TEST_ASSERT_FALSE(iface.dualSync.isActive());
    hal.transactions.clear();

    lr1110AnswerIrq(hal, RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED);
    TEST_ASSERT_FALSE(iface.dualSyncFrameReadyLocked());
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR11X0_CMD_CLEAR_IRQ)));
    // The radio thread resumes frame A after the readout task has already seen frame B's preamble.
    lr1110AnswerIrq(hal, 0, RADIOLIB_LR11X0_STAT_2_MODE_RX);
    TEST_ASSERT_TRUE(iface.tryResume());
    TEST_ASSERT_TRUE(iface.dualSync.isWaitingSwitch());
    TEST_ASSERT_EQUAL_UINT32(0, lr1110SyncWrites(hal).size());

    // Duplicate preamble does not reset the deadline; nothing written at 40999 us.
    iface.simNowUs = 15000;
    iface.handleDualSyncIrqLocked();
    iface.simNowUs = 40999;
    lr1110AnswerIrq(hal, 0);
    iface.serviceDualSyncLocked();
    TEST_ASSERT_EQUAL_UINT32(0, lr1110SyncWrites(hal).size());

    // At 41000 us (+40 ms), switches to 0x12.
    iface.simNowUs = 41000;
    iface.serviceDualSyncLocked();
    TEST_ASSERT_TRUE(iface.dualSync.isHoldingAlt());
    TEST_ASSERT_EQUAL_UINT32(1, lr1110SyncWrites(hal).size());
    TEST_ASSERT_EQUAL_UINT8(0x12, lr1110SyncWrites(hal)[0]);

    // Before 103000 us, stays on 0x12; at 103000 us (+62 ms), restores 0x2B.
    iface.simNowUs = 102999;
    iface.serviceDualSyncLocked();
    TEST_ASSERT_EQUAL_UINT32(1, lr1110SyncWrites(hal).size());
    iface.simNowUs = 103000;
    iface.serviceDualSyncLocked();
    TEST_ASSERT_FALSE(iface.dualSync.isActive());
    const auto writes = lr1110SyncWrites(hal);
    TEST_ASSERT_EQUAL_UINT32(2, writes.size());
    TEST_ASSERT_EQUAL_UINT8(0x12, writes[0]);
    TEST_ASSERT_EQUAL_UINT8(0x2B, writes[1]);

    powerMon = saved;
}

// Verifies valid-header handling, stale HEADER_ERR suppression, cancel on TX, and write-failure fallback.
static void test_lr1110_dynamic_dual_rx_header_cancel_and_failure()
{
    auto &hal = freshHal();
    auto &iface = lr1110TestInstance(hal);
    static PowerMon monitor;
    auto *saved = powerMon;
    powerMon = &monitor;

    hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR11X0_PACKET_TYPE_LORA}, 1);
    lr1110AnswerIrq(hal, 0);
    iface.resetStateForTest();
    iface.hostDualSync = true;
    iface.simNowUs = 0;
    iface.setModem(7, 62.5f, 16, 0x2B, true, false);
    iface.startReceive();
    hal.transactions.clear();

    // Valid header during WaitSwitch cancels switch to 0x12.
    lr1110AnswerIrq(hal, RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED);
    iface.handleDualSyncIrqLocked();
    iface.simNowUs = 40000;
    lr1110AnswerIrq(hal, RADIOLIB_LR11X0_IRQ_SYNC_WORD_HEADER_VALID);
    iface.serviceDualSyncLocked();
    TEST_ASSERT_FALSE(iface.dualSync.isActive());
    TEST_ASSERT_EQUAL_UINT32(0, lr1110SyncWrites(hal).size());

    // Valid header with stale HEADER_ERR during HoldAlt defers restore until RX ends.
    lr1110AnswerIrq(hal, RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED);
    iface.handleDualSyncIrqLocked();
    iface.simNowUs = 80000;
    lr1110AnswerIrq(hal, 0);
    iface.serviceDualSyncLocked();
    TEST_ASSERT_TRUE(iface.dualSync.isHoldingAlt());
    iface.simNowUs = 142000;
    lr1110AnswerIrq(hal, RADIOLIB_LR11X0_IRQ_SYNC_WORD_HEADER_VALID | RADIOLIB_LR11X0_IRQ_HEADER_ERR);
    iface.serviceDualSyncLocked();
    TEST_ASSERT_TRUE(iface.dualSync.isHoldingAlt());
    TEST_ASSERT_TRUE(iface.dualSync.isRestorePending());
    iface.onDualSyncRxEndedLocked();
    TEST_ASSERT_FALSE(iface.dualSync.isActive());
    TEST_ASSERT_EQUAL_UINT8(0x2B, lr1110SyncWrites(hal).back());

    // A rejected dynamic switch must mark RX offline instead of claiming 0x12 succeeded.
    hal.transactions.clear();
    lr1110AnswerIrq(hal, RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED);
    iface.handleDualSyncIrqLocked();
    hal.rejectUnless(op16(RADIOLIB_LR11X0_CMD_SET_LORA_SYNC_WORD), [](const std::vector<uint8_t> &) { return false; }, 0x02);
    iface.simNowUs = 190000;
    lr1110AnswerIrq(hal, 0);
    iface.serviceDualSyncLocked();
    TEST_ASSERT_TRUE(iface.rxOffline);
    TEST_ASSERT_TRUE(iface.dualSyncRestoreFailed);
    TEST_ASSERT_FALSE(iface.tryResume());
    TEST_ASSERT_FALSE(iface.dualSync.chipSyncWordValid());

    powerMon = saved;
}

// A refused sync word leaves one protocol unheard. RX must be restarted at once, not at the next maintenance tick, and a
// restart must bring both back: the switch to 0x12 and the return to 0x2B can each be the write that fails.
static void test_lr1110_dual_rx_restarts_after_a_refused_sync_word()
{
    static PowerMon monitor;
    auto *saved = powerMon;
    powerMon = &monitor;

    for (const bool failRestore : {false, true}) {
        RecordingHal &hal = freshHal();
        auto &iface = lr1110TestInstance(hal);
        hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR11X0_PACKET_TYPE_LORA}, 1);
        lr1110AnswerIrq(hal, 0);
        iface.resetStateForTest();
        iface.hostDualSync = true;
        iface.simNowUs = 1000;
        iface.setModem(7, 62.5f, 16, 0x2B, true, false);
        iface.startReceive();
        TEST_ASSERT_FALSE(iface.restartRequested());

        lr1110AnswerIrq(hal, RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED);
        iface.handleDualSyncIrqLocked();
        lr1110AnswerIrq(hal, 0);
        iface.simNowUs += 40000;
        if (failRestore) {
            iface.serviceDualSyncLocked();
            TEST_ASSERT_TRUE(iface.dualSync.isHoldingAlt());
            iface.simNowUs += 62000;
        }
        bool refuse = true;
        hal.rejectUnless(
            op16(RADIOLIB_LR11X0_CMD_SET_LORA_SYNC_WORD), [&refuse](const std::vector<uint8_t> &) { return !refuse; }, 0x02);
        iface.serviceDualSyncLocked();
        TEST_ASSERT_TRUE(iface.rxOffline);
        TEST_ASSERT_TRUE(iface.restartRequested());

        refuse = false;
        iface.rearmReceive(); // what the radio thread does with that notification
        TEST_ASSERT_FALSE(iface.rxOffline);
        TEST_ASSERT_FALSE(iface.dualSyncRestoreFailed);
        TEST_ASSERT_TRUE(iface.isLrDualSyncActive());
        TEST_ASSERT_EQUAL_UINT8(0x2B, lr1110SyncWrites(hal).back());
        iface.simNowUs += 200000;
        lr1110AnswerIrq(hal, RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED);
        iface.handleDualSyncIrqLocked();
        TEST_ASSERT_TRUE(iface.dualSync.isWaitingSwitch());
        iface.resetStateForTest();
    }
    powerMon = saved;
}

// The radio thread can look before the readout task has served a preamble, and an edge can be lost to a failed status
// read. Either way the flag stays for the task: clearing it here would lose the sync window and the MeshCore frame.
static void test_lr1110_dual_rx_leaves_a_latched_preamble_to_the_readout_task()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr1110TestInstance(hal);
    static PowerMon monitor;
    auto *saved = powerMon;
    powerMon = &monitor;

    hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR11X0_PACKET_TYPE_LORA}, 1);
    lr1110AnswerIrq(hal, 0);
    iface.resetStateForTest();
    iface.hostDualSync = true;
    iface.simNowUs = 1000;
    iface.setModem(7, 62.5f, 16, 0x2B, true, false);
    iface.startReceive();
    hal.transactions.clear();

    TEST_ASSERT_FALSE(iface.isActivelyReceiving());
    lr1110AnswerIrq(hal, RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED);
    TEST_ASSERT_TRUE(iface.isActivelyReceiving());
    TEST_ASSERT_FALSE(iface.checkRxDoneIrqFlag());
    TEST_ASSERT_EQUAL_UINT32(0, hal.count(op16(RADIOLIB_LR11X0_CMD_CLEAR_IRQ)));
    iface.handleDualSyncIrqLocked();
    TEST_ASSERT_TRUE(iface.dualSync.isWaitingSwitch());
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR11X0_CMD_CLEAR_IRQ)));

    // Without dual RX the preamble is still cleared and held, as before.
    lr1110AnswerIrq(hal, 0);
    iface.resetStateForTest();
    iface.setModem(7, 62.5f, 16, 0x2B, false, false);
    iface.startReceive();
    hal.transactions.clear();
    lr1110AnswerIrq(hal, RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED);
    TEST_ASSERT_TRUE(iface.isActivelyReceiving());
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR11X0_CMD_CLEAR_IRQ)));

    hal.reset();
    iface.resetStateForTest();
    powerMon = saved;
}

// A HEADER_ERR left latched by a failed frame must not swallow the switch for
// the next preamble.
static void test_lr1110_dynamic_dual_rx_ignores_stale_header_error()
{
    auto &hal = freshHal();
    auto &iface = lr1110TestInstance(hal);
    static PowerMon monitor;
    auto *saved = powerMon;
    powerMon = &monitor;

    hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR11X0_PACKET_TYPE_LORA}, 1);
    lr1110AnswerIrq(hal, 0);
    iface.resetStateForTest();
    iface.hostDualSync = true;
    iface.simNowUs = 0;
    iface.setModem(7, 62.5f, 16, 0x2B, true, false);
    iface.startReceive();
    hal.transactions.clear();

    lr1110AnswerIrq(hal, RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED | RADIOLIB_LR11X0_IRQ_HEADER_ERR);
    iface.handleDualSyncIrqLocked();
    TEST_ASSERT_TRUE(iface.dualSync.isWaitingSwitch());

    powerMon = saved;
}

static void runLr1110InterfaceTests()
{
    RUN_TEST(test_lr1110_dynamic_dual_rx_ignores_stale_header_error);
    RUN_TEST(test_lr1110_dual_rx_restarts_after_a_refused_sync_word);
    RUN_TEST(test_lr1110_dual_rx_leaves_a_latched_preamble_to_the_readout_task);
    RUN_TEST(test_lr1110_raw_setup_failure_then_resend);
    RUN_TEST(test_lr1110_rearm_after_tx_programs_rx_word_and_rejects_failure);
    RUN_TEST(test_lr1110_dynamic_dual_rx_preamble_timeline);
    RUN_TEST(test_lr1110_dynamic_dual_rx_header_cancel_and_failure);
}
#endif
