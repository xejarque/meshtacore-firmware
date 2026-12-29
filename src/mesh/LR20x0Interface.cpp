#include "configuration.h"

#if (defined(USE_LR2021) || defined(ARCH_PORTDUINO)) && RADIOLIB_EXCLUDE_LR2021 != 1
#include "LR20x0Band.h"
#include "LR20x0Interface.h"
#include "LR2021SemtechPaTables.h"
#include "LR2021Interface.h" // Nexus-28005: apply hook for /mtc LR2021_SF uses LR2021Interface accessors
#include "error.h"
#include "mesh/NodeDB.h"
#include "modules/NexusModule.h" // Nexus FSK/FLRC: altModem state (Phase 2: LR2021/X1)

// Keep LR20x0 naming while RadioLib exposes LR2021 symbols.
#ifndef LR20x0
#define LR20x0 LR2021
#endif

#ifdef LR2021_DIO_AS_RF_SWITCH
#include "rfswitch.h"
#elif ARCH_PORTDUINO
#include "PortduinoGlue.h"

// Switch-capable DIOs in slot order with this part's constants.
static const int8_t lr20x0_switch_dio_nums[] = {5, 6, 7, 8, 9, 10, 11};
static const uint32_t lr20x0_switch_dio_consts[] = {RADIOLIB_LR2021_DIO5, RADIOLIB_LR2021_DIO6, RADIOLIB_LR2021_DIO7,
                                                    RADIOLIB_LR2021_DIO8, RADIOLIB_LR2021_DIO9, RADIOLIB_LR2021_DIO10,
                                                    RADIOLIB_LR2021_DIO11};
static_assert(sizeof(lr20x0_switch_dio_nums) / sizeof(lr20x0_switch_dio_nums[0]) ==
                  sizeof(lr20x0_switch_dio_consts) / sizeof(lr20x0_switch_dio_consts[0]),
              "LR20x0 switch DIO numbers and constants must describe the same slots");

// This part has MODE_RX_HF and no MODE_TX_HP/MODE_GNSS/MODE_WIFI.
static const int32_t lr20x0_rfswitch_mode_map[RFSW_MODE_COUNT] = {
    LR20x0::MODE_STBY,  LR20x0::MODE_RX,    LR20x0::MODE_TX,       RFSW_MODE_UNSUPPORTED,
    LR20x0::MODE_TX_HF, LR20x0::MODE_RX_HF, RFSW_MODE_UNSUPPORTED, RFSW_MODE_UNSUPPORTED,
};

static uint32_t lr20x0_rfswitch_dio_pins[Module::RFSWITCH_MAX_PINS];
static Module::RfSwitchMode_t lr20x0_rfswitch_table[RFSW_MODE_COUNT + 1];
#else
static const uint32_t lr20x0_rfswitch_dio_pins[] = {RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC};
static const Module::RfSwitchMode_t lr20x0_rfswitch_table[] = {
    {LR20x0::MODE_STBY, {}},  {LR20x0::MODE_RX, {}},    {LR20x0::MODE_TX, {}},
    {LR20x0::MODE_RX_HF, {}}, {LR20x0::MODE_TX_HF, {}}, END_OF_MODE_TABLE,
};
#endif

#ifdef LR2021_CUSTOM_PA_TABLE
#include "pa_table.h"
#endif

// Particular boards might define a different max power based on what their hardware can do, default to max power output if not
// specified (may be dangerous if using external PA and LR20x0 power config forgotten)
#if ARCH_PORTDUINO
#define LR2021_MAX_POWER portduino_config.lr2021_max_power
#endif
#ifndef LR2021_MAX_POWER
#define LR2021_MAX_POWER 22
#endif

// the 2.4G part maxes at 12dBm

#if ARCH_PORTDUINO
#define LR2021_MAX_POWER_HF portduino_config.lr2021_max_power_hf
#endif
#ifndef LR2021_MAX_POWER_HF
#define LR2021_MAX_POWER_HF 12
#endif

// Last programmed carrier; LF/HF hops use full begin() (live setOutputPower returns -706).
static float lr20x0LastFreqMHz = 0;

// Boards whose NRESET is not a GPIO (e.g. behind an IO expander) pulse it here; RadioLib's reset() is a no-op then.
// A weak default rather than a weak reference: Mach-O ld rejects undefined weak symbols.
extern "C" __attribute__((weak, noinline)) bool variant_pre_radio_reset(void)
{
    return true;
}

// Unlike SX126x/LR11x0 (on/off bool), the LR2021 RX gain boost is a 0-7 level (0 = disabled, 7 = max boost).
// Map the historical on/off sx126x_rx_boosted_gain flag to max boost when enabled.
#ifndef LR2021_RX_GAIN_BOOST_LEVEL
#define LR2021_RX_GAIN_BOOST_LEVEL 7
#endif

template <typename T>
LR20x0Interface<T>::LR20x0Interface(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
                                    RADIOLIB_PIN_TYPE busy)
    : RadioLibInterface(hal, cs, irq, rst, busy, &lora), lora(&module)
{
    LOG_DEBUG_RADIO("LR20x0Interface(cs=%d, irq=%d, rst=%d, busy=%d)", cs, irq, rst, busy);
}

