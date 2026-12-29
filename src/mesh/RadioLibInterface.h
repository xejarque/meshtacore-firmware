#pragma once

#include "MeshPacketQueue.h"
#include "RadioInterface.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "concurrency/NotifiedWorkerThread.h"

#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
#include "MeshCoreAdaptiveCad.h"
#include "MeshCoreRepeater.h"
#endif

#include <RadioLib.h>
#include <sys/types.h>

// ESP32 has special rules about ISR code
#ifdef ARDUINO_ARCH_ESP32
#define INTERRUPT_ATTR IRAM_ATTR
#else
#define INTERRUPT_ATTR
#endif

#define RADIOLIB_PIN_TYPE uint32_t

// Each received frame is read out of the radio by a FreeRTOS task woken by RX_DONE, rather than whenever the main loop next
// runs the radio thread: the radio holds one frame, and the next one overwrites it. It needs FreeRTOS and a DIO1 interrupt;
// -DMESHTASTIC_EXCLUDE_READOUT_TASK=1 keeps the readout on the radio thread.
#if defined(HAS_FREE_RTOS) && !defined(ARCH_PORTDUINO) && !defined(LORA_DIO1_SOFTWARE_POLL) && !MESHTASTIC_EXCLUDE_READOUT_TASK
#define MESHTASTIC_RX_READOUT_TASK
#endif

// In addition to the default Rx flags, we need the PREAMBLE_DETECTED flag to detect whether we are actively receiving
#define MESHTASTIC_RADIOLIB_IRQ_RX_FLAGS (RADIOLIB_IRQ_RX_DEFAULT_FLAGS | (1 << RADIOLIB_IRQ_PREAMBLE_DETECTED))

#define AGC_RESET_INTERVAL_MS (60 * 1000) // 60 seconds: how often the loop runs periodicRadioMaintenance()
// An AGC reset takes the radio off the air for over 100 ms, so it runs only on a radio that has decoded nothing for
// AGC_IDLE_RESET_MS (gain stuck low would look like that), or at least once per AGC_FORCED_RESET_MS on a busy one
#ifndef AGC_IDLE_RESET_MS
#define AGC_IDLE_RESET_MS (60 * 1000UL)
#endif
#ifndef AGC_FORCED_RESET_MS
#define AGC_FORCED_RESET_MS (24 * 60 * 60 * 1000UL)
#endif

// Nexus LORACHIPSTATS: chip-state sample cadence (internal throttle inside sampleChipState())
#define CHIP_STATE_SAMPLE_INTERVAL_MS (1000)

// 1 = send each radio command as one buffered SPI transfer, instead of RadioLib's one
// SPI.transfer() call per byte. On nRF52 and ESP32 that per-byte call is its own DMA transfer, which
// put a 200-byte payload write about 1.9 ms past the end of a SHORT_TURBO channel scan; buffered, it
// finishes inside the scan. On every other architecture there is no buffered call to use.
// This guards a virtual override, so it must hold the same value in every translation unit: set it
// here rather than per-env, or the vtable disagrees across the build.
#ifndef RADIO_SPI_BULK
#if ARCH_PORTDUINO || defined(ARDUINO_NRF52_ADAFRUIT) || defined(ARDUINO_ARCH_ESP32)
#define RADIO_SPI_BULK 1
#else
#define RADIO_SPI_BULK 0
#endif
#endif
#if RADIO_SPI_BULK && !(ARCH_PORTDUINO || defined(ARDUINO_NRF52_ADAFRUIT) || defined(ARDUINO_ARCH_ESP32))
#error "RADIO_SPI_BULK: no buffered SPI call on this architecture"
#endif

/**
 * We need to override the RadioLib ArduinoHal class to add mutex protection for SPI bus access
 */
class LockingArduinoHal : public ArduinoHal
{
  public:
    LockingArduinoHal(SPIClass &spi, SPISettings spiSettings) : ArduinoHal(spi, spiSettings) {};

    void spiBeginTransaction() override;
    void spiEndTransaction() override;
#if RADIO_SPI_BULK
    void spiTransfer(uint8_t *out, size_t len, uint8_t *in) override;

#endif
};

// TCXO_OPTIONAL (variant define) or Lora.TCXO_OPTIONAL (Portduino YAML): probe for a TCXO and
// fall back to the XTAL. LR11x0 tries XTAL first - TCXO-first hangs RadioLib's calibration wait.
#if ARCH_PORTDUINO
#define TCXO_OPTIONAL_ENABLED (portduino_config.tcxo_optional)
#elif defined(TCXO_OPTIONAL)
#define TCXO_OPTIONAL_ENABLED true
#else
#define TCXO_OPTIONAL_ENABLED false
#endif

// RadioLib's own default Vref, for a probe with no explicit voltage configured.
#define TCXO_OPTIONAL_DEFAULT_VOLTAGE 1.6f

// TCXO start-up delay programmed after every begin(). Meshtastic 2.8.2 lowered it to 1000 us; we keep RadioLib's 5000 us:
// after the periodic AGC reset's warm sleep, SX1262 boards with a slow TCXO can fail to start it in 1 ms and arm RX deaf
// until the next TX, and the 4 ms saved is small next to the CSMA backoff. A clear CAD leaves the chip on its RC
// oscillator, so the TX after it waits this long before the PA ramps. Set it in variant.h for a slower or faster TCXO.
#ifndef TCXO_STARTUP_DELAY_US
#define TCXO_STARTUP_DELAY_US 5000
#endif

// How long RadioLib waits on BUSY before failing a command; its own default is 1000 ms. A chip whose command was split
// holds BUSY until the wait gives up, and the radio is deaf meanwhile. 0 keeps RadioLib's default.
#ifndef MESHTASTIC_RADIOLIB_SPI_TIMEOUT_MS
#define MESHTASTIC_RADIOLIB_SPI_TIMEOUT_MS 50
#endif

#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
class RadioLibInterface;

/**
 * Owns the wake-ups of the MeshCore relay. The radio thread has a single notification slot, shared with the Meshtastic
 * TX timer: a relay timer armed there either displaces the TX timer or is displaced by it. A thread of its own keeps
 * the two schedules independent; both still serialise on the radio, which only the radio thread and this one touch.
 */
class MeshCoreRelayThread : public concurrency::OSThread
{
  public:
    explicit MeshCoreRelayThread(RadioLibInterface *radio);

    /** Run the relay step in ms (idle until then if nothing else wakes it). */
    void wakeIn(uint32_t ms);

    /** True while a wake-up is scheduled. */
    bool isArmed() const { return enabled; }

  protected:
    int32_t runOnce() override;

  private:
    RadioLibInterface *radio;
};
#endif

#if defined(USE_STM32WLx)
/**
 * A wrapper for the RadioLib STM32WLx_Module class, that doesn't connect any pins as they are virtual
 */
class STM32WLx_ModuleWrapper : public STM32WLx_Module
{
  public:
    STM32WLx_ModuleWrapper(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
                           RADIOLIB_PIN_TYPE busy)
        : STM32WLx_Module() {};
};
#endif

// Nexus port (Nexus-28001): forward-declare NexusModule at file scope (see NodeDB.h for rationale).
namespace meshtastic { class NexusModule; }

class RadioLibInterface : public RadioInterface, protected concurrency::NotifiedWorkerThread
{
    // Nexus port: NexusModule reads getInstantaneousRSSI() (a protected member) via
    // RadioLibInterface::instance to power /mtc RSSI. Friend is preferred over moving
    // the method to public — the protected access keeps the API surface narrow.
    friend class meshtastic::NexusModule;

    MeshPacketQueue txQueue = MeshPacketQueue(MAX_TX_QUEUE);

  protected:
    /// Used as our notification from the ISR
    enum PendingISR { ISR_NONE = 0, ISR_RX, ISR_TX, TRANSMIT_DELAY_COMPLETED, ISR_POLL_TICK };

