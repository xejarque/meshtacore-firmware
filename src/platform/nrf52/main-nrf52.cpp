#include "UptimeClock.h"
#include "configuration.h"
#include "memGet.h"
#include "mesh/Throttle.h"
#include <Adafruit_TinyUSB.h>
#include <Adafruit_nRFCrypto.h>
#include <InternalFileSystem.h>
#include <SPI.h>
#include <Wire.h>

#define APP_WATCHDOG_SECS 90
#define NRFX_WDT_ENABLED 1
#define NRFX_WDT0_ENABLED 1
#define NRFX_WDT_CONFIG_NO_IRQ 1
#include "nrfx_power.h"
#include <assert.h>
#include <ble_gap.h>
#include <memory.h>
#include <nrf_sdm.h>
#include <nrfx_wdt.c>
#include <nrfx_wdt.h>
#include <stdio.h>
// #include <Adafruit_USBD_Device.h>
#include "FSCommon.h"
#include "HardwareRNG.h"
#include "NodeDB.h"
#include "Power.h"
#include "PowerMon.h"
#include "error.h"
#include "main.h"
#include "meshUtils.h"
#include <power/PowerHAL.h>

#include "Nrf52SaadcLock.h"
#include "SPILock.h"
#include "concurrency/LockGuard.h"
#include "flash/flash_nrf5x.h"
#include <hal/nrf_lpcomp.h>

#ifdef BQ25703A_ADDR
#include "BQ25713.h"
#endif

// WARNING! THRESHOLD + HYSTERESIS should be less than regulated VDD voltage - which depends on board
// and is 3.0 or 3.3V. Also VDD likes to read values like 2.9999 so make sure you account for that
// otherwise board will not boot at all. Before you modify this part - please triple read NRF52840 power design
// section in datasheet and you understand how REG0 and REG1 regulators work together.
#ifndef SAFE_VDD_VOLTAGE_THRESHOLD
#define SAFE_VDD_VOLTAGE_THRESHOLD 2.7
#endif

// hysteresis value
#ifndef SAFE_VDD_VOLTAGE_THRESHOLD_HYST
#define SAFE_VDD_VOLTAGE_THRESHOLD_HYST 0.2
#endif

uint16_t getVDDVoltage();

// Weak empty variant shutdown prep function.
// May be redefined by variant files.
// noinline: same reason as variant_enableBatteryLpcompWake() below -- weak default and call
// site are in this file, so LTO would inline the empty body and drop the variant's override.
__attribute__((noinline)) void variant_shutdown() __attribute__((weak));
__attribute__((noinline)) void variant_shutdown() {}

// Optional variant hook called each nrf52Loop(); e.g. for low-VDD System OFF.
__attribute__((noinline)) void variant_nrf52LoopHook(void) __attribute__((weak));
__attribute__((noinline)) void variant_nrf52LoopHook(void) {}

// Return false to skip LPCOMP wake when entering System OFF (e.g. user CLI shutdown).
// noinline: weak default and call site are in this file; without it GCC may inline the
// weak body and never link the strong override from variant.cpp.
__attribute__((noinline)) bool variant_enableBatteryLpcompWake() __attribute__((weak));
__attribute__((noinline)) bool variant_enableBatteryLpcompWake()
{
    return true;
}

static nrfx_wdt_t nrfx_wdt = NRFX_WDT_INSTANCE(0);
static nrfx_wdt_channel_id nrfx_wdt_channel_id_nrf52_main;

// This is a public global so that the debugger can set it to false automatically from our gdbinit
// @phaseloop comment: most part of codebase, including filesystem flash driver depend on softdevice
// methods so disabling it may actually crash thing. Proceed with caution.

bool useSoftDevice = true; // Set to false for easier debugging

static inline void debugger_break(void)
{
    __asm volatile("bkpt #0x01\n\t"
                   "mov pc, lr\n\t");
}

// PowerHAL NRF52 specific function implementations
bool powerHAL_isVBUSConnected()
{
    return NRF_POWER->USBREGSTATUS & POWER_USBREGSTATUS_VBUSDETECT_Msk;
}

bool powerHAL_isPowerLevelSafe()
{
    static bool powerLevelSafe = true;

#ifdef SAFE_VDD_VOLTAGE_THRESHOLD_MV
    uint16_t threshold = SAFE_VDD_VOLTAGE_THRESHOLD_MV;
#else
    uint16_t threshold = (uint16_t)(SAFE_VDD_VOLTAGE_THRESHOLD * 1000.0f + 0.5f); // convert V to mV
#endif
#ifdef SAFE_VDD_VOLTAGE_THRESHOLD_HYST_MV
    uint16_t hysteresis = SAFE_VDD_VOLTAGE_THRESHOLD_HYST_MV;
#else
    uint16_t hysteresis = (uint16_t)(SAFE_VDD_VOLTAGE_THRESHOLD_HYST * 1000.0f + 0.5f);
#endif

    if (powerLevelSafe) {
        if (getVDDVoltage() < threshold) {
            powerLevelSafe = false;
        }
    } else {
        // power level is only safe again when it raises above threshold + hysteresis
        if (getVDDVoltage() >= (threshold + hysteresis)) {
            powerLevelSafe = true;
        }
    }

    return powerLevelSafe;
}

