#pragma once

// LR20x0Interface::isChannelActive() in src/mesh/LR20x0Interface.cpp, run against the modelled LR2021
// in lr2021_tests.h. The tests there pin what RadioLib sends for a given config; these pin the config
// the firmware builds. A detected preamble must be reported busy, and that needs a CAD the chip
// accepts. develop sends exit byte 0x01 from its own local CAD_EXIT_MODE_RX and is fine; an interface
// that sent RadioLib's RADIOLIB_LR2021_CAD_EXIT_MODE_RX (0x02) instead would have its scan refused
// (-706), read the error as a free channel, and transmit over live frames - 16/16 on the bench, and
// 539 scans without a busy verdict on a Mesh-Tracker X1. These tests fail on that change.
//
// applyRegulator() in the same file must send SetRegMode from STBY_RC, the only mode the LR2021 takes it in, and read
// the verdict itself so a refusal cannot fail the next command: a Mesh-Tracker X1 failed init() that way and booted
// with no radio interface.
//
// Leaving RX with standby must empty the RX FIFO: it appends, so what a cut-off frame left there is read out
// as the start of the next frame, which then fails to decode.

#include "PowerMon.h"
#include "RecordingHal.h"
#include "TestUtil.h"
#include "UptimeClock.h"
#include "lr2021_tests.h"
#include "mesh/LR2021Interface.h"
#include "mesh/MeshRadio.h"
#include "mesh/NodeDB.h"

// A LockingArduinoHal, as the interface requires, that forwards everything to the suite's RecordingHal.
// spiBeginTransaction() skips the base class, which takes spiLock: nothing here shares the bus.
class RecordingLockingHal : public LockingArduinoHal
{
  public:
    explicit RecordingLockingHal(RecordingHal &rec) : LockingArduinoHal(SPI, SPISettings()), rec(rec) {}

    void init() override {}
    void term() override {}
    void pinMode(uint32_t pin, uint32_t mode) override { rec.pinMode(pin, mode); }
    void digitalWrite(uint32_t pin, uint32_t value) override { rec.digitalWrite(pin, value); }
    uint32_t digitalRead(uint32_t pin) override { return rec.digitalRead(pin); }
    void attachInterrupt(uint32_t num, void (*cb)(void), uint32_t mode) override { rec.attachInterrupt(num, cb, mode); }
    void detachInterrupt(uint32_t num) override { rec.detachInterrupt(num); }
    void delay(RadioLibTime_t ms) override { rec.delay(ms); }
    void delayMicroseconds(RadioLibTime_t us) override { rec.delayMicroseconds(us); }
    RadioLibTime_t millis() override { return rec.millis(); }
    RadioLibTime_t micros() override { return rec.micros(); }
    long pulseIn(uint32_t pin, uint32_t state, RadioLibTime_t timeout) override { return rec.pulseIn(pin, state, timeout); }
    void spiBegin() override {}
    void spiBeginTransaction() override {}
    void spiTransfer(uint8_t *out, size_t len, uint8_t *in) override { rec.spiTransfer(out, len, in); }
    void spiEndTransaction() override {}
    void spiEnd() override {}
    void yield() override {}
    uint32_t pinToInterrupt(uint32_t pin) override { return pin; }

  private:
    RecordingHal &rec;
};

static constexpr uint32_t LR20X0_TEST_IRQ_PIN = 7;

class TestLr2021Interface : public LR2021Interface
{
  public:
    explicit TestLr2021Interface(RecordingLockingHal *hal)
        : LR2021Interface(hal, 1, LR20X0_TEST_IRQ_PIN, RADIOLIB_NC, RADIOLIB_NC)
    {
    }

    unsigned irqArms = 0;
    void setRadioIsr(void (*)()) override { ++irqArms; }
    bool rawPending() const { return isRawSending() || rawTxLen != 0; }
    bool hostDualSync = false;
    uint32_t simNowUs = 0;

    bool dualSyncSupportedByHost() const override { return hostDualSync; }
    uint32_t dualSyncNowUs() const override { return simNowUs; }