/// Initialise the Driver transport hardware and software.
/// Make sure the Driver is properly configured before calling init().
/// \return true if initialisation succeeded.
template <typename T> bool LR20x0Interface<T>::init()
{
#ifdef LR2021_POWER_EN
    pinMode(LR2021_POWER_EN, OUTPUT);
    digitalWrite(LR2021_POWER_EN, HIGH);
#endif

#if ARCH_PORTDUINO
    // An explicit Vref wins; probing with none given tries the radio default first.
    float tcxoVoltage;
    if (portduino_config.dio3_tcxo_voltage > 0)
        tcxoVoltage = (float)portduino_config.dio3_tcxo_voltage / 1000;
    else if (TCXO_OPTIONAL_ENABLED)
        tcxoVoltage = TCXO_OPTIONAL_DEFAULT_VOLTAGE;
    else
        tcxoVoltage = 0;
    if (portduino_config.dio3_tcxo_voltage <= 0 && TCXO_OPTIONAL_ENABLED)
        LOG_DEBUG_RADIO("TCXO_OPTIONAL: no Lora.DIO3_TCXO_VOLTAGE set, trying default TCXO Vref %f V first", tcxoVoltage);
#elif defined(LR2021_DIO3_TCXO_VOLTAGE)
    float tcxoVoltage = LR2021_DIO3_TCXO_VOLTAGE;
    LOG_DEBUG_RADIO("LR2021_DIO3_TCXO_VOLTAGE defined, DIO3 as TCXO Vref %f V", LR2021_DIO3_TCXO_VOLTAGE);
    // (DIO3 is not free to be used as an IRQ)
#elif defined(TCXO_OPTIONAL)
    float tcxoVoltage = 1.6f; // TCXO_OPTIONAL: try default 1.6 V first, fall back to XTAL on failure
    LOG_DEBUG_RADIO("TCXO_OPTIONAL: no LR2021_DIO3_TCXO_VOLTAGE, try default TCXO Vref 1.6 V first");
#else
    float tcxoVoltage =
        0; // "TCXO reference voltage to be set on DIO3. Defaults to 1.6 V, set to 0 to skip." per
           // https://github.com/jgromes/RadioLib/blob/690a050ebb46e6097c5d00c371e961c1caa3b52e/src/modules/LR11x0/LR11x0.h#L471C26-L471C104
    // (DIO3 is free to be used as an IRQ)
    LOG_DEBUG_RADIO("LR2021_DIO3_TCXO_VOLTAGE not defined, DIO3 not used as TCXO Vref");
#endif

    RadioLibInterface::init();

#ifdef LR2021_IRQ_DIO_NUM
    lora.irqDioNum = LR2021_IRQ_DIO_NUM;
    LOG_DEBUG_RADIO("Set irqDioNum %d", lora.irqDioNum);
#elif defined(IRQ_DIO_NUM)
    lora.irqDioNum = IRQ_DIO_NUM;
    LOG_DEBUG_RADIO("Set irqDioNum %d", lora.irqDioNum);
#elif defined(ARCH_PORTDUINO)
    // Unset keeps RadioLib's default of DIO5, which many carriers also drive as a switch line. The
    // range is checked again here because a DIO the radio cannot drive is a silently dead receiver.
    if (portduino_config.irq_dio_num < 0) {
        LOG_DEBUG_RADIO("Use default irqDioNum %d", lora.irqDioNum);
    } else if (portduino_config.irq_dio_num >= kLr20x0IrqDioMin && portduino_config.irq_dio_num <= kLr20x0IrqDioMax) {
        lora.irqDioNum = portduino_config.irq_dio_num;
        LOG_DEBUG_RADIO("Set irqDioNum %d from config", lora.irqDioNum);
    } else {
        LOG_WARN("Config irqDioNum %d outside DIO%d-DIO%d, using default irqDioNum %d", portduino_config.irq_dio_num,
                 kLr20x0IrqDioMin, kLr20x0IrqDioMax, lora.irqDioNum);
    }
#else
    LOG_DEBUG_RADIO("Use default irqDioNum %d", lora.irqDioNum);
#endif

    if (config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_LORA_24) { // clamp if wide freq range
        limitPower(LR2021_MAX_POWER_HF);
    } else {
        limitPower(LR2021_MAX_POWER); // default clamp for non-wide freq range
    }

#ifdef LR2021_RF_SWITCH_SUBGHZ
    pinMode(LR2021_RF_SWITCH_SUBGHZ, OUTPUT);
    digitalWrite(LR2021_RF_SWITCH_SUBGHZ, isLr20x0HighBand(getFreq()) ? LOW : HIGH);
    LOG_DEBUG_RADIO("Set RF0 switch to %s", isLr20x0HighBand(getFreq()) ? "2.4GHz" : "SubGHz");
#endif

#ifdef LR2021_RF_SWITCH_2_4GHZ
    pinMode(LR2021_RF_SWITCH_2_4GHZ, OUTPUT);
    digitalWrite(LR2021_RF_SWITCH_2_4GHZ, isLr20x0HighBand(getFreq()) ? HIGH : LOW);
    LOG_DEBUG_RADIO("Set RF1 switch to %s", isLr20x0HighBand(getFreq()) ? "2.4GHz" : "SubGHz");
#endif

    // Allow extra time for TCXO to stabilize after power-on
    delay(10);

    int res = lora.begin(getFreq(), bw, sf, cr, syncWord, power, preambleLength, tcxoVoltage);

    // Retry if we get SPI command failed - some units need extra TCXO stabilization time
    if (res == RADIOLIB_ERR_SPI_CMD_FAILED) {
        LOG_WARN("LR20x0 init failed with %d (SPI_CMD_FAILED), retry after delay", res);
        delay(100);
        res = lora.begin(getFreq(), bw, sf, cr, syncWord, power, preambleLength, tcxoVoltage);
    }

    // If init failed for any reason other than chip not found, retry without TCXO (XTAL mode)
    if (TCXO_OPTIONAL_ENABLED && res != RADIOLIB_ERR_NONE && res != RADIOLIB_ERR_CHIP_NOT_FOUND && tcxoVoltage > 0) {
        LOG_WARN("LR20x0 init failed with TCXO Vref %f V (err %d), retry without TCXO", tcxoVoltage, res);
        tcxoVoltage = 0;
        res = lora.begin(getFreq(), bw, sf, cr, syncWord, power, preambleLength, tcxoVoltage);
        if (res == RADIOLIB_ERR_NONE)
            LOG_INFO("LR20x0 init success without TCXO (XTAL mode)");
    }

    // \todo Display actual typename of the adapter, not just `LR20x0`
    LOG_INFO("LR20x0 init result %d", res);
    if (res == RADIOLIB_ERR_CHIP_NOT_FOUND || res == RADIOLIB_ERR_SPI_CMD_FAILED)
        return false;

    if (res == RADIOLIB_ERR_NONE && tcxoVoltage > 0) {
        // Standby and TX/RX fallback on STDBY_XOSC keep the TCXO powered
        // to avoid the TCXO startup time on each TX/RX transition.
        const int16_t xoscRes = lora.setStandbyXOSC(true);
        LOG_DEBUG("Keep TCXO on in standby, result: %d", xoscRes);
    }

    // Some basic info about the module's explicit firmware version - no other info available
    // Currently requires radiolib godmode

#if RADIOLIB_GODMODE
    if (res == RADIOLIB_ERR_NONE) {
        uint8_t fwMajor = 0;
        uint8_t fwMinor = 0;
        int versionRes = lora.getVersion(&fwMajor, &fwMinor);
        if (versionRes == RADIOLIB_ERR_NONE)
            LOG_DEBUG_RADIO("LR20x0 FW %d.%d", fwMajor, fwMinor);
    }
#endif

    if (res == RADIOLIB_ERR_NONE) {
        applyRegulator();
        chipResetBySleep = false; // begin() has programmed the chip again
    }

    applyPostResetTuning(getFreq());

    LOG_INFO("Frequency set to %f", getFreq());
    LOG_INFO("Bandwidth set to %f", bw);
    LOG_INFO("Power output set to %d", power);

    // Nexus-28005 (2026-09-13): boot-time safety-net apply for the
    // LR2021 multi-SF side-detector table. The /mtc LR2021_SF CLI handler
    // already applies immediately on the command (see NexusCommands.cpp), so
    // under normal operation this hook is a no-op (table is empty after
    // boot because storage is RAM-only). It catches two edge cases:
    //   1. Soft reset or fast-reboot that preserves RAM.
    //   2. Any future non-CLI path that writes sideSFs_[] without calling
    //      configureSideDetectors() — the hook re-establishes chip state
    //      from the stored table on next init().
    // No-op when the table is empty (configSideDetectors(nullptr, 0) sends
    // a clear-and-disable opcode to the chip). LR2021 hardware only — the
    // LR1121/LR1110/LR1120 derivatives don't have the side-detector command
    // (different opcode set), so we cast the pointer to LR2021Interface
    // first; the down-cast is safe because we're inside the
    // LR20x0Interface<LR2021Radio> template instantiation.
    {
        LR2021Interface *lr2021 = static_cast<LR2021Interface *>(this);
        lr2021->applyStoredSideDetectors();
    }

    if (res == RADIOLIB_ERR_NONE)
        res = lora.setCRC(2);

#ifdef LR2021_DIO_AS_RF_SWITCH
    bool dioAsRfSwitch = true;
#elif defined(ARCH_PORTDUINO)
    bool dioAsRfSwitch = portduino_config.has_rfswitch_table;
    if (dioAsRfSwitch)
        buildRfSwitchTable(lr20x0_rfswitch_dio_pins, lr20x0_rfswitch_table, RFSW_MODE_COUNT + 1, lr20x0_switch_dio_nums,
                           lr20x0_switch_dio_consts, sizeof(lr20x0_switch_dio_nums) / sizeof(lr20x0_switch_dio_nums[0]),
                           lr20x0_rfswitch_mode_map);
#else
    bool dioAsRfSwitch = false;
#endif

    if (dioAsRfSwitch) {
        lora.setRfSwitchTable(lr20x0_rfswitch_dio_pins, lr20x0_rfswitch_table);
        LOG_DEBUG_RADIO("Set DIO RF switch");
    }

    if (res == RADIOLIB_ERR_NONE) {
        if (config.lora.sx126x_rx_boosted_gain) { // the name is unfortunate but historically accurate
            res = lora.setRxBoostedGainMode(LR2021_RX_GAIN_BOOST_LEVEL);
            LOG_INFO("Set RX gain to boosted mode (level %d); result: %d", LR2021_RX_GAIN_BOOST_LEVEL, res);
        } else {
            res = lora.setRxBoostedGainMode(0);
            LOG_INFO("Set RX gain to power saving mode (boosted mode off); result: %d", res);
        }
    }

    if (res == RADIOLIB_ERR_NONE) {
        boundBusyWait();
        startReceive(); // start receiving
    }

    lr20x0LastFreqMHz = getFreq();
    return res == RADIOLIB_ERR_NONE;
}

template <typename T> int16_t LR20x0Interface<T>::programAltModemFSK()
{
    const meshtastic::NexusModule::NexusAltModem &m = meshtastic::nexusModule->altModem;
    // fullBegin() already ran (RF-switch GPIOs + resolved TCXO + chip begin) — pass
    // lora.tcxoVoltage back through beginGFSK so the DIO3 reference fullBegin resolved
    // is preserved instead of RadioLib's 1.6 V default.
    int16_t err = lora.beginGFSK(getFreq(), m.brKbps, m.freqDevKHz, m.rxBwKHz, power,
                                 m.preambleBits, lora.tcxoVoltage);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR2021 beginGFSK(%.3fM/%.1fk/%.1fk/%.1fk/%d/%u) %s%d", getFreq(), m.brKbps,
                  m.freqDevKHz, m.rxBwKHz, power, m.preambleBits, radioLibErr, err);
        return err;
    }
    // Uniform Nexus wire profile (same pins as SX126x/LR11x0 GFSK).
    uint8_t wireSync[2] = {0x12, 0xAD};
    err = lora.setSyncWord(wireSync, sizeof(wireSync));
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR2021 GFSK setSyncWord %s%d", radioLibErr, err);
        return err;
    }
    err = lora.setCRC(2, 0x1D0F, 0x1021, true);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR2021 GFSK setCRC %s%d", radioLibErr, err);
        return err;
    }
    err = lora.setWhitening(false, 0x01FF);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR2021 GFSK setWhitening %s%d", radioLibErr, err);
        return err;
    }
    err = lora.setDataShaping(RADIOLIB_SHAPING_NONE);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR2021 GFSK setDataShaping %s%d", radioLibErr, err);
        return err;
    }

    // beginGFSK() internally calls modSetup() -> findChip() -> reset(), which hardware-resets
    // the LR2021 chip and wipes DIO RF switch config, custom PA table, RX boosted gain, and
    // DCDC regulator setup configured by fullBegin(). Re-apply them here.
    applyPostResetTuning(getFreq());
#ifdef LR2021_DIO_AS_RF_SWITCH
    lora.setRfSwitchTable(lr20x0_rfswitch_dio_pins, lr20x0_rfswitch_table);