void powerHAL_platformInit()
{

    // Enable POF power failure comparator. It will prevent writing to NVMC flash when supply voltage is too low.
    // Set to some low value as last resort - powerHAL_isPowerLevelSafe uses different method and should manage proper node
    // behaviour on its own.

    // POFWARN is pretty useless for node power management because it triggers only once and clearing this event will not
    // re-trigger it again until voltage rises to safe level and drops again. So we will use SAADC routed to VDD to read safely
    // voltage.

    // @phaseloop: I disable POFCON for now because it seems to be unreliable or buggy. Even when set at 2.0V it
    // triggers below 2.8V and corrupts data when pairing bluetooth - because it prevents filesystem writes and
    // adafruit BLE library triggers lfs_assert which reboots node and formats filesystem.
    // I did experiments with bench power supply and no matter what is set to POFCON, it always triggers right below
    // 2.8V. I compared raw registry values with datasheet.

    NRF_POWER->POFCON =
        ((POWER_POFCON_THRESHOLD_V22 << POWER_POFCON_THRESHOLD_Pos) | (POWER_POFCON_POF_Enabled << POWER_POFCON_POF_Pos));

    // remember to always match VBAT_AR_INTERNAL with AREF_VALUE in variant definition file
#ifdef VBAT_AR_INTERNAL
    analogReference(VBAT_AR_INTERNAL);
#else
    analogReference(AR_INTERNAL); // 3.6V
#endif
}

// get VDD voltage (in millivolts)
uint16_t getVDDVoltage()
{
    concurrency::LockGuard guard(concurrency::nrf52SaadcLock);

    // Match battery read resolution; SAADC is shared with AnalogBatteryLevel in Power.cpp.
    analogReadResolution(BATTERY_SENSE_RESOLUTION_BITS);

    // VDD range on NRF52840 is 1.8-3.3V so we need to remap analog reference to 3.6V
    analogReference(AR_INTERNAL);

    uint16_t vddADCRead = analogReadVDD();
    float voltage = ((1000 * 3.6) / pow(2, BATTERY_SENSE_RESOLUTION_BITS)) * vddADCRead;

// restore default battery reading reference
#ifdef VBAT_AR_INTERNAL
    analogReference(VBAT_AR_INTERNAL);
#endif

    return voltage;
}

bool loopCanSleep()
{
    // turn off sleep only while connected via USB
    // return true;
    return !Serial; // the bool operator on the nrf52 serial class returns true if connected to a PC currently
    // return !(TinyUSBDevice.mounted() && !TinyUSBDevice.suspended());
}

void nrf52NoteAssertReset(); // reset log, defined further down

// TinyUSB's flush only queues the next USB packet, so a reset straight after it drops the rest of the CDC FIFO.
// Wait, bounded, for the FIFO to drain. Skipped where the USB task can't run (ISR, scheduler stopped).
static void drainConsoleBeforeReset()
{
    Serial.flush();
#ifdef USE_TINYUSB
    // wio-sdk-wm1110 unflags USE_TINYUSB for its CH340, so the tud_cdc API is absent there.
    if (__get_IPSR() != 0 || xTaskGetSchedulerState() != taskSCHEDULER_RUNNING || !tud_cdc_connected())
        return;
    for (uint32_t waitedMs = 0; waitedMs < 250 && tud_cdc_write_available() < CFG_TUD_CDC_TX_BUFSIZE; waitedMs++) {
        tud_cdc_write_flush();
        delay(1);
    }
    // An empty FIFO means the last packet reached the endpoint buffer, not the host; it's collected on the next 1 ms frame
    delay(20);
#endif
}

// What file:line can't say: the task that asserted (the log's [thread] tag is the last OSThread to run), how close
// its stack came to overflowing, and whether the heap was exhausted, fragmented or corrupt.
static void logAssertContext()
{
    if (__get_IPSR() != 0) {
        LOG_ERROR("assert context: exception %lu", (unsigned long)__get_IPSR());
        return;
    }
    if (xTaskGetSchedulerState() != taskSCHEDULER_RUNNING)
        return;
    const char *task = pcTaskGetName(NULL);
    const unsigned stackFree = uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
    // mallinfo() behind getFreeHeap() walks the same list unchecked, so only call it once the list checks out
    if (!memGet.heapLooksIntact()) {
        LOG_ERROR("assert context: task %s, stack free %u B, heap free list corrupt", task, stackFree);
        return;
    }
    LOG_ERROR("assert context: task %s, stack free %u B, heap free %u, largest block %u", task, stackFree, memGet.getFreeHeap(),
              memGet.getMaxAllocHeap());
}

// handle standard gcc assert failures
void __attribute__((noreturn)) __assert_func(const char *file, int line, const char *func, const char *failedexpr)
{
    // An assert raised while logging this one (an allocation failing inside the log) resets rather than recursing;
    // the drain neither logs nor allocates, so the lines already written still reach the host
    static bool asserting = false;
    if (asserting) {
        drainConsoleBeforeReset();
        NVIC_SystemReset();
    }
    asserting = true;
    LOG_ERROR("assert failed %s: %d, %s, test=%s", file, line, func, failedexpr);
    nrf52NoteAssertReset();
    logAssertContext();
    drainConsoleBeforeReset();
    // debugger_break(); FIXME doesn't work, possibly for segger
    // Reboot cpu
    NVIC_SystemReset();
}

