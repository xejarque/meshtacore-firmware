#pragma once

// LR2021: the calls LR20x0Interface makes, minus begin(). The DC-DC workaround tests come first:
// under ASan the first overrun aborts the program, and it should abort on the test that names it.

#include "RecordingHal.h"
#include "TestUtil.h"
#include "mesh/LR2021Radio.h"
#include "mesh/LR2021SemtechPaTables.h"
#include "mesh/LR20x0Band.h"
#include <modules/LR2021/LR2021_registers.h>

#include <type_traits>
#include <utility>

// jgromes/RadioLib#1864 added the DC-DC workaround together with a public setRegulatorDCDC(), so that
// method marks a RadioLib the DC-DC tests apply to. Earlier pins (7.7.1 and before) have neither.
template <typename T, typename = void> struct HasDcdcWorkaround : std::false_type {
};
template <typename T>
struct HasDcdcWorkaround<T, std::void_t<decltype(std::declval<T &>().setRegulatorDCDC())>> : std::true_type {
};

// begin() sets a frequency before anything else; without one the DC-DC workaround's closing
// setFrequency(freqMHz) fails with INVALID_FREQUENCY. The log starts after it.
static void lr2021Tune(RecordingHal &hal, LR2021 &radio)
{
    (void)radio.setFrequency(915.0);
    hal.transactions.clear();
}

// As LR11x0: the packet type comes back in the data byte of the next transaction. 0x00 is LoRa.
#define LR2021_RADIO(hal)                                                                                                        \
    RecordingHal &hal = freshHal();                                                                                              \
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR2021_PACKET_TYPE_LORA}, true);                  \
    Module mod(&hal, 1, RADIOLIB_NC, RADIOLIB_NC, 2);                                                                            \
    LR2021 radio(&mod);                                                                                                          \
    lr2021Tune(hal, radio)

// The first transaction carrying `opcode` for register `addr`: 16-bit opcode, then a 24-bit address.
static const std::vector<uint8_t> *lr2021RegMemAccess(const RecordingHal &hal, uint16_t opcode, uint32_t addr)
{
    return hal.first({static_cast<uint8_t>(opcode >> 8), static_cast<uint8_t>(opcode & 0xFF),
                      static_cast<uint8_t>((addr >> 16) & 0xFF), static_cast<uint8_t>((addr >> 8) & 0xFF),
                      static_cast<uint8_t>(addr & 0xFF)});
}

// setRxBoostedGainMode() -> setRxPath() -> setDCDCworkaround(), the route LR20x0Interface takes.
static void lr2021RunDcdcWorkaround(RecordingHal &hal, LR2021 &radio)
{
    (void)hal;
    (void)radio.setRxBoostedGainMode(0);
}

static void test_lr2021_setRxPath_runs_the_dcdc_workaround()
{
    LR2021_RADIO(hal);
    lr2021RunDcdcWorkaround(hal, radio);
    // Guards the premise: without these the two word-count tests below would pass vacuously.
    TEST_ASSERT_NOT_NULL(lr2021RegMemAccess(hal, RADIOLIB_LR2021_CMD_READ_REG_MEM_32, RADIOLIB_LR2021_REG_DCDC_ADC_CTRL));
    TEST_ASSERT_NOT_NULL(lr2021RegMemAccess(hal, RADIOLIB_LR2021_CMD_WRITE_REG_MEM_32, RADIOLIB_LR2021_REG_DCDC_FREQ_LF));
}

static void test_lr2021_dcdc_adc_ctrl_read_asks_for_one_word()
{
    LR2021_RADIO(hal);
    lr2021RunDcdcWorkaround(hal, radio);
    const auto *req = lr2021RegMemAccess(hal, RADIOLIB_LR2021_CMD_READ_REG_MEM_32, RADIOLIB_LR2021_REG_DCDC_ADC_CTRL);
    TEST_ASSERT_NOT_NULL(req);
    // READ_REG_MEM_32 request: opcode(2) + address(3) + word count(1)
    TEST_ASSERT_EQUAL_UINT32(6, req->size());
    TEST_ASSERT_EQUAL_UINT8(1, (*req)[5]);
}

static void test_lr2021_dcdc_freq_lf_write_sends_one_word()
{
    LR2021_RADIO(hal);
    lr2021RunDcdcWorkaround(hal, radio);
    const auto *wr = lr2021RegMemAccess(hal, RADIOLIB_LR2021_CMD_WRITE_REG_MEM_32, RADIOLIB_LR2021_REG_DCDC_FREQ_LF);
    TEST_ASSERT_NOT_NULL(wr);
    // WRITE_REG_MEM_32: opcode(2) + address(3) + one data word(4); four words is 21 bytes
    TEST_ASSERT_EQUAL_UINT32(2 + 3 + 4, wr->size());
}