    /**
     * Raw ISR handler that just calls our polymorphic method
     */
    static void isrTxLevel0(), isrLevel0Common(PendingISR code);

    ModemType_t modemType = RADIOLIB_MODEM_LORA;
    DataRate_t getDataRate() const { return {.lora = {.spreadingFactor = sf, .bandwidth = bw, .codingRate = cr}}; }
    PacketConfig_t getPacketConfig() const
    {
        return {.lora = {.preambleLength = preambleLength,
                         .implicitHeader = false,
                         .crcEnabled = true,
                         // We use auto LDRO, meaning it is enabled if the symbol time is >= 16msec
                         .ldrOptimize = (1 << sf) / bw >= 16}};
    }

    /**
     * We use a meshtastic sync word, but hashed with the Channel name.  For releases before 1.2 we used 0x12 (or for very old
     * loads 0x14) Note: do not use 0x34 - that is reserved for lorawan
     *
     * We now use 0x2b (so that someday we can possibly use NOT 2b - because that would be funny pun).  We will be staying with
     * this code for a long time.
     *
     * Nexus port (Nexus-28001, 2026-08-16): the `const` was removed so NexusModule can override the
     * sync word at runtime via /mtc SYNCWORD. The override is applied at the top of
     * RadioInterface::applyModemConfig() (which runs at boot AND on every LoRa config change,
     * including the deferred apply triggered by SYNCWORD itself). Nexus persists the value
     * in vault v40 and loads it via NexusModule::loadVault() during setupModules() — which
     * runs before initLoRa() per main.cpp ordering, so the override is in place before
     * rIf->init() reads syncWord for the first time.
     */
    static constexpr uint8_t meshtasticSyncWord = 0x2b;
    uint8_t syncWord = meshtasticSyncWord;

    /** MeshCore's sync word (RADIOLIB_SX126X_SYNC_WORD_PRIVATE), used to transmit relayed MeshCore frames. */
    const uint8_t meshCoreSyncWord = 0x12;

#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
    /** True while RX listens on the hybrid sync word (Meshtastic and MeshCore); /mtc MESHCORE HYBRID OFF turns it off until reboot. */
    bool meshCoreHybridSync = true;
#endif

    float currentLimit = 100; // 100mA OCP - Should be acceptable for RFM95/SX127x chipset.

    // RadioLib has no CS getter, and keeps the RF switch pins private, so usesPin() reads these copies
    RADIOLIB_PIN_TYPE csPin, rfSwitchRxPin = RADIOLIB_NC, rfSwitchTxPin = RADIOLIB_NC;

    void noteRfSwitchPins(RADIOLIB_PIN_TYPE rx, RADIOLIB_PIN_TYPE tx)
    {
        rfSwitchRxPin = rx;
        rfSwitchTxPin = tx;
    }

#if !defined(USE_STM32WLx)
    Module module; // The HW interface to the radio
#else
    STM32WLx_ModuleWrapper module;
#endif

    /// Apply MESHTASTIC_RADIOLIB_SPI_TIMEOUT_MS. Called after begin(), so its calibration keeps RadioLib's default.
    void boundBusyWait()
    {
        if (MESHTASTIC_RADIOLIB_SPI_TIMEOUT_MS)
            module.spiConfig.timeout = MESHTASTIC_RADIOLIB_SPI_TIMEOUT_MS;
    }

    /**
     * provides lowest common denominator RadioLib API
     */
    PhysicalLayer *iface;

    /// are _trying_ to receive a packet currently (note - we might just be waiting for one)
    bool isReceiving = false;

    /// has the radio IRQ ever been armed? latches true and is never cleared, so ISR context only reads it
    volatile bool isrEverArmed = false;

  protected:
    // Noise floor tracking - rolling window of samples.
    static const uint8_t NOISE_FLOOR_SAMPLES = 20;
    static const int32_t NOISE_FLOOR_DEFAULT = -120;
    static const int32_t NOISE_FLOOR_VALID_MIN = -127;
    static const int32_t NOISE_FLOOR_INVALID = -128;
    int32_t noiseFloorSamples[NOISE_FLOOR_SAMPLES];
    uint8_t currentSampleIndex = 0;
    bool isNoiseFloorBufferFull = false;
    uint32_t lastNoiseFloorUpdate = 0;
    static const uint32_t NOISE_FLOOR_UPDATE_INTERVAL_MS = 5000;
    int32_t currentNoiseFloor = NOISE_FLOOR_DEFAULT;
    static bool isValidNoiseRssi(int16_t rssi) { return rssi < 0 && rssi >= NOISE_FLOOR_VALID_MIN; }

    /**
     * Pure virtual hook for derived radio interfaces to provide instantaneous RSSI.
     * Implementations should return dBm, or an invalid value that updateNoiseFloor()
     * can reject.
     */
    virtual int16_t getCurrentRSSI() = 0;

    // Nexus port: instantaneous RSSI as float dBm, kept for /mtc RSSI command which
    // surfaces the live reading rather than the noise-floor-compensated getCurrentRSSI.
    // The Nexus cherry-pick auto-merged the .cpp definition but lost this declaration
    // because RadioLibInterface.h was in the conflict set. Restoring here so the
    // SX126xInterface override below compiles cleanly. Default body in RadioLibInterface.cpp.
    // Made public (with re-declaration below in the public block) so NexusModule can read it
    // via RadioLibInterface::instance->getInstantaneousRSSI() — the protected access here
    // blocked NexusModule from seeing it without the friend declaration.
    virtual float getInstantaneousRSSI();

  public:
    /** Our ISR code currently needs this to find our active instance
     */
    static RadioLibInterface *instance;

    /** One noise-floor sample for Nexus, taken as one chip-read sequence so the readout task cannot land inside it.
     *  False, with rssi untouched, while a frame is on the air or being received: that sample would not be noise. */
    bool sampleNoiseFloor(float &rssi);

    /** Clear instance on destruction so stale pointer checks in loop() are safe */
    virtual ~RadioLibInterface()
    {
        if (instance == this)
            instance = nullptr;
#ifdef MESHTASTIC_RX_READOUT_TASK
        // initLoRa() destroys an interface whose init() failed, and the mutex is made in the constructor
        if (radioSeqMutex) {
            vSemaphoreDelete(radioSeqMutex);
            radioSeqMutex = nullptr;
        }
#endif
    }

    /**
     * Nexus-28002 (2026-08-21): syncword getter for /mtc LRS.
     * Returns the actual byte programmed into the LoRa chip — either the
     * Meshtastic default 0x2B or NexusModule::syncword_override (vault v40).
     * Source of truth is the `syncWord` member; /mtc LRS MUST read this
     * instead of NexusModule::syncword_override directly so the chip-actual
     * byte is reported (Nexus-269 design, commit 86e833112).
     */
    [[nodiscard]] uint8_t getSyncWord() const { return syncWord; }

    /**
     * Get the current calculated noise floor in dBm
     * Returns -120 dBm if not yet calibrated
     */
    int32_t getNoiseFloor();

    /**
     * Calculate the average noise floor from collected samples
     */
    int32_t getAverageNoiseFloor();

    /**
     * Glue functions called from ISR land
     *
     * Skip the detach until the IRQ has been armed once: the first setStandby() runs before any
     * enableInterrupt(), and ESP-IDF logs "GPIO isr service is not installed" for that call.
     */
    void disableInterrupt()
    {
        if (!isrEverArmed)
            return;
        clearRadioIsr();
    }

    /**
     * Enable a particular ISR callback glue function
     */
    void enableInterrupt(void (*callback)())
    {
        // Latch before arming: the ISR can fire the moment the handler is installed.
        isrEverArmed = true;
        setRadioIsr(callback);
    }

    /**
     * Poll as a backup to catch missed edge-triggered interrupts.
     */
    void pollMissedIrqs();

    // Time::getMillis() at which a CAD->RX handoff left the chip listening without us arming it, or 0
    // if none is outstanding. 0 is a sentinel, so it must be tested before any elapsed comparison.
    uint32_t cadHandoffRxStart = 0;