// Bluefruit LESC pairing only uses secp256r1. Replacing the cc310 lookup keeps the parameter
// tables of its ten other curves (~7.4 KB) from being linked through ecDomainsFuncP.
extern "C" const CRYS_ECPKI_Domain_t *SaSi_ECPKI_GetSecp256r1DomainP(void);
extern "C" const CRYS_ECPKI_Domain_t *CRYS_ECPKI_GetEcDomain(CRYS_ECPKI_DomainID_t domainId)
{
    return domainId == CRYS_ECPKI_DomainID_secp256r1 ? SaSi_ECPKI_GetSecp256r1DomainP() : nullptr;
}

void getMacAddr(uint8_t *dmac)
{
    const uint8_t *src = (const uint8_t *)NRF_FICR->DEVICEADDR;
    dmac[5] = src[0];
    dmac[4] = src[1];
    dmac[3] = src[2];
    dmac[2] = src[3];
    dmac[1] = src[4];
    dmac[0] = src[5] | 0xc0; // MSB high two bits get set elsewhere in the bluetooth stack
}

bool getBluetoothAddr(uint8_t *addr)
{
    uint8_t sdEnabled = 0;
    ble_gap_addr_t gapAddr;
    if (sd_softdevice_is_enabled(&sdEnabled) == NRF_SUCCESS && sdEnabled && sd_ble_gap_addr_get(&gapAddr) == NRF_SUCCESS) {
        for (size_t i = 0; i < BLE_GAP_ADDR_LEN; i++)
            addr[i] = gapAddr.addr[BLE_GAP_ADDR_LEN - 1 - i]; // the SoftDevice stores it least significant byte first
        return true;
    }
    // SoftDevice not running: it would advertise on its default identity address, the FICR one getMacAddr() reads.
    getMacAddr(addr);
    return true;
}

bool getDeviceId(uint8_t *deviceId)
{
    // Nordic burns a FIPS-compliant random id into each chip at the factory. We concatenate
    // the device address to that random id to form the 16-byte hardware identifier.
    uint64_t device_id_start = ((uint64_t)NRF_FICR->DEVICEID[1] << 32) | NRF_FICR->DEVICEID[0];
    uint64_t device_id_end = ((uint64_t)NRF_FICR->DEVICEADDR[1] << 32) | NRF_FICR->DEVICEADDR[0];
    memcpy(deviceId, &device_id_start, sizeof(device_id_start));
    memcpy(deviceId + sizeof(device_id_start), &device_id_end, sizeof(device_id_end));
    return true;
}

#if !MESHTASTIC_EXCLUDE_BLUETOOTH
void setBluetoothEnable(bool enable)
{
    // For debugging use: don't use bluetooth
    if (!useSoftDevice) {
        if (enable)
            LOG_INFO("Disable NRF52 BLUETOOTH WHILE DEBUGGING");
        return;
    }

    // If user disabled bluetooth: init then disable advertising & reduce power
    // Workaround. Avoid issue where device hangs several days after boot..
    // Allegedly, no significant increase in power consumption
    if (!config.bluetooth.enabled) {
        static bool initialized = false;
        if (!initialized) {
            nrf52Bluetooth = new NRF52Bluetooth();
            nrf52Bluetooth->startDisabled();
            initialized = true;
        }
        return;
    }

    if (enable) {
        powerMon->setState(meshtastic_PowerMon_State_BT_On);

        // If not yet set-up
        if (!nrf52Bluetooth) {
            LOG_DEBUG("Init NRF52 Bluetooth");
            nrf52Bluetooth = new NRF52Bluetooth();
            nrf52Bluetooth->setup();
        }
        // Already setup, apparently
        else
            nrf52Bluetooth->resumeAdvertising();
    }
    // Disable (if previously set-up)
    else if (nrf52Bluetooth) {
        powerMon->clearState(meshtastic_PowerMon_State_BT_On);
        nrf52Bluetooth->shutdown();
    }
}
#else
#warning NRF52 "Bluetooth disable" workaround does not apply to builds with MESHTASTIC_EXCLUDE_BLUETOOTH
void setBluetoothEnable(bool enable) {}
#endif
/**
 * Override printf to use the SEGGER output library (note - this does not effect the printf method on the debug console)
 */
int printf(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    auto res = SEGGER_RTT_vprintf(0, fmt, &args);
    va_end(args);
    return res;
}