    using LR20x0Interface<LR2021Radio>::applyRegulator;
    using LR20x0Interface<LR2021Radio>::dualSync;
    using LR20x0Interface<LR2021Radio>::dualSyncRestoreFailed;
    using LR20x0Interface<LR2021Radio>::handleDualSyncIrqLocked;
    using LR20x0Interface<LR2021Radio>::dualSyncFrameReadyLocked;
    using LR20x0Interface<LR2021Radio>::isChannelActive;
    using LR20x0Interface<LR2021Radio>::rearmReceive;
    using LR20x0Interface<LR2021Radio>::launchTransmit;
    using LR20x0Interface<LR2021Radio>::onDualSyncRxEndedLocked;
    using LR20x0Interface<LR2021Radio>::serviceDualSyncLocked;
    using LR20x0Interface<LR2021Radio>::startReceive;
    using LR20x0Interface<LR2021Radio>::startTransmitChecked;
    using LR20x0Interface<LR2021Radio>::isActivelyReceiving;
    using LR20x0Interface<LR2021Radio>::checkRxDoneIrqFlag;

    bool restartRequested() const { return pendingNotification() == ISR_RX; }

    bool tryResume() { return static_cast<RadioLibInterface *>(this)->resumeRunningReceive(); }

    void setModem(uint8_t newSf, float newBw, uint16_t newPreamble = 16, uint8_t newSync = 0x2B, bool hybrid = true,
                  bool mcFirst = false)
    {
        sf = newSf;
        bw = newBw;
        preambleLength = newPreamble;
        syncWord = newSync;
#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
        const bool wasDisabled = disabled;
        disabled = true;
        setMeshCoreSyncFirst(mcFirst);
        disabled = wasDisabled;
        meshCoreHybridSync = hybrid;
#else
        (void)hybrid;
        (void)mcFirst;
#endif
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
        irqArms = 0;
    }

    // The plain chip command: setStandbyXOSC() would also latch XOSC standby into the suite's shared driver.
    int16_t chipStandby(uint8_t mode) { return lora.standby(mode); }
    int16_t setCrc() { return lora.setCRC(2); }

    // init() would set the SF via begin(); RadioLib's default det_peak lookup needs one (see lr2021SetSf).
    void setSpreadingFactor(uint8_t sf) { TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, lora.setSpreadingFactor(sf)); }

    // begin() also tunes before it writes the SF, and that ordering is load-bearing: the SF write ends
    // in the DC-DC workaround's closing setFrequency(freqMHz), so without a frequency it fails with
    // INVALID_FREQUENCY (see lr2021Tune).
    void tune(RecordingHal &hal) { lr2021Tune(hal, lora); }
};

// One interface for the whole suite, never destroyed: the constructor registers a worker thread and
// sets RadioLibInterface::instance, and a failed assertion would skip a test-local destructor anyway.
// Each test gets the shared HAL reset, the chip modelled, and its IRQ line high so scanChannel()
// returns.
static TestLr2021Interface &lr20x0Interface(RecordingHal &hal)
{
    static RecordingLockingHal lockingHal(hal);
    // RadioInterface's constructor computes the slot time from myRegion, which nothing else here sets.
    static TestLr2021Interface *iface = [] {
        config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
        initRegion();
        return new TestLr2021Interface(&lockingHal);
    }();
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
    lr2021ModelCadExitCheck(hal);
    hal.irqPin = LR20X0_TEST_IRQ_PIN;
    iface->tune(hal);
    iface->setSpreadingFactor(9);
    hal.transactions.clear();
    return *iface;
}

#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
static void checkRawRefusal(uint16_t command, unsigned launches)
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    hal.rejectUnless(op16(command), [](const std::vector<uint8_t> &) { return false; }, 0x02);
    const uint8_t frame[] = {1, 2, 3, 4};
    PowerMon monitor;
    auto *saved = powerMon;
    const bool enabled = config.lora.tx_enabled;
    powerMon = &monitor;
    config.lora.tx_enabled = true;
    iface.irqArms = 0;
    const bool sent = static_cast<RadioInterface &>(iface).sendRawFrame(frame, sizeof(frame));
    config.lora.tx_enabled = enabled;
    powerMon = saved;
    TEST_ASSERT_FALSE(sent);
    TEST_ASSERT_FALSE(iface.rawPending());
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(command)));
    TEST_ASSERT_EQUAL_UINT32(launches, hal.count(op16(RADIOLIB_LR2021_CMD_SET_TX)));
    TEST_ASSERT_EQUAL_UINT32(0, iface.irqArms);
}

