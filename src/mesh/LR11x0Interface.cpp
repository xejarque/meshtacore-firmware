#if RADIOLIB_EXCLUDE_LR11X0 != 1
#include "LR11x0Interface.h"
#include "Throttle.h"
#include "configuration.h"
#include "error.h"
#include "mesh/NodeDB.h"
#include "modules/NexusModule.h" // Nexus FSK: altModem state (Phase 2: LR11x0/T1000-E GFSK)

// A variant may define LR11X0_UPDATE_FIRMWARE_TO to a Semtech transceiver firmware version (e.g. 0x0402) to
// bake that image in and update the radio on first boot. Every supported image is 61320 words, so this costs
// ~240 kB of flash regardless of the version chosen - only enable it on a variant with the headroom, and
// only for as long as it takes to update the affected units.
#ifdef LR11X0_UPDATE_FIRMWARE_TO
#if LR11X0_UPDATE_FIRMWARE_TO == 0x0402
#define RADIOLIB_LR1110_FIRMWARE_0402
#elif LR11X0_UPDATE_FIRMWARE_TO == 0x0401
#define RADIOLIB_LR1110_FIRMWARE_0401
#elif LR11X0_UPDATE_FIRMWARE_TO == 0x0307
#define RADIOLIB_LR1110_FIRMWARE_0307
#else
// Note: RadioLib ships lr1110_transceiver_0308.h but has no selector for it in LR11x0_firmware.h.
#error "LR11X0_UPDATE_FIRMWARE_TO must be one of 0x0307, 0x0401, 0x0402"
#endif
#include <algorithm>
#include <modules/LR11x0/LR11x0_firmware.h>

namespace
{
// RadioLib keeps the bootloader commands protected; naming them through a derived type is the standard way to reach them.
template <class R> struct LR11x0BootCmds : R {
    static int16_t eraseFlash(R &r) { return (r.*&LR11x0BootCmds::bootEraseFlash)(); }
    static int16_t writeFlash(R &r, uint32_t offset, const uint32_t *data, size_t len)
    {
        return (r.*&LR11x0BootCmds::bootWriteFlashEncrypted)(offset, data, len, true);
    }
};

// LR11x0::updateFirmware() minus its opening normal-mode REBOOT, which a radio already in its bootloader rejects (-706).
template <class R> int16_t lr11x0FlashFromBootloader(R &lora, Module &module)
{
    int16_t state = LR11x0BootCmds<R>::eraseFlash(lora);
    if (state != RADIOLIB_ERR_NONE)
        return state;
    const uint32_t start = millis();
    while (module.hal->digitalRead(module.getGpio())) {
        if (Throttle::hasElapsed(start, 3000))
            return RADIOLIB_ERR_SPI_CMD_TIMEOUT;
        delay(1);
    }
    constexpr size_t chunkWords = 64;
    const size_t imageWords = LR11XX_FIRMWARE_IMAGE_SIZE;
    for (size_t off = 0; off < imageWords; off += chunkWords) {
        // Status errors are ignored, as in RadioLib; the version check after reset decides success.
        state = LR11x0BootCmds<R>::writeFlash(lora, off * sizeof(uint32_t), &lr11xx_firmware_image[off],
                                              std::min(chunkWords, imageWords - off));
        // A stuck BUSY would otherwise cost the full SPI timeout (1 s before boundBusyWait()) on every chunk.
        if (state == RADIOLIB_ERR_SPI_CMD_TIMEOUT)
            return state;
    }
    state = lora.reset();
    if (state != RADIOLIB_ERR_NONE)
        return state;
    LR11x0VersionInfo_t info = {};
    state = lora.getVersionInfo(&info);
    if (state == RADIOLIB_ERR_NONE && info.device == RADIOLIB_LR11X0_DEVICE_BOOT)
        return RADIOLIB_ERR_CHIP_NOT_FOUND;
    return state;
}
} // namespace
#endif

#ifdef LR11X0_DIO_AS_RF_SWITCH
#include "rfswitch.h"
#elif ARCH_PORTDUINO
#include "PortduinoGlue.h"

// Switch-capable DIOs in slot order with this part's constants; no DIO9, so slot 4 is DIO10.
static const int8_t lr11x0_switch_dio_nums[] = {5, 6, 7, 8, 10};
static const uint32_t lr11x0_switch_dio_consts[] = {RADIOLIB_LR11X0_DIO5, RADIOLIB_LR11X0_DIO6, RADIOLIB_LR11X0_DIO7,
                                                    RADIOLIB_LR11X0_DIO8, RADIOLIB_LR11X0_DIO10};
static_assert(sizeof(lr11x0_switch_dio_nums) / sizeof(lr11x0_switch_dio_nums[0]) ==
                  sizeof(lr11x0_switch_dio_consts) / sizeof(lr11x0_switch_dio_consts[0]),
              "LR11x0 switch DIO numbers and constants must describe the same slots");

// This part has MODE_TX_HP/MODE_GNSS/MODE_WIFI and no MODE_RX_HF.
static const int32_t lr11x0_rfswitch_mode_map[RFSW_MODE_COUNT] = {
    LR11x0::MODE_STBY,  LR11x0::MODE_RX,       LR11x0::MODE_TX,   LR11x0::MODE_TX_HP,
    LR11x0::MODE_TX_HF, RFSW_MODE_UNSUPPORTED, LR11x0::MODE_GNSS, LR11x0::MODE_WIFI,
};

static uint32_t rfswitch_dio_pins[Module::RFSWITCH_MAX_PINS];
static Module::RfSwitchMode_t rfswitch_table[RFSW_MODE_COUNT + 1];
#else
static const uint32_t rfswitch_dio_pins[] = {RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC};
static const Module::RfSwitchMode_t rfswitch_table[] = {
    {LR11x0::MODE_STBY, {}},  {LR11x0::MODE_RX, {}},   {LR11x0::MODE_TX, {}},   {LR11x0::MODE_TX_HP, {}},
    {LR11x0::MODE_TX_HF, {}}, {LR11x0::MODE_GNSS, {}}, {LR11x0::MODE_WIFI, {}}, END_OF_MODE_TABLE,
};
#endif

// Particular boards might define a different max power based on what their hardware can do, default to max power output if not
// specified (may be dangerous if using external PA and LR11x0 power config forgotten)
#if ARCH_PORTDUINO
#define LR1110_MAX_POWER portduino_config.lr1110_max_power
#endif
#ifndef LR1110_MAX_POWER
#define LR1110_MAX_POWER 22
#endif

// the 2.4G part maxes at 13dBm
#if ARCH_PORTDUINO
#define LR1120_MAX_POWER portduino_config.lr1120_max_power
#endif
#ifndef LR1120_MAX_POWER
#define LR1120_MAX_POWER 13
#endif

// Vref to assume for a board that declares a TCXO may be fitted without saying at what voltage.
// "TCXO reference voltage to be set on DIO3. Defaults to 1.6 V, set to 0 to skip." per
// https://github.com/jgromes/RadioLib/blob/690a050ebb46e6097c5d00c371e961c1caa3b52e/src/modules/LR11x0/LR11x0.h#L471C26-L471C104
static inline float lr11x0TcxoDefaultVoltage()
{
    if (TCXO_OPTIONAL_ENABLED)
        return TCXO_OPTIONAL_DEFAULT_VOLTAGE;
    return 0;
}