    // True between the handoff and the rearmReceive() that consumes it: the chip is already in RX, so
    // that one re-arm must not standby. Both fields are cleared by setStandby().
    bool cadHandedToRx = false;

    /** Record that CAD left the chip in RX: arms both the flag and the no-show window below. */
    void noteCadHandoffToRx();

    /** True where DIO1 is only seen through libch341's pin poll (a CH341 USB host), so an interrupt arrives up to
     *  one poll interval after the chip raised it, and every command is a USB round trip. */
    bool irqPolledOverUsb() const;

    /** Re-arm if a CAD->RX handoff has produced no packet well past one max-length airtime. */
    void checkCadHandoffTimeout();

    /** A CAD->RX handoff is outstanding and its RX has ended without a frame: TIMEOUT if it expired empty, CRC_ERR or
     *  HEADER_ERR on a damaged header. Either way the chip may have stopped listening, so the handoff needs a re-arm. */
    bool cadHandoffRxEnded();

    // What a damaged header raises inside a handoff's RX, with no RX_DONE behind it. A handoff routes both to DIO1.
    static constexpr uint32_t cadHandoffRxErrorIrqs = (1UL << RADIOLIB_IRQ_CRC_ERR) | (1UL << RADIOLIB_IRQ_HEADER_ERR);

    // Time::getMillis() when plain RX was first seen holding PREAMBLE/HEADER flags, or 0 if none.
    uint32_t rxFlagsSeenMs = 0;
    // rxFlagsSeenMs was stamped by a header, not by a bare preamble before it
    bool rxFlagsSeenHeader = false;
    // ...and that header was a valid one, not a failed header before it
    bool rxFlagsSeenValidHeader = false;

    /** Plain-RX twin of checkCadHandoffTimeout(): retire flags no RX_DONE consumed within a max packet. */
    virtual void checkStaleRxFlags();

    /** Whether a header error leaves this chip's RX wedged, so only a re-arm recovers it (SX1280 DS 16.2). */
    virtual bool headerErrWedgesRx() const { return false; }

    /**
     * Reset AGC by power-cycling the analog frontend.
     * Subclasses override with chip-specific calibration sequences.
     * Safe to call periodically - skips if currently sending or receiving.
     * @return false if it skipped the reset or could not complete it, so the next maintenance tick retries
     */
    virtual bool resetAGC();

    /** Periodic radio upkeep: re-arms RX if a failed startReceive() left it off, otherwise resets AGC when it is due. */
    void periodicRadioMaintenance();

    /** Chip-specific recovery of a chip that lost its state to a reset/brownout. Returns true if reprogrammed. */
    virtual bool recoverChipStateLoss() { return false; }

    /** Throttled recoverChipStateLoss(), so a dead chip can't stall the RX/TX hot paths with repeated begin(). */
    bool maybeRecoverChipStateLoss();

    uint32_t lastChipRecoveryMs = 0;

    /// Consecutive recovery attempts that never got RX armed again, before rebooting to re-run init()
    static constexpr uint8_t MAX_CHIP_RECOVERY_FAILURES = 5;
    uint8_t chipRecoveryFailures = 0;

    /// Set by a driver's startReceive() when it gives up and leaves RX off; cleared once RX is armed again.
    bool rxOffline = false;

    /**
     * Debugging counts
     */
    uint32_t rxBad = 0, rxGood = 0, txGood = 0, txRelay = 0;
    uint32_t rxMeshCore = 0; // MeshCore frames heard; they never reach rxGood/rxBad
    uint32_t lastRxGoodMs = 0, lastAgcResetMs = 0; // 0: none yet
    uint16_t txDrop = 0;

#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
    // Meshtastic side of the contention measurements (MeshCore's live in meshCoreRepeater): CAD hits before a send, and airtime.
    uint32_t meshtasticCadBusy = 0, meshtasticTxAirtimeMs = 0, meshtasticRxAirtimeMs = 0;
#endif

    // Nexus LORACHIPSTATS (/mtc LCS): cumulative chip-state samples, one per
    // CHIP_STATE_SAMPLE_INTERVAL_MS (RAM-only, cleared on boot or LCS RESET).
    enum ChipStateSample : uint8_t {
        CHIP_TX = 0,   // sendingPacket in flight (software; no SPI touch during TX)
        CHIP_RX,       // chip status reports RX mode (or LR: RX armed in software)
        CHIP_STDBY,    // chip standby
        CHIP_FS,       // frequency synthesiser (FSRX/FSTX, between STDBY and RX/TX)
        CHIP_SLP,      // chip sleep (RF95 reads this from OP_MODE; others never sleep while running)
        CHIP_BUSY,     // BUSY pin high at sample time (chip mid-command)
        CHIP_RXOFF,    // rxOffline: RX re-arm failed, recovery ladder active
        CHIP_UNK,      // SPI read failed / mode not readable on this family
        CHIP_STATE_COUNT
    };
    uint32_t chipStateCount[CHIP_STATE_COUNT] = {0};
    uint32_t chipStateTotal = 0;
    uint32_t lastChipStateMs = 0;

    /** Take one throttled chip-state sample (called at ~1 Hz from NexusModule::runOnce()). */
    void sampleChipState();

    /** Read the chip's current state; returns a ChipStateSample. Base impl: CHIP_UNK. */
    virtual uint8_t readChipState();

  public:
    RadioLibInterface(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
                      RADIOLIB_PIN_TYPE busy, PhysicalLayer *iface = NULL);

    bool usesPin(uint32_t pin) const override;

    virtual ErrorCode send(meshtastic_MeshPacket *p) override;

    /**
     * Return true if we think the board can go to sleep (i.e. our tx queue is empty, we are not sending or receiving)
     *
     * This method must be used before putting the CPU into deep or light sleep.
     * With deepSleep set, an in-flight transmission also vetoes sleep (see RadioInterface).
     */
    virtual bool canSleep(bool deepSleep) override;

    /**
     * Start waiting to receive a message
     *
     * External functions can call this method to wake the device from sleep.
     * Subclasses must override and call this base method
     */
    virtual void startReceive();

    /**
     * Re-arm RX after a busy-channel CAD detect or after servicing an RX_DONE. Normally a full
     * startReceive(); after a CAD->RX handoff the chip is already listening, so that one re-arm
     * re-attaches the MCU ISR only - a startReceive() there would standby over the packet CAD found.
     */
    void rearmReceive();

    /** Resume an RX the chip is still running instead of restarting it; false if it is not known to be running. */
    virtual bool resumeRunningReceive() { return false; }

    /** Whether a TX payload written into the chip's buffer while this frame arrived can have overwritten part of it */
    virtual bool rxFrameOverlapsTxStage(size_t length) { return false; }

    /** A backoff shorter than this is waited out as before, and its payload staged at the scan */
    static constexpr uint32_t TX_STAGE_EARLY_MIN_MS = 5;
    /** When the TX timer really falls due, 0 if it was not brought forward to stage the payload */
    uint32_t txStageDueMs = 0;
    /** Whether a payload can be written during its backoff (checked from the thread that queues it) */
    virtual bool wantsEarlyTxStage() const { return false; }
    /** Write the next packet's payload while RX runs, ahead of its scan */
    virtual void stageTxEarly(meshtastic_MeshPacket *p) {}
    /** notifyLater(delay, TRANSMIT_DELAY_COMPLETED), brought forward where the payload can be staged early */
    void scheduleTransmitDelayCompleted(uint32_t delay, bool allowShorten = false);

    /** can we detect a LoRa preamble on the current channel?
     *  A true return means the chip may have been handed to RX in place, so the caller MUST follow it
     *  with rearmReceive() before anything else touches the radio. */
    virtual bool isChannelActive() = 0;

#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
    /** Whether the last channel scan failed (no verdict, reported clear), clearing the flag. MeshCore does not transmit on
     *  a failed scan (ZephCore 1.19.0); Meshtastic still treats it as clear. */
    bool takeCadScanFailure()
    {
        const bool failed = cadScanFailed;
        cadScanFailed = false;
        return failed;
    }