static void test_lr2021_setFrequency_sends_hertz()
{
    LR2021_RADIO(hal);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setFrequency(915.0));
    const auto *t = hal.first(op16(RADIOLIB_LR2021_CMD_SET_RF_FREQUENCY));
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_EQUAL_UINT32(6, t->size());
    const uint8_t hz[] = {0x36, 0x89, 0xCA, 0xC0}; // 915000000
    TEST_ASSERT_EQUAL_UINT8_ARRAY(hz, t->data() + 2, 4);
}

static void test_lr2021_lora_modulation_setters_send_modulation_params()
{
    LR2021_RADIO(hal);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setSpreadingFactor(9));
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setBandwidth(250.0));
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setCodingRate(5, true));
    TEST_ASSERT_EQUAL_UINT32(3, hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_MODULATION_PARAMS)));
}

// LR20x0Interface passes cr != 7 as the long-interleave flag: 4/7 has no long-interleaver code.
static void test_lr2021_coding_rate_long_interleaves_except_4_7()
{
    LR2021_RADIO(hal);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setCodingRate(5, true));
    const auto *t = hal.last(op16(RADIOLIB_LR2021_CMD_SET_LORA_MODULATION_PARAMS));
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_EQUAL_UINT32(4, t->size());   // opcode(2) + sf|bw, cr|ldro
    TEST_ASSERT_EQUAL_UINT8(5, (*t)[3] >> 4); // 4/5, long interleaver
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setCodingRate(7, false));
    t = hal.last(op16(RADIOLIB_LR2021_CMD_SET_LORA_MODULATION_PARAMS));
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_EQUAL_UINT8(3, (*t)[3] >> 4); // 4/7, short interleaver
}

static void test_lr2021_packet_setters_send_packet_params()
{
    LR2021_RADIO(hal);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setPreambleLength(16));
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setCRC(2));
    TEST_ASSERT_TRUE(hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_PACKET_PARAMS)) >= 2);
}

static void test_lr2021_other_setters_and_modes_succeed()
{
    LR2021_RADIO(hal);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setSyncWord(0x2B));
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setOutputPower(22));
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.standby());
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.startReceive());
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.sleep());
    TEST_ASSERT_TRUE(hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_SYNCWORD)) >= 1);
    TEST_ASSERT_TRUE(hal.count(op16(RADIOLIB_LR2021_CMD_SET_TX_PARAMS)) >= 1);
    TEST_ASSERT_TRUE(hal.count(op16(RADIOLIB_LR2021_CMD_SET_RX)) >= 1);
}

// SetPaConfig carries pa<<7|mode, then lfDuty<<4|lfSlices, then the HF duty cycle; SetTxParams the power in half-dBm.
static void assertPaSetting(const RecordingHal &hal, uint8_t lfDutySlices, uint8_t hfDuty, int8_t halfDbm)
{
    const auto *pa = hal.last(op16(RADIOLIB_LR2021_CMD_SET_PA_CONFIG));
    const auto *tx = hal.last(op16(RADIOLIB_LR2021_CMD_SET_TX_PARAMS));
    TEST_ASSERT_NOT_NULL(pa);
    TEST_ASSERT_NOT_NULL(tx);
    TEST_ASSERT_EQUAL_HEX8(lfDutySlices, (*pa)[3]);
    TEST_ASSERT_EQUAL_UINT8(hfDuty, (*pa)[4]);
    TEST_ASSERT_EQUAL_INT8(halfDbm, static_cast<int8_t>((*tx)[2]));
}

// Semtech's table and the boards' own are measured around 868/915 MHz: at 433 MHz the first falls short at low powers,
// so RadioLib's, swept there, has to stay.
static void test_lr2021_lf_pa_table_follows_the_band()
{
    TEST_ASSERT_TRUE(lr20x0LfPaTable(433.0f, false) == Lr20x0LfPaTable::RadioLib);
    TEST_ASSERT_TRUE(lr20x0LfPaTable(433.0f, true) == Lr20x0LfPaTable::RadioLib);
    TEST_ASSERT_TRUE(lr20x0LfPaTable(869.5f, false) == Lr20x0LfPaTable::Semtech);
    TEST_ASSERT_TRUE(lr20x0LfPaTable(915.0f, true) == Lr20x0LfPaTable::Board);
}