// A chip that never answers can surface either way depending on where RadioLib gave up: a bounded
// per-command BUSY wait in Module::SPItransferStream() reports SPI_CMD_TIMEOUT rather than
// SPI_CMD_FAILED, so both have to count as "the chip did not talk to us"
static inline bool lr11x0SpiFailed(int res)
{
    return res == RADIOLIB_ERR_SPI_CMD_FAILED || res == RADIOLIB_ERR_SPI_CMD_TIMEOUT;
}

template <typename T>
LR11x0Interface<T>::LR11x0Interface(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
                                    RADIOLIB_PIN_TYPE busy)
    : RadioLibInterface(hal, cs, irq, rst, busy, &lora), lora(&module)
{
    LOG_DEBUG_RADIO("LR11x0Interface(cs=%d, irq=%d, rst=%d, busy=%d)", cs, irq, rst, busy);
}

/// Initialise the Driver transport hardware and software.
/// Make sure the Driver is properly configured before calling init().
/// \return true if initialisation succeeded.
template <typename T> bool LR11x0Interface<T>::init()
{
#ifdef LR11X0_POWER_EN
    pinMode(LR11X0_POWER_EN, OUTPUT);
    digitalWrite(LR11X0_POWER_EN, HIGH);
#endif

    // An explicit Vref always wins; TCXO_OPTIONAL only supplies a default for boards that declare a
    // TCXO may be fitted without saying at what voltage. Both may appear in the same variant file.
#if ARCH_PORTDUINO
    // Portduino leaves dio3_tcxo_voltage at 0 whenever the YAML omits DIO3_TCXO_VOLTAGE, which is the
    // "no explicit Vref" case, so the TCXO_OPTIONAL default still has to apply there
    float tcxoVoltage =
        portduino_config.dio3_tcxo_voltage > 0 ? (float)portduino_config.dio3_tcxo_voltage / 1000 : lr11x0TcxoDefaultVoltage();
#elif defined(LR11X0_DIO3_TCXO_VOLTAGE)
    float tcxoVoltage = LR11X0_DIO3_TCXO_VOLTAGE;
#else
    float tcxoVoltage = lr11x0TcxoDefaultVoltage();
#endif

    // DIO3 is free to be used as an IRQ only while no TCXO Vref is driven on it
    if (tcxoVoltage > 0)
        LOG_DEBUG_RADIO("LR11x0 TCXO Vref %f V on DIO3 (DIO3 unavailable as IRQ)", tcxoVoltage);
    else
        LOG_DEBUG_RADIO("LR11x0 no TCXO Vref, XTAL only (DIO3 free as IRQ)");
    if (TCXO_OPTIONAL_ENABLED)
        LOG_DEBUG_RADIO("TCXO_OPTIONAL: osc type unknown, probe XTAL first, TCXO Vref as fallback");

    RadioLibInterface::init();

    if (config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_LORA_24) { // clamp if wide freq range
        limitPower(LR1120_MAX_POWER);
    } else {
        limitPower(LR1110_MAX_POWER); // default clamp for non-wide freq range
    }

#ifdef LR11X0_RF_SWITCH_SUBGHZ
    pinMode(LR11X0_RF_SWITCH_SUBGHZ, OUTPUT);
    digitalWrite(LR11X0_RF_SWITCH_SUBGHZ, getFreq() < 1e9 ? HIGH : LOW);
    LOG_DEBUG_RADIO("Set RF0 switch to %s", getFreq() < 1e9 ? "SubGHz" : "2.4GHz");
#endif

#ifdef LR11X0_RF_SWITCH_2_4GHZ
    pinMode(LR11X0_RF_SWITCH_2_4GHZ, OUTPUT);
    digitalWrite(LR11X0_RF_SWITCH_2_4GHZ, getFreq() < 1e9 ? LOW : HIGH);
    LOG_DEBUG_RADIO("Set RF1 switch to %s", getFreq() < 1e9 ? "SubGHz" : "2.4GHz");
#endif

    // Allow extra time for TCXO to stabilize after power-on
    delay(10);

    // Timestamped brackets so a hang inside RadioLib leaves a dangling "attempt" line in the boot log
    auto tryBegin = [&](int attempt, float vref) {
        uint32_t attemptStart = millis();
        LOG_INFO("LR11x0 begin() attempt %d: tcxoVoltage=%.3fV at t=%ums", attempt, vref, attemptStart);
        int res = lora.begin(getFreq(), bw, sf, cr, syncWord, power, preambleLength, vref);
        LOG_INFO("LR11x0 begin() attempt %d returned %d after %ums", attempt, res, millis() - attemptStart);
        return res;
    };

    // 1. XTAL first when probing (see TCXO_OPTIONAL_ENABLED), else the configured Vref. Not a
    // ternary: cppcheck sees both branches as 0 when tcxoVoltage above already folded to it.
    float attemptVoltage = tcxoVoltage;
    if (TCXO_OPTIONAL_ENABLED)
        attemptVoltage = 0;
    int res = tryBegin(1, attemptVoltage);

    // 2. XTAL failed with the chip present, so fall back to the TCXO if one was configured
    if (TCXO_OPTIONAL_ENABLED && res != RADIOLIB_ERR_NONE && res != RADIOLIB_ERR_CHIP_NOT_FOUND && tcxoVoltage > 0) {
        LOG_WARN("LR11x0 XTAL init failed (err %d), retry with TCXO Vref %f V", res, tcxoVoltage);
        attemptVoltage = tcxoVoltage;
        res = tryBegin(2, attemptVoltage);
        if (res == RADIOLIB_ERR_NONE)
            LOG_INFO("LR11x0 init success with TCXO Vref %f V", tcxoVoltage);
    }

    // 3. Some units need extra settling time, so give whichever oscillator we settled on one retry.
    //    After a step 2 fallback that is a second TCXO attempt, which is where settling actually matters.
    if (lr11x0SpiFailed(res)) {
        LOG_WARN("LR11x0 init failed with %d (SPI cmd failure), retry after delay", res);
        delay(100);
        res = tryBegin(3, attemptVoltage);
    }

    resolvedTcxoVoltage = attemptVoltage;

    if (res == RADIOLIB_ERR_NONE && resolvedTcxoVoltage > 0) {
        // Standby and TX/RX fallback on STDBY_XOSC keep the TCXO powered
        // to avoid the TCXO startup time on each TX/RX transition.
        const int16_t xoscRes = lora.setStandbyXOSC(true);
        LOG_DEBUG("Keep TCXO on in standby, result: %d", xoscRes);
    }

    // \todo Display actual typename of the adapter, not just `LR11x0`
    LOG_INFO("LR11x0 init result %d", res);

#ifdef LR11X0_UPDATE_FIRMWARE_TO
    if (res != RADIOLIB_ERR_NONE) {
        // An interrupted update leaves the radio in its bootloader, where begin() fails; re-flash only then, so running
        // firmware is never replaced. Read twice: the first read can fail on the status of begin()'s rejected command.
        LR11x0VersionInfo_t boot = {};
        for (int i = 0; i < 2 && boot.device == 0; i++)
            lora.getVersionInfo(&boot);
        if (boot.device == RADIOLIB_LR11X0_DEVICE_BOOT) {
            LOG_WARN("LR11x0 in bootloader mode (init result %d); retrying the interrupted firmware update", res);
            const int16_t upd = lr11x0FlashFromBootloader(lora, module);
            if (upd == RADIOLIB_ERR_NONE) {
                LOG_INFO("LR1110 firmware recovery OK, re-init radio");
                res = lora.begin(getFreq(), bw, sf, cr, syncWord, power, preambleLength, tcxoVoltage);
                if (res == RADIOLIB_ERR_NONE)
                    resolvedTcxoVoltage = tcxoVoltage;
            } else {
                LOG_ERROR("LR1110 firmware recovery FAILED %s%d - reboot to retry", radioLibErr, upd);
            }
            if (res != RADIOLIB_ERR_NONE)
                return false;
        }
    }
#endif

    if (res == RADIOLIB_ERR_CHIP_NOT_FOUND || lr11x0SpiFailed(res))
        return false;

    LR11x0VersionInfo_t version;
    res = lora.getVersionInfo(&version);
    if (res == RADIOLIB_ERR_NONE) {
        // INFO, not radio debug: a transceiver firmware too old for a preset is otherwise invisible in a normal log
        LOG_INFO("LR11x0 Device %d, HW %d, FW %d.%d, WiFi %d.%d, GNSS %d.%d", version.device, version.hardware, version.fwMajor,
                 version.fwMinor, version.fwMajorWiFi, version.fwMinorWiFi, version.fwGNSS, version.almanacGNSS);
        transceiverFw = ((uint16_t)version.fwMajor << 8) | version.fwMinor;
        transceiverDevice = version.device;
    }

#ifdef LR11X0_UPDATE_FIRMWARE_TO
    // One-shot transceiver firmware update, opt-in per variant. Only runs when the part is an LR1110 running
    // older firmware than the baked-in image, so once it has succeeded it is a no-op on subsequent boots.
    if (transceiverDevice == RADIOLIB_LR11X0_DEVICE_LR1110 && transceiverFw != 0 && transceiverFw < LR11X0_UPDATE_FIRMWARE_TO) {
        LOG_WARN("LR1110 transceiver FW %d.%d older than %d.%d - updating. DO NOT POWER OFF: "
                 "rewrites radio's own flash",
                 transceiverFw >> 8, transceiverFw & 0xFF, LR11X0_UPDATE_FIRMWARE_TO >> 8, LR11X0_UPDATE_FIRMWARE_TO & 0xFF);

        int upd = lora.updateFirmware(lr11xx_firmware_image, LR11XX_FIRMWARE_IMAGE_SIZE, true);
        if (upd != RADIOLIB_ERR_NONE) {
            // The radio is likely sitting in bootloader mode. It is not bricked - the update is retried on
            // the next boot because the version check above will still see old (or unreadable) firmware.
            LOG_ERROR("LR1110 firmware update FAILED %s%d - power-cycle to retry", radioLibErr, upd);
            return false;
        }

        LOG_INFO("LR1110 firmware update complete, re-init radio");
        res = lora.begin(getFreq(), bw, sf, cr, syncWord, power, preambleLength, tcxoVoltage);
        if (res != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR11x0 re-init after firmware update failed %s%d", radioLibErr, res);
            return false;
        }
        resolvedTcxoVoltage = tcxoVoltage;

        if (lora.getVersionInfo(&version) == RADIOLIB_ERR_NONE) {
            transceiverFw = ((uint16_t)version.fwMajor << 8) | version.fwMinor;
            transceiverDevice = version.device;
            LOG_INFO("LR1110 now running transceiver FW %d.%d", version.fwMajor, version.fwMinor);
        }
    }
#endif

    LOG_INFO("Frequency set to %f", getFreq());
    LOG_INFO("Bandwidth set to %f", bw);
    LOG_INFO("Power output set to %d", power);

    if (res == RADIOLIB_ERR_NONE) {
        // Every begin() above reset the delay to RadioLib's default
        applyTcxoStartupDelay(lora, resolvedTcxoVoltage);
        res = lora.setCRC(2);
    }

    // FIXME: May want to set depending on a definition, currently all LR1110 variant files use the DC-DC regulator option
    if (res == RADIOLIB_ERR_NONE)
        res = lora.setRegulatorDCDC();

#ifdef LR11X0_DIO_AS_RF_SWITCH
    bool dioAsRfSwitch = true;
#elif defined(ARCH_PORTDUINO)
    bool dioAsRfSwitch = portduino_config.has_rfswitch_table;
    if (dioAsRfSwitch)
        buildRfSwitchTable(rfswitch_dio_pins, rfswitch_table, RFSW_MODE_COUNT + 1, lr11x0_switch_dio_nums,
                           lr11x0_switch_dio_consts, sizeof(lr11x0_switch_dio_nums) / sizeof(lr11x0_switch_dio_nums[0]),
                           lr11x0_rfswitch_mode_map);
#else
    bool dioAsRfSwitch = false;
#endif

    if (dioAsRfSwitch) {
        lora.setRfSwitchTable(rfswitch_dio_pins, rfswitch_table);
        LOG_DEBUG_RADIO("Set DIO RF switch");
    }

#ifdef LR11X0_FORCE_HP_PA
    // begin() picked the PA from the power level; re-apply it on the high-power PA (see applyOutputPower())
    if (res == RADIOLIB_ERR_NONE)
        res = applyOutputPower();
#endif

    if (res == RADIOLIB_ERR_NONE) {
        if (config.lora.sx126x_rx_boosted_gain) { // the name is unfortunate but historically accurate
            res = lora.setRxBoostedGainMode(true);
            LOG_INFO("Set RX gain to boosted mode; result: %d", res);
        } else {
            res = lora.setRxBoostedGainMode(false);
            LOG_INFO("Set RX gain to power saving mode; result: %d", res);
        }
    }

    if (res == RADIOLIB_ERR_NONE) {
        boundBusyWait();
        startReceive(); // start receiving
    }

    return res == RADIOLIB_ERR_NONE;
}