namespace
{
// Last boots, kept in RAM that a soft reset, watchdog or lockup leaves alone (a power loss clears it, which the
// magic detects). The GAT562 bootloader clears RESETREAS before the app starts, so the hardware cause is useless
// there: the log records what the PREVIOUS run said about itself instead. A run that was marked running and left no
// deliberate-reset note was killed from outside (watchdog, reset pin, lockup or a brownout that spared the RAM).
constexpr uint32_t RESET_LOG_MAGIC = 0x52534C48; // "RSLH"
constexpr uint8_t RESET_LOG_DEPTH = 6;
constexpr uint8_t RESET_FLAG_VBUS = 1 << 0;      // USB power present at that boot
constexpr uint8_t RESET_FLAG_FORMATTED = 1 << 1; // LittleFS was formatted at that boot
constexpr uint8_t RESET_FLAG_POFWARN = 1 << 2;   // the power-failure comparator had fired in the previous run

enum ResetOutcome : uint8_t {
    OUTCOME_COLD = 0,     // RAM lost: power was cut (switch, battery sag, plug glitch)
    OUTCOME_KILLED = 1,   // previous run was alive and left no note: watchdog, pin reset, lockup, brownout
    OUTCOME_REBOOT = 2,   // deliberate reboot (admin, CLI, button)
    OUTCOME_LFS = 3,      // lfs_assert
    OUTCOME_ASSERT = 4,   // gcc assert
};

struct ResetEntry {
    uint32_t resetreas; // what the bootloader left us; 0 when it clears the register
    uint32_t prevUptimeS;
    uint16_t vddMv;
    uint8_t outcome;
    uint8_t flags;
};
struct ResetLog {
    uint32_t magic;
    uint8_t count;
    uint8_t running; // 1 while this run is alive, set at boot
    uint8_t intent;  // ResetOutcome noted just before a deliberate reset
    uint8_t flags;   // flags to carry into the next entry (POFWARN)
    uint32_t aliveS; // uptime of this run, refreshed from the loop
    ResetEntry entries[RESET_LOG_DEPTH]; // newest first
};
__attribute__((section(".noinit"))) ResetLog resetLog;
bool formattedThisBoot = false;

void noteResetIntent(uint8_t outcome, uint8_t flags = 0)
{
    if (resetLog.magic != RESET_LOG_MAGIC)
        return;
    resetLog.intent = outcome;
    resetLog.flags |= flags;
}

void recordBoot(uint32_t resetreas, uint16_t vddMv, bool vbus)
{
    ResetEntry e = {};
    e.resetreas = resetreas;
    e.vddMv = vddMv;
    const bool valid = resetLog.magic == RESET_LOG_MAGIC && resetLog.count <= RESET_LOG_DEPTH;
    if (!valid) {
        memset(&resetLog, 0, sizeof(resetLog));
        resetLog.magic = RESET_LOG_MAGIC;
        e.outcome = OUTCOME_COLD;
    } else {
        e.outcome = resetLog.intent ? resetLog.intent : (resetLog.running ? OUTCOME_KILLED : OUTCOME_COLD);
        e.prevUptimeS = resetLog.aliveS;
        e.flags = resetLog.flags & RESET_FLAG_POFWARN;
    }
    if (vbus)
        e.flags |= RESET_FLAG_VBUS;
    if (formattedThisBoot)
        e.flags |= RESET_FLAG_FORMATTED;
    memmove(&resetLog.entries[1], &resetLog.entries[0], sizeof(ResetEntry) * (RESET_LOG_DEPTH - 1));
    resetLog.entries[0] = e;
    if (resetLog.count < RESET_LOG_DEPTH)
        resetLog.count++;
    resetLog.intent = 0;
    resetLog.flags = 0;
    resetLog.aliveS = 0;
    resetLog.running = 1;
}

const char *resetOutcomeName(const ResetEntry &e)
{
    if (e.resetreas & POWER_RESETREAS_RESETPIN_Msk)
        return "PIN";
    if (e.resetreas & POWER_RESETREAS_DOG_Msk)
        return "WDT";
    if (e.resetreas & POWER_RESETREAS_LOCKUP_Msk)
        return "LOCKUP";
    switch (e.outcome) {
    case OUTCOME_KILLED:
        return "KILLED";
    case OUTCOME_REBOOT:
        return "REBOOT";
    case OUTCOME_LFS:
        return "LFS";
    case OUTCOME_ASSERT:
        return "ASSERT";
    default:
        return "COLD";
    }
}
} // namespace

/// Called from the main loop: lets the next boot know how long this run lived.
void nrf52ResetLogHeartbeat()
{
    if (resetLog.magic == RESET_LOG_MAGIC)
        resetLog.aliveS = millis() / 1000;
}

void nrf52NoteAssertReset()
{
    noteResetIntent(OUTCOME_ASSERT);
}

/// A deliberate reboot (admin, CLI, button): the next boot reads it as REBOOT instead of KILLED.
void nrf52NoteDeliberateReboot()
{
    noteResetIntent(OUTCOME_REBOOT);
}

/// Newest first, one boot per line: "<how the previous run ended> after <s>s, <VDD>V[ USB][ FMT][ POF]".
void nrf52DescribeResetLog(char *out, size_t outLen)
{
    size_t used = 0;
    out[0] = '\0';
    for (uint8_t i = 0; i < resetLog.count && used < outLen; i++) {
        const ResetEntry &e = resetLog.entries[i];
        char after[16] = "";
        if (e.outcome != OUTCOME_COLD)
            snprintf(after, sizeof(after), " after %us", (unsigned)e.prevUptimeS);
        int n = snprintf(out + used, outLen - used, "%s%s%s %u.%02uV%s%s%s", i ? "\n" : "", resetOutcomeName(e), after,
                         (unsigned)(e.vddMv / 1000), (unsigned)((e.vddMv % 1000) / 10), (e.flags & RESET_FLAG_VBUS) ? " USB" : "",
                         (e.flags & RESET_FLAG_FORMATTED) ? " FMT" : "", (e.flags & RESET_FLAG_POFWARN) ? " POF" : "");
        if (n < 0 || (size_t)n >= outLen - used)
            break;
        used += n;
    }
}

namespace
{
constexpr uint8_t NRF52_MAGIC_LFS_IS_CORRUPT = 0xF5;
// preFSBegin() formatted: the node starts from defaults. The format time itself is kept by FSCommon.
static bool formatted_at_boot = false;

// Report the critical error from loop(), giving a chance for the screen to be initialized first.
inline void reportLittleFSCorruptionOnce()
{
    static bool report_corruption = formatted_at_boot;
    if (report_corruption) {
        report_corruption = false;
        RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_FLASH_CORRUPTION_UNRECOVERABLE);
    }
}