static void test_raw_refused_sync_does_not_launch()
{
    checkRawRefusal(RADIOLIB_LR2021_CMD_SET_LORA_SYNCWORD, 0);
}

static void test_raw_refused_tx_does_not_arm_irq()
{
    checkRawRefusal(RADIOLIB_LR2021_CMD_SET_TX, 1);
}

static void lr2021AnswerStatusIrq(RecordingHal &hal, uint32_t irq)
{
    hal.replies.erase(std::remove_if(hal.replies.begin(), hal.replies.end(),
                                     [](const RecordingHal::Reply &r) {
                                         return r.prefix.size() == 6 &&
                                                std::all_of(r.prefix.begin(), r.prefix.end(), [](uint8_t b) { return b == 0; });
                                     }),
                      hal.replies.end());
    hal.reply({0, 0, 0, 0, 0, 0}, 0x04,
              {0x04, 0x04, static_cast<uint8_t>(irq >> 24), static_cast<uint8_t>(irq >> 16), static_cast<uint8_t>(irq >> 8),
               static_cast<uint8_t>(irq)},
              0);
}

static uint32_t lr2021DioIrqMask(const RecordingHal &hal)
{
    const auto *t = hal.last(op16(RADIOLIB_LR2021_CMD_SET_DIO_IRQ_CONFIG));
    if (!t || t->size() < 7)
        return 0;
    return (static_cast<uint32_t>((*t)[3]) << 24) | (static_cast<uint32_t>((*t)[4]) << 16) |
           (static_cast<uint32_t>((*t)[5]) << 8) | static_cast<uint32_t>((*t)[6]);
}

static std::vector<uint8_t> lr2021SyncWrites(const RecordingHal &hal)
{
    std::vector<uint8_t> out;
    const auto op = op16(RADIOLIB_LR2021_CMD_SET_LORA_SYNCWORD);
    for (const auto &t : hal.transactions) {
        if (t.size() == 3 && t[0] == op[0] && t[1] == op[1])
            out.push_back(t[2]);
    }
    return out;
}

static void test_lr20x0_rearm_after_tx_programs_rx_word_and_rejects_failure()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    PowerMon monitor;
    auto *saved = powerMon;
    powerMon = &monitor;

    iface.resetStateForTest();
    iface.hostDualSync = true;
    iface.setModem(7, 62.5f, 16, 0x2B, true, false);
    lr2021AnswerStatusIrq(hal, 0);
    iface.startReceive();
    TEST_ASSERT_FALSE(iface.rxOffline);
    TEST_ASSERT_TRUE(iface.isLrDualSyncActive());
    const auto dyn = lr2021SyncWrites(hal);
    TEST_ASSERT_EQUAL_UINT32(1, dyn.size());
    TEST_ASSERT_EQUAL_UINT8(0x2B, dyn[0]);
    TEST_ASSERT_TRUE((lr2021DioIrqMask(hal) & RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED) != 0);

    for (bool mcFirst : {false, true}) {
        freshHal();
        auto &i2 = lr20x0Interface(hal);
        lr2021AnswerStatusIrq(hal, 0);
        i2.resetStateForTest();
        i2.hostDualSync = true;
        i2.setModem(9, 62.5f, 16, 0x2B, true, mcFirst);
        i2.startReceive();
        TEST_ASSERT_FALSE(i2.rxOffline);
        TEST_ASSERT_FALSE(i2.isLrDualSyncActive());
        const auto w = lr2021SyncWrites(hal);
        TEST_ASSERT_EQUAL_UINT32(1, w.size());
        TEST_ASSERT_EQUAL_UINT8(mcFirst ? 0x22 : 0x1B, w[0]);
        TEST_ASSERT_EQUAL_UINT32(0, lr2021DioIrqMask(hal) & RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED);
    }

    freshHal();
    auto &i3 = lr20x0Interface(hal);
    hal.rejectUnless(op16(RADIOLIB_LR2021_CMD_SET_LORA_SYNCWORD), [](const std::vector<uint8_t> &) { return false; }, 0x02);
    i3.resetStateForTest();
    i3.hostDualSync = true;
    // Keep the shared test instance's SPI status width unchanged by skipping begin() recovery here.
    i3.lastChipRecoveryMs = Time::skipZero(Time::getMillis());
    i3.setModem(7, 62.5f, 16, 0x2B, true, false);
    i3.startReceive();
    TEST_ASSERT_TRUE(i3.rxOffline);
    TEST_ASSERT_FALSE(i3.isLrDualSyncActive());
    TEST_ASSERT_EQUAL_UINT32(0, hal.count(op16(RADIOLIB_LR2021_CMD_SET_RX)));
    TEST_ASSERT_FALSE(i3.dualSync.chipSyncWordValid());

    powerMon = saved;
}