template <typename T> int16_t LR11x0Interface<T>::programAltModemFSK()
{
    const meshtastic::NexusModule::NexusAltModem &m = meshtastic::nexusModule->altModem;
    // beginGFSK(br kbps, freqDev kHz, rxBw kHz, preamble bits) — no freq argument
    // (same shape as SX126x); frequency/power/gain below mirror the LoRa tail so
    // T1000-E and SX126x boards share one uniform wire profile (Jenny ruling
    // 2026-10-14: GFSK chips must interop with each other).
    // QUALIFIED CALL — do NOT un-qualify: LR1110/LR1120 declare their own
    // beginGFSK(freq, br, freqDev, rxBw, ...) chip-level overload with no
    // `using LR11x0::beginGFSK`, so name hiding would bind an unqualified 4-arg
    // call to that one with our bit rate read as the FREQUENCY (same bug as
    // SX126x FSK, bench 2026-10-17 -> INVALID_FREQUENCY, radio down).
    // Floor preamble at 32 bits for reliable bit-sync lock at higher data rates
    uint16_t preambleBits = max(m.preambleBits, (uint16_t)32);
    int16_t err = lora.LR11x0::beginGFSK(m.brKbps, m.freqDevKHz, m.rxBwKHz, preambleBits);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR11x0 beginGFSK(%.1fk/%.1fk/%.1fk/%u) %s%d", m.brKbps, m.freqDevKHz,
                  m.rxBwKHz, preambleBits, radioLibErr, err);
        return err;
    }
    // beginGFSK() internally calls modSetup() -> findChip() -> reset(), which hardware-resets
    // the LR11x0 chip (wiping DIO RF switch config, image calibration, and switching to LDO).
    // Force image calibration for the active frequency before setFrequency() (whose 4 MHz
    // delta check against cached this->freqMHz would otherwise skip calibration after reset).
    (void)lora.calibrateImageRejection(getFreq() - 4.0f, getFreq() + 4.0f);
    err = lora.setFrequency(getFreq());
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR11x0 setFrequency(%.3f) %s%d", getFreq(), radioLibErr, err);
        return err;
    }
    uint8_t wireSync[2] = {0x12, 0xAD};
    err = lora.setSyncWord(wireSync, sizeof(wireSync)); // GFSK multi-byte overload
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR11x0 GFSK setSyncWord %s%d", radioLibErr, err);
        return err;
    }
    err = lora.setCRC(2, 0x1D0F, 0x1021, true); // uniform 2-byte CCITT inverted
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR11x0 GFSK setCRC %s%d", radioLibErr, err);
        return err;
    }
    err = lora.setWhitening(false, 0x01FF); // wire profile: whitening OFF
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR11x0 GFSK setWhitening %s%d", radioLibErr, err);
        return err;
    }

    // Restore DCDC regulator and DIO RF switch table wiped by beginGFSK()'s hardware reset
    err = lora.setRegulatorDCDC();
    if (err != RADIOLIB_ERR_NONE) {
        LOG_WARN("LR11x0 GFSK setRegulatorDCDC %s%d", radioLibErr, err);
    }
