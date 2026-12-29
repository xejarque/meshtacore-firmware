#pragma once
#if RADIOLIB_EXCLUDE_LR2021 != 1
#include "LR20x0Band.h"
#include "LrDualSync.h"
#include "MeshCoreCadPeak.h"
#include "RadioLibInterface.h"

// After TX_DONE the LR2021 waits in standby for the radio thread to restart RX, which a main-loop hold can stretch. With the
// readout task, the TX_DONE interrupt has the task restart it instead.
//
// Restarting RX after a frame is a standby and the whole RX setup again, deaf throughout, where a continuous RX is still
// listening. We keep that RX running instead, checking the chip is still in RX first.

/**
 * \brief Adapter for LR20x0 radio family. Implements common logic for child classes.
 * \tparam T RadioLib module type for LR20x0, e.g. LR2021.
 */
template <class T> class LR20x0Interface : public RadioLibInterface
{
  public:
    LR20x0Interface(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
                    RADIOLIB_PIN_TYPE busy);

    /// Initialise the Driver transport hardware and software.
    /// Make sure the Driver is properly configured before calling init().
    /// \return true if initialisation succeeded.
    virtual bool init() override;

    /// Apply any radio provisioning changes
    /// Make sure the Driver is properly configured before calling init().
    /// \return true if initialisation succeeded.
    virtual bool reconfigure() override;

    // Nexus FSK/FLRC (Phase 2): GFSK + FLRC programming for LR2021 (X1, sub-GHz FLRC).
    int16_t programAltModemFSK();
    int16_t programAltModemFLRC();
    uint8_t altModemCaps() const override { return 0x03; } // FSK + FLRC
    float altSensitivityDbm();

    int16_t setConvolutionalCodingRate(uint8_t raw) override;
    uint8_t getConvolutionalCodingRate() const override { return convolutionalCr; }

    /// Prepare hardware for sleep.  Call this _only_ for deep sleep, not needed for light sleep.
    virtual bool sleep() override;

    bool isIRQPending() override { return lora.getIrqFlags() != 0; }

#ifdef LR20X0_AGC_RESET
    bool resetAGC() override;
#endif

    /** Nexus LCS: busy pin + software RX view (LRxxxx::getStatus is protected, Stat1 mode bits unconfirmed). */
    uint8_t readChipState() override;

#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
    bool meshCoreTxSupported() const override { return true; }
    bool hasMeshCoreSyncPriority() const override { return true; }
    uint16_t meshCoreHybridRxWord() const override
    {
        return isMeshCoreSyncFirst() ? MESHTASTIC_LR20X0_MESHCORE_FIRST_RX_SYNCWORD : MESHTASTIC_LR20X0_MESHCORE_RX_SYNCWORD;
    }
    bool isLrDualSyncActive() const override { return dualSync.isEnabled() && rxArmedContinuous; }
#endif

#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
    uint8_t meshCoreCadBasePeak() override { return MeshCoreCadPeak::lr20x0(sf, getCadSymbolCount()); }
    uint8_t meshCoreCadPeakMin() const override { return MeshCoreCadPeak::LR20X0_MIN; }
    uint8_t meshCoreCadPeakMax() const override { return MeshCoreCadPeak::LR20X0_MAX; }
#endif

  protected:
    /**
     * Specific module instance
     */
    T lora;

    /** Program the sync word used for RX: the hybrid one when enabled, else ours. */
    int16_t setRxSyncWord();

    int16_t getCurrentRSSI() override;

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

    float readFrequencyError() override;

    virtual void setStandby() override;

    // GetLoraPacketStatus's coding rate accumulates the bitwise OR of every received header's rate since reset,
    // so one frame at another rate corrupts it for the session - it even reports values DS Table 9-4 does not define.
    // The frame was already decoded on its own header's rate, so time received frames on the configured one.
    uint32_t getPacketTime(uint32_t pl, bool received) override { return computePacketTime(lora, pl, received, false); }

    // LR2021 works in both bands. 4 sub-GHz is Table 6-19's row we use; 8 on 2.4 GHz matches SX1280,
    // the other part sharing that band, so one mesh keeps one CW slot.
    uint8_t getCadSymbolCountSubGhz() const override { return 4; }
    uint8_t getCadSymbolCountWideLora() const override { return 8; }

    /** Empty the TX FIFO of anything an earlier TX left behind, for Meshtastic packets and raw MeshCore frames alike */
    void discardStaleTxBytes() override;

    /** Empty the RX FIFO of a frame nothing read out: RadioLib empties it only at the end of readData() */
    void discardUnreadRxFrame() override;

    /** The RX FIFO's fill level against the frame length the chip reports; true where the level cannot be read */
    bool rxFifoHoldsFrame(size_t len) override;

    /** DC-DC regulator after every begin(), LDO if the variant defines LR2021_REGULATOR_LDO. Warn-only. */
    void applyRegulator();

  private:
    /** A FIFO's fill level in bytes, from GET_TX_FIFO_LEVEL or GET_RX_FIFO_LEVEL; false on SPI failure */
    bool readFifoLevel(uint16_t cmd, uint16_t &level);

    /** All the data bytes of GetLoraPacketStatus (RadioLib reads 6, without freq_offset); false on SPI failure */
    bool readLoRaPacketStatus(uint8_t (&status)[LR2021_LORA_PACKET_STATUS_LEN]);

    /** Chip-side re-init shared by the band-hop and recovery paths: front-end GPIOs, begin(), CRC, RF switch, RX gain */
    bool fullBegin(float freq);

    /// /mtc CONVOLUTIONAL: raw coding rate 8 or 9 for every LoRa TX, 0 = the configured rate
    uint8_t convolutionalCr = 0;

    /// Put convolutionalCr into RadioLib's coding rate and resend SetLoraModulationParams. Every later RadioLib
    /// modulation setter reuses it; only setCodingRate() and begin() replace it, so call this after either.
    void applyConvolutionalCodingRate();

    /** After a chip reset: the PA tables through setOutputPower, and the crystal compensation without a TCXO. Warn-only. */
    void applyPostResetTuning(float freq);

    /** Point RadioLib at the PA tables for this frequency (lr20x0LfPaTable, and Semtech's on 2.4 GHz). */
    void selectPaTables(float freq);

    /** sleep() reset the chip: nothing programmed before it is left. */
    bool chipResetBySleep = false;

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

    /** The chip's mode (stat2 bits 2..0, as the LR20X0_CHIP_MODE_* below), waiting out a passing FS; 0xFF on SPI failure */
    uint8_t readChipMode();
    static constexpr uint8_t LR20X0_CHIP_MODE_STBY_RC = 1;
    static constexpr uint8_t LR20X0_CHIP_MODE_STBY_XOSC = 2;
    static constexpr uint8_t LR20X0_CHIP_MODE_FS = 3;
    static constexpr uint8_t LR20X0_CHIP_MODE_RX = 4;
    static constexpr uint8_t LR20X0_CHIP_MODE_TX = 5;

    /** RX was armed continuous and nothing has put the chip into standby since */
    bool rxArmedContinuous = false;
    bool resumeRunningReceive() override;

    LrDualSync::Config computeDualSyncConfig() const;
    uint32_t rxIrqMask() const;
    LrDualSync::IrqFlags readDualSyncIrqFlags();
    int16_t writeDualSyncWord(uint8_t word);
    void failDualSyncWrite();
    /** Recover a chip that lost its runtime state via the same full begin() the band-hop path uses */
    bool recoverChipStateLoss() override;
};
#endif