static void test_lr20x0_dynamic_dual_rx_timeline_and_failure()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    PowerMon monitor;
    auto *saved = powerMon;
    powerMon = &monitor;

    lr2021AnswerStatusIrq(hal, 0);
    iface.resetStateForTest();
    iface.hostDualSync = true;
    iface.simNowUs = 1000;
    iface.setModem(7, 62.5f, 16, 0x2B, true, false);
    iface.startReceive();
    hal.transactions.clear();

    // RX_DONE joined PREAMBLE after the readout task's first negative check. Consume it on the same wake.
    lr2021AnswerStatusIrq(hal, RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED | RADIOLIB_LR2021_IRQ_RX_DONE);
    TEST_ASSERT_TRUE(iface.dualSyncFrameReadyLocked());
    TEST_ASSERT_FALSE(iface.dualSync.isActive());
    hal.transactions.clear();

    lr2021AnswerStatusIrq(hal, RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED);
    TEST_ASSERT_FALSE(iface.dualSyncFrameReadyLocked());
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR2021_CMD_CLEAR_IRQ)));
    // The radio thread resumes frame A after the readout task has already seen frame B's preamble.
    lr2021AnswerStatusIrq(hal, 0);
    hal.reply({0, 0}, 0x04, {0x04, 0x04}, 0);
    TEST_ASSERT_TRUE(iface.tryResume());
    hal.replies.pop_back();
    TEST_ASSERT_TRUE(iface.dualSync.isWaitingSwitch());

    iface.simNowUs = 40999;
    lr2021AnswerStatusIrq(hal, 0);
    iface.serviceDualSyncLocked();
    TEST_ASSERT_EQUAL_UINT32(0, lr2021SyncWrites(hal).size());

    iface.simNowUs = 41000;
    iface.serviceDualSyncLocked();
    TEST_ASSERT_TRUE(iface.dualSync.isHoldingAlt());
    TEST_ASSERT_EQUAL_UINT8(0x12, lr2021SyncWrites(hal).back());

    // Valid header with stale HEADER_ERR defers restore until frame end.
    iface.simNowUs = 103000;
    lr2021AnswerStatusIrq(hal, RADIOLIB_LR2021_IRQ_LORA_HEADER_VALID | RADIOLIB_LR2021_IRQ_LORA_HDR_CRC_ERROR);
    iface.serviceDualSyncLocked();
    TEST_ASSERT_TRUE(iface.dualSync.isRestorePending());
    iface.onDualSyncRxEndedLocked();
    TEST_ASSERT_FALSE(iface.dualSync.isActive());
    TEST_ASSERT_EQUAL_UINT8(0x2B, lr2021SyncWrites(hal).back());

    // Refused switch marks RX offline.
    hal.transactions.clear();
    lr2021AnswerStatusIrq(hal, RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED);
    iface.handleDualSyncIrqLocked();
    hal.rejectUnless(op16(RADIOLIB_LR2021_CMD_SET_LORA_SYNCWORD), [](const std::vector<uint8_t> &) { return false; }, 0x02);
    iface.simNowUs = 150000;
    lr2021AnswerStatusIrq(hal, 0);
    iface.serviceDualSyncLocked();
    TEST_ASSERT_TRUE(iface.rxOffline);
    TEST_ASSERT_TRUE(iface.dualSyncRestoreFailed);
    TEST_ASSERT_FALSE(iface.tryResume());

    powerMon = saved;
}