#ifdef LR11X0_DIO_AS_RF_SWITCH
    lora.setRfSwitchTable(rfswitch_dio_pins, rfswitch_table);
#elif defined(ARCH_PORTDUINO)
    if (portduino_config.has_rfswitch_table)
        lora.setRfSwitchTable(rfswitch_dio_pins, rfswitch_table);
#endif

    // Power + RX gain — same tail as the LoRa path.
    if (config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_LORA_24) {
        limitPower(LR1120_MAX_POWER);
    } else {
        limitPower(LR1110_MAX_POWER);
    }
    err = applyOutputPower();
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR11x0 setOutputPower(%d) %s%d", power, radioLibErr, err);
        return err;
    }
    err = lora.setRxBoostedGainMode(config.lora.sx126x_rx_boosted_gain);
    if (err != RADIOLIB_ERR_NONE)
        LOG_WARN("LR11x0 setRxBoostedGainMode %s%d", radioLibErr, err);

    LOG_INFO("LR11x0 GFSK armed: BR=%.1fk dev=%.1fk bw=%.1fk pre=%u freq=%.3f", m.brKbps,
             m.freqDevKHz, m.rxBwKHz, m.preambleBits, getFreq());
    return RADIOLIB_ERR_NONE;
}

template <typename T> int16_t LR11x0Interface<T>::applyOutputPower()
{
#ifdef LR11X0_FORCE_HP_PA
    // The board reaches its sub-GHz antenna only through the high-power PA, but RadioLib picks the
    // low-power PA at 14 dBm and below. The high-power PA's lower limit is -9 dBm.
    return lora.setOutputPower(power < -9 ? (int8_t)-9 : power, true);
#else
    return lora.setOutputPower(power);
#endif
}

template <typename T> int16_t LR11x0Interface<T>::programModemParams()
{
    // Nexus FSK (Phase 2): GFSK armed -> program GFSK instead of LoRa; re-read on
    // every reconfigure (persist-until-disabled ruling, 2026-10-14).
    if (meshtastic::nexusModule && meshtastic::nexusModule->altModem.mode == 1) {
        return programAltModemFSK();
    }

    // configure publicly accessible settings
    int16_t err = lora.setSpreadingFactor(sf);
    // Nexus FSK: Returning to LoRa from FSK modem triggers RADIOLIB_ERR_WRONG_MODEM
    // because hardware packet type is still GFSK. Re-init chip cleanly to restore LoRa
    // packet mode without triggering a spurious critical error.
    if (err == RADIOLIB_ERR_WRONG_MODEM) {
        LOG_INFO("LR11x0 wrong modem (returning to LoRa), re-initializing");
        if (!reinitChip()) {
            return RADIOLIB_ERR_CHIP_NOT_FOUND;
        }
        err = lora.setSpreadingFactor(sf);
    }
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR11x0 setSpreadingFactor(%u) %s%d", sf, radioLibErr, err);
        return err;
    }

    err = lora.setBandwidth(bw, wideLora() && (getFreq() > 1000.0f));
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR11x0 setBandwidth(%.1f) %s%d", bw, radioLibErr, err);
        return err;
    }

    err = lora.setCodingRate(cr, cr != 7); // use long interleaving except if CR is 4/7 which doesn't support it
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR11x0 setCodingRate(%u) %s%d", cr, radioLibErr, err);
        return err;
    }

    err = setRxSyncWord();
    if (err != RADIOLIB_ERR_NONE)
        return err;

    if (config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_LORA_24) { // clamp if wide freq range
        limitPower(LR1120_MAX_POWER);
    } else {
        limitPower(LR1110_MAX_POWER); // default clamp for non-wide freq range
    }

    err = lora.setPreambleLength(preambleLength);
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR11x0 setPreambleLength(%u) %s%d", preambleLength, radioLibErr, err);
        return err;
    }

    err = lora.setFrequency(getFreq());
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR11x0 setFrequency(%.3f) %s%d", getFreq(), radioLibErr, err);
        return err;
    }

    err = applyOutputPower();
    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("LR11x0 setOutputPower(%d) %s%d", power, radioLibErr, err);
        return err;
    }

    // Apply RX gain mode - valid in STDBY, matches resetAGC() pattern
    err = lora.setRxBoostedGainMode(config.lora.sx126x_rx_boosted_gain);
    if (err != RADIOLIB_ERR_NONE)
        LOG_WARN("LR11x0 setRxBoostedGainMode %s%d", radioLibErr, err);

    return RADIOLIB_ERR_NONE;
}