// Format and write the settings back from RAM, so they survive instead of resetting to defaults. At boot this runs
// after NodeDB has loaded whatever was still readable.
inline void repairLittleFSIfCorrupt()
{
    if (!fsCorruptionReported() || !nodeDB)
        return;
    const NodeDB::FormatBlock block = nodeDB->formatBlock();
    // These clear on their own, and this runs every loop: wait quietly.
    if (block == NodeDB::FormatBlock::LOW_POWER || block == NodeDB::FormatBlock::FILE_TRANSFER ||
        block == NodeDB::FormatBlock::SETTINGS_LOADING)
        return;
    static bool reportedRefusal = false;
    if (block != NodeDB::FormatBlock::NONE) {
        if (!reportedRefusal) {
            reportedRefusal = true;
            nodeDB->formatAndResave(); // Refuses, logging why and recording the critical error
        }
        return;
    }
    reportedRefusal = false; // A refusal after this repair reports again
    LOG_WARN("LittleFS corruption detected, formatting and resaving settings");
    if (nodeDB->formatAndResave())
        LOG_INFO("LittleFS format complete; settings resaved");
}
} // namespace

void preFSBegin()
{
    // The GPREGRET register keeps its value across warm boots. Check that this is a warm boot and, if GPREGRET
    // is set to NRF52_MAGIC_LFS_IS_CORRUPT, format LittleFS.
    if (!(NRF_POWER->RESETREAS == 0 && NRF_POWER->GPREGRET == NRF52_MAGIC_LFS_IS_CORRUPT))
        return;
    NRF_POWER->GPREGRET = 0;
    fsNoteFormat();
    formatted_at_boot = true;
    formattedThisBoot = true;
    InternalFS.format();
    LOG_INFO("LittleFS format complete; restoring default settings");
}

extern "C" void lfs_assert(const char *reason)
{
    LOG_ERROR("LittleFS corruption detected: %s", reason);
    noteResetIntent(OUTCOME_LFS, NRF_POWER->EVENTS_POFWARN ? RESET_FLAG_POFWARN : 0);
    if (fsFormattedRecently()) {
        RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_FLASH_CORRUPTION_UNRECOVERABLE);
        // Same clock Throttle just read, and clamped: the check above and a second, later read
        // can straddle the backoff, which would wrap the remainder into a ~50-day delay().
        const uint32_t elapsed = Time::getMillis() - fsLastFormatMs();
        const uint32_t millis_remain = elapsed < FS_FORMAT_BACKOFF_MS ? FS_FORMAT_BACKOFF_MS - elapsed : 0;
        LOG_WARN("Pausing %u seconds to avoid wear on flash storage", millis_remain / 1000);
        delay(millis_remain);
    }
    LOG_INFO("Rebooting to format LittleFS");
    delay(500); // Give the serial port a bit of time to output that last message.
    // Try setting GPREGRET with the SoftDevice first. If that fails (perhaps because the SD hasn't been initialize yet) then set
    // NRF_POWER->GPREGRET directly.

    // TODO: this will/can crash CPU if bluetooth stack is not compiled in or bluetooth is not initialized
    // (regardless if enabled or disabled) - as there is no live SoftDevice stack
    // implement "safe" functions detecting softdevice stack state and using proper method to set registers

    // do not set GPREGRET if POFWARN is triggered because it means lfs_assert reports flash undervoltage protection
    // and not data corruption. Reboot is fine as boot procedure will wait until power level is safe again

    if (!NRF_POWER->EVENTS_POFWARN) {
        if (!(sd_power_gpregret_clr(0, 0xFF) == NRF_SUCCESS &&
              sd_power_gpregret_set(0, NRF52_MAGIC_LFS_IS_CORRUPT) == NRF_SUCCESS)) {
            NRF_POWER->GPREGRET = NRF52_MAGIC_LFS_IS_CORRUPT;
        }
    }

    // TODO: this should not be done when SoftDevice is enabled as device will not boot back on soft reset
    // as some data is retained in RAM which will prevent re-enabling bluetooth stack
    // Google what Nordic has to say about NVIC_* + SoftDevice
    NVIC_SystemReset();
}

extern "C" void lfs_corrupt_dir_pair(uint32_t pair0, uint32_t pair1)
{
    // Pair 0/1 holds the superblock. A blank or damaged one fails the mount, and InternalFS.begin() formats then.
    if (pair0 <= 1 && pair1 <= 1)
        return;
    // LittleFS holds its lock here, so formatting now would deadlock (#5896). repairLittleFSIfCorrupt() formats.
    fsReportCorruption();
}

// Defined by the core's InternalFileSystem, completes a pending sd_flash_write()
extern "C" void flash_nrf5x_event_cb(uint32_t event);

void checkSDEvents()
{
    if (useSoftDevice) {
        uint32_t evt;
        while (NRF_SUCCESS == sd_evt_get(&evt)) {
            switch (evt) {
            case NRF_EVT_POWER_FAILURE_WARNING:
                RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_BROWNOUT);
                break;
            // Bluefruit's SoC task polls the same queue; an event taken here must still reach the flash driver
            case NRF_EVT_FLASH_OPERATION_SUCCESS:
            case NRF_EVT_FLASH_OPERATION_ERROR:
                flash_nrf5x_event_cb(evt);
                break;

            default:
                LOG_DEBUG("Unexpected SDevt %d", evt);
                break;
            }
        }
    } else {
        if (NRF_POWER->EVENTS_POFWARN)
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_BROWNOUT);
    }
}