// A refused sync word leaves one protocol unheard. RX must be restarted at once, not at the next maintenance tick, and a
// restart must bring both back: the switch to 0x12 and the return to 0x2B can each be the write that fails.
static void test_lr20x0_dual_rx_restarts_after_a_refused_sync_word()
{
    static PowerMon monitor;
    auto *saved = powerMon;
    powerMon = &monitor;

    for (const bool failRestore : {false, true}) {
        RecordingHal &hal = freshHal();
        auto &iface = lr20x0Interface(hal);
        lr2021AnswerStatusIrq(hal, 0);
        iface.resetStateForTest();
        iface.hostDualSync = true;
        iface.simNowUs = 1000;
        iface.setModem(7, 62.5f, 16, 0x2B, true, false);
        iface.startReceive();
        TEST_ASSERT_FALSE(iface.restartRequested());

        lr2021AnswerStatusIrq(hal, RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED);
        iface.handleDualSyncIrqLocked();
        lr2021AnswerStatusIrq(hal, 0);
        iface.simNowUs += 40000;
        if (failRestore) {
            iface.serviceDualSyncLocked();
            TEST_ASSERT_TRUE(iface.dualSync.isHoldingAlt());
            iface.simNowUs += 62000;
        }
        bool refuse = true;
        hal.rejectUnless(
            op16(RADIOLIB_LR2021_CMD_SET_LORA_SYNCWORD), [&refuse](const std::vector<uint8_t> &) { return !refuse; }, 0x02);
        iface.serviceDualSyncLocked();
        TEST_ASSERT_TRUE(iface.rxOffline);
        TEST_ASSERT_TRUE(iface.restartRequested());

        refuse = false;
        iface.rearmReceive(); // what the radio thread does with that notification
        TEST_ASSERT_FALSE(iface.rxOffline);
        TEST_ASSERT_FALSE(iface.dualSyncRestoreFailed);
        TEST_ASSERT_TRUE(iface.isLrDualSyncActive());
        TEST_ASSERT_EQUAL_UINT8(0x2B, lr2021SyncWrites(hal).back());
        iface.simNowUs += 200000;
        lr2021AnswerStatusIrq(hal, RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED);
        iface.handleDualSyncIrqLocked();
        TEST_ASSERT_TRUE(iface.dualSync.isWaitingSwitch());
        iface.resetStateForTest();
    }
    powerMon = saved;
}

// The radio thread can look before the readout task has served a preamble, and an edge can be lost to a failed status
// read. Either way the flag stays for the task: clearing it here would lose the sync window and the MeshCore frame.
static void test_lr20x0_dual_rx_leaves_a_latched_preamble_to_the_readout_task()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    static PowerMon monitor;
    auto *saved = powerMon;
    powerMon = &monitor;

    lr2021AnswerStatusIrq(hal, 0);
    iface.resetStateForTest();
    iface.hostDualSync = true;
    iface.simNowUs = 1000;
    iface.setModem(7, 62.5f, 16, 0x2B, true, false);
    iface.startReceive();
    hal.transactions.clear();

    TEST_ASSERT_FALSE(iface.isActivelyReceiving());
    lr2021AnswerStatusIrq(hal, RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED);
    TEST_ASSERT_TRUE(iface.isActivelyReceiving());
    TEST_ASSERT_FALSE(iface.checkRxDoneIrqFlag());
    TEST_ASSERT_EQUAL_UINT32(0, hal.count(op16(RADIOLIB_LR2021_CMD_CLEAR_IRQ)));
    iface.handleDualSyncIrqLocked();
    TEST_ASSERT_TRUE(iface.dualSync.isWaitingSwitch());
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR2021_CMD_CLEAR_IRQ)));

    // Without dual RX the preamble is still cleared and held, as before.
    lr2021AnswerStatusIrq(hal, 0);
    iface.resetStateForTest();
    iface.setModem(7, 62.5f, 16, 0x2B, false, false);
    iface.startReceive();
    hal.transactions.clear();
    lr2021AnswerStatusIrq(hal, RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED);
    TEST_ASSERT_TRUE(iface.isActivelyReceiving());
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR2021_CMD_CLEAR_IRQ)));

    hal.reset();
    iface.resetStateForTest();
    powerMon = saved;
}

