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
};

// A refused setup must leave the same interface ready for the next channel attempt.
static void test_lr1110_raw_setup_failure_then_resend()
{
    auto &hal = freshHal();
    static RecordingLockingHal locking(hal);
    static auto *iface = new TestLr1110Interface(&locking);
    static PowerMon monitor;
    auto *saved = powerMon;
    const bool enabled = config.lora.tx_enabled;
    powerMon = &monitor;
    config.lora.tx_enabled = true;
    const uint8_t frame[] = {0x15, 0, 1, 2, 3};
    for (uint16_t refused : {RADIOLIB_LR11X0_CMD_SET_LORA_SYNC_WORD, RADIOLIB_LR11X0_CMD_SET_PACKET_PARAMS,
                             RADIOLIB_LR11X0_CMD_SET_TX, 0}) {
        freshHal();
        hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR11X0_PACKET_TYPE_LORA}, 1);
        if (refused)
            hal.rejectUnless(op16(refused), [](const std::vector<uint8_t> &) { return false; }, 0x02);
        const bool sent = static_cast<RadioInterface *>(iface)->sendRawFrame(frame, sizeof(frame));
        TEST_ASSERT_EQUAL_INT(refused == 0, sent);
        TEST_ASSERT_EQUAL_INT(sent, iface->pending());
        TEST_ASSERT_EQUAL_UINT32(sent, iface->arms);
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
#endif