void nrf52CryptoCellIdleCheck(); // NRF52CryptoEngine.cpp

void nrf52Loop()
{
    {
        static bool watchdog_running = false;
        if (!watchdog_running) {
            nrfx_wdt_enable(&nrfx_wdt);
            watchdog_running = true;
        }
    }
    nrfx_wdt_channel_feed(&nrfx_wdt, nrfx_wdt_channel_id_nrf52_main);
    nrf52CryptoCellIdleCheck();
    nrf52ResetLogHeartbeat();

    if (nrf52Bluetooth) {
        nrf52Bluetooth->tick();
    }

    checkSDEvents();
    reportLittleFSCorruptionOnce(); // First, so its once-only latch sees only a format from before this loop
    repairLittleFSIfCorrupt();

    variant_nrf52LoopHook(); // Optional variant hook called each nrf52Loop();
}

#ifdef USE_SEMIHOSTING
#include <SemihostingStream.h>
#include <meshUtils.h>

/**
 * Note: this variable is in BSS and therfore false by default.  But the gdbinit
 * file will be installing a temporary breakpoint that changes wantSemihost to true.
 */
bool wantSemihost;

/**
 * Turn on semihosting if the ICE debugger wants it.
 */
void nrf52InitSemiHosting()
{
    if (wantSemihost) {
        static SemihostingStream semiStream;
        // We must dynamically alloc because the constructor does semihost operations which
        // would crash any load not talking to a debugger
        semiStream.open();
        semiStream.println("Semihosting starts!");
        // Redirect our serial output to instead go via the ICE port
        console->setDestination(&semiStream);
    }
}
#endif

#ifdef BATTERY_LPCOMP_INPUT
// Stops the comparator and clears its interrupts and events, so a System OFF wake leaves no stale state.
static void resetBatteryLpcomp()
{
    nrf_lpcomp_task_trigger(NRF_LPCOMP, NRF_LPCOMP_TASK_STOP);
    nrf_lpcomp_disable(NRF_LPCOMP);
    nrf_lpcomp_int_disable(NRF_LPCOMP, 0xFFFFFFFF);
    nrf_lpcomp_event_clear(NRF_LPCOMP, NRF_LPCOMP_EVENT_READY);
    nrf_lpcomp_event_clear(NRF_LPCOMP, NRF_LPCOMP_EVENT_DOWN);
    nrf_lpcomp_event_clear(NRF_LPCOMP, NRF_LPCOMP_EVENT_UP);
    nrf_lpcomp_event_clear(NRF_LPCOMP, NRF_LPCOMP_EVENT_CROSS);
}

static bool waitBatteryLpcompReady()
{
    constexpr uint32_t LPCOMP_READY_TIMEOUT_US = 1000;
    uint32_t start = micros();
    while (!nrf_lpcomp_event_check(NRF_LPCOMP, NRF_LPCOMP_EVENT_READY)) {
        if ((uint32_t)(micros() - start) >= LPCOMP_READY_TIMEOUT_US)
            return false;
    }
    return true;
}

static nrf_lpcomp_ref_t batteryLpcompWakeRef = BATTERY_LPCOMP_THRESHOLD;

// Arms the comparator to wake on a rising battery voltage; false if it never became ready.
static bool armBatteryLpcompWake()
{
    constexpr uint8_t LPCOMP_ARM_ATTEMPTS = 2;
    nrf_lpcomp_config_t c;
    c.reference = batteryLpcompWakeRef;
    c.detection = NRF_LPCOMP_DETECT_UP;
    c.hyst = NRF_LPCOMP_HYST_ENABLED;

    battery_adcEnable();
    for (uint8_t attempt = 0; attempt < LPCOMP_ARM_ATTEMPTS; attempt++) {
        resetBatteryLpcomp();
        nrf_lpcomp_configure(NRF_LPCOMP, &c);
        nrf_lpcomp_input_select(NRF_LPCOMP, BATTERY_LPCOMP_INPUT);
        nrf_lpcomp_enable(NRF_LPCOMP);
        nrf_lpcomp_task_trigger(NRF_LPCOMP, NRF_LPCOMP_TASK_START);
        if (waitBatteryLpcompReady())
            return true;
    }
    resetBatteryLpcomp();
    return false;
}

struct LpcompFraction {
    uint8_t num, den;
    nrf_lpcomp_ref_t ref;
};

static constexpr LpcompFraction LPCOMP_FRACTIONS[] = {
    {1, 8, NRF_LPCOMP_REF_SUPPLY_1_8},     {2, 8, NRF_LPCOMP_REF_SUPPLY_2_8},     {3, 8, NRF_LPCOMP_REF_SUPPLY_3_8},
    {4, 8, NRF_LPCOMP_REF_SUPPLY_4_8},     {5, 8, NRF_LPCOMP_REF_SUPPLY_5_8},     {6, 8, NRF_LPCOMP_REF_SUPPLY_6_8},
    {7, 8, NRF_LPCOMP_REF_SUPPLY_7_8},     {1, 16, NRF_LPCOMP_REF_SUPPLY_1_16},   {3, 16, NRF_LPCOMP_REF_SUPPLY_3_16},
    {5, 16, NRF_LPCOMP_REF_SUPPLY_5_16},   {7, 16, NRF_LPCOMP_REF_SUPPLY_7_16},   {9, 16, NRF_LPCOMP_REF_SUPPLY_9_16},
    {11, 16, NRF_LPCOMP_REF_SUPPLY_11_16}, {13, 16, NRF_LPCOMP_REF_SUPPLY_13_16}, {15, 16, NRF_LPCOMP_REF_SUPPLY_15_16},
};