    /** MeshCore adaptive CAD: this family's base detPeak at the current modem settings (0 = none here), and the range the
     *  driver programs. Meshtastic's own CAD does not use them. */
    virtual uint8_t meshCoreCadBasePeak() { return 0; }
    virtual uint8_t meshCoreCadPeakMin() const { return 0; }
    virtual uint8_t meshCoreCadPeakMax() const { return 0; }
#endif

  protected:
#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
    /** isChannelActive(): the scan errored out, or the radio could not be put in standby for it. */
    void noteCadScanFailed() { cadScanFailed = true; }

    /** The detPeak a MeshCore scan asks for (0 = none): the driver's own table otherwise. */
    uint8_t cadDetPeakOr(uint8_t own) const { return cadPeakOverride ? cadPeakOverride : own; }

    /** The scan running is one of MeshCore's: a driver whose CAD-to-RX exit is unreliable arms that RX itself. */
    bool cadScanIsMeshCore() const { return meshCoreScan; }
    /// True while the scan calibrates the CAD: the RX that follows a detection answers it.
    bool cadScanIsProbe() const { return meshCoreCadProbe; }
#else
    void noteCadScanFailed() {}
    uint8_t cadDetPeakOr(uint8_t own) const { return own; }
    bool cadScanIsMeshCore() const { return false; }
    bool cadScanIsProbe() const { return false; }
#endif

  public:
    /** are we actively receiving a packet (only called during receiving state)
     *  This method is only public to facilitate debugging.  Do not call.
     */
    virtual bool isActivelyReceiving() = 0;

    /** Are we are currently sending a packet?
     * This method is public, intending to expose this information to other firmware components
     */
    virtual bool isSending();

    /** Attempt to cancel a previously sent packet.  Returns true if a packet was found we could cancel */
    virtual bool cancelSending(NodeNum from, PacketId id) override;

    /** Like cancelSending(), but only if the queued packet is addressed to `to` */
    virtual bool cancelSendingTo(NodeNum from, PacketId id, NodeNum to) override;

    /** Attempt to find a packet in the TxQueue. Returns true if the packet was found. */
    virtual bool findInTxQueue(NodeNum from, PacketId id) override;

    uint8_t packetsInTxQueue() { return txQueue.getMaxLen() - txQueue.getFree(); }

    /**
     * Update the noise floor measurement by sampling RSSI from a slow path.
     * This should not be called from radio interrupt or TX/RX critical paths.
     */
    void updateNoiseFloor();

    /**
     * Check if we have collected any noise floor samples
     */
    bool hasNoiseFloorSamples();

    /**
     * Get the number of samples in the rolling window
     */
    uint8_t getNoiseFloorSampleCount();

    /**
     * Reset the noise floor calibration
     * Will automatically restart collection
     */
    void resetNoiseFloor();

    /**
     * Request randomness sourced from the LoRa modem, if supported by the active RadioLib interface.
     * @return true if len bytes were produced, false otherwise.
     */
    bool randomBytes(uint8_t *buffer, size_t length);

  private:
    /** Release a packet taken out of txQueue by a cancel; returns whether one was taken */
    bool releaseCancelled(meshtastic_MeshPacket *p, PacketId id);

#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
    bool cadScanFailed = false;
    // Set only by isChannelActiveForMeshCore(); Meshtastic's scans run with both clear.
    uint8_t cadPeakOverride = 0;
    bool meshCoreScan = false;
    bool meshCoreCadProbe = false;
#endif
    uint8_t getNoiseFloorSampleCountInternal() const;
    int32_t getAverageNoiseFloorInternal() const;

    /** if we have something waiting to send, start a short (random) timer so we can come check for collision before actually
     * doing the transmit */
    void setTransmitDelay(bool allowShorten = false);

    /**
     * random timer with certain min. and max. settings
     * @return Timestamp after which the packet may be sent
     */
    void startTransmitTimer(bool withDelay = true, bool allowShorten = false);

    /**
     * timer scaled to SNR of to be flooded packet
     * @return Timestamp after which the packet may be sent
     */
    void startTransmitTimerRebroadcast(meshtastic_MeshPacket *p, bool allowShorten = false);

    /** Detach the sent packet and undo its pre-TX switch; the caller re-arms RX, then finishSentPacket(). */
    meshtastic_MeshPacket *handleTransmitInterrupt();

  protected:
    /** A frame the readout task took out of the radio, and what addReceiveMetadata() would have read with it */
    struct CapturedRxInfo {
        int32_t rssi;
        float snr;
        float frequencyError; // corrected frequency offset, read with the frame (Nexus operator data)
        int16_t state;        // readData()'s result
        uint16_t len;
        uint8_t rxCR;         // the LoRa header's raw coding rate, read with the frame
        bool hasCRC;          // the LoRa header's CRC flag, likewise
        bool headerInfoValid; // false where the chip would not report them
        uint32_t endMs;       // millis() when the reception ended (the readout ran), for the MeshCore LBT timing
    };

    /** Read out and deliver the frame behind RX_DONE; with captured, deliver one the readout task already took */
    void handleReceiveInterrupt(const CapturedRxInfo *captured = nullptr);

  private:
    /** Set across the getPacketTime() of a captured frame, so computePacketTime() takes that frame's header info
     *  instead of reading the chip. Only ever set and cleared on the radio thread, inside handleReceiveInterrupt(). */
    const CapturedRxInfo *rxCapturedHeader = nullptr;

    static void timerCallback(void *p1, uint32_t p2);

    virtual void onNotify(uint32_t notification) override;

    /**
     * Provide a raw LoRa frame for transmission without the Meshtastic PacketHeader, for the
     * experimental MeshCore relay. The frame is copied; TX is tracked by rawSending and
     * completed in handleTransmitInterrupt() without touching sendingPacket/radioBuffer.
     */
    bool sendRawFrame(const uint8_t *bytes, size_t len) override;

    /** Queue a raw MeshCore frame for the next idle radio slot (see RadioInterface::queueMeshCoreFrame). */
    bool queueMeshCoreFrame(const uint8_t *bytes, size_t len, uint32_t delayMs = 0) override;

    size_t formatContentionStats(char *buf, size_t len) override;

    /** True if a MeshCore frame may go on air now: meshCoreTxPossible() and within the duty cycle. */
    bool meshCoreTxAllowed();
    /** True unless MeshCore TX is refused for good: radio disabled, tx_enabled off, alternate modem or unsupported chip. */
    bool meshCoreTxPossible();
    /** True while our TX airtime stays within the regional duty cycle (or it is overridden). */
    bool meshCoreWithinDutyCycle();

    /** True when the driver switches to the MeshCore sync word for a raw frame (SX126x, LR11x0, LR20x0). */
    virtual bool meshCoreTxSupported() const { return false; }

#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
    /** Dedup + optional relay for MeshCore frames, fed from handleReceiveInterrupt. */
    MeshCoreRepeater meshCoreRepeater;

    /** True if the frame in radioBuffer decrypts as a Meshtastic packet on one of our channels. */
    bool isMeshtasticOnOurChannels(size_t length);
#endif

    /**
     * If a MeshCore frame is due and the radio and channel are free, transmit it raw. Otherwise it stays queued for the
     * next meshCoreRelayTick(). No-op when the sniffer is disabled.
     */
    void maybeSendMeshCoreFrame();

#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
    /** The channel scan and the transmit it decides, as one radio sequence. True when the frame went on air. */
    bool scanAndSendMeshCoreFrame(const uint8_t *frame, size_t len, uint32_t now, bool forced);
    /** True, with the frame held for one slot draw, while the radio cannot take a transmit. */
    bool holdMeshCoreWhileRadioBusy(uint32_t now);
    /** Drop the due frame: MeshCore cannot transmit at all. */
    void dropUnsendableMeshCoreFrame();
    /** isChannelActive() for MeshCore's LBT and its CAD probes, at detPeak (0 = the driver's own). */
    bool isChannelActiveForMeshCore(uint8_t detPeak);
    bool meshCoreDeferralWantsLog();
    uint32_t lastMeshCoreDeferLogMs = 0;

