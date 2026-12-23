#pragma once
#if RADIOLIB_EXCLUDE_LR11X0 != 1
#include "LrDualSync.h"
#include "MeshCoreCadPeak.h"
#include "RadioLibInterface.h"

// After TX_DONE the LR11x0 waits in standby for the radio thread to restart RX, which a main-loop hold can stretch by
// hundreds of ms. With the readout task, the TX_DONE interrupt has the task restart it instead.
//
// Restarting RX after a frame is a standby and the whole RX setup again, deaf throughout, where a continuous RX is still
// listening. We pick that RX back up instead, once the chip reports it is still in RX.

/**
 * \brief Adapter for LR11x0 radio family. Implements common logic for child classes.
 * \tparam T RadioLib module type for LR11x0: SX1262, SX1268.
 */
template <class T> class LR11x0Interface : public RadioLibInterface
{
  public:
    LR11x0Interface(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
                    RADIOLIB_PIN_TYPE busy);

    /// Initialise the Driver transport hardware and software.
    /// Make sure the Driver is properly configured before calling init().
    /// \return true if initialisation succeeded.
    virtual bool init() override;

    /// Apply any radio provisioning changes
    /// Make sure the Driver is properly configured before calling init().
    /// \return true if initialisation succeeded.
    virtual bool reconfigure() override;

    /// Prepare hardware for sleep.  Call this _only_ for deep sleep, not needed for light sleep.
    virtual bool sleep() override;

    bool isIRQPending() override { return lora.getIrqFlags() != 0; }

#ifdef LR11X0_AGC_RESET
    bool resetAGC() override;
#endif

    /** Nexus LCS: busy pin + software RX view (LRxxxx::getStatus is protected, Stat1 mode bits unconfirmed). */
    uint8_t readChipState() override;

#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
    bool meshCoreTxSupported() const override { return true; }
    bool hasMeshCoreSyncPriority() const override { return true; }
    uint16_t meshCoreHybridRxWord() const override
    {
        return isMeshCoreSyncFirst() ? MESHTASTIC_LR11X0_MESHCORE_FIRST_RX_SYNCWORD : MESHTASTIC_LR11X0_MESHCORE_RX_SYNCWORD;
    }
    bool isLrDualSyncActive() const override { return dualSync.isEnabled() && rxArmedContinuous; }
#endif

#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
    uint8_t meshCoreCadBasePeak() override { return MeshCoreCadPeak::lr11x0(sf, (uint32_t)(bw * 1000.0f), getCadSymbolCount()); }
    uint8_t meshCoreCadPeakMin() const override { return MeshCoreCadPeak::LR11X0_MIN; }
    uint8_t meshCoreCadPeakMax() const override { return MeshCoreCadPeak::LR11X0_MAX; }
#endif

  protected:
    /**
     * Specific module instance
     */
    T lora;

    /** Program the sync word used for RX: the hybrid one when enabled, else ours. */
    int16_t setRxSyncWord();


    int16_t getCurrentRSSI() override;

    /// Transceiver firmware version as (major << 8 | minor), and which LR11x0 part this is. Captured at
    /// init() from getVersionInfo(); 0 if the query failed.
    uint16_t transceiverFw = 0;
    uint8_t transceiverDevice = 0;

    /**
     * Glue functions called from ISR land
     */
    virtual void clearRadioIsr() override;

    /**
     * Enable a particular ISR callback glue function
     */
    virtual void setRadioIsr(void (*callback)()) override { lora.setIrqAction(callback); }

    /** can we detect a LoRa preamble on the current channel? */
    virtual bool isChannelActive() override;

    /** After a MeshCore CAD that exited to standby: listen for what it found, for timeoutUsec at most. */
    bool startReceiveAfterCad(RadioLibTime_t timeoutUsec);

    /** are we actively receiving a packet (only called during receiving state) */
    virtual bool isActivelyReceiving() override;

    /**
     * Start waiting to receive a message
     */
    virtual void startReceive() override;

    /** Restore the RX-side radio config (hybrid sync word, our preamble) before an RX arm */
    int16_t applyReceiveConfig();

    virtual bool dualSyncSupportedByHost() const { return rxReadoutActive(); }
    virtual uint32_t dualSyncNowUs() const { return static_cast<uint32_t>(module.hal->micros()); }
    uint32_t dualSyncWaitUs() const override;
    void handleDualSyncIrqLocked() override;
    void onDualSyncRxEndedLocked() override;
    void serviceDualSyncLocked() override;
    LrDualSync::State dualSync;
    bool dualSyncRestoreFailed = false;

    /**
     *  We override to turn on transmitter power as needed.
     */
    virtual int16_t configHardwareForSend() override;

    /**
     * Add SNR data to received messages
     */
    virtual void addReceiveMetadata(meshtastic_MeshPacket *mp) override;

    virtual void setStandby() override;

    uint32_t getPacketTime(uint32_t pl, bool received) override { return computePacketTime(lora, pl, received); }

    float readFrequencyError() override { return lora.getFrequencyError(); }

    bool readRxHeaderInfo(uint8_t &cr, bool &hasCRC) override
    {
        return lora.getLoRaRxHeaderInfo(&cr, &hasCRC) == RADIOLIB_ERR_NONE;
    }

    // LR1120/LR1121 work in both bands. 4 sub-GHz is the SWSD003 table's row we use; 8 on 2.4 GHz
    // matches SX1280, the other part sharing that band, so one mesh keeps one CW slot.
    uint8_t getCadSymbolCountSubGhz() const override { return 4; }
    uint8_t getCadSymbolCountWideLora() const override { return 8; }

  private:
    /** Program all modem parameters into the chip; returns the first RadioLib error, or RADIOLIB_ERR_NONE */
    int16_t programModemParams();
    /// setOutputPower() on the PA the board needs; LR11X0_FORCE_HP_PA forces the sub-GHz high-power PA.
    int16_t applyOutputPower();

    // Nexus FSK (Phase 2): GFSK programming for LR11x0 (T1000-E); no FLRC on this family.
    int16_t programAltModemFSK();
    uint8_t altModemCaps() const override { return 0x01; } // FSK only
    float altSensitivityDbm();

    /** Reset and re-begin() a chip that lost its runtime configuration (reset/brownout) */
    bool reinitChip();

    /** setStandby()'s body, returning the standby error instead of asserting - for callers that can recover */
    int16_t trySetStandby() override;

#ifdef MESHTASTIC_RX_READOUT_TASK
    bool rearmReceiveFromIsr() override;
    void rearmReceiveFromTask() override;
    bool adoptReceiveArmedFromIsr() override;
    enum RearmState : uint8_t { REARM_NONE, REARM_PENDING, REARM_ARMED, REARM_FAILED };
    volatile uint8_t rearmState = REARM_NONE;
    volatile int16_t rearmErr = 0;
#endif

    /** The chip's mode (stat2 bits 3..1, as RADIOLIB_LR11X0_STAT_2_MODE_*), waiting out a passing FS; 0xFF on failure */
    uint8_t readChipMode();

    /** RX was armed continuous and nothing has taken the chip out of it since, so it is still listening */
    bool rxArmedContinuous = false;
    bool resumeRunningReceive() override;

    LrDualSync::Config computeDualSyncConfig() const;
    uint32_t rxIrqMask() const;
    LrDualSync::IrqFlags readDualSyncIrqFlags();
    int16_t writeDualSyncWord(uint8_t word);
    void failDualSyncWrite();
    /** Recover a chip that lost its runtime state: hardware-reset via begin() and reprogram */
    bool recoverChipStateLoss() override { return reinitChip() && programModemParams() == RADIOLIB_ERR_NONE; }

    /// The TCXO Vref that init() settled on, so reinitChip() can begin() with the same oscillator setup
    float resolvedTcxoVoltage = 0;
};
#endif