// A HEADER_ERR left latched by a failed frame must not swallow the switch for
// the next preamble.
static void test_lr20x0_dynamic_dual_rx_ignores_stale_header_error()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    PowerMon monitor;
    auto *saved = powerMon;
    powerMon = &monitor;

    lr2021AnswerStatusIrq(hal, 0);
    iface.resetStateForTest();
    iface.hostDualSync = true;
    iface.simNowUs = 0;
    iface.setModem(7, 62.5f, 16, 0x2B, true, false);
    iface.startReceive();
    hal.transactions.clear();

    lr2021AnswerStatusIrq(hal, RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED | RADIOLIB_LR2021_IRQ_LORA_HDR_CRC_ERROR);
    iface.handleDualSyncIrqLocked();
    TEST_ASSERT_TRUE(iface.dualSync.isWaitingSwitch());

    powerMon = saved;
}

// A CAD handoff would leave the chip deaf to one network, so a busy scan in dual mode re-arms the dual RX.
static void test_lr20x0_busy_cad_rearms_the_dual_rx()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    PowerMon monitor;
    auto *saved = powerMon;
    powerMon = &monitor;

    lr2021AnswerStatusIrq(hal, 0);
    iface.resetStateForTest();
    iface.hostDualSync = true;
    iface.setModem(7, 62.5f, 16, 0x2B, true, false);
    iface.startReceive();
    hal.transactions.clear();

    lr2021AnswerIrq(hal, RADIOLIB_LR2021_IRQ_CAD_DETECTED | RADIOLIB_LR2021_IRQ_CAD_DONE);
    TEST_ASSERT_TRUE(iface.isChannelActive());
    TEST_ASSERT_EQUAL_UINT8(0x00, lr2021CadParams(hal)[4]);
    iface.rearmReceive();
    TEST_ASSERT_TRUE(iface.isLrDualSyncActive());
    TEST_ASSERT_EQUAL_UINT8(0x2B, lr2021SyncWrites(hal).back());

    powerMon = saved;
}

// Side detectors carry their own sync word (0x2B or operator override) independent of the main detector.
// A refused CAD never raises the IRQ pin: the scan must give up and report the channel free, not spin.
static void test_lr20x0_isChannelActive_gives_up_on_a_cad_that_never_answers()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    PowerMon monitor;
    auto *saved = powerMon;
    powerMon = &monitor;
    hal.irqPin = RADIOLIB_NC;

    TEST_ASSERT_FALSE(iface.isChannelActive());

    powerMon = saved;
}

static void test_lr20x0_side_detectors_keep_own_syncword()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    iface.setModem(9, 62.5f, 16, 0x2B, true, true);
    const uint8_t sfs[] = {10}; // LR2021 requires side-detector SFs strictly above the primary SF
    TEST_ASSERT_TRUE(iface.configureSideDetectors(sfs, 1));
    const auto *sdSync = hal.last(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_SYNCWORD));
    TEST_ASSERT_NOT_NULL(sdSync);
    TEST_ASSERT_EQUAL_UINT32(3, sdSync->size());
    TEST_ASSERT_EQUAL_UINT8(0x2B, (*sdSync)[2]);
}
#endif

// The exit byte the interface sends is one the chip takes, and the CAD it asks for actually starts.
static void test_lr20x0_isChannelActive_starts_a_cad_the_chip_accepts()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    lr2021AnswerIrq(hal, RADIOLIB_LR2021_IRQ_CAD_DONE);
    (void)iface.isChannelActive();
    const auto &t = lr2021CadParams(hal);
    TEST_ASSERT_TRUE_MESSAGE(lr2021AcceptsLoraCadExit(t[4]), "SetLoraCadParams exit byte the LR2021 refuses (0x02 -> -706)");
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_CAD)));
    TEST_ASSERT_EQUAL_UINT32(0, hal.count(op16(RADIOLIB_LR2021_CMD_SET_CAD)));
}