    /** The radio side of the MeshCore adaptive CAD. */
    class MeshCoreCadPort : public MeshCoreCadRadio
    {
      public:
        explicit MeshCoreCadPort(RadioLibInterface &radio) : radio(radio) {}
        uint8_t cadBasePeak() override { return radio.meshCoreCadBasePeak(); }
        uint8_t cadPeakMin() override { return radio.meshCoreCadPeakMin(); }
        uint8_t cadPeakMax() override { return radio.meshCoreCadPeakMax(); }
        bool idleForNoiseSample() override;
        int readRssiBurst(int16_t *out, int n) override;
        int noiseFloorMinDbm() override;
        ProbeResult cadProbe(uint8_t peak) override;
        uint32_t cadProbeRxMs() override;
        uint32_t clockMs() override;
        void pauseMs(uint32_t ms) override;

        /** cadHandoffRxStart of the RX the last busy probe handed over to; 0 = none. */
        uint32_t probeHandoff = 0;

      private:
        RadioLibInterface &radio;
    };
    MeshCoreCadPort meshCoreCadPort{*this};
    MeshCoreAdaptiveCad meshCoreCad{meshCoreCadPort};
    MeshCoreCadModemWatch meshCoreCadModem;

    /** One step of the adaptive CAD, from the service thread; persists a moved offset. Returns ms until the next. */
    uint32_t meshCoreCadTick();
    void forgetMeshCoreCadLearning(uint8_t base);
    void persistMeshCoreCadOffset(int8_t offset, uint8_t base);

    /** The RX that began at handoffStart (a CAD handoff) ended so: the probe that handed over to it is answered. */
    void noteMeshCoreCadProbeOutcome(uint32_t handoffStart, MeshCoreCadController::ProbeOutcome outcome);

    /** Owns the MeshCore relay's wake-ups, apart from the radio thread's single notification slot. */
    MeshCoreRelayThread *meshCoreRelayThread = nullptr;

    /** Create the relay and ADVERT threads on the first armed RX. */
    void startMeshCoreThreads();

    /** Schedule the relay thread for when the next queued MeshCore frame can go out. */
    void wakeMeshCoreRelay();

    /**
     * A reception ended at endMs, with a frame or a damaged one: the MeshCore relay dates its next slot draw from it, and
     * a deferral waiting for it is woken.
     */
    void noteMeshCoreRxEnd(uint32_t endMs);

    /** Give the relay the listen-before-talk slot of the modem now in use. */
    void refreshMeshCoreLbtSlot();

    /** Owns the ADVERT schedule; the radio thread's single notification slot cannot hold a long timer. */
    concurrency::OSThread *meshCoreAdvertThread = nullptr;
    // Next flood ADVERT. Zero-hop adverts are not sent: a flood reaches the direct neighbours as well.
    uint32_t nextMeshCoreFloodAdvertMs = 0;
    // The alias flood that belongs with the current flood ADVERT is still to be queued (one own frame at a time).
    bool meshCoreAliasFloodPending = false;
    // Queue attempts spent on that alias flood, so a persistent failure does not retry every minute until the next slot.
    uint8_t meshCoreAliasFloodAttempts = 0;
    // The wait after an ADVERT the queue refused.
    MeshCoreAdvertHold meshCoreAdvertHold;
    // A flood ADVERT has gone out since boot: an alias enabled after that must be announced without waiting 12 h.
    bool meshCoreFloodAdvertSent = false;

    /** Keep the announced MeshCore type and the relay alias in step with the Meshtastic role and rebroadcast policy. */
    void updateMeshCoreRole();

  public:
    /**
     * One step of the MeshCore relay, run from its own thread: sends what is due and returns ms until the next step,
     * or disables the thread when nothing is queued.
     */
    uint32_t meshCoreRelayTick();

    /**
     * One step of the MeshCore ADVERT schedule, run from its own thread: loads the identity, queues a signed
     * ADVERT when due, and nudges the radio thread until it is on air. Returns ms until the next step.
     */
    uint32_t meshCoreAdvertTick();

    /**
     * Housekeeping around the ADVERT schedule, run from the same thread: hands the identity to the companion once it
     * exists, restores the saved contacts, saves them again when they changed, and times out unanswered direct
     * messages. Returns ms until the next step.
     */
    uint32_t meshCoreServiceTick();

#if MESHTASTIC_ENABLE_MESHCORE_COMPANION
    /// Write the MeshCore nodes to flash when they changed and their save window has run out.
    void saveMeshCoreContactsIfChanged();
#endif

    /// Load /prefs/meshcore_config.bin into the settings and apply them. A missing or bad file changes nothing.
    void reloadMeshCoreConfig();

    /// Write the settings to /prefs/meshcore_config.bin. False if the write failed.
    bool saveMeshCoreConfig();

    /// Write the identity in use back to flash after a format, or the node would get another key on reboot. True if there is none.
    bool resaveMeshCoreIdentity();

    /// Save and load MeshCore regions to /prefs/meshcore_regions.bin.
    bool saveMeshCoreRegions();
    bool reloadMeshCoreRegions();

    /// Set the relay policy (MeshCoreConfig::RelayMode) and apply it at once.
    void setMeshCoreRelayMode(MeshCoreConfig::RelayMode mode);

    /// Set the flood ADVERT period in hours, 0 for the built-in default. The next scheduled flood uses it.
    void setMeshCoreAdvertHours(uint8_t hours);

    /// The settings in force, loaded from flash first if that has not happened yet.
    MeshCoreConfig currentMeshCoreConfig();

    /// Set the firewall: MeshCoreConfig::DROP_* bits, minutes between two kept adverts of one key, and frames a minute from one
    /// neighbouring repeater (0 = no limit). Applies at once; /mtc SAVE keeps it.
    void setMeshCoreFirewall(uint8_t dropMask, uint8_t advertGapMin, uint8_t hopRatePerMin);

    /// Set the path hash size in bytes (1..3) of the floods this node originates, 0 for the default.
    void setMeshCorePathHashSize(uint8_t bytes);

    /// Set how many repeaters a flood may have crossed before it is not relayed: any flood, an unscoped one, an ADVERT.
    /// 0 keeps a limit's default.
    void setMeshCoreFloodLimits(uint8_t general, uint8_t unscoped, uint8_t advert);

    /// Set cad.ceiling: seconds a busy channel may hold a MeshCore frame back before it goes out without listening (5..59),
    /// 0 for the default.
    void setMeshCoreCadCeiling(uint8_t secs);

    /// Turn the relay's twin guard on or off (damaged copies of a forwarded flood are not flooded again).
    void setMeshCoreTwinGuard(bool on);

    /// Adaptive CAD settings (ZephCore cad.*): auto, the offset (-8..12), seconds between probes (0 = off, else 10..255)
    /// and the busy cap in % (0 = off, 1..90). Each applies at once; SAVE keeps them.
    void setMeshCoreCadAuto(bool on);
    void setMeshCoreCadOffset(int8_t offset);
    void setMeshCoreCadProbeSecs(uint8_t secs, bool useDefault);
    void setMeshCoreCadBusycap(uint8_t pct, bool useDefault);
    /// Forget the probe statistics and put the offset back to 0.
    void resetMeshCoreCad();
    /// `/mtcl MESHCORE CAD`: the adaptive CAD's state. Returns its length.
    size_t formatMeshCoreCadStatus(char *buf, size_t len);

    /// `/mtcl MESHCORE LBT`: the relay's listen-before-talk streak and counters (ZephCore `get lbt.stats`). Returns its length.
    size_t formatMeshCoreLbtStatus(char *buf, size_t len);