// ZephCore 1.19.0 drives the sub-GHz PA from Semtech's measured table; through RadioLib it lands as setPaTable entries.
static void test_lr2021_semtech_lf_table_reaches_the_chip()
{
    LR2021_RADIO(hal);
    LR2021PaTableEntry_t lf[RADIOLIB_LR2021_PA_TABLE_LEN];
    LR2021SemtechPa::fillRadioLibTable(lf, false);
    radio.setPaTable(lf, false);

    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setOutputPower(22));
    assertPaSetting(hal, 0x77, RADIOLIB_LR2021_PA_HF_DUTY_CYCLE_UNUSED, 44); // {44, 7, 7}
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setOutputPower(0));
    assertPaSetting(hal, 0x10, RADIOLIB_LR2021_PA_HF_DUTY_CYCLE_UNUSED, 16); // {16, 1, 0}
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setOutputPower(-9));
    assertPaSetting(hal, 0x30, RADIOLIB_LR2021_PA_HF_DUTY_CYCLE_UNUSED, -6); // {-6, 3, 0}
}

// The 2.4 GHz table: the HF duty cycle (16-31) comes back whole, and RadioLib's -19/-18 dBm take Semtech's -17.
static void test_lr2021_semtech_hf_table_reaches_the_chip()
{
    LR2021_RADIO(hal);
    LR2021PaTableEntry_t hf[RADIOLIB_LR2021_PA_TABLE_LEN];
    LR2021SemtechPa::fillRadioLibTable(hf, true);
    radio.setPaTable(hf, true);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setFrequency(2440.0));

    const uint8_t lfUnused = (RADIOLIB_LR2021_PA_LF_DUTY_CYCLE_UNUSED << 4) | 7;
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setOutputPower(12));
    assertPaSetting(hal, lfUnused, 16, 24); // {24, 16, 7}
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setOutputPower(0));
    assertPaSetting(hal, lfUnused, 26, 2); // {2, 26, 7}
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setOutputPower(-19));
    assertPaSetting(hal, lfUnused, 28, -39); // {-39, 28, 7}
}

static void test_lr2021_semtech_levels_clamp_to_their_band()
{
    TEST_ASSERT_EQUAL_INT8(-8, LR2021SemtechPa::level(-40, false).halfDbm);
    TEST_ASSERT_EQUAL_INT8(44, LR2021SemtechPa::level(30, false).halfDbm);
    TEST_ASSERT_EQUAL_INT8(-39, LR2021SemtechPa::level(-40, true).halfDbm);
    TEST_ASSERT_EQUAL_INT8(24, LR2021SemtechPa::level(22, true).halfDbm);
    for (const auto &l : LR2021SemtechPa::HF) {
        TEST_ASSERT_TRUE(l.dutyCycle >= 16 && l.dutyCycle <= 31);
        TEST_ASSERT_EQUAL_UINT8(7, l.lfSlices);
    }
}

// SetTempCompCfg (0x0132), relative mode, no NTC: a plain crystal's drift corrected while it heats up in TX (ZephCore 1.19.0).
static void test_lr2021_crystal_compensation_sends_set_temp_comp_cfg()
{
    RecordingHal &hal = freshHal();
    Module mod(&hal, 1, RADIOLIB_NC, RADIOLIB_NC, 2);
    LR2021Radio radio(&mod);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setXtalTempComp(LR2021Radio::XtalTempComp::Relative));
    const auto *t = hal.first(op16(0x0132));
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_EQUAL_UINT32(3, t->size());
    TEST_ASSERT_EQUAL_HEX8(0x01, (*t)[2]);
}

// Grows here - each needs replies scripted per opcode:
//   begin(): getVersion() check and the calibration sequence
//   resetDCDCworkaround() via setPacketType(): only begin() reaches it; same one-word write as above
//   readData() / getPacketLength(): a chip-reported length longer than the caller's buffer
//   getRSSI() / getSNR() / getPacketStatus(): decoding of known reply bytes
//   scanChannel(): the CAD parameters sent (LR2021 has two CAD commands)

static void runLr2021Tests()
{
    if constexpr (HasDcdcWorkaround<LR2021>::value) {
        RUN_TEST(test_lr2021_setRxPath_runs_the_dcdc_workaround);
        RUN_TEST(test_lr2021_dcdc_adc_ctrl_read_asks_for_one_word);
        RUN_TEST(test_lr2021_dcdc_freq_lf_write_sends_one_word);
    }
    RUN_TEST(test_lr2021_setFrequency_sends_hertz);
    RUN_TEST(test_lr2021_lora_modulation_setters_send_modulation_params);
    RUN_TEST(test_lr2021_coding_rate_long_interleaves_except_4_7);
    RUN_TEST(test_lr2021_packet_setters_send_packet_params);
    RUN_TEST(test_lr2021_other_setters_and_modes_succeed);
    RUN_TEST(test_lr2021_lf_pa_table_follows_the_band);
    RUN_TEST(test_lr2021_semtech_lf_table_reaches_the_chip);
    RUN_TEST(test_lr2021_semtech_hf_table_reaches_the_chip);
    RUN_TEST(test_lr2021_semtech_levels_clamp_to_their_band);
    RUN_TEST(test_lr2021_crystal_compensation_sends_set_temp_comp_cfg);
}