#elif ARCH_PORTDUINO
    if (portduino_config.has_rfswitch_table)
        lora.setRfSwitchTable(lr20x0_rfswitch_dio_pins, lr20x0_rfswitch_table);
#endif
    (void)lora.setRxBoostedGainMode(config.lora.sx126x_rx_boosted_gain ? LR2021_RX_GAIN_BOOST_LEVEL : 0);
    applyRegulator();

    LOG_INFO("LR2021 GFSK armed: BR=%.1fk dev=%.1fk bw=%.1fk pre=%u freq=%.3f", m.brKbps,
             m.freqDevKHz, m.rxBwKHz, m.preambleBits, getFreq());
    return RADIOLIB_ERR_NONE;
}

template <typename T> int16_t LR20x0Interface<T>::programAltModemFLRC()
{
    const meshtastic::NexusModule::NexusAltModem &m = meshtastic::nexusModule->altModem;
    uint8_t cr = (m.cr == 2) ? RADIOLIB_LR2021_FLRC_CR_1_2
               : (m.cr == 3) ? RADIOLIB_LR2021_FLRC_CR_3_4
                             : RADIOLIB_LR2021_FLRC_CR_1_0;
    uint8_t shaping = (m.bt == 0) ? RADIOLIB_SHAPING_NONE
                    : (m.bt == 1) ? RADIOLIB_SHAPING_0_3
                                  : RADIOLIB_SHAPING_0_5;
    uint16_t preambleBits = max(m.preambleBits, (uint16_t)32);
    int16_t err = lora.beginFLRC(getFreq(), (uint16_t)m.brKbps, cr, power, preambleBits,
                                 shaping, lora.tcxoVoltage);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR2021 beginFLRC(%.3fM/%.1fk/cr=%u/%d/%u) %s%d", getFreq(), m.brKbps, cr,
                  power, m.preambleBits, radioLibErr, err);
        return err;
    }

    // beginFLRC() internally calls modSetup() -> findChip() -> reset(), wiping DIO RF switch
    // config, custom PA table, RX boosted gain, and DCDC regulator setup. Re-apply them here.
    applyPostResetTuning(getFreq());
#ifdef LR2021_DIO_AS_RF_SWITCH
    lora.setRfSwitchTable(lr20x0_rfswitch_dio_pins, lr20x0_rfswitch_table);
#elif ARCH_PORTDUINO
    if (portduino_config.has_rfswitch_table)
        lora.setRfSwitchTable(lr20x0_rfswitch_dio_pins, lr20x0_rfswitch_table);
#endif
    (void)lora.setRxBoostedGainMode(config.lora.sx126x_rx_boosted_gain ? LR2021_RX_GAIN_BOOST_LEVEL : 0);
    applyRegulator();

    LOG_INFO("LR2021 FLRC armed: BR=%.1fk cr=%u bt=%u pre=%u freq=%.3f", m.brKbps, cr, shaping,
             m.preambleBits, getFreq());
    return RADIOLIB_ERR_NONE;
}

template <typename T> bool LR20x0Interface<T>::reconfigure()
{
    // A readout between these calls would clear the flags they set up, or move the chip out from under them
    RadioSequence seq(this);
    // Propagated to the return value below, separately from the chip-programming outcome, so a
    // base-class failure isn't masked as success.
    const bool reconfigureSuccess = RadioLibInterface::reconfigure();

#ifdef MESHTASTIC_RX_READOUT_TASK
    // A reconfigure standbys the chip and owns the re-arm that follows, so an RX the readout task armed at TX_DONE is
    // void from here. Left set, adoptReceiveArmedFromIsr() would report armed for an RX that no longer exists and, via
    // the base startReceive() it calls, clear rxOffline and chipRecoveryFailures for a chip that never took one -
    // zeroing the ladder and the rxOffline that periodicRadioMaintenance() gates its retry on.
    rearmState = REARM_NONE;
#endif

    if (config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_LORA_24) {
        limitPower(LR2021_MAX_POWER_HF);
    } else {
        limitPower(LR2021_MAX_POWER);
    }

    // Nexus FSK/FLRC (Phase 2): alt modem armed -> program GFSK/FLRC instead of
    // the incremental LoRa path below (persist-until-disabled ruling, 2026-10-14).
    // Mirrors the bandHop path: fullBegin() handles RF-switch GPIOs + resolved TCXO,
    // then the alt begin() switches packet type, then startReceive.
    if (meshtastic::nexusModule && meshtastic::nexusModule->altModem.mode != 0) {
        (void)trySetStandby();
        if (!fullBegin(getFreq()))
            return false;
        int16_t altErr = (meshtastic::nexusModule->altModem.mode == 1) ? programAltModemFSK()
                                                                      : programAltModemFLRC();
        if (altErr != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR2021 alt-modem programming failed %s%d", radioLibErr, altErr);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            return false;
        }
        startReceive();
        return reconfigureSuccess;
    }

    const float freq = getFreq();
    const bool bandHop = lr20x0ReconfigurePath(lr20x0LastFreqMHz, freq) == Lr20x0ReconfigurePath::FullBegin;

    if (bandHop || chipResetBySleep) {
        LOG_INFO("LR20x0 %s at %.1f MHz, full begin()", bandHop ? "LF/HF band hop" : "reset by sleep", freq);
        // fullBegin() hardware-resets the chip, so a standby failure is survivable here
        (void)trySetStandby();

        if (!fullBegin(freq))
            return false;

        startReceive();
        return reconfigureSuccess;
    }

    // Same-band reconfigure (previous incremental path)
    bool standbySuccess = true;
    int16_t standbyErr = trySetStandby();
    if (standbyErr != RADIOLIB_ERR_NONE)
        standbySuccess = false;

    if (standbyErr == RADIOLIB_ERR_NONE) {
        int err = lora.setFrequency(freq);
        if (err != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR20x0 setFrequency %.3f MHz %s%d", freq, radioLibErr, err);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            standbySuccess = false;
        }

        err = lora.setSpreadingFactor(sf);
        // Nexus FSK/FLRC: Returning to LoRa from FSK/FLRC modem triggers RADIOLIB_ERR_WRONG_MODEM
        // because hardware packet type is still GFSK/FLRC. fullBegin() re-initializes the chip cleanly.
        if (err == RADIOLIB_ERR_WRONG_MODEM) {
            LOG_INFO("LR2021 wrong modem (returning to LoRa), full begin");
            (void)trySetStandby();
            if (!fullBegin(freq))
                return false;
            startReceive();
            return reconfigureSuccess;
        }
        if (err != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR20x0 setSpreadingFactor(%u) %s%d", sf, radioLibErr, err);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            standbySuccess = false;
        }

        err = lora.setBandwidth(bw);
        if (err != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR20x0 setBandwidth(%.1f) %s%d", bw, radioLibErr, err);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            standbySuccess = false;
        }

        err = lora.setCodingRate(cr, cr != 7);
        if (err != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR20x0 setCodingRate(%u) %s%d", cr, radioLibErr, err);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            standbySuccess = false;
        }
        applyConvolutionalCodingRate();

        err = setRxSyncWord();
        if (err != RADIOLIB_ERR_NONE) {
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            standbySuccess = false;
        }

        err = lora.setPreambleLength(preambleLength);
        if (err != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR20x0 setPreambleLength(%u) %s%d", preambleLength, radioLibErr, err);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            standbySuccess = false;
        }

        selectPaTables(freq);
        err = lora.setOutputPower(power);
        if (err != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR20x0 setOutputPower %d dBm @ %.3f MHz %s%d", power, freq, radioLibErr, err);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            standbySuccess = false;
        }

        // Warn-only, as in LR11x0: a rejected gain mode is cosmetic and not a lost-state signature, so
        // it must not drag reconfigure() into a full chip reset.
        err = lora.setRxBoostedGainMode(config.lora.sx126x_rx_boosted_gain ? LR2021_RX_GAIN_BOOST_LEVEL : 0);
        if (err != RADIOLIB_ERR_NONE)
            LOG_WARN("LR20x0 setRxBoostedGainMode %s%d", radioLibErr, err);
    }

    if (!standbySuccess) {
        // A chip that fails standby or rejects parameter programming (typically WRONG_MODEM, -20) has
        // lost its runtime configuration to a chip-internal reset or brownout. Recover in place with the
        // same full begin() the band-hop path uses - it hardware-resets the chip. Crashing here instead
        // would reboot before MeshService persists the config change that triggered us.
        LOG_ERROR("LR20x0 rejected modem params, chip state lost? Full re-init");
        if (!fullBegin(freq)) {
            LOG_ERROR("LR20x0 unrecoverable, radio down until reboot");
            return false;
        }
        LOG_INFO("LR20x0 recovered after re-init");
    }

    // Nexus-28005 (2026-09-13): re-apply the stored side detector
    // table on the same-band reconfigure path. setlora goes through
    // reconfigure() (this function), not init(), and the same-band path
    // reconfigures via per-parameter setters (setFrequency,
    // setSpreadingFactor, setBandwidth, etc.) — none of which touch the
    // side detector slots. Without this call, /mtc LR2021_SF 7 followed
    // by /mtc LORA leaves the chip in single-SF RX even though the
    // table is stored in RAM. The band-hop path (line 230) and recovery
    // path (line 297) both call fullBegin() which already applies; this
    // covers the fast per-parameter-setter path. Same source of truth
    // as the init() and fullBegin() hooks — see
    // LR2021Interface::applyStoredSideDetectors().
    {
        LR2021Interface *lr2021 = static_cast<LR2021Interface *>(this);
        lr2021->applyStoredSideDetectors();
    }

    startReceive();
    lr20x0LastFreqMHz = freq;
    return reconfigureSuccess;
}