// The bench failure as a test: a preamble on the air must read as busy, so the caller defers.
static void test_lr20x0_isChannelActive_reports_a_detected_preamble_busy()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    lr2021AnswerIrq(hal, RADIOLIB_LR2021_IRQ_CAD_DETECTED | RADIOLIB_LR2021_IRQ_CAD_DONE);
    TEST_ASSERT_TRUE_MESSAGE(iface.isChannelActive(), "CAD detected a preamble, interface reported the channel free");
}

static void test_lr20x0_isChannelActive_reports_cad_done_free()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    lr2021AnswerIrq(hal, RADIOLIB_LR2021_IRQ_CAD_DONE);
    TEST_ASSERT_FALSE(iface.isChannelActive());
}

// A SetTx the chip refuses must fail the launch, so startSend() takes its error path at once instead of
// waiting for a TX_DONE that never comes. Without paranoid SPI, only launchTransmit()'s status read finds it.
static void test_lr20x0_launchTransmit_reports_a_refused_settx()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    hal.rejectUnless(op16(RADIOLIB_LR2021_CMD_SET_TX), [](const std::vector<uint8_t> &) { return false; }, 0x02);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_SPI_CMD_INVALID, iface.launchTransmit(8));
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR2021_CMD_SET_TX)));
}

// RadioLib's TX staging appends to the FIFO, so bytes a cut-short TX left there go out ahead of the next frame. A raw
// MeshCore frame reaches startTransmitChecked() without launchTransmit(), so the clearing has to happen there.
static void test_lr20x0_startTransmitChecked_clears_a_stale_tx_fifo()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    // The level comes back in the transfer after the command: the status byte, then 5 bytes held. One status byte, not
    // the chip's two: only begin() widens it, and no test here runs it.
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_TX_FIFO_LEVEL), 0x04, {0x04, 0x00, 0x05}, 1);
    const uint8_t frame[4] = {1, 2, 3, 4};
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.startTransmitChecked(frame, sizeof(frame)));
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR2021_CMD_CLEAR_TX_FIFO)));
}

// develop's verdict on a failed scan: a CAD the chip refuses (-706) reads as a free channel, after one
// attempt. #12038 replaces this with ChannelScan::Failed; update this test there.
static void test_lr20x0_isChannelActive_reports_a_refused_cad_free()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    hal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_LORA_CAD), [](const std::vector<uint8_t> &) { return false; },
        RADIOLIB_LRXXXX_STAT_1_CMD_PERR);
    // A preamble on the air: if the refusal were ignored, the scan would report busy and fail this.
    lr2021AnswerIrq(hal, RADIOLIB_LR2021_IRQ_CAD_DETECTED | RADIOLIB_LR2021_IRQ_CAD_DONE);
    TEST_ASSERT_FALSE(iface.isChannelActive());
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_CAD)));
}

// The standby mode of the last SetStandby before the transaction being checked, which is transactions.back().
static uint8_t lr2021StandbyModeBeforeLast(const RecordingHal &hal)
{
    const auto &t = hal.transactions;
    const auto op = op16(RADIOLIB_LR2021_CMD_SET_STANDBY);
    for (size_t i = t.size() - 1; i-- > 0;)
        if (t[i].size() > 2 && std::equal(op.begin(), op.end(), t[i].begin()))
            return t[i][2];
    return 0xFF;
}

// The LR2021 takes SetRegMode only in STBY_RC (DS 6.3.18) and reports a refusal in the next command's status. init()
// moves a TCXO board to STBY_XOSC before it sets the regulator, so on a Mesh-Tracker X1 the refusal failed setCRC(2),
// init() returned false, and the node booted with no radio interface. applyRegulator() must leave STBY_XOSC first.
static void test_lr20x0_applyRegulator_sends_SetRegMode_from_standby_rc()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.chipStandby(RADIOLIB_LR2021_STANDBY_XOSC)); // where init() leaves it
    static bool fromRc;
    fromRc = false;
    hal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_REG_MODE),
        [&hal](const std::vector<uint8_t> &) { return fromRc = lr2021StandbyModeBeforeLast(hal) == RADIOLIB_LR2021_STANDBY_RC; },
        RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    iface.applyRegulator();
    TEST_ASSERT_TRUE_MESSAGE(fromRc, "SetRegMode sent outside STBY_RC, which the LR2021 refuses");
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.setCrc());
}