    /// Turn the hybrid RX sync word on or off and re-arm RX at once. False when this radio has no hybrid sync word. A diagnostic
    /// switch, not saved: with it off the radio does not hear MeshCore, and a reboot turns it on again.
    bool setMeshCoreHybridSync(bool enabled);
    bool isMeshCoreHybridSync() const;
    /// True when the driver has a hybrid sync word to switch (SX126x, LR11x0, LR20x0).
    bool supportsMeshCoreHybridSync() const { return meshCoreTxSupported(); }
    /// The word RX listens on while the hybrid sync is on.
    virtual uint16_t meshCoreHybridRxWord() const { return MESHTASTIC_MESHCORE_RX_SYNCWORD; }
    /// True where no single word hears both networks at every level, so one of them has to come first.
    virtual bool hasMeshCoreSyncPriority() const { return false; }
    /// Put MeshCore or Meshtastic first, turning the hybrid sync on; /mtc SAVE keeps it. False without a priority.
    bool setMeshCoreSyncFirst(bool meshCoreFirst);
    bool isMeshCoreSyncFirst() const { return meshCoreConfig.meshCoreSyncFirst(); }

    /// Queue a flood ADVERT now. False while the last one asked for this way is less than MESHCORE_ADVERT_NOW_MIN_MS old.
    bool requestMeshCoreAdvertNow();

    /// Milliseconds until the next scheduled flood ADVERT, 0 when it is due.
    uint32_t meshCoreAdvertDueInMs() const;

    /// Views for /mtc MESHCORE.
    const MeshCoreConfig &getMeshCoreConfig() const { return meshCoreConfig; }
    const MeshCoreRepeater &getMeshCoreRepeater() const { return meshCoreRepeater; }
    MeshCoreRepeater &getMeshCoreRepeater() { return meshCoreRepeater; }

  private:
    uint32_t meshCoreContactsFingerprint = 0; // of what is on flash, so a save happens only on a change
    uint32_t meshCoreRepeatersFingerprint = 0; // same for the repeater names saved in that file
    uint32_t meshCoreStoreRevisionSeen = 0;    // the store revision the fingerprints were last computed at
    bool meshCoreContactsChanged = false;      // the contacts differ from what is on flash
    bool meshCoreRepeatersChanged = false;     // the repeater names differ from what is on flash
    uint32_t lastMeshCoreContactsSaveMs = 0;
    uint32_t lastMeshCoreNodeDbSyncMs = 0;
    bool meshCoreContactsLoaded = false;

    // The settings Nexus changes, applied to the repeater. Loaded on the first service tick or the first change,
    // whichever comes first, so a change made before that tick is not overwritten by the file.
    MeshCoreConfig meshCoreConfig;
    bool meshCoreConfigLoaded = false;
    // The RX running now still listens on the word of the other priority.
    bool meshCoreSyncStale = false;
    void applyStaleMeshCoreSync();
    void ensureMeshCoreConfigLoaded();
    /// Push the loaded settings into the repeater.
    void applyMeshCoreConfig();
    // The last ADVERT asked for by Nexus: a request again within MESHCORE_ADVERT_NOW_MIN_MS is refused.
    bool meshCoreAdvertNowSent = false;
    uint32_t lastMeshCoreAdvertNowMs = 0;

  public:
#endif

  public:
    /// True while continuous RX dynamically switches from 0x2B to 0x12 after preamble detection.
    virtual bool isLrDualSyncActive() const { return false; }

  protected:
    /** True if a raw (non-MeshPacket) frame is currently being transmitted. */
    bool isRawSending() const { return rawSending; }

    uint8_t rawTxBuf[MAX_LORA_PAYLOAD_LEN];
    size_t rawTxLen = 0;
    bool rawSending = false;

    /**
     * Start an immediate transmit
     *  This method is virtual so subclasses can hook as needed, subclasses should not call directly
     *  @return true if packet was sent
     */
    virtual bool startSend(meshtastic_MeshPacket *txp);

    meshtastic_QueueStatus getQueueStatus();

  protected:
    uint32_t activeReceiveStart = 0;
    // Time::getMillis() when a look cleared PREAMBLE_DETECTED and began holding TX, or 0 if no hold.
    uint32_t preambleHoldStart = 0;
    // Whether a look has found HEADER_VALID since this hold began, which makes it a frame rather than a bare preamble.
    bool preambleHoldHeaderSeen = false;

    /** Airtime of the longest frame we could be receiving: 255 bytes at CR 4/8 with CRC, whatever our own CR. */
    uint32_t maxRxFrameMsec();

    /** True while a cleared preamble still holds TX; ends the hold once one max frame has passed. */
    bool preambleHoldActive();

    /** Clear a bare PREAMBLE_DETECTED and hold TX one max frame, unless a hold is already running. */
    void holdOnPreamble();

    /** True while a bare-preamble hold has outlived the time a frame we could decode needs to show its header, so the
     *  pre-TX CAD may settle it rather than the TX path waiting out the whole hold. */
    bool preambleHoldPeekable();

    /** Whether a packet is waiting to transmit; txQueue itself stays private. */
    bool hasQueuedTx() { return !txQueue.empty(); }

    bool receiveDetected(uint16_t irq, unsigned long syncWordHeaderValidFlag, unsigned long preambleDetectedFlag);

    /** Do any hardware setup needed on entry into send configuration for the radio.
     * Call the base method on success. A setup error must prevent launch. */
    virtual int16_t configHardwareForSend();
    int16_t checkedTxCommand(int16_t res);

    /** RadioLib's scanChannel() with a bounded wait: a refused CAD never raises the IRQ it blocks on. */
    template <typename Radio> int16_t boundedScanChannel(Radio &radio, const ChannelScanConfig_t &cfg)
    {
        const int16_t res = checkedTxCommand(radio.startChannelScan(cfg));
        if (res != RADIOLIB_ERR_NONE)
            return res;
        const uint32_t startedMs = Time::getMillis();
        const uint32_t limitMs = 4 * preambleTimeMsec + 500; // well past the longest CAD
        while (!module.hal->digitalRead(module.getIrq())) {
            if (!Throttle::isWithinTimespanMs(startedMs, limitMs))
                return RADIOLIB_ERR_RX_TIMEOUT;
            module.hal->yield();
        }
        return radio.getChannelScanResult();
    }

    /** Put radioBuffer's first numbytes on air; a subclass may launch a payload it staged during the scan */
    virtual int16_t launchTransmit(size_t numbytes);

    /** The chip's RSSI includes any FEM LNA gain ahead of it; refer it to the antenna so it does not step when the LNA
     *  switches */
    static int32_t rssiAtAntenna(int32_t chipRssi);

    /** Drop what an earlier TX left staged in the chip, before the next one is written */
    virtual void discardStaleTxBytes() {}

    /** startTransmit(), then ask the chips that report it late whether they refused SetTx */
    int16_t startTransmitChecked(const uint8_t *data, size_t len);

    /** The packet the running channel scan is clearing the way for, so the scan can stage it; null otherwise */
    meshtastic_MeshPacket *scanForTx = nullptr;

    /** Could we send right now (i.e. either not actively receiving or transmitting)? */
    virtual bool canSendImmediately();

    /** busyRx deferrals since the last line, and when that line went out (0 = never) */
    uint32_t lastBusyRxLogMs = 0;
    uint32_t busyRxDeferred = 0;

    /**
     * Raw ISR handler that just calls our polymorphic method
     */
    static void isrRxLevel0();

    /**
     * If a send was in progress finish it and return the buffer to the pool */
    void completeSending();

    /** If a raw (non-MeshPacket) frame was being transmitted, mark it finished and log its airtime. */
    void completeRawSend();

    /** Clear sendingPacket and release its per-packet radio state; returns the packet, or null. */
    meshtastic_MeshPacket *detachSentPacket();