template <typename T> bool LR11x0Interface<T>::reinitChip()
{
    // Clamp here, not just in programModemParams(): applyModemConfig() resets `power` to the raw
    // config value, and the recovery path reaches begin() without passing through the params clamp
    if (config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_LORA_24) { // clamp if wide freq range
        limitPower(LR1120_MAX_POWER);
    } else {
        limitPower(LR1110_MAX_POWER); // default clamp for non-wide freq range
    }

    rxArmedContinuous = false; // begin() resets the chip
    dualSync.cancel();
    dualSyncRestoreFailed = false;
    int res = lora.begin(getFreq(), bw, sf, cr, syncWord, power, preambleLength, resolvedTcxoVoltage);
    if (res == RADIOLIB_ERR_NONE) {
        // begin() reset the delay to RadioLib's default
        applyTcxoStartupDelay(lora, resolvedTcxoVoltage);
        res = lora.setCRC(2);
    }
    if (res == RADIOLIB_ERR_NONE)
        res = lora.setRegulatorDCDC();

#ifdef LR11X0_DIO_AS_RF_SWITCH
    bool dioAsRfSwitch = true;
#elif defined(ARCH_PORTDUINO)
    bool dioAsRfSwitch = portduino_config.has_rfswitch_table;
#else
    bool dioAsRfSwitch = false;
#endif

    // setRfSwitchTable() pushed the DIO switch config to the chip when init() called it; a reset chip has
    // lost it and begin() does not restore it
    if (res == RADIOLIB_ERR_NONE && dioAsRfSwitch)
        lora.setRfSwitchTable(rfswitch_dio_pins, rfswitch_table);

    if (res != RADIOLIB_ERR_NONE)
        LOG_ERROR("LR11x0 re-init failed %s%d", radioLibErr, res);
    return res == RADIOLIB_ERR_NONE;
}

template <typename T> bool LR11x0Interface<T>::reconfigure()
{
    // A readout between these calls would clear the flags they set up, or move the chip out from under them
    RadioSequence seq(this);
    RadioLibInterface::reconfigure();

#ifdef MESHTASTIC_RX_READOUT_TASK
    // A reconfigure standbys the chip and owns the re-arm that follows, so an RX the readout task armed at TX_DONE is
    // void from here. Left set, adoptReceiveArmedFromIsr() would report armed for an RX that no longer exists and, via
    // the base startReceive() it calls, clear rxOffline and chipRecoveryFailures for a chip that never took one -
    // zeroing the ladder and the rxOffline that periodicRadioMaintenance() gates its retry on.
    rearmState = REARM_NONE;
#endif

    // set mode to standby - a chip that lost its state to a reset/brownout can time out here (-707),
    // so don't let setStandby()'s assert fire before the recovery below gets a chance
    int16_t err = trySetStandby();
    if (err == RADIOLIB_ERR_NONE)
        err = programModemParams();

    if (err != RADIOLIB_ERR_NONE) {
        // A chip that fails standby or rejects parameter programming (typically WRONG_MODEM, -20) has
        // lost its runtime configuration - packet type included - to a chip-internal reset or brownout.
        // Recover in place: begin() hardware-resets the chip and restores the LoRa packet type. Crashing
        // here instead would reboot before MeshService persists the config change that triggered us.
        RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
        LOG_ERROR("LR11x0 rejected modem params, chip state lost? Full re-init");
        if (!reinitChip() || (err = programModemParams()) != RADIOLIB_ERR_NONE) {
            LOG_ERROR("LR11x0 unrecoverable %s%d, radio down until reboot", radioLibErr, err);
            return false;
        }
        LOG_INFO("LR11x0 recovered after re-init");
    }

    startReceive(); // restart receiving

    return true;
}

template <typename T> void LR11x0Interface<T>::clearRadioIsr()
{
    lora.clearIrqAction();
}

template <typename T> int16_t LR11x0Interface<T>::trySetStandby()
{
    // Handle any pending interrupts before we force standby, but not a TX whose backoff timer is pending: it would start
    // here, before its delay is up, and the standby below would cut it off with its payload still in the radio
    checkNotificationExcept(TRANSMIT_DELAY_COMPLETED);

    int16_t err = lora.standby();

    if (err != RADIOLIB_ERR_NONE) {
        LOG_DEBUG_RADIO("LR11x0 standby failed, err %d", err);
    }

    isReceiving = false; // If we were receiving, not any more
    rxArmedContinuous = false;
    dualSync.cancel();
    dualSyncRestoreFailed = false;
    activeReceiveStart = 0;
    disableInterrupt();
    completeSending(); // If we were sending, not anymore
    RadioLibInterface::setStandby();
    return err;
}

template <typename T> void LR11x0Interface<T>::setStandby()
{
    int16_t err = trySetStandby();
    assert(err == RADIOLIB_ERR_NONE);
}

/**
 * Add SNR data to received messages
 */
template <typename T> void LR11x0Interface<T>::addReceiveMetadata(meshtastic_MeshPacket *mp)
{
    // LOG_DEBUG("PacketStatus %x", lora.getPacketStatus());
    // Nexus FSK: no chirp SNR in GFSK — RSSI-based pseudo-SNR (Jenny ruling 2026-10-14).
    if (meshtastic::nexusModule && meshtastic::nexusModule->altModem.mode != 0) {
        mp->rx_snr = meshtastic::NexusModule::altPseudoSnr(lora.getRSSI());
    } else {
        mp->rx_snr = lora.getSNR();
    }
    mp->rx_rssi = lround(lora.getRSSI());
    mp->has_rx_rssi = true; // rx_rssi has explicit presence - a genuine reading must be marked present to survive encoding
    // Nexus port (Nexus-28001, 2026-08-16): see SX126xInterface.cpp for rationale.
    mp->rx_frequency_error = lora.getFrequencyError();
    LOG_DEBUG_RADIO("Corrected frequency offset: %f", mp->rx_frequency_error);

    // Nexus port (Nexus-28001, 2026-08-16): see SX126xInterface.cpp for CR rationale.
    {
        uint8_t rxCR = 0;
        bool hasCRC = true;
        if (lora.getLoRaRxHeaderInfo(&rxCR, &hasCRC) == RADIOLIB_ERR_NONE) {
            mp->rx_coding_rate = rxCR;
        }
    }
}

template <typename T> LrDualSync::Config LR11x0Interface<T>::computeDualSyncConfig() const
{
#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
    const bool hybridOn = meshCoreHybridSync && dualSyncSupportedByHost();
    return LrDualSync::computeConfig(hybridOn, altModemActive(), syncWord, meshCoreSyncWord, preambleLength, sf,
                                     LrDualSync::bwKhzToHz(bw));
#else
    return {};
#endif
}

template <typename T> uint32_t LR11x0Interface<T>::rxIrqMask() const
{
    return RADIOLIB_IRQ_RX_DEFAULT_MASK | (dualSync.isEnabled() ? (1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED) : 0UL);
}

template <typename T> LrDualSync::IrqFlags LR11x0Interface<T>::readDualSyncIrqFlags()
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
    // A stale HEADER_ERR can also stay latched beside a fresh HEADER_VALID on LR11x0.
    return {preamble, headerValid, rxDone || crcErr || timeout || (headerErr && !headerValid && !staleHeaderErr)};
}