static const LpcompFraction *findLpcompFraction(nrf_lpcomp_ref_t ref)
{
    for (const auto &f : LPCOMP_FRACTIONS)
        if (f.ref == ref)
            return &f;
    return nullptr;
}
#endif

bool nrf52HasBatteryLpcompWake()
{
#ifdef BATTERY_LPCOMP_INPUT
    return true;
#else
    return false;
#endif
}

bool nrf52ArmsBatteryLpcompWake()
{
    return nrf52HasBatteryLpcompWake() && variant_enableBatteryLpcompWake();
}

bool nrf52SetBatteryLpcompWakeFraction(uint8_t num, uint8_t den)
{
#ifdef BATTERY_LPCOMP_INPUT
    if (num == 0 || den == 0) {
        batteryLpcompWakeRef = BATTERY_LPCOMP_THRESHOLD;
        return true;
    }
    for (const auto &f : LPCOMP_FRACTIONS) {
        if (f.num * den == num * f.den) {
            batteryLpcompWakeRef = f.ref;
            return true;
        }
    }
#endif
    return false;
}

bool nrf52GetBatteryLpcompWakeFraction(uint8_t *num, uint8_t *den)
{
#ifdef BATTERY_LPCOMP_INPUT
    const LpcompFraction *f = findLpcompFraction(batteryLpcompWakeRef);
    if (f) {
        *num = f->num;
        *den = f->den;
        return true;
    }
#endif
    return false;
}

uint32_t nrf52EstimateBatteryLpcompWakeMv()
{
#if defined(BATTERY_LPCOMP_INPUT) && defined(ADC_MULTIPLIER)
    constexpr float NOMINAL_VDD_MV = 3300.0f;
    const LpcompFraction *f = findLpcompFraction(batteryLpcompWakeRef);
    if (f)
        return (uint32_t)(NOMINAL_VDD_MV * f->num / f->den * ADC_MULTIPLIER);
#endif
    return 0;
}

void nrf52Setup()
{
#if GPS_PPS_DISCIPLINE
    Time::startMicrosClock(); // RTC2: the PPS edge to 30.5 µs instead of 1 ms
#endif
#ifdef ADC_V
    pinMode(ADC_V, INPUT);
#endif

    // The Adafruit core's init() (cores/nRF5/wiring.c) caches RESETREAS into a static and then
    // W1C-clears the hardware register before setup() ever runs, so a raw NRF_POWER->RESETREAS
    // read here is ALWAYS 0. Use the core's cached copy so this log line is actually meaningful
    // (0x1 pin reset, 0x2 watchdog, 0x4 soft reset/SREQ, 0x8 CPU lockup, 0x10000 System OFF wake).
    uint32_t why = readResetReason();
    // per
    // https://infocenter.nordicsemi.com/index.jsp?topic=%2Fcom.nordic.infocenter.nrf52832.ps.v1.1%2Fpower.html
    LOG_DEBUG("Reset reason: 0x%x", why);
    recordBoot(why, getVDDVoltage(), powerHAL_isVBUSConnected());
#ifdef BATTERY_LPCOMP_INPUT
    resetBatteryLpcomp();
#endif

#ifdef USE_SEMIHOSTING
    nrf52InitSemiHosting();
#endif

    // Per
    // https://devzone.nordicsemi.com/nordic/nordic-blog/b/blog/posts/monitor-mode-debugging-with-j-link-and-gdbeclipse
    // This is the recommended setting for Monitor Mode Debugging
    NVIC_SetPriority(DebugMonitor_IRQn, 6UL);

#ifdef BQ25703A_ADDR
    auto *bq = new BQ25713();
    if (!bq->setup())
        LOG_ERROR("Charge controller init failed");
#endif

    // Init random seed
    uint32_t seed = 0;
    if (!HardwareRNG::seed(seed)) {
        LOG_WARN("Hardware RNG seed unavailable, using PRNG fallback");
        // Use a hardware timer value as a fallback seed for better entropy
        seed = micros();
    }
    LOG_DEBUG("Set random seed %u", seed);
    randomSeed(seed);

    // Set up nrfx watchdog. Do not enable the watchdog yet (we do that
    // the first time through the main loop), so that other threads can
    // allocate their own wdt channel to protect themselves from hangs.
    nrfx_wdt_config_t wdt0_config = {
        .behaviour = NRF_WDT_BEHAVIOUR_PAUSE_SLEEP_HALT, .reload_value = APP_WATCHDOG_SECS * 1000,
        // Note: Not using wdt interrupts.
        // .interrupt_priority = NRFX_WDT_DEFAULT_CONFIG_IRQ_PRIORITY
    };
    nrfx_err_t r = nrfx_wdt_init(&nrfx_wdt, &wdt0_config,
                                 nullptr // Watchdog event handler, not used, we just reset.
    );
    assert(r == NRFX_SUCCESS);

    r = nrfx_wdt_channel_alloc(&nrfx_wdt, &nrfx_wdt_channel_id_nrf52_main);
    assert(r == NRFX_SUCCESS);
}