    /** Airtime, counters, log and pool release for a packet detachSentPacket() returned. */
    void finishSentPacket(meshtastic_MeshPacket *p);

    /**
     * Add SNR data to received messages
     */
    virtual void addReceiveMetadata(meshtastic_MeshPacket *mp) = 0;

    /** Chip specific arm/disarm of the radio IRQ; call enableInterrupt()/disableInterrupt() instead */
    virtual void setRadioIsr(void (*callback)()) = 0;
    virtual void clearRadioIsr() = 0;

    /**
     * Subclasses must override, implement and then call into this base class implementation
     */
    virtual void setStandby();

    /** setStandby() for callers that can recover: a driver that can lose its state returns the error instead. */
    virtual int16_t trySetStandby()
    {
        setStandby();
        return RADIOLIB_ERR_NONE;
    }

    /** The LoRa header's raw coding rate and CRC flag for the frame the chip holds now; false where it cannot report
     *  them. Read with the frame, not later: on a chip left listening the status describes whatever it is receiving. */
    virtual bool readRxHeaderInfo(uint8_t &, bool &) { return false; }

    /** Corrected frequency offset for the frame the chip holds now. Read with the frame on the readout-task path, so
     *  the Nexus stats get this frame's offset rather than the next one's. Defaults to none. */
    virtual float readFrequencyError() { return 0.0f; }

    /** Drop what the chip still holds of a frame nobody will read out. Only a chip that receives into a FIFO keeps it:
     *  there the next readout would start with the dropped frame's bytes. */
    virtual void discardUnreadRxFrame() {}

    /** False when the chip's RX FIFO holds fewer than len bytes, which readData() would pad out with filler and pass as a
     *  clean frame. Asked just before readData(); a chip without a FIFO, or one that cannot tell, answers true. */
    virtual bool rxFifoHoldsFrame(size_t len)
    {
        (void)len;
        return true;
    }

    /// RadioLib returns its negative RADIOLIB_ERR_* codes through the same unsigned microsecond count it
    /// returns durations in, so an error reads as 4294967ms of airtime for one packet and takes the node
    /// off the air until it reboots (#11935). The codes are int16_t, so they wrap to the top of the
    /// range; the slowest packet we can configure is ~229s, well clear of it.
    static bool isRadioLibTimeError(RadioLibTime_t usec) { return usec == 0 || usec >= (RadioLibTime_t)0 - 32768; }

    // Nexus port (Nexus-28001, 2026-08-16): override the virtual applyNexusSyncwordOverride() to
    // apply NexusModule::syncword_override (vault v40) to the subclass's syncWord member.
    // Called from RadioInterface::applyModemConfig() before any driver reads syncWord.
    // syncword_override == 0 means "use Meshtastic default 0x2b" and writes it back, so RESET
    // takes effect without a reboot.
    void applyNexusSyncwordOverride() override;

    /** True while the Nexus alternate modem (FSK/FLRC) is active. Defined in the .cpp to keep NexusModule.h out of this header. */
    static bool altModemActive();

    /**
     * Airtime in ms of a pl-byte packet on the alternate modem, from RadioLib's reported time-on-air or, when RadioLib
     * omits the active modem branch, from the modem parameters. 0 when neither is usable (caller falls back to LoRa maths).
     */
    static uint32_t altModemPacketTime(uint32_t pl, RadioLibTime_t reported);

    /**
     * Derive packet time either for a received (using header info) or a transmitted packet.
     * Without useRxHeaderInfo a received packet is timed on the configured coding rate and CRC.
     */
    template <typename T> uint32_t computePacketTime(T &lora, uint32_t pl, bool received, bool useRxHeaderInfo = true)
    {
        // Nexus FSK/FLRC: When alternate modem is active, calculate airtime directly
        // from the active modem driver parameters rather than applying LoRa DR math.
        if (altModemActive()) {
            if (uint32_t ms = altModemPacketTime(pl, lora.getTimeOnAir(pl)))
                return ms;
        }

        DataRate_t dr = getDataRate();
        PacketConfig_t pc = getPacketConfig();

        if (received && useRxHeaderInfo) {
            // Received packet configuration must be the same as configured, except for coding rate and CRC
            uint8_t rxCR = 0;
            bool hasCRC = true;
            // A frame the readout task took carries its own header info, read off the chip with it. Asking the chip
            // here would read the status of whatever it is receiving now, since the resume leaves it listening.
            bool haveHeaderInfo;
            if (rxCapturedHeader) {
                haveHeaderInfo = rxCapturedHeader->headerInfoValid;
                rxCR = rxCapturedHeader->rxCR;
                hasCRC = rxCapturedHeader->hasCRC;
            } else {
                RadioSequence seq(this); // a chip read, from callers that hold no sequence: see getTimeOnAir() below
                haveHeaderInfo = lora.getLoRaRxHeaderInfo(&rxCR, &hasCRC) == RADIOLIB_ERR_NONE;
            }
            if (haveHeaderInfo) {
                // Raw 0 is reserved and >7 is either undefined or an LR2021-only convolutional rate no
                // Meshtastic peer can send. calculateTimeOnAir() would multiply by it unchecked.
                if (rxCR < 1 || rxCR > 7) {
                    LOG_WARN("Bogus RX coding rate %d from radio, use configured %d", rxCR, dr.lora.codingRate);
                } else {
                    // Go from raw header value to denominator
                    if (rxCR < 5) {
                        rxCR += 4;
                    } else if (rxCR == 7) {
                        rxCR = 8;
                    }

                    dr.lora.codingRate = rxCR;
                    pc.lora.crcEnabled = hasCRC;
                }
            }
        } else if (!received) {
            // Reads the packet type back over SPI, so a chip that lost its config answers WRONG_MODEM. Called after every
            // send by finishSentPacket() and the router, which hold no sequence: unlocked, a readout could land inside it.
            RadioLibTime_t reported;
            {
                RadioSequence seq(this);
                reported = lora.getTimeOnAir(pl);
            }
            if (!isRadioLibTimeError(reported))
                return reported / 1000;
            LOG_WARN("%s%d from getTimeOnAir, use configured modem", radioLibErr, (int)(int16_t)reported);
        }

        // Arithmetic on the config we asked for, with no readback to fail. Guarded too: once a code is
        // in milliseconds nothing downstream can tell it from a duration.
        RadioLibTime_t computed = lora.calculateTimeOnAir(modemType, dr, pc, pl);
        if (isRadioLibTimeError(computed)) {
            LOG_ERROR("%s%d from calculateTimeOnAir", radioLibErr, (int)(int16_t)computed);
            return 0;
        }

        return computed / 1000;
    }

    const char *radioLibErr = "RadioLib err=";

    /// TCXO_STARTUP_DELAY_US, or Lora.DIO3_TCXO_DELAY_US on Portduino
    static uint32_t tcxoStartupDelayUs();

    /// Reprogram the TCXO start-up delay, which begin() resets to RadioLib's 5000 us. No-op without a TCXO Vref.
    template <typename R> void applyTcxoStartupDelay(R &radio, float tcxoVoltage)
    {
        if (tcxoVoltage <= 0)
            return;
        const uint32_t delayUs = tcxoStartupDelayUs();
        const int16_t err = radio.setTCXO(tcxoVoltage, delayUs);
        if (err == RADIOLIB_ERR_NONE)
            LOG_DEBUG("TCXO start-up delay %u us", (unsigned)delayUs);
        else
            LOG_WARN("TCXO start-up delay %u us not set %s%d", (unsigned)delayUs, radioLibErr, err);
    }

    /**
     * If the packet is not already in the late rebroadcast window, move it there
     */
    void clampToLateRebroadcastWindow(NodeNum from, PacketId id);

    /**
     * If there is a packet pending TX in the queue with a worse hop limit, remove it pending replacement with a better version
     * @return Whether a pending packet was removed
     */

    bool removePendingTXPacket(NodeNum from, PacketId id, uint32_t hop_limit_lt) override;