template <typename T> int16_t LR11x0Interface<T>::writeDualSyncWord(uint8_t word)
{
    const int16_t err = checkedTxCommand(lora.setSyncWord(word));
    if (err != RADIOLIB_ERR_NONE)
        LOG_ERROR("LR11x0 dual sync setSyncWord 0x%02x %s%d", word, radioLibErr, err);
    return err;
}

template <typename T> void LR11x0Interface<T>::failDualSyncWrite()
{
    dualSyncRestoreFailed = true;
    rxArmedContinuous = false;
    rxOffline = true;
    // One protocol is deaf until RX restarts: do it now, not at the next maintenance tick
    notifyReadout();
}

template <typename T> uint32_t LR11x0Interface<T>::dualSyncWaitUs() const
{
    if (!rxArmedContinuous || !dualSync.isActive() || dualSync.isRestorePending())
        return UINT32_MAX;
    return dualSync.remainingUs(dualSyncNowUs());
}

template <typename T> void LR11x0Interface<T>::handleDualSyncIrqLocked()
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

template <typename T> void LR11x0Interface<T>::onDualSyncRxEndedLocked()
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

template <typename T> void LR11x0Interface<T>::serviceDualSyncLocked()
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
template <typename T> int16_t LR11x0Interface<T>::setRxSyncWord()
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
        LOG_ERROR("LR11x0 setSyncWord 0x%02x %s%d", word, radioLibErr, err);
    return err;
}

template <typename T> int16_t LR11x0Interface<T>::configHardwareForSend()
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
            LOG_ERROR("LR11x0 setSyncWord 0x%02x %s%d", txWord, radioLibErr, err);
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

// For power draw measurements, helpful to force radio to stay sleeping
// #define SLEEP_ONLY

/** RX-side radio config: the hybrid sync word and our preamble. A TX (Meshtastic or a raw MeshCore frame) leaves the
 * chip on its own sync word and preamble, so every RX arm goes through here, including the readout task's re-arm. */
template <typename T> int16_t LR11x0Interface<T>::applyReceiveConfig()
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

template <typename T> void LR11x0Interface<T>::startReceive()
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
                lora.startReceive(RADIOLIB_LR11X0_RX_TIMEOUT_INF, MESHTASTIC_RADIOLIB_IRQ_RX_FLAGS, rxIrqMask(), 0));
    }

    if (err != RADIOLIB_ERR_NONE) {
        LOG_ERROR("StartReceive error: %d", err);
        if (maybeRecoverChipStateLoss()) {
            dualSync.configure(computeDualSyncConfig());
            dualSyncRestoreFailed = false;
            err = applyReceiveConfig();
            if (err == RADIOLIB_ERR_NONE)
                err = checkedTxCommand(
                    lora.startReceive(RADIOLIB_LR11X0_RX_TIMEOUT_INF, MESHTASTIC_RADIOLIB_IRQ_RX_FLAGS, rxIrqMask(), 0));
        }
    }

    if (err != RADIOLIB_ERR_NONE) {
        // No assert: leave RX off rather than reboot; periodicRadioMaintenance() re-arms it, throttled
        LOG_ERROR("LR11x0 RX offline %s%d", radioLibErr, err);
        dualSync.cancel();
        rxArmedContinuous = false;
        rxOffline = true;
        return;
    }

    RadioLibInterface::startReceive();
    rxArmedContinuous = true; // RADIOLIB_LR11X0_RX_TIMEOUT_INF: continuous

    // Must be done AFTER, starting transmit, because startTransmit clears (possibly stale) interrupt pending register bits
    enableInterrupt(isrRxLevel0);
    checkRxDoneIrqFlag();
#endif
}

template <typename T> uint8_t LR11x0Interface<T>::readChipMode()
{
    // GetStatus is protected in RadioLib, so read it the way LRxxxx::getStatus() does: any NOP transfer returns stat1,
    // stat2 and the IRQ word. SPItransferStream() drops the status width (8 bits on LR11x0) from the front of what it
    // returns, so stat2 lands in buff[0]. FS is the chip on its way to TX or RX: look again for up to 1 ms.
    const uint8_t skipped = module.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_STATUS] / 8;
    if (skipped > 1)
        return 0xFF;
    uint8_t buff[6] = {0};
    uint8_t mode = 0xFF;
    for (int tries = 0; tries < 10; tries++) {
        if (module.SPItransferStream(NULL, 0, false, NULL, buff, sizeof(buff), true) != RADIOLIB_ERR_NONE)
            return 0xFF;
        mode = buff[1 - skipped] & 0x0E;
        if (mode != RADIOLIB_LR11X0_STAT_2_MODE_FS)
            break;
        delayMicroseconds(100);
    }
    return mode;
}