// Waits out any flash write another task has in flight, drains the shared page cache, and keeps
// both locks: the caller resets next, and a reset mid-program tears the page.
void nrf52FlashQuiesce()
{
    spiLock->lock();
    InternalFS._lockFS();
    flash_nrf5x_flush();
}

// System OFF has no timer wake, so a timed sleep stays in System ON low power and resets when it ends.
static bool timedSleepRequested = false;

void nrf52RequestTimedSleep()
{
    timedSleepRequested = true;
}

void cpuDeepSleep(uint32_t msecToWake)
{
    // FIXME, configure RTC or button press to wake us
    // FIXME, power down SPI, I2C, RAMs
#if HAS_WIRE
    Wire.end();
#endif
    SPI.end();
#if SPI_INTERFACES_COUNT > 1
    SPI1.end();
#endif
    if (Serial)       // Another check in case of disabled default serial, does nothing bad
        Serial.end(); // This may cause crashes as debug messages continue to flow.

    // This causes troubles with waking up on nrf52 (on pro-micro in particular):
    // we have no Serial1 in use on nrf52, check Serial and GPS modules.
#ifdef PIN_SERIAL1_RX
    if (Serial1) // A straightforward solution to the wake from deepsleep problem
        Serial1.end();
#endif

    setBluetoothEnable(false);

#ifdef RAK4630
#ifdef PIN_3V3_EN
    digitalWrite(PIN_3V3_EN, LOW);
#endif
#ifdef AQ_SET_PIN
    // RAK-12039 set pin for Air quality sensor
    digitalWrite(AQ_SET_PIN, LOW);
#endif
#endif
    // Run shutdown code if specified in variant.cpp
    variant_shutdown();

    nrf52FlashQuiesce();

    // Sleepy trackers or sensors can low power "sleep", and so can any role after nrf52RequestTimedSleep()
    // Don't enter this if we're sleeping portMAX_DELAY, since that's a shutdown event
    if (msecToWake != portMAX_DELAY &&
        (timedSleepRequested ||
         (IS_ONE_OF(config.device.role, meshtastic_Config_DeviceConfig_Role_TRACKER,
                    meshtastic_Config_DeviceConfig_Role_TAK_TRACKER, meshtastic_Config_DeviceConfig_Role_SENSOR) &&
          config.power.is_power_saving == true))) {
        sd_power_mode_set(NRF_POWER_MODE_LOWPWR);
        // The watchdog pauses only while the CPU sleeps; over a sleep of hours the SoftDevice and the remaining tasks wake
        // it often enough to add up past APP_WATCHDOG_SECS. Feed it in slices so a long STORM sleep runs its full length.
        constexpr uint32_t WDT_FEED_SLICE_MS = 30 * 1000;
        static_assert(WDT_FEED_SLICE_MS < APP_WATCHDOG_SECS * 1000, "a slice must end before the watchdog does");
        uint32_t remainingMs = msecToWake;
        while (remainingMs > 0) {
            const uint32_t sliceMs = remainingMs < WDT_FEED_SLICE_MS ? remainingMs : WDT_FEED_SLICE_MS;
            nrfx_wdt_channel_feed(&nrfx_wdt, nrfx_wdt_channel_id_nrf52_main);
            delay(sliceMs);
            remainingMs -= sliceMs;
        }
        NVIC_SystemReset();
    } else {
        // Resume on user button press
        // https://github.com/lyusupov/SoftRF/blob/81c519ca75693b696752235d559e881f2e0511ee/software/firmware/source/SoftRF/src/platform/nRF52.cpp#L1738
        constexpr uint32_t DFU_MAGIC_SKIP = 0x6d;
        sd_power_gpregret_clr(0, 0xFF);           // Clear the register before setting a new values in it for stability reasons
        sd_power_gpregret_set(0, DFU_MAGIC_SKIP); // Equivalent NRF_POWER->GPREGRET = DFU_MAGIC_SKIP

        // FIXME, use system off mode with ram retention for key state?
        // FIXME, use non-init RAM per
        // https://devzone.nordicsemi.com/f/nordic-q-a/48919/ram-retention-settings-with-softdevice-enabled

#ifdef BATTERY_LPCOMP_INPUT
        // Only enable LPCOMP wake if the variant allows it. System OFF without a working wake
        // source would need a site visit, so a comparator that never reports READY resets instead.
        if (variant_enableBatteryLpcompWake() && !armBatteryLpcompWake())
            NVIC_SystemReset();
#endif

        auto ok = sd_power_system_off();
        if (ok != NRF_SUCCESS) {
            LOG_ERROR("FIXME: Ignoring soft device (EasyDMA pending?) and forcing system-off");
            NRF_POWER->SYSTEMOFF = 1;
        }
    }

    // The following code should not be run, because we are off
    while (1) {
        delay(5000);
        LOG_DEBUG(".");
    }
}

void clearBonds()
{
    if (!nrf52Bluetooth) {
        nrf52Bluetooth = new NRF52Bluetooth();
        nrf52Bluetooth->setup();
    }
    nrf52Bluetooth->clearBonds();
}

void enterDfuMode()
{
    nrf52FlashQuiesce();
// SDK kit does not have native USB like almost all other NRF52 boards
#ifdef NRF_USE_SERIAL_DFU
    enterSerialDfu();
#else
    enterUf2Dfu();
#endif
}
