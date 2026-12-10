// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 adapters/radio/LoRaRadio (triggerNoiseFloorCalibrate, cadMaintenance, setCadParams) (MIT):
// LICENSES/MIT-ZephCore.txt.
#pragma once

#include "MeshCoreCadController.h"
#include "MeshCoreNoiseFloorEstimator.h"
#include <cstddef>
#include <cstdint>

/** What the adaptive CAD needs from the radio. */
class MeshCoreCadRadio
{
  public:
    enum ProbeResult { PROBE_CLEAR, PROBE_BUSY, PROBE_FAILED };

    /** The family's base detPeak at the current modem settings; 0 = this radio has no adaptive CAD. */
    virtual uint8_t cadBasePeak() = 0;
    /** The detPeak range the driver programs. */
    virtual uint8_t cadPeakMin() = 0;
    virtual uint8_t cadPeakMax() = 0;
    /** Listening and idle - no transmit, no reception under way - so an RSSI read measures the channel. */
    virtual bool idleForNoiseSample() = 0;
    /** Up to n instantaneous RSSI reads; the count read, or -1 when a reception started meanwhile. */
    virtual int readRssiBurst(int16_t *out, int n) = 0;
    /** Thermal noise for the current bandwidth, in dBm: a reading below it is a bad read. */
    virtual int noiseFloorMinDbm() = 0;
    /** One CAD at `peak`. PROBE_BUSY leaves the radio receiving on what it found, for cadProbeRxMs() at most. */
    virtual ProbeResult cadProbe(uint8_t peak) = 0;
    /** The longest RX a busy probe hands over to; 0 = no CAD-to-RX here, so no probing. */
    virtual uint32_t cadProbeRxMs() = 0;
    /** The time now: a busy probe's RX is dated from the end of its CAD, which takes a while. */
    virtual uint32_t clockMs() = 0;
    /** Block for ms: the RSSI start-up dip is waited out before a reading is confirmed. */
    virtual void pauseMs(uint32_t ms) = 0;

  protected:
    ~MeshCoreCadRadio() = default;
};

/** Tells a changed modem from the first sight of it: what was learnt belongs to one spreading factor and bandwidth. */
class MeshCoreCadModemWatch
{
  public:
    enum Change { SAME, FIRST_SEEN, CHANGED };
    /** basePeak 0 = no adaptive CAD at these settings, which is neither a first sight nor a change. */
    Change note(uint8_t spreadingFactor, float bandwidthKHz, uint8_t basePeak);

  private:
    uint8_t sf = 0;
    float bw = 0;
    uint8_t base = 0;
};

/** The MeshCore LBT's detPeak, learnt from noise-floor samples and CAD probes (ZephCore 1.19.0). */
class MeshCoreAdaptiveCad : private MeshCoreCadHw
{
  public:
    explicit MeshCoreAdaptiveCad(MeshCoreCadRadio &radio);

    /** Apply the settings. probeSecs 0 turns probing (and sampling) off; storedBase as MeshCoreCadController::configure. */
    void configure(bool autoEnabled, int8_t offset, uint8_t probeSecs, uint8_t busycapPct, uint8_t storedBase);

    /** One maintenance step at nowMs: resolves a probe past its deadline, samples the floor and probes when due. Returns ms
     *  until the next step is useful. */
    uint32_t tick(uint32_t nowMs);

    /** The detPeak the next MeshCore LBT CAD runs at; 0 = the driver's own. */
    uint8_t lbtPeak();

    /** The RX a busy probe handed over to ended so. Only the first outcome counts. */
    void noteProbeOutcome(MeshCoreCadController::ProbeOutcome outcome);
    bool awaitingProbeOutcome() const { return controller.hasPending() && probeOutcome == MeshCoreCadController::UNRESOLVED; }

    /** MeshCore's own transmits have been refused for a long while: one step less sensitive. */
    void onTxStarved() { controller.relaxOnTxStarvation(); }

    /** True once after the offset moved, so the caller persists it (with cadBasePeak() as its base). */
    bool takeOffsetChanged();

    /** The modem changed: the stats describe another configuration, and the base moved with it. */
    void resetStats() { controller.resetStats(); }

    int8_t offset() const { return controller.offset(); }
    uint8_t basePeak() { return radio.cadBasePeak(); }
    int noiseFloor() const { return floorEstimator.floor(); }
    uint8_t probeSecs() const { return probeIntervalSecs; }
    const MeshCoreCadController &stats() const { return controller; }

    /** `/mtcl MESHCORE CAD`: offset, base, settings, floor and the per-level probe counts. Returns its length. */
    size_t formatStatus(char *buf, size_t len);

  private:
    static constexpr uint32_t RETRY_MS = 5000; // a due sample that found the radio busy
    static constexpr uint8_t MAX_RETRIES = 2;  // then wait for the next full interval
    static constexpr uint32_t PROBE_SLACK_MS = 100;
    static constexpr uint32_t IDLE_TICK_MS = 60000;

    // MeshCoreCadHw, for the controller
    uint8_t cadBasePeak() override { return radio.cadBasePeak(); }
    uint8_t cadPeakMin() override { return radio.cadPeakMin(); }
    uint8_t cadPeakMax() override { return radio.cadPeakMax(); }
    void setCadPeakOffset(int8_t offset) override;

    void resolveDueProbe(uint32_t nowMs);
    void decayIfDue(uint32_t nowMs);
    /** Take one floor sample; true with *rssi set when a full one landed. */
    bool sampleFloor(uint32_t nowMs, int *rssi);
    bool readMedian(int16_t *median);
    void probe();
    uint32_t msUntilNextStep(uint32_t nowMs) const;
    uint8_t peakAt(int8_t level);

    MeshCoreCadRadio &radio;
    MeshCoreCadController controller;
    MeshCoreNoiseFloorEstimator floorEstimator;
    uint8_t probeIntervalSecs = 0;
    int8_t programmedOffset = 0;
    bool offsetChanged = false;
    bool configured = false;
    uint32_t nextSampleMs = 0;
    uint8_t sampleRetries = 0;
    uint32_t lastDecayMs = 0;
    bool decayStarted = false;
    MeshCoreCadController::ProbeOutcome probeOutcome = MeshCoreCadController::UNRESOLVED;
};