// The chip-side re-init the band-hop and recovery paths share: front-end switch GPIOs for the target
// band, a fresh begin() (which hardware-resets the chip), CRC, DIO RF-switch table, and RX gain.
template <typename T> bool LR20x0Interface<T>::fullBegin(float freq)
{
    {
#ifdef LR2021_POWER_EN
        digitalWrite(LR2021_POWER_EN, HIGH); // sleep() cuts it
#endif
        // Match init(): external LF/HF front-end GPIOs (if board defines them).
#ifdef LR2021_RF_SWITCH_SUBGHZ
        pinMode(LR2021_RF_SWITCH_SUBGHZ, OUTPUT);
        digitalWrite(LR2021_RF_SWITCH_SUBGHZ, isLr20x0HighBand(freq) ? LOW : HIGH);
        LOG_DEBUG_RADIO("Set RF0 switch to %s", isLr20x0HighBand(freq) ? "2.4GHz" : "SubGHz");
#endif
#ifdef LR2021_RF_SWITCH_2_4GHZ
        pinMode(LR2021_RF_SWITCH_2_4GHZ, OUTPUT);
        digitalWrite(LR2021_RF_SWITCH_2_4GHZ, isLr20x0HighBand(freq) ? HIGH : LOW);
        LOG_DEBUG_RADIO("Set RF1 switch to %s", isLr20x0HighBand(freq) ? "2.4GHz" : "SubGHz");
#endif

#if ARCH_PORTDUINO
        float tcxoVoltage;
        if (portduino_config.dio3_tcxo_voltage > 0)
            tcxoVoltage = (float)portduino_config.dio3_tcxo_voltage / 1000;
        else if (TCXO_OPTIONAL_ENABLED)
            tcxoVoltage = TCXO_OPTIONAL_DEFAULT_VOLTAGE;
        else
            tcxoVoltage = 0;
#elif defined(LR2021_DIO3_TCXO_VOLTAGE)
        float tcxoVoltage = LR2021_DIO3_TCXO_VOLTAGE;
#elif defined(TCXO_OPTIONAL)
        float tcxoVoltage = TCXO_OPTIONAL_DEFAULT_VOLTAGE;
#else
        float tcxoVoltage = 0;
#endif

        if (!variant_pre_radio_reset()) {
            LOG_ERROR("LR20x0 variant reset pulse failed");
            return false;
        }

        delay(10); // same TCXO settle window as init()

        rxArmedContinuous = false; // begin() resets the chip
        dualSync.cancel();
        dualSyncRestoreFailed = false;
        int res = lora.begin(freq, bw, sf, cr, syncWord, power, preambleLength, tcxoVoltage);
        if (res == RADIOLIB_ERR_SPI_CMD_FAILED) {
            LOG_WARN("LR20x0 band-hop begin SPI_CMD_FAILED, retrying");
            delay(100);
            res = lora.begin(freq, bw, sf, cr, syncWord, power, preambleLength, tcxoVoltage);
        }
        if (TCXO_OPTIONAL_ENABLED && res != RADIOLIB_ERR_NONE && res != RADIOLIB_ERR_CHIP_NOT_FOUND && tcxoVoltage > 0) {
            LOG_WARN("LR20x0 band-hop begin TCXO failed (%s%d), retry without TCXO", radioLibErr, res);
            tcxoVoltage = 0;
            res = lora.begin(freq, bw, sf, cr, syncWord, power, preambleLength, tcxoVoltage);
        }
        if (res != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR20x0 band-hop begin %s%d", radioLibErr, res);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            return false;
        }

        chipResetBySleep = false;
        applyRegulator();
        applyPostResetTuning(freq);

        lr20x0LastFreqMHz = freq;

        res = lora.setCRC(2);
        if (res != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR20x0 band-hop setCRC %s%d", radioLibErr, res);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            return false;
        }

#ifdef LR2021_DIO_AS_RF_SWITCH
        lora.setRfSwitchTable(lr20x0_rfswitch_dio_pins, lr20x0_rfswitch_table);
#elif ARCH_PORTDUINO
        if (portduino_config.has_rfswitch_table)
            lora.setRfSwitchTable(lr20x0_rfswitch_dio_pins, lr20x0_rfswitch_table);
#endif

        res = lora.setRxBoostedGainMode(config.lora.sx126x_rx_boosted_gain ? LR2021_RX_GAIN_BOOST_LEVEL : 0);
        if (res != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR20x0 band-hop setRxBoostedGainMode %s%d", radioLibErr, res);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            return false;
        }

        // begin() put RadioLib's own coding rate back
        applyConvolutionalCodingRate();

        // Nexus-28005 (2026-09-13): re-apply the stored side detector
        // table after a band-hop begin(). fullBegin() hardware-resets the
        // chip, wiping any previously-programmed side detectors; without
        // this call, the side SF7 detector would silently vanish every time
        // an operator crossed the LF/HF band boundary. Same source of
        // truth as the init() hook — see LR2021Interface::applyStoredSideDetectors().
        {
            LR2021Interface *lr2021 = static_cast<LR2021Interface *>(this);
            lr2021->applyStoredSideDetectors();
        }

        return true;
    }
}

// Semtech's PA tables (ZephCore 1.19.0), filled once in RadioLib's layout; RadioLib keeps the pointers.
static LR2021PaTableEntry_t lr2021SemtechPaLf[RADIOLIB_LR2021_PA_TABLE_LEN];
static LR2021PaTableEntry_t lr2021SemtechPaHf[RADIOLIB_LR2021_PA_TABLE_LEN];

static void fillLr2021SemtechPaTables()
{
    static bool filled = false;
    if (filled)
        return;
    LR2021SemtechPa::fillRadioLibTable(lr2021SemtechPaLf, false);
    LR2021SemtechPa::fillRadioLibTable(lr2021SemtechPaHf, true);
    filled = true;
}

// What a chip reset wipes and begin() does not restore: the PA tables (applied through setOutputPower) and, on a plain
// crystal, its temperature compensation. Warn-only: a miss must not fail init/fullBegin, keep the begin() settings.
template <typename T> void LR20x0Interface<T>::applyPostResetTuning(float freq)
{
    selectPaTables(freq);
    int16_t paRes = lora.setOutputPower(power);
    if (paRes != RADIOLIB_ERR_NONE)
        LOG_WARN("LR2021 PA table setOutputPower failed (%s%d)", radioLibErr, paRes);
    else
        LOG_DEBUG_RADIO("LR2021 PA tables set at %.3f MHz", freq);

    if (lora.tcxoVoltage > 0.0f)
        return;
    int16_t compRes = lora.setXtalTempComp(LR2021Radio::XtalTempComp::Relative);
    if (compRes != RADIOLIB_ERR_NONE)
        LOG_WARN("LR2021 crystal temperature compensation failed (%s%d)", radioLibErr, compRes);
}

// RadioLib retains the pointers, so every retune has to choose again.
template <typename T> void LR20x0Interface<T>::selectPaTables(float freq)
{
    fillLr2021SemtechPaTables();
#ifdef LR2021_CUSTOM_PA_TABLE
    const Lr20x0LfPaTable choice = lr20x0LfPaTable(freq, true);
#else
    const Lr20x0LfPaTable choice = lr20x0LfPaTable(freq, false);
#endif
    LR2021PaTableEntry_t *lf = choice == Lr20x0LfPaTable::Semtech ? lr2021SemtechPaLf : nullptr; // nullptr: RadioLib's
#ifdef LR2021_CUSTOM_PA_TABLE
    if (choice == Lr20x0LfPaTable::Board)
        lf = lr2021_pa_table_lf;
#endif
    lora.setPaTable(lf, false);
    lora.setPaTable(lr2021SemtechPaHf, true);
}

template <typename T> void LR20x0Interface<T>::applyRegulator()
{
    // SetRegMode is refused outside STBY_RC (DS 6.3.18), and init() has already moved a TCXO board to STBY_XOSC
    int16_t regRes = lora.standby(RADIOLIB_LR2021_STANDBY_RC);
#ifdef LR2021_REGULATOR_LDO
    // For modules built without the SIMO inductor on LXA/LXB
    if (regRes == RADIOLIB_ERR_NONE)
        regRes = lora.setRegulatorLDO();
    const char *regName = "LDO";
#else
    if (regRes == RADIOLIB_ERR_NONE)
        regRes = lora.setRegulatorDCDC();
    const char *regName = "DC-DC";
#endif
#if !RADIOLIB_SPI_PARANOID
    // The verdict comes back on the next transfer: read it here, or a refusal fails whichever command follows
    const int16_t statusRes = module.spiConfig.checkStatusCb(&module);
    if (regRes == RADIOLIB_ERR_NONE)
        regRes = statusRes;
#endif
    if (regRes != RADIOLIB_ERR_NONE)
        LOG_WARN("LR20x0 set %s regulator %s%d", regName, radioLibErr, regRes);
    else
        LOG_INFO("LR20x0 regulator: %s", regName);
}

