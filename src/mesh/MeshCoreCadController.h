// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 adapters/radio/CadController (MIT): LICENSES/MIT-ZephCore.txt.
#pragma once

#include "MeshCoreCadTuning.h"
#include <cstdint>

/** The detPeak side of the radio, as the controller sees it. */
class MeshCoreCadHw
{
  public:
    /** The family's base detPeak at the current SF/BW; 0 = no adaptive CAD. */
    virtual uint8_t cadBasePeak() = 0;
    /** The driver's absolute detPeak clamp; 0 = none reported. */
    virtual uint8_t cadPeakMin() = 0;
    virtual uint8_t cadPeakMax() = 0;
    /** The offset every later MeshCore LBT CAD runs at. */
    virtual void setCadPeakOffset(int8_t offset) = 0;

  protected:
    ~MeshCoreCadHw() = default;
};

/**
 * Learns the MeshCore LBT detPeak offset from probe verdicts: a probe is a CAD at some level on a channel the noise floor
 * calls quiet, and a busy verdict is resolved later by what the RX that follows it heard. A level whose busy verdicts are
 * mostly false positives is too sensitive; the staircase steps towards the knee of that curve.
 */
class MeshCoreCadController
{
  public:
    struct LevelStats {
        uint16_t probes; // probes run at this level
        uint16_t busy;   // raw busy verdicts
        uint16_t fp;     // busy with no transmitter seen after it (false positive)
        uint16_t tp;     // busy that turned into a received packet
        uint16_t pre;    // busy with a preamble or header seen but nothing decoded: a real transmitter, not a false positive
    };

    /** What the RX after a busy probe ended in. */
    enum ProbeOutcome : int { UNRESOLVED = 0, PACKET = 1, NOTHING = 2, PREAMBLE_ONLY = 3 };

    explicit MeshCoreCadController(MeshCoreCadHw &hw);

    /** Apply the settings. storedBase is the base the persisted offset was learnt against (0 = unknown): across a
     *  base-table change the peak is kept, not the offset. Programs the radio. */
    void configure(bool autoEnabled, int8_t offset, uint8_t busycapPct, uint8_t storedBase);

    bool autoEnabled() const { return autoOn; }
    uint8_t busycapPct() const { return busycap; }
    /** The configured offset: the one that is persisted. */
    int8_t offset() const { return operatingOffset; }

    /** The level window in use: [CAD_LEVEL_MIN, CAD_LEVEL_MAX] narrowed so every level programs a distinct peak under the
     *  driver's clamp. The stats stay indexed by the static window. */
    int8_t levelMinEff();
    int8_t levelMaxEff();

    void resetStats();
    void decayStats();
    const LevelStats &stats(int level) const { return levelStats[level - MeshCoreCadTuning::CAD_LEVEL_MIN]; }

    int8_t pickProbeLevel();
    void recordProbe(int8_t level, bool busy);
    /** A busy probe whose ground truth arrives later, from the RX it handed over to. */
    void setPending(int8_t level, uint32_t deadlineMs)
    {
        pendingLevel = level;
        pendingDeadlineMs = deadlineMs;
    }
    bool hasPending() const { return pendingLevel != NO_PENDING; }
    int8_t pendingProbeLevel() const { return pendingLevel; }
    uint32_t pendingDeadline() const { return pendingDeadlineMs; }
    /** Book the pending probe's outcome; UNRESOLVED withdraws the sample. */
    void resolvePending(ProbeOutcome outcome);

    /** After a verdict: the safety rung first, the optimiser only when the safety did not act and auto is on. */
    void adapt()
    {
        if (!safetyStep() && autoOn)
            staircaseStep();
    }
    /** Airtime protection, whatever auto says. True when it moved. */
    bool safetyStep();
    /** Knee-seeking optimiser. */
    void staircaseStep();
    /** Our own transmits are being refused: one step less sensitive, whatever auto and the stats say. */
    bool relaxOnTxStarvation();

  private:
    static constexpr int8_t NO_PENDING = INT8_MIN;

    int fpRate(int idx) const;
    int busyRate(int idx) const;
    void stepOffset(int8_t to);

    MeshCoreCadHw &hw;
    LevelStats levelStats[MeshCoreCadTuning::CAD_NUM_LEVELS];
    bool autoOn = false;
    int8_t operatingOffset = 0;
    uint8_t busycap = 0;
    uint8_t probeRoundRobin = 0;
    int8_t pendingLevel = NO_PENDING;
    uint32_t pendingDeadlineMs = 0;
};