    /** Retire RX_DONE and CRC_ERR, and the chip's copy of the frame, for a frame nothing will read out. readData() clears
     * its own, so this is for the early outs in handleReceiveInterrupt() that return before it: left latched, they would
     * be taken for an unread frame and re-notified for as long as they sit there. */
    void clearReadIrqs();

    /** @return whether a latched RX_DONE was found and notified, so a caller can say which look caught it */
    bool checkRxDoneIrqFlag();
    void checkTxDoneIrqFlag();

    /** From the TX_DONE interrupt, put the chip straight back into RX; false if it did not */
    virtual bool rearmReceiveFromIsr() { return false; }

    /** After TX, take over the RX that rearmReceiveFromIsr() started instead of restarting it; false if there is none */
    virtual bool adoptReceiveArmedFromIsr() { return false; }

    /** LR dynamic dual-RX hooks driven by the readout task under RadioSequence; no-op on other radios. */
    virtual uint32_t dualSyncWaitUs() const { return UINT32_MAX; }
    virtual void handleDualSyncIrqLocked() {}
    bool dualSyncFrameReadyLocked()
    {
        if (!isLrDualSyncActive())
            return false;
        handleDualSyncIrqLocked();
        // RX_DONE can join a high PREAMBLE line before its selective clear, producing no second edge.
        return iface->checkIrq(RADIOLIB_IRQ_RX_DONE) == 1;
    }
    virtual void onDualSyncRxEndedLocked() {}
    virtual void serviceDualSyncLocked() {}

    /** Wake the radio thread for a captured frame, or an RX to re-arm, without clobbering a pending TX/fragment notification. */
    bool notifyReadout();
    /** Dual RX: a preamble still latched is an edge the readout task has not served. Wake it to open the sync window,
     *  never clear the flag here. False when `irqPreamble` is not set or this is not a dual RX. */
    bool wakeForLatchedPreamble(bool irqPreamble);

    /** Software-poll substitute for a hardware DIO interrupt, for radios whose IRQ line sits behind
     * an I2C IO expander with no INT routed to the MCU (e.g. Meshnology W10, LORA_DIO1_SOFTWARE_POLL).
     * The chip-specific subclass polls the radio's IRQ status register from the radio thread and
     * synthesizes ISR_TX/ISR_RX events equivalent to the hardware DIO1 interrupt. */
    void deliverPendingIrqFromPoll(PendingISR cause);
    void scheduleIrqPollTick();
    static bool isIsrTxCallback(void (*callback)());
    virtual void handleSoftwareLoraIrqPoll() {}

    /** Take the radio-sequence lock, returning whether it was actually taken - see RadioSequence. The lock is
     *  created in the constructor, so every sequence in a readout-task build holds it; a sequence that could not
     *  take one has nothing to release. Without a readout task at all, both are no-ops. */
#ifdef MESHTASTIC_RX_READOUT_TASK
    bool lockRadioSequence();
    void unlockRadioSequence();
#else
    bool lockRadioSequence() { return false; }
    void unlockRadioSequence() {}
#endif

    /** Held across a whole RadioLib call sequence, so the readout task cannot run between its calls.
     *
     *  The SPI lock is per transaction, so it does not span a sequence, and every driver's readData() ends by
     *  clearing the chip's IRQ flags - SX128x also drops to standby first. A readout landing inside a channel
     *  scan, an RX arm, a transmit setup or a reconfigure would therefore clear flags that sequence is about to
     *  rely on, or move the chip out from under it.
     *
     *  The lock is recursive, because these sequences nest, and it inherits priority, so a readout waiting on
     *  the radio thread lifts it rather than sitting behind it. Holding it does NOT bound a readout by the whole
     *  main loop - only by the radio call sequence in flight, which is why packet delivery stays outside it.
     *
     *  Lock order: this lock is always taken BEFORE the SPI lock, never while holding it. RadioLib takes the SPI
     *  lock per transaction inside the calls a sequence makes, so every holder acquires them in that order; a
     *  caller that took the SPI lock first and then entered a sequence would invert it. */
    class RadioSequence
    {
      public:
        explicit RadioSequence(RadioLibInterface *iface) : iface(iface), held(iface->lockRadioSequence()) {}
        ~RadioSequence()
        {
            if (held)
                iface->unlockRadioSequence();
        }
        RadioSequence(const RadioSequence &) = delete;
        RadioSequence &operator=(const RadioSequence &) = delete;

      private:
        RadioLibInterface *iface; // declared before held: held's initializer calls through it
        bool held;
    };

#ifdef MESHTASTIC_RX_READOUT_TASK
    /** From the RX_DONE interrupt, wake the readout task; false if there is none. The interrupt stays enabled, and the
     *  task notifies ISR_RX once the frame is out of the radio. */
    bool rxDoneFromIsr();
    bool rxReadoutActive() const { return rxReadoutTask != nullptr; }
    /** Hand an RX_DONE found by a poll to the readout task; false if there is no task. Does not wait: the
     *  radio-sequence lock, not a wait here, is what keeps the task out of the caller's RadioLib calls. */
    bool wakeRxReadout();
    /** Deliver every frame the readout task captured; returns how many */
    unsigned deliverCapturedFrames();
    /** Frames the readout task took out of the radio that are still to be delivered */
    bool hasCapturedFrames() const { return rxRingHead != rxRingTail; }
    /** From the TX_DONE interrupt, have the readout task call rearmReceiveFromTask() before anything else; false if there
     *  is no task. For drivers that re-arm RX through RadioLib, which an interrupt cannot call. */
    bool requestRearmFromIsr();
    /** The readout task's half of requestRearmFromIsr() */
    virtual void rearmReceiveFromTask() {}
    /** Ensure startRxReadoutTask() has run before arming an IRQ mask that relies on it. */
    void ensureRxReadoutTask()
    {
        if (!rxReadoutTaskTried)
            startRxReadoutTask();
    }

  private:
    /** Start the readout task above the calling task (the main loop), once */
    void startRxReadoutTask();
    TickType_t dualSyncWaitTicks() const;
    static void rxReadoutTaskMain(void *arg);
    /** One readout, from the task, with the RadioLib calls handleReceiveInterrupt() makes */
    void readOutFromTask();
    /** Move the oldest captured frame into radioBuffer; false if there is none */
    bool takeCapturedFrame(CapturedRxInfo &info);

    TaskHandle_t rxReadoutTask = nullptr;
    bool rxReadoutTaskTried = false;
    /** Recursive, priority-inheriting; guards a whole RadioLib call sequence - see RadioSequence */
    SemaphoreHandle_t radioSeqMutex = nullptr;
    /** Captured frames: the task produces, the radio thread consumes */
    struct CapturedFrame {
        CapturedRxInfo info;
        uint8_t data[sizeof(RadioBuffer)];
    };
    static constexpr uint8_t rxRingSize = 9; // holds 8, for frames that end back to back behind a long main-loop hold
    CapturedFrame rxRing[rxRingSize] = {};
    volatile uint8_t rxRingHead = 0, rxRingTail = 0;
    volatile uint32_t rxReadoutFrames = 0, rxReadoutDropped = 0, rxReadoutBadLength = 0;
    /** Set by requestRearmFromIsr(), taken by the task */
    volatile bool rxRearmFromTaskPending = false;

  protected:
    /** The task re-armed RX at TX_DONE and the radio thread has not yet handled that TX_DONE: until it does, a frame the
     *  task reads must not overwrite the pending ISR_TX, or the TX is never completed. onNotify() delivers it instead. */
    volatile bool rxArmedBeforeTxDone = false;
#else
    bool rxDoneFromIsr() { return false; }
    bool requestRearmFromIsr() { return false; }
    bool rxReadoutActive() const { return false; }
    bool wakeRxReadout() { return false; }
    unsigned deliverCapturedFrames() { return 0; }
    bool hasCapturedFrames() const { return false; }
    void ensureRxReadoutTask() {}
#endif
};