template <typename T> void LR20x0Interface<T>::clearRadioIsr()
{
    lora.clearIrqAction();
}

template <typename T> int16_t LR20x0Interface<T>::trySetStandby()
{
    // Handle any pending interrupts before we force standby, but not a TX whose backoff timer is pending: it would start
    // here, before its delay is up, and the standby below would cut it off with its payload still in the radio
    checkNotificationExcept(TRANSMIT_DELAY_COMPLETED);

    const bool wasReceiving = isReceiving || rxArmedContinuous;
    int16_t err = lora.standby();

    if (err != RADIOLIB_ERR_NONE) {
        LOG_DEBUG_RADIO("LR20x0 standby failed, err %d", err);
    } else if (wasReceiving) {
        discardUnreadRxFrame(); // standby cut off a frame part-way: its bytes would prefix the next one
    }

    isReceiving = false; // If we were receiving, not any more
    activeReceiveStart = 0;
    rxArmedContinuous = false;
    dualSync.cancel();
    dualSyncRestoreFailed = false;
    disableInterrupt();
    completeSending(); // If we were sending, not anymore
    RadioLibInterface::setStandby();
    return err;
}

template <typename T> void LR20x0Interface<T>::setStandby()
{
    int16_t err = trySetStandby();
    assert(err == RADIOLIB_ERR_NONE);
}

/**
 * Add SNR data to received messages
 */
template <typename T> void LR20x0Interface<T>::addReceiveMetadata(meshtastic_MeshPacket *mp)
{
    // LOG_DEBUG("PacketStatus %x", lora.getPacketStatus());
    // Nexus FSK/FLRC: no chirp SNR in GFSK/FLRC — RSSI-based pseudo-SNR (2026-10-14).
    if (meshtastic::nexusModule && meshtastic::nexusModule->altModem.mode != 0) {
        mp->rx_snr = meshtastic::NexusModule::altPseudoSnr(lora.getRSSI());
    } else {
        mp->rx_snr = lora.getSNR();
    }
    mp->rx_rssi = lround(lora.getRSSI());
    mp->has_rx_rssi = true; // rx_rssi has explicit presence - a genuine reading must be marked present to survive encoding

    // Nexus port (Nexus-28005, 2026-09-11): re-populate rx_coding_rate. The LoRa
    // header byte carries the sender's CR (1-7); SX126xInterface.cpp:413-424 already
    // does this via getLoRaRxHeaderInfo(), so LR2021 (which inherits from this base)
    // should too. Verified RadioLib LR2021.h:832 exposes the same call. Failures
    // fall back to 0 (raw 0 = reserved / unknown); nexusCRDisplay() maps it to 0.
    {
        uint8_t rxCR = 0;
        bool hasCRC = true;
        if (lora.getLoRaRxHeaderInfo(&rxCR, &hasCRC) == RADIOLIB_ERR_NONE) {
            mp->rx_coding_rate = rxCR;
        }
    }

    mp->rx_frequency_error = readFrequencyError();
}

template <typename T> LrDualSync::Config LR20x0Interface<T>::computeDualSyncConfig() const
{
#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
    const bool hybridOn = meshCoreHybridSync && dualSyncSupportedByHost();
    return LrDualSync::computeConfig(hybridOn, altModemActive(), syncWord, meshCoreSyncWord, preambleLength, sf,
                                     LrDualSync::bwKhzToHz(bw));
#else
    return {};
#endif
}

template <typename T> uint32_t LR20x0Interface<T>::rxIrqMask() const
{
    return RADIOLIB_IRQ_RX_DEFAULT_MASK | (dualSync.isEnabled() ? (1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED) : 0UL);
}

template <typename T> LrDualSync::IrqFlags LR20x0Interface<T>::readDualSyncIrqFlags()
{
    const uint32_t raw = lora.getIrqFlags();
    const bool preamble = (raw & lora.getIrqMapped(1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED)) != 0;
    const bool headerValid = (raw & lora.getIrqMapped(1UL << RADIOLIB_IRQ_HEADER_VALID)) != 0;
    const bool headerErr = (raw & lora.getIrqMapped(1UL << RADIOLIB_IRQ_HEADER_ERR)) != 0;
    const bool rxDone = (raw & lora.getIrqMapped(1UL << RADIOLIB_IRQ_RX_DONE)) != 0;
    const bool crcErr = (raw & lora.getIrqMapped(1UL << RADIOLIB_IRQ_CRC_ERR)) != 0;
    const bool timeout = (raw & lora.getIrqMapped(1UL << RADIOLIB_IRQ_TIMEOUT)) != 0;
    // HEADER_ERR never reaches the IRQ line, so beside a new preamble it is left over from an earlier frame.
    const bool staleHeaderErr = headerErr && preamble && !headerValid && !rxDone && !crcErr && !timeout;
    if (staleHeaderErr)
        lora.clearIrq(1UL << RADIOLIB_IRQ_HEADER_ERR);
    // A stale HEADER_ERR can also stay latched beside a fresh HEADER_VALID on LR20x0.
    return {preamble, headerValid, rxDone || crcErr || timeout || (headerErr && !headerValid && !staleHeaderErr)};
}

template <typename T> int16_t LR20x0Interface<T>::writeDualSyncWord(uint8_t word)
{
    const int16_t err = checkedTxCommand(lora.setSyncWord(word));
    if (err != RADIOLIB_ERR_NONE)
        LOG_ERROR("LR20x0 dual sync setSyncWord 0x%02x %s%d", word, radioLibErr, err);
    return err;
}

template <typename T> void LR20x0Interface<T>::failDualSyncWrite()
{
    dualSyncRestoreFailed = true;
    rxArmedContinuous = false;
    rxOffline = true;
    // One protocol is deaf until RX restarts: do it now, not at the next maintenance tick
    notifyReadout();
}

template <typename T> uint32_t LR20x0Interface<T>::dualSyncWaitUs() const
{
    if (!rxArmedContinuous || !dualSync.isActive() || dualSync.isRestorePending())
        return UINT32_MAX;
    return dualSync.remainingUs(dualSyncNowUs());
}

template <typename T> void LR20x0Interface<T>::handleDualSyncIrqLocked()
{
    if (!rxArmedContinuous || !dualSync.isEnabled())
        return;
    const uint32_t nowUs = dualSyncNowUs();
    const LrDualSync::IrqFlags irq = readDualSyncIrqFlags();
    if (irq.preamble)
        lora.clearIrq(1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED);
    if (irq.terminal) {
        onDualSyncRxEndedLocked();
        return;
    }
    dualSync.onIrq(irq, nowUs);
    const LrDualSync::Action action = dualSync.takeDueAction(nowUs, irq);
    if (action.type != LrDualSync::ActionType::None) {
        const bool ok = writeDualSyncWord(action.syncWord) == RADIOLIB_ERR_NONE;
        dualSync.completeAction(action, ok, nowUs);
        if (!ok)
            failDualSyncWrite();
    }
}

template <typename T> void LR20x0Interface<T>::onDualSyncRxEndedLocked()
{
    if (!dualSync.isEnabled())
        return;
    const LrDualSync::Action action = dualSync.beginRxEnd(rxArmedContinuous);
    if (action.type != LrDualSync::ActionType::None) {
        const bool ok = writeDualSyncWord(action.syncWord) == RADIOLIB_ERR_NONE;
        dualSync.completeAction(action, ok, dualSyncNowUs());
        if (!ok)
            failDualSyncWrite();
    }
}

template <typename T> void LR20x0Interface<T>::serviceDualSyncLocked()
{
    if (!rxArmedContinuous || !dualSync.isActive())
        return;
    const uint32_t nowUs = dualSyncNowUs();
    const LrDualSync::IrqFlags irq = readDualSyncIrqFlags();
    const LrDualSync::Action action = dualSync.takeDueAction(nowUs, irq);
    if (action.type == LrDualSync::ActionType::None)
        return;
    const bool ok = writeDualSyncWord(action.syncWord) == RADIOLIB_ERR_NONE;
    dualSync.completeAction(action, ok, nowUs);
    if (!ok)
        failDualSyncWrite();
}

/** We override to turn on transmitter power as needed.
 */
template <typename T> int16_t LR20x0Interface<T>::setRxSyncWord()
{
#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
    // Dynamic dual RX starts at Meshtastic's word; static fallback honors the priority word.
    const uint8_t word = (altModemActive() || !meshCoreHybridSync)
                             ? syncWord
                             : (dualSync.isEnabled() ? dualSync.config().baseSyncWord : (uint8_t)meshCoreHybridRxWord());
#else
    const uint8_t word = syncWord;
#endif
    const int16_t err = checkedTxCommand(lora.setSyncWord(word));
    dualSync.noteChipSyncWord(word, err == RADIOLIB_ERR_NONE);
    if (err != RADIOLIB_ERR_NONE)
        LOG_ERROR("LR20x0 setSyncWord 0x%02x %s%d", word, radioLibErr, err);
    return err;
}