template <typename T> bool LR11x0Interface<T>::resumeRunningReceive()
{
    // Continuous RX survives RX_DONE and CRC or header errors: the chip is still listening. A restart is a standby and
    // the whole RX setup again, deaf throughout, so pick the RX back up instead.
    if (!rxArmedContinuous || dualSyncRestoreFailed)
        return false;
    // Only a chip that reports RX is resumed: one that left it unseen (a chip reset, or RX not surviving the frame) would
    // otherwise stay deaf with nothing left to re-arm it. The restart also runs the chip-state recovery.
    const uint8_t mode = readChipMode();
    if (mode != RADIOLIB_LR11X0_STAT_2_MODE_RX) {
        LOG_WARN("LR11x0 RX not running after a frame (stat2 mode 0x%02x), restarting it", mode);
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
template <typename T> bool INTERRUPT_ATTR LR11x0Interface<T>::rearmReceiveFromIsr()
{
    // The interrupt cannot call RadioLib, so the readout task, above the main loop, re-arms as soon as it returns.
    rearmState = REARM_PENDING;
    if (requestRearmFromIsr())
        return true;
    rearmState = REARM_NONE;
    return false;
}

template <typename T> void LR11x0Interface<T>::rearmReceiveFromTask()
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
            checkedTxCommand(lora.startReceive(RADIOLIB_LR11X0_RX_TIMEOUT_INF, MESHTASTIC_RADIOLIB_IRQ_RX_FLAGS, rxIrqMask(), 0));
    rearmErr = err;
    if (err != RADIOLIB_ERR_NONE) {
        dualSync.cancel();
        rearmState = REARM_FAILED;
        return;
    }
    rearmState = REARM_ARMED;
    rxArmedContinuous = true; // so a frame the task reads before the thread adopts sees continuous RX armed
    // The TX_DONE interrupt detached the radio's interrupt. Attach the RX one now, so a frame that ends before the radio
    // thread runs wakes this task to read it, rather than waiting in the chip for the next frame to overwrite it.
    rxArmedBeforeTxDone = true;
    enableInterrupt(isrRxLevel0);
}

template <typename T> bool LR11x0Interface<T>::adoptReceiveArmedFromIsr()
{
    // Called inside the post-TX sequence, so the task cannot be mid re-arm: it has either finished or not started, and
    // clearing the state here stops it starting.
    const uint8_t state = rearmState;
    rearmState = REARM_NONE;
    rxArmedBeforeTxDone = false; // this is the TX_DONE; frames the task read meanwhile were delivered ahead of it
    if (state == REARM_FAILED)
        LOG_WARN("LR11x0 RX re-arm at TX_DONE failed %s%d, restarting RX", radioLibErr, rearmErr);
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

template <typename T> bool LR11x0Interface<T>::startReceiveAfterCad(RadioLibTime_t timeoutUsec)
{
    // SetRx counts its timeout in 32.768 kHz RTC steps, in 24 bits; all ones would mean continuous.
    const uint64_t steps = (uint64_t)timeoutUsec * 32768 / 1000000;
    const int16_t err =
        lora.startReceive((uint32_t)std::min<uint64_t>(steps, RADIOLIB_LR11X0_RX_TIMEOUT_INF - 1),
                          MESHTASTIC_RADIOLIB_IRQ_RX_FLAGS, RADIOLIB_IRQ_RX_DEFAULT_MASK | cadHandoffRxErrorIrqs, 0);
    if (err == RADIOLIB_ERR_NONE)
        return true;
    LOG_WARN("LR11x0 RX after a MeshCore CAD failed %s%d", radioLibErr, err);
    noteCadScanFailed();
    return false;
}

/** Is the channel currently active? */
template <typename T> bool LR11x0Interface<T>::isChannelActive()
{
    // check if we can detect a LoRa preamble on the current channel.
    // symNum is SetCadParams SymbolNum - a plain count - so take it straight from getCadSymbolCount(),
    // which follows the band (8 on 2.4 GHz, as SX1280 scans) and is what sizes the CW slot.
    const uint8_t symNum = getCadSymbolCount();
    // detPeak: Semtech SWSD003 lr11xx/apps/cad/main_cad.c optimized_parameters[symbols][BW][SF5..SF12],
    // its measured best CAD detection rates. RadioLib's  default is this table's [2 symbols][BW250] row.
    // 50 = SWSD003's CAD_DETECT_PEAK fallback, used where it has no measured value.
    static constexpr uint8_t CAD_DET_PEAK[4][4][8] = {
        // Each block is one symbol count. Within a block the 4 rows are BW 62.5 / 125 / 250 / 500 kHz,
        // and the 8 columns are SF5..SF12.
        // 2 symbols:
        {{39, 45, 47, 53, 59, 61, 64, 63},
         {44, 51, 49, 55, 56, 60, 62, 68},
         {48, 48, 50, 55, 55, 59, 61, 65},
         {76, 80, 71, 77, 69, 50, 50, 50}}, // SF10-12: SWSD003 has no measurement, 50 is its fallback
        // 4 symbols:
        {{43, 45, 45, 50, 53, 57, 59, 63},
         {44, 46, 49, 53, 53, 55, 57, 62},
         {45, 47, 47, 51, 51, 56, 59, 62},
         {58, 66, 58, 65, 62, 55, 60, 57}},
        // 8 symbols:
        {{43, 44, 46, 48, 51, 53, 56, 59},
         {45, 43, 44, 50, 52, 55, 56, 61},
         {42, 44, 45, 48, 50, 53, 55, 60},
         {49, 52, 50, 59, 56, 57, 57, 60}},
        // 16 symbols:
        {{41, 44, 43, 46, 49, 52, 54, 60},
         {42, 42, 43, 48, 49, 53, 55, 59},
         {41, 42, 43, 48, 48, 53, 54, 58},
         {44, 47, 45, 53, 52, 53, 57, 62}}};
    // SWSD003 characterises symbol counts 2/4/8/16 against the sub-GHz LoRa modem's four bandwidths.
    // Use exact matches to avoid mixing widelora (406.25/812.5/1625 kHz)
    // Anything unmatched uses RadioLib default.
    // Whole sub-GHz set today; a narrower BW or a symbol count outside 2/4/8/16 needs a row adding.
    static constexpr float TABLE_BW_KHZ[4] = {62.5f, 125.0f, 250.0f, 500.0f};
    const int symIdx = symNum == 2 ? 0 : symNum == 4 ? 1 : symNum == 8 ? 2 : symNum == 16 ? 3 : -1;
    int bwIdx = -1;
    for (int i = 0; i < 4; i++) {
        if (bw > TABLE_BW_KHZ[i] - 1.0f && bw < TABLE_BW_KHZ[i] + 1.0f)
            bwIdx = i;
    }
    const uint8_t detPeak = (symIdx < 0 || bwIdx < 0) ? (uint8_t)RADIOLIB_LR11X0_CAD_PARAM_DEFAULT
                                                      : CAD_DET_PEAK[symIdx][bwIdx][(sf >= 5 && sf <= 12) ? sf - 5 : 6];
    // Keep preamble/header off the pin - they would fire the ISR mid-frame. Same set the normal RX path
    // already programs (stageMode sends irqFlags & irqMask), so isActivelyReceiving() sees no change.
    const uint32_t cadIrqFlags = RADIOLIB_IRQ_CAD_DEFAULT_FLAGS | (1UL << RADIOLIB_IRQ_RX_DONE) | (1UL << RADIOLIB_IRQ_TIMEOUT) |
                                 (1UL << RADIOLIB_IRQ_CRC_ERR) | (1UL << RADIOLIB_IRQ_HEADER_ERR);
    // UM Table 8-8: the timeout bounds the RX that follows a detection, so use one max-length airtime.
    // RadioLib scales it by 30.52 us against a real 31.25, landing ~2% long - not worth pre-compensating.
    const RadioLibTime_t cadRxTimeoutUsec =
        (RadioLibTime_t)getPacketTime(meshtastic_Constants_DATA_PAYLOAD_LEN + sizeof(PacketHeader), false) * 1000;
    // MeshCore's scans arm their RX by hand: the one the chip's CAD exit starts was measured deaf (ZephCore LLD 04 §13).
    const bool armRxByHand = cadScanIsMeshCore();
    // Dual RX needs the preamble interrupt, which a CAD handoff lacks: go back to standby and re-arm it instead.
    const bool handOffToRx = !dualSync.isEnabled() || cadScanIsProbe();
    ChannelScanConfig_t cfg = {
        .cad = {.symNum = symNum,
                .detPeak = cadDetPeakOr(detPeak),
                // PARAM_DEFAULT lands on 10 in RadioLib, which is SWSD003's CAD_DETECT_MIN
                .detMin = RADIOLIB_LR11X0_CAD_PARAM_DEFAULT,
                .exitMode = (uint8_t)(armRxByHand || !handOffToRx ? RADIOLIB_LR11X0_CAD_EXIT_MODE_STBY_RC
                                                                : RADIOLIB_LR11X0_CAD_EXIT_MODE_RX),
                .timeout = cadRxTimeoutUsec,
                .irqFlags = cadIrqFlags,
                .irqMask = cadIrqFlags}}; // ignored: startChannelScan() sends irqFlags twice
    // Nexus FSK: GFSK has no LoRa CAD — RSSI energy sniff instead (Jenny ruling
    // 2026-10-14): an active FSK carrier sits well above -100 dBm.
    // MUST sample instantaneous RSSI while still in continuous RX mode: entering standby
    // drops getRSSI to the standby floor and makes channel activity detection blind.
    if (meshtastic::nexusModule && meshtastic::nexusModule->altModem.mode != 0) {
        float rssi = rssiAtAntenna(lround(lora.getRSSI(false, true))); // instantaneous, referred to the antenna like the noise floor
        float threshold = max(altSensitivityDbm(), (float)getNoiseFloor()) + 10.0f;
        LOG_TRACE("LR11x0 alt-modem channel sniff RSSI=%.1f dBm (busy above %.1f)", rssi, threshold);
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
            // The chip is in RX, or about to be put there. Drop the latched CAD verdict so the pin releases and the coming
            // RX_DONE is a clean edge.
            lora.clearIrqFlags(RADIOLIB_LR11X0_IRQ_CAD_DONE | RADIOLIB_LR11X0_IRQ_CAD_DETECTED);
            if (!handOffToRx)
                return true; // the caller's rearmReceive() starts the dual RX again
            if (armRxByHand && !startReceiveAfterCad(cadRxTimeoutUsec))
                return false;
            noteCadHandoffToRx(); // nothing below arms the radio; the caller's rearmReceive() adopts it
            return true;
        }
        if (result != RADIOLIB_CHANNEL_FREE) {
            LOG_WARN("LR11x0 channel scan failed %s%d, reported clear", radioLibErr, result);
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
template <typename T> bool LR11x0Interface<T>::isActivelyReceiving()
{
    // The IRQ status will be cleared when we start our read operation. Check if we've started a header, but haven't yet
    // received and handled the interrupt for reading the packet/handling errors.
    // Nexus FSK: the shared sync/header bit also covers GFSK sync-word detection, so the
    // LoRa flags stay valid in alt mode — but the stale-latch hazard (bench 2026-10-17,
    // same as SX126x FSK) applies there: clear false-detection latches.
    if (meshtastic::nexusModule && meshtastic::nexusModule->altModem.mode != 0) {
        const uint16_t irq = lora.getIrqStatus();
        const uint16_t latch = RADIOLIB_LR11X0_IRQ_SYNC_WORD_HEADER_VALID | RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED;
        const bool detected = receiveDetected(irq, RADIOLIB_LR11X0_IRQ_SYNC_WORD_HEADER_VALID,
                                              RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED);
        if (!detected && (irq & latch)) {
            lora.clearIrqFlags(latch);
            LOG_TRACE("LR11x0 alt-modem stale RX latch cleared (irq=0x%04X)", (unsigned)irq);
        }
        return detected;
    }
    if (dualSync.isActive())
        return true;
    const uint32_t irq = lora.getIrqStatus();
    if (wakeForLatchedPreamble(irq & RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED))
        return true;
    return receiveDetected(irq, RADIOLIB_LR11X0_IRQ_SYNC_WORD_HEADER_VALID, RADIOLIB_LR11X0_IRQ_PREAMBLE_DETECTED);
}

#ifdef LR11X0_AGC_RESET
template <typename T> bool LR11x0Interface<T>::resetAGC()
{
    // Safety: don't reset mid-packet
    if (isSending() || (isReceiving && isActivelyReceiving()))
        return false;

    LOG_DEBUG_RADIO("LR11x0 AGC reset: warm sleep + Calibrate(0x3F)");
    rxArmedContinuous = false; // the warm sleep below stops RX
    dualSync.cancel();

    // 1. Warm sleep - powers down the analog frontend, resetting AGC state
    lora.sleep(true, 0);

    // 2. Wake to RC standby for stable calibration
    lora.standby(RADIOLIB_LR11X0_STANDBY_RC, true);

    // 3. Calibrate all blocks (PLL, ADC, image, RC oscillators)
    //    calibrate() is protected on LR11x0, so use raw SPI (same as internal implementation)
    uint8_t calData = RADIOLIB_LR11X0_CALIBRATE_ALL;
    module.SPIwriteStream(RADIOLIB_LR11X0_CMD_CALIBRATE, &calData, 1, true, true);

    // 4. Re-calibrate image rejection for actual operating frequency
    //    Calibrate(0x3F) defaults to 902-928 MHz which is wrong for other regions.
    lora.calibrateImageRejection(getFreq() - 4.0f, getFreq() + 4.0f);

    // 5. Re-apply RX boosted gain mode
    lora.setRxBoostedGainMode(config.lora.sx126x_rx_boosted_gain);

    // 6. Resume receiving
    startReceive();
    return true;
}
#endif

template <typename T> uint8_t LR11x0Interface<T>::readChipState()
{
    // Busy pin first: same wedged-chip protection as the SX126x path.
    if (module.getGpio() != RADIOLIB_NC && module.hal->digitalRead(module.getGpio()))
        return CHIP_BUSY;

    // LRxxxx::getStatus() is protected in RadioLib and Stat1 only reliably carries
    // command status - no datasheet-confirmed mode bits decoded here. Software view:
    // RX armed -> RX; otherwise UNK rather than guess the datasheet.
    if (isReceiving)
        return CHIP_RX;
    return CHIP_UNK;
}

template <typename T> bool LR11x0Interface<T>::sleep()
{
    // \todo Display actual typename of the adapter, not just `LR11x0`
    LOG_DEBUG_RADIO("LR11x0 entering sleep mode");
    rxArmedContinuous = false;
    dualSync.cancel();
    // trySetStandby() and the sleep command below are one sequence: a readout landing between them talks to a chip
    // that is on its way down, and the standby would be undone by the arm a readout's caller can follow it with.
    RadioSequence seq(this);
    (void)trySetStandby(); // Stop any pending operations - the chip is being put to sleep, a failure must not crash

    // turn off TCXO if it was powered
    lora.setTCXO(0);

    // put chipset into sleep mode. Interrupts are not necessarily detached here - disable() and NodeDB's
    // config-reload park both reach this with the ISR still attached - so the lock above is what keeps
    // the readout task out of it rather than the absence of interrupts.
    bool keepConfig = false;
    lora.sleep(keepConfig, 0); // Note: we do not keep the config, full reinit will be needed

#ifdef LR11X0_POWER_EN
    digitalWrite(LR11X0_POWER_EN, LOW);
#endif

    return true;
}

template <typename T> int16_t LR11x0Interface<T>::getCurrentRSSI()
{
#ifdef ARCH_PORTDUINO_WASM
    float rssi = lora.getRSSI(); // installed RadioLib's LR11x0 getRSSI() is 0-arg
#else
    float rssi = lora.getRSSI(false, true);
#endif
    return (int16_t)round(rssi);
}

/// Approximate LR11x0 sensitivity (Semtech datasheet) of the active GFSK setting
template <typename T> float LR11x0Interface<T>::altSensitivityDbm()
{
    const auto &m = meshtastic::nexusModule->altModem;
    if (getFreq() > 1000.0f) {
        return m.brKbps >= 2000 ? -85.0f : m.brKbps >= 1000 ? -89.0f : m.brKbps >= 500 ? -92.0f : -95.0f;
    }
    return m.brKbps >= 250 ? -99.0f : m.brKbps >= 150 ? -103.0f : m.brKbps >= 50 ? -108.0f : m.brKbps >= 10 ? -114.0f : -118.0f;
}

#endif