// applyRegulator() is warn-only, but a refusal lands on whatever command comes next. It must read the verdict itself,
// or a regulator the chip will not take fails the next step of init() instead.
static void test_lr20x0_applyRegulator_keeps_a_refused_SetRegMode_to_itself()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    hal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_REG_MODE), [](const std::vector<uint8_t> &) { return false; },
        RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    iface.applyRegulator();
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR2021_CMD_SET_REG_MODE)));
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.setCrc());
}

// Re-arming a running RX clears the FIFO between the standby that stops it and the SetRx that restarts it.
static void test_lr20x0_startReceive_clears_a_cut_off_frame_from_the_rx_fifo()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    iface.startReceive();
    hal.transactions.clear();
    iface.startReceive();

    const auto lastIndexOf = [&hal](uint16_t opcode) {
        const std::vector<uint8_t> op = op16(opcode);
        int last = -1;
        for (size_t i = 0; i < hal.transactions.size(); i++) {
            const auto &t = hal.transactions[i];
            if (t.size() >= 2 && t[0] == op[0] && t[1] == op[1])
                last = (int)i;
        }
        return last;
    };
    const int standby = lastIndexOf(RADIOLIB_LR2021_CMD_SET_STANDBY);
    const int clear = lastIndexOf(RADIOLIB_LR2021_CMD_CLEAR_RX_FIFO);
    const int setRx = lastIndexOf(RADIOLIB_LR2021_CMD_SET_RX);
    TEST_ASSERT_GREATER_OR_EQUAL_INT_MESSAGE(0, standby, "no standby before the re-arm");
    TEST_ASSERT_GREATER_THAN_INT_MESSAGE(standby, clear, "RX FIFO not cleared after the standby");
    TEST_ASSERT_GREATER_THAN_INT_MESSAGE(clear, setRx, "RX FIFO cleared after RX was re-armed");
}

static void runLr20x0InterfaceTests()
{
#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
    RUN_TEST(test_raw_refused_sync_does_not_launch);
    RUN_TEST(test_raw_refused_tx_does_not_arm_irq);
    RUN_TEST(test_lr20x0_rearm_after_tx_programs_rx_word_and_rejects_failure);
    RUN_TEST(test_lr20x0_dynamic_dual_rx_timeline_and_failure);
    RUN_TEST(test_lr20x0_side_detectors_keep_own_syncword);
    RUN_TEST(test_lr20x0_dynamic_dual_rx_ignores_stale_header_error);
    RUN_TEST(test_lr20x0_dual_rx_restarts_after_a_refused_sync_word);
    RUN_TEST(test_lr20x0_dual_rx_leaves_a_latched_preamble_to_the_readout_task);
    RUN_TEST(test_lr20x0_busy_cad_rearms_the_dual_rx);
    RUN_TEST(test_lr20x0_isChannelActive_gives_up_on_a_cad_that_never_answers);
#endif
    RUN_TEST(test_lr20x0_isChannelActive_starts_a_cad_the_chip_accepts);
    RUN_TEST(test_lr20x0_isChannelActive_reports_a_detected_preamble_busy);
    RUN_TEST(test_lr20x0_isChannelActive_reports_cad_done_free);
    RUN_TEST(test_lr20x0_launchTransmit_reports_a_refused_settx);
    RUN_TEST(test_lr20x0_startTransmitChecked_clears_a_stale_tx_fifo);
    RUN_TEST(test_lr20x0_isChannelActive_reports_a_refused_cad_free);
    RUN_TEST(test_lr20x0_applyRegulator_sends_SetRegMode_from_standby_rc);
    RUN_TEST(test_lr20x0_applyRegulator_keeps_a_refused_SetRegMode_to_itself);
    RUN_TEST(test_lr20x0_startReceive_clears_a_cut_off_frame_from_the_rx_fifo);
}