template <typename T> int16_t LR20x0Interface<T>::configHardwareForSend()
{
    rxArmedContinuous = false; // the transmission takes the chip out of RX
    dualSync.cancel();
    dualSyncRestoreFailed = false;
#ifdef MESHTASTIC_RX_READOUT_TASK
    rearmState = REARM_NONE; // only this TX's TX_DONE may re-arm, never a stale one from a TX the poll completed
    rxArmedBeforeTxDone = false;
#endif
#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
    // RX runs on the hybrid sync word; each protocol must go out on its own. Already in standby here (startSend()).
    if (!altModemActive()) {
        const uint8_t txWord = isRawSending() ? meshCoreSyncWord : syncWord;
        const int16_t err = checkedTxCommand(lora.setSyncWord(txWord));
        if (err != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR20x0 setSyncWord 0x%02x %s%d", txWord, radioLibErr, err);
            return err;
        }
    }
#endif
#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
    // MeshCore listens for a longer preamble at low SF (RadioLibWrapper::preambleLengthForSF: 32 at SF<=8, else 16).
    // startReceive() always puts ours back.
    const uint16_t meshCorePreamble = sf <= 8 ? 32 : 16;
    if (!altModemActive() && isRawSending() && meshCorePreamble != preambleLength) {
        const int16_t err = checkedTxCommand(lora.setPreambleLength(meshCorePreamble));
        if (err != RADIOLIB_ERR_NONE)
            return err;
    }
#endif
    return RadioLibInterface::configHardwareForSend();
}

template <typename T> void LR20x0Interface<T>::discardStaleTxBytes()
{
    // RadioLib's TX staging appends to the TX FIFO and never empties it, so bytes a cut-short TX left there would go out
    // ahead of this packet, at this packet's length, and push every later packet out of line by the same amount.
    uint16_t level = 0;
    const bool levelRead = readFifoLevel(RADIOLIB_LR2021_CMD_GET_TX_FIFO_LEVEL, level);
    if (level)
        LOG_WARN("LR20x0 TX FIFO held %u bytes from an earlier TX, cleared", (unsigned)level);
    if (!levelRead || level)
        module.SPIwriteStream((uint16_t)RADIOLIB_LR2021_CMD_CLEAR_TX_FIFO, NULL, 0, true, true); // private in RadioLib
}

template <typename T> void LR20x0Interface<T>::discardUnreadRxFrame()
{
    // The FIFO appends, so a frame left in it is read out as the start of the next one, which then fails to decode
    module.SPIwriteStream((uint16_t)RADIOLIB_LR2021_CMD_CLEAR_RX_FIFO, NULL, 0, true, true); // private in RadioLib
}

namespace
{
// RadioLib keeps the LoRa coding rate in a protected LRxxxx member, and its public setCodingRate() stops at raw 0x07.
// Naming the member through a derived class is the access a subclass has; R itself is never constructed.
template <class R> struct LoRaCodingRateAccess : R {
    static uint8_t &of(R &radio) { return radio.*(&LoRaCodingRateAccess::codingRate); }
};
} // namespace

template <typename T> void LR20x0Interface<T>::applyConvolutionalCodingRate()
{
    if (!convolutionalCr || altModemActive())
        return;
    LoRaCodingRateAccess<T>::of(lora) = convolutionalCr;
    // autoLDRO() resends SetLoraModulationParams with the coding rate above (LDRO stays automatic, as it was)
    const int16_t err = lora.autoLDRO();
    if (err != RADIOLIB_ERR_NONE)
        LOG_ERROR("LR20x0 convolutional CR%u %s%d", convolutionalCr, radioLibErr, err);
}

template <typename T> int16_t LR20x0Interface<T>::setConvolutionalCodingRate(uint8_t raw)
{
    if (raw != 0 && raw != LR2021_CR_LI_CONV_4_6 && raw != LR2021_CR_LI_CONV_4_8)
        return RADIOLIB_ERR_INVALID_CODING_RATE;
    if (raw && altModemActive())
        return RADIOLIB_ERR_WRONG_MODEM;
    convolutionalCr = raw;
    // The full reconfigure restores the configured rate on OFF, re-arms the side detectors
    // SetLoraModulationParams disables, and restarts RX
    return reconfigure() ? RADIOLIB_ERR_NONE : RADIOLIB_ERR_UNKNOWN;
}

template <typename T> float LR20x0Interface<T>::readFrequencyError()
{
    // freq_offset of the last LoRa packet, in Hz, as the chip latched it at RxDone; 0 if unknown. LoRa only: an alternate
    // modem's frame has its own status command.
    uint8_t status[LR2021_LORA_PACKET_STATUS_LEN] = {0};
    if (altModemActive() || !readLoRaPacketStatus(status))
        return 0.0f;
    return (float)lr2021LoraFreqOffsetHz(status);
}

template <typename T> bool LR20x0Interface<T>::readLoRaPacketStatus(uint8_t (&status)[LR2021_LORA_PACKET_STATUS_LEN])
{
    // As readFifoLevel(): the command, then the reply in a second transfer with no command in front.
    if (module.SPIwriteStream((uint16_t)RADIOLIB_LR2021_CMD_GET_LORA_PACKET_STATUS, NULL, 0, true, false) != RADIOLIB_ERR_NONE)
        return false;
    const Module::BitWidth_t width = module.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_CMD];
    module.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_CMD] = Module::BITS_0;
    const int16_t res = module.SPIreadStream((uint16_t)RADIOLIB_LR2021_CMD_NOP, status, sizeof(status), true, false);
    module.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_CMD] = width;
    return res == RADIOLIB_ERR_NONE;
}

template <typename T> bool LR20x0Interface<T>::rxFifoHoldsFrame(size_t len)
{
    // The chip can latch RX_DONE, with a valid header and the frame's length in its packet status, over an empty FIFO
    uint16_t level = 0;
    return !readFifoLevel(RADIOLIB_LR2021_CMD_GET_RX_FIFO_LEVEL, level) || level >= len;
}

template <typename T> bool LR20x0Interface<T>::readFifoLevel(uint16_t cmd, uint16_t &level)
{
    // RadioLib's FIFO level getters are private, so read as RadioLib does: the command, then the reply in a second transfer
    // with no command in front. The width swap is safe for the reason readChipMode() gives.
    uint8_t buff[2] = {0};
    if (module.SPIwriteStream(cmd, NULL, 0, true, false) != RADIOLIB_ERR_NONE)
        return false;
    const Module::BitWidth_t width = module.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_CMD];
    module.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_CMD] = Module::BITS_0;
    const int16_t res = module.SPIreadStream((uint16_t)RADIOLIB_LR2021_CMD_NOP, buff, sizeof(buff), true, false);
    module.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_CMD] = width;
    if (res != RADIOLIB_ERR_NONE)
        return false;
    level = ((uint16_t)buff[0] << 8) | buff[1];
    return true;
}

// For power draw measurements, helpful to force radio to stay sleeping
// #define SLEEP_ONLY

/** RX-side radio config: the hybrid sync word and our preamble. A TX (Meshtastic or a raw MeshCore frame) leaves the
 * chip on its own sync word and preamble, so every RX arm goes through here, including the readout task's re-arm. */
template <typename T> int16_t LR20x0Interface<T>::applyReceiveConfig()
{
    if (altModemActive())
        return RADIOLIB_ERR_NONE; // the alternate modem programmed its own sync word and preamble in bits
#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
    const int16_t syncErr = setRxSyncWord();
    if (syncErr != RADIOLIB_ERR_NONE)
        return syncErr;
#endif
    return checkedTxCommand(lora.setPreambleLength(preambleLength)); // Solve RX ack fail after direct message sent.
}

template <typename T> void LR20x0Interface<T>::startReceive()
{
#ifdef SLEEP_ONLY
    sleep();
#else

    int16_t err = trySetStandby();

    if (err == RADIOLIB_ERR_NONE) {
        ensureRxReadoutTask();
        dualSync.configure(computeDualSyncConfig());
        dualSyncRestoreFailed = false;
        err = applyReceiveConfig(); // back to the RX sync word and our preamble after a TX
        if (err == RADIOLIB_ERR_NONE)
            err = checkedTxCommand(
                lora.startReceive(RADIOLIB_LR2021_RX_TIMEOUT_INF, MESHTASTIC_RADIOLIB_IRQ_RX_FLAGS, rxIrqMask(), 0));
    }

    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("StartReceive error: %d", err);
        if (maybeRecoverChipStateLoss()) {
            dualSync.configure(computeDualSyncConfig());
            dualSyncRestoreFailed = false;
            err = applyReceiveConfig();
            if (err == RADIOLIB_ERR_NONE)
                err = checkedTxCommand(
                    lora.startReceive(RADIOLIB_LR2021_RX_TIMEOUT_INF, MESHTASTIC_RADIOLIB_IRQ_RX_FLAGS, rxIrqMask(), 0));
        }
    }

    if (err != RADIOLIB_ERR_NONE) {
        // No assert: leave RX off rather than reboot; periodicRadioMaintenance() re-arms it, throttled
        LOG_ERROR("LR20x0 RX offline %s%d", radioLibErr, err);
        dualSync.cancel();
        rxArmedContinuous = false;
        rxOffline = true;
        return;
    }

    RadioLibInterface::startReceive();
    rxArmedContinuous = true; // RADIOLIB_LR2021_RX_TIMEOUT_INF: continuous

    // Must be done AFTER starting receive, because startReceive clears (possibly stale) interrupt pending register bits
    enableInterrupt(isrRxLevel0);
    checkRxDoneIrqFlag();
#endif
}

template <typename T> uint8_t LR20x0Interface<T>::readChipMode()
{
    // Any NOP transfer returns stat1 and stat2 first, but SPItransferStream() drops the configured 16-bit status from the
    // front, so read them as data with the width cleared for the transfer, as RadioLib's own status reads do. stat2 bits
    // 2..0 are the mode. FS is the chip on its way to TX or RX, so look again for up to 1 ms.
    //
    // spiConfig belongs to the Module, so the swap below would be visible to anything else talking to this radio: every
    // caller of this is inside a RadioSequence, which is also what the readout task takes before it touches the chip, so
    // nothing else can be mid-transfer here. RadioLib's own LRxxxx::getStatus() would make the swap unnecessary, but it
    // is protected, and reads the reply at the wrong offset until jgromes/RadioLib fixes it.
    uint8_t buff[2] = {0};
    uint8_t mode = 0xFF;
    for (int tries = 0; tries < 10; tries++) {
        const Module::BitWidth_t width = module.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_STATUS];
        module.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_STATUS] = Module::BITS_0;
        const int16_t res = module.SPItransferStream(NULL, 0, false, NULL, buff, sizeof(buff), true);
        module.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_STATUS] = width;
        if (res != RADIOLIB_ERR_NONE)
            return 0xFF;
        mode = buff[1] & 0x07;
        if (mode != LR20X0_CHIP_MODE_FS)
            break;
        delayMicroseconds(100);
    }
    return mode;
}

template <typename T> bool LR20x0Interface<T>::resumeRunningReceive()
{
    // A continuous RX keeps listening after RX_DONE and after CRC or header errors, so pick it back up instead of a standby
    // and restart. Checked on the chip, as the LR2021 datasheet does not say it for every error.
    if (!rxArmedContinuous || dualSyncRestoreFailed)
        return false;
    const uint8_t mode = readChipMode();
    if (mode != LR20X0_CHIP_MODE_RX) {
        LOG_WARN("LR20x0 RX not running after a frame (chip mode %u), restarting it", (unsigned)mode);
        rxArmedContinuous = false;
        dualSync.cancel();
        return false;
    }
    // Readout already ended the captured frame. Any active sync window or latched RX_DONE belongs to the next frame.
    activeReceiveStart = 0; // the frame it timed is done; a preamble now is the next one
    RadioLibInterface::startReceive();
    enableInterrupt(isrRxLevel0);
    checkRxDoneIrqFlag(); // an RX_DONE that beat the resume
    return true;
}

#ifdef MESHTASTIC_RX_READOUT_TASK
template <typename T> bool INTERRUPT_ATTR LR20x0Interface<T>::rearmReceiveFromIsr()
{
    // The interrupt cannot call RadioLib, so the readout task, above the main loop, re-arms as soon as it returns.
    rearmState = REARM_PENDING;
    if (requestRearmFromIsr())
        return true;
    rearmState = REARM_NONE;
    return false;
}

template <typename T> void LR20x0Interface<T>::rearmReceiveFromTask()
{
    // Outside any radio-thread sequence. If the thread got there first, it took the re-arm over and left nothing to do.
    RadioSequence seq(this);
    if (rearmState != REARM_PENDING)
        return;
    // What startReceive() sends, less the standby: after TX_DONE the chip has already fallen back to standby.
    // The last TX may have left the raw MeshCore sync word or an alt-modem config: restore the RX one first.
    dualSync.configure(computeDualSyncConfig());
    dualSyncRestoreFailed = false;
    int16_t err = applyReceiveConfig();
    if (err == RADIOLIB_ERR_NONE)
        err =
            checkedTxCommand(lora.startReceive(RADIOLIB_LR2021_RX_TIMEOUT_INF, MESHTASTIC_RADIOLIB_IRQ_RX_FLAGS, rxIrqMask(), 0));
    rearmErr = err;
    if (err != RADIOLIB_ERR_NONE) {
        dualSync.cancel();
        rearmState = REARM_FAILED;
        return;
    }
    rearmState = REARM_ARMED;
    rxArmedContinuous = true; // so a frame the task reads before the thread adopts finds the chip still listening
    // The TX_DONE interrupt detached the radio's interrupt. Attach the RX one now, so a frame that ends before the radio
    // thread runs wakes this task to read it, rather than waiting in the chip for the next frame to overwrite it.
    rxArmedBeforeTxDone = true;
    enableInterrupt(isrRxLevel0);
}

template <typename T> bool LR20x0Interface<T>::adoptReceiveArmedFromIsr()
{
    // Called inside the post-TX sequence, so the task cannot be mid re-arm: it has either finished or not started, and
    // clearing the state here stops it starting.
    const uint8_t state = rearmState;
    rearmState = REARM_NONE;
    rxArmedBeforeTxDone = false; // this is the TX_DONE; frames the task read meanwhile were delivered ahead of it
    if (state == REARM_FAILED)
        LOG_WARN("LR20x0 RX re-arm at TX_DONE failed %s%d, restarting RX", radioLibErr, rearmErr);
    // A sync word write that failed since the task armed it left the word unknown: only a restart knows it again
    if (state != REARM_ARMED || dualSyncRestoreFailed)
        return false;
    RadioLibInterface::startReceive();
    rxArmedContinuous = true; // the task armed a continuous RX
    enableInterrupt(isrRxLevel0);
    checkRxDoneIrqFlag(); // an RX_DONE that completed before the interrupt was attached
    return true;
}
#endif

/** Is the channel currently active? */
template <typename T> bool LR20x0Interface<T>::isChannelActive()
{
    // check if we can detect a LoRa preamble on the current channel.
    // symNum is SetLoraCadParams nb_symbols - a plain count - so take it straight from
    // getCadSymbolCount(), which follows the band (8 on 2.4 GHz, as SX1280 scans) and sizes the CW slot.
    // det_peak is the peak-to-average ratio threshold: a higher value demands a stronger correlation
    // peak and so detects less readily, which is why the recommended value falls as the scan lengthens.
    // Indexed by that same count, so the threshold tracks the scan instead of drifting out of step.
    // Table 6-19 stops at 4 symbols, so a longer scan reuses that row - the last measured point, and
    // erring high, i.e. slightly less sensitive than a true 8-symbol value would be.
    static constexpr uint8_t CAD_DET_PEAK[4][8] = {
        // LR20xx datasheet rev 2.2, Table 6-19 - recommended det_peak, SF5..SF12
        {60, 60, 60, 64, 64, 66, 70, 74}, // 1 symbol
        {56, 56, 56, 58, 58, 60, 64, 68}, // 2 symbols (RadioLib's default row)
        {51, 51, 52, 54, 56, 60, 60, 65}, // 3 symbols
        {51, 51, 51, 54, 56, 60, 60, 64}, // 4 symbols
    };
    const uint8_t symNum = getCadSymbolCount();
    const uint8_t detPeak = CAD_DET_PEAK[(symNum >= 1 && symNum <= 4) ? symNum - 1 : 3]
                                        [(sf >= 5 && sf <= 12) ? sf - 5 : 6]; // out of range: 4 symbols, SF11
    // Times the RX that follows a detection. lr20xx_driver calls this field PLL steps of 31.25 us (the
    // datasheet's "32 MHz periods" disagrees); RadioLib scales it as 30.52, so we land ~2% long.
    const RadioLibTime_t cadRxTimeoutUsec =
        (RadioLibTime_t)getPacketTime(meshtastic_Constants_DATA_PAYLOAD_LEN + sizeof(PacketHeader), false) * 1000;
    // SetLoraCadParams exit mode: 0x00 CAD only, 0x01 RX on detection, 0x10 TX when clear, as on LR11x0. RadioLib's
    // RADIOLIB_LR2021_CAD_EXIT_MODE_RX is 0x02, which the chip refuses with a processing error (-706), so no scan runs.
    static constexpr uint8_t CAD_EXIT_MODE_RX = 0x01;
    // Dual RX needs the preamble interrupt, which a CAD handoff lacks: go back to standby and re-arm it instead.
    static constexpr uint8_t CAD_EXIT_MODE_STANDBY = 0x00;
    const bool handOffToRx = !dualSync.isEnabled() || cadScanIsProbe();
    ChannelScanConfig_t cfg = {.cad = {.symNum = symNum,
                                       .detPeak = cadDetPeakOr(detPeak),
                                       // ignored: SetLoraCadParams has no det_min - that byte carries
                                       // pnr_delta, which scanChannel() takes from lora.fastCad below
                                       .detMin = RADIOLIB_LR2021_CAD_PARAM_DEFAULT,
                                       .exitMode = handOffToRx ? CAD_EXIT_MODE_RX : CAD_EXIT_MODE_STANDBY,
                                       .timeout = cadRxTimeoutUsec,
                                       // DS rev 2.2 6.8.3: only routes IRQs to a pin, so keep
                                       // preamble/header off it - they would fire the ISR mid-frame
                                       .irqFlags = RADIOLIB_IRQ_CAD_DEFAULT_FLAGS | (1UL << RADIOLIB_IRQ_RX_DONE) |
                                                   (1UL << RADIOLIB_IRQ_TIMEOUT) | (1UL << RADIOLIB_IRQ_CRC_ERR) |
                                                   (1UL << RADIOLIB_IRQ_HEADER_ERR),
                                       .irqMask = RADIOLIB_IRQ_CAD_DEFAULT_MASK}}; // ignored: startChannelScan() drops it
    // fastCad is not in ChannelScanConfig_t - scanChannel() reads it off the radio object - so pin it.
    // false is pnr_delta 0: the scan runs the full nb_symbols, which is what the slot time assumes.
    lora.fastCad = false;
    // Nexus FSK/FLRC: no LoRa CAD in GFSK/FLRC — RSSI energy sniff (2026-10-14).
    // MUST sample instantaneous RSSI while still in continuous RX mode: entering standby
    // drops getRSSI to the standby floor and makes channel activity detection blind.
    if (meshtastic::nexusModule && meshtastic::nexusModule->altModem.mode != 0) {
        float rssi = rssiAtAntenna(lround(lora.getRSSI(false, true))); // instantaneous, referred to the antenna like the noise floor
        float threshold = max(altSensitivityDbm(), (float)getNoiseFloor()) + 10.0f;
        LOG_TRACE("LR2021 alt-modem channel sniff RSSI=%.1f dBm (busy above %.1f)", rssi, threshold);
        if (rssi > threshold)
            return true;
        int16_t result = trySetStandby();
        if (result != RADIOLIB_ERR_NONE) {
            maybeRecoverChipStateLoss();
        }
        return false;
    }

    int16_t result = trySetStandby();
    if (result == RADIOLIB_ERR_NONE) {
        result = boundedScanChannel(lora, cfg);
        if (result == RADIOLIB_LORA_DETECTED) {
            // The chip auto-entered RX. Drop the latched CAD verdict so the pin releases and the coming
            // RX_DONE is a clean edge.
            lora.clearIrqFlags(RADIOLIB_LR2021_IRQ_CAD_DONE | RADIOLIB_LR2021_IRQ_CAD_DETECTED);
            if (handOffToRx)
                noteCadHandoffToRx(); // nothing below arms the radio; the caller's rearmReceive() adopts it
            return true;
        }
        if (result != RADIOLIB_CHANNEL_FREE) {
            LOG_WARN("LR20x0 channel scan failed %s%d, reported clear", radioLibErr, result);
            noteCadScanFailed();
        }
        if (result != RADIOLIB_ERR_WRONG_MODEM)
            return false;
    }

    // standby failed or the LoRa modem type is gone - the chip lost its runtime state
    noteCadScanFailed();
    maybeRecoverChipStateLoss();
    return false; // report the channel free: a recovered chip can TX, a dead one fails startSend safely
}

/** Could we send right now (i.e. either not actively receiving or transmitting)? */
template <typename T> bool LR20x0Interface<T>::isActivelyReceiving()
{
    // The IRQ status will be cleared when we start our read operation. Check if we've started a header, but haven't yet
    // received and handled the interrupt for reading the packet/handling errors.
    // Nexus FSK/FLRC: the shared header/sync bit also covers alt-modem packet start,
    // so the LoRa flags stay valid there — but the stale-latch hazard (bench 2026-10-17,
    // same as SX126x FSK) applies: clear false-detection latches in alt mode.
    if (meshtastic::nexusModule && meshtastic::nexusModule->altModem.mode != 0) {
        const uint16_t irq = lora.getIrqStatus();
        const uint16_t latch = RADIOLIB_LR2021_IRQ_LORA_HEADER_VALID | RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED;
        const bool detected = receiveDetected(irq, RADIOLIB_LR2021_IRQ_LORA_HEADER_VALID,
                                              RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED);
        if (!detected && (irq & latch)) {
            lora.clearIrqFlags(latch);
            LOG_TRACE("LR2021 alt-modem stale RX latch cleared (irq=0x%04X)", (unsigned)irq);
        }
        return detected;
    }
    if (dualSync.isActive())
        return true;
    const uint32_t irq = lora.getIrqStatus();
    if (wakeForLatchedPreamble(irq & RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED))
        return true;
    return receiveDetected(irq, RADIOLIB_LR2021_IRQ_LORA_HEADER_VALID, RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED);
}

#ifdef LR20X0_AGC_RESET
template <typename T> bool LR20x0Interface<T>::resetAGC()
{
    // Safety: don't reset mid-packet
    if (isSending() || (isReceiving && isActivelyReceiving()))
        return false;

    LOG_DEBUG_RADIO("LR20x0 AGC reset: warm sleep + Calibrate(0x3F)");

    // 1. Warm sleep - powers down the analog frontend, resetting AGC state
    rxArmedContinuous = false; // the warm sleep stops RX
    dualSync.cancel();
    lora.sleep(true, 0);

    // 2. Wake to RC standby for stable calibration
    lora.standby(RADIOLIB_LR20X0_STANDBY_RC, true);

    // 3. Calibrate all blocks (PLL, ADC, image, RC oscillators)
    //    calibrate() is protected on LR20x0, so use raw SPI (same as internal implementation)
    uint8_t calData = RADIOLIB_LR20X0_CALIBRATE_ALL;
    module.SPIwriteStream(RADIOLIB_LR20X0_CMD_CALIBRATE, &calData, 1, true, true);

    // 4. Re-calibrate image rejection for actual operating frequency
    //    Calibrate(0x3F) defaults to 902-928 MHz which is wrong for other regions.
    lora.calibrateImageRejection(getFreq() - 4.0f, getFreq() + 4.0f);

    // 5. Re-apply RX boosted gain mode
    lora.setRxBoostedGainMode(config.lora.sx126x_rx_boosted_gain ? LR2021_RX_GAIN_BOOST_LEVEL : 0);

    // 6. Resume receiving
    startReceive();
    return true;
}
#endif

template <typename T> uint8_t LR20x0Interface<T>::readChipState()
{
    // Busy pin first: same wedged-chip protection as the SX126x path.
    if (module.getGpio() != RADIOLIB_NC && module.hal->digitalRead(module.getGpio()))
        return CHIP_BUSY;

    // Same LR-status caveat as LR11x0Interface::readChipState - no decoded mode bits.
    if (isReceiving)
        return CHIP_RX;
    return CHIP_UNK;
}

template <typename T> bool LR20x0Interface<T>::sleep()
{
    // \todo Display actual typename of the adapter, not just `LR20x0`
    LOG_DEBUG_RADIO("LR20x0 entering sleep mode");
    rxArmedContinuous = false;
    dualSync.cancel();
    // trySetStandby() and the sleep command below are one sequence: a readout landing between them talks to a chip
    // that is on its way down, and the standby would be undone by the arm a readout's caller can follow it with.
    RadioSequence seq(this);
    (void)trySetStandby(); // Stop any pending operations - the chip is being put to sleep, a failure must not crash

    // turn off TCXO if it was powered. RadioLib hardware-resets the chip here, so the next reconfigure() starts over.
    lora.setTCXO(0);
    chipResetBySleep = true;

    // put chipset into sleep mode. Interrupts are not necessarily detached here - disable() and NodeDB's
    // config-reload park both reach this with the ISR still attached - so the lock above is what keeps
    // the readout task out of it rather than the absence of interrupts.
    bool keepConfig = false;
    lora.sleep(keepConfig, 0); // Note: we do not keep the config, full reinit will be needed

#ifdef LR2021_POWER_EN
    digitalWrite(LR2021_POWER_EN, LOW);
#endif

    return true;
}

template <typename T> int16_t LR20x0Interface<T>::getCurrentRSSI()
{
    float rssi = lora.getRSSI(false, true);
    return (int16_t)round(rssi);
}

template <typename T> bool LR20x0Interface<T>::recoverChipStateLoss()
{
    if (!fullBegin(getFreq()))
        return false;
    if (meshtastic::nexusModule && meshtastic::nexusModule->altModem.mode != 0) {
        int16_t err = (meshtastic::nexusModule->altModem.mode == 1) ? programAltModemFSK() : programAltModemFLRC();
        return err == RADIOLIB_ERR_NONE;
    }
    return true;
}

// Don't leak the alias into the files InterfacesTemplates.cpp includes after this one.
#undef LR20x0
/// Approximate LR2021 sensitivity (Semtech datasheet) of the active GFSK/FLRC setting
template <typename T> float LR20x0Interface<T>::altSensitivityDbm()
{
    const auto &m = meshtastic::nexusModule->altModem;
    if (m.mode == 2) {
        float s = m.brKbps >= 1300 ? -99.0f : m.brKbps >= 1000 ? -100.0f : m.brKbps >= 520 ? -104.0f : -106.0f;
        return s + (m.cr == 3 ? 2.0f : m.cr == 4 ? 3.0f : 0.0f);
    }
    if (getFreq() > 1000.0f) {
        return m.brKbps >= 2000 ? -85.0f : m.brKbps >= 1000 ? -89.0f : m.brKbps >= 500 ? -92.0f : -95.0f;
    }
    return m.brKbps >= 250 ? -99.0f : m.brKbps >= 150 ? -103.0f : m.brKbps >= 50 ? -108.0f : m.brKbps >= 10 ? -114.0f : -118.0f;
}

#endif
