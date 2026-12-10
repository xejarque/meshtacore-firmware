// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 adapters/radio/CadController (MIT): LICENSES/MIT-ZephCore.txt.
#include "MeshCoreCadController.h"

#include "DebugConfiguration.h"
#include <string.h>

using namespace MeshCoreCadTuning;

MeshCoreCadController::MeshCoreCadController(MeshCoreCadHw &hw) : hw(hw)
{
    memset(levelStats, 0, sizeof(levelStats));
}

// The clamp only binds when base + CAD_LEVEL_MIN would land below it.
int8_t MeshCoreCadController::levelMinEff()
{
    const uint8_t base = hw.cadBasePeak();
    const uint8_t pmin = hw.cadPeakMin();
    if (base == 0 || pmin == 0 || (int)base + CAD_LEVEL_MIN >= (int)pmin)
        return CAD_LEVEL_MIN;
    return (int8_t)((int)pmin - (int)base);
}

int8_t MeshCoreCadController::levelMaxEff()
{
    const uint8_t base = hw.cadBasePeak();
    const uint8_t pmax = hw.cadPeakMax();
    if (base == 0 || pmax == 0 || (int)pmax - (int)base >= CAD_LEVEL_MAX)
        return CAD_LEVEL_MAX;
    return (int8_t)((int)pmax - (int)base);
}

void MeshCoreCadController::configure(bool autoEnabled, int8_t offset, uint8_t busycapPct, uint8_t storedBase)
{
    const int8_t lo = levelMinEff();
    const int8_t hi = levelMaxEff();
    const uint8_t base = hw.cadBasePeak();

    // Re-anchor across a base-table change: the offset is persisted, the stats behind it are not, so keep the measured
    // peak. A peak the new window cannot reach is clamped below.
    if (storedBase != 0 && base != 0 && storedBase != base) {
        const int adj = (int)offset + (int)storedBase - (int)base;
        LOG_INFO("MeshCore CAD: base %u -> %u, offset %d -> %d (peak %d held)", (unsigned)storedBase, (unsigned)base, (int)offset,
                 adj, (int)storedBase + (int)offset);
        offset = (int8_t)(adj < -128 ? -128 : (adj > 127 ? 127 : adj));
    }
    if (offset < lo)
        offset = lo;
    if (offset > hi)
        offset = hi;

    autoOn = autoEnabled;
    operatingOffset = offset;
    busycap = busycapPct;
    hw.setCadPeakOffset(operatingOffset);
}

void MeshCoreCadController::resetStats()
{
    memset(levelStats, 0, sizeof(levelStats));
    probeRoundRobin = 0;
    // A probe in flight belongs to the table being dropped.
    pendingLevel = NO_PENDING;
    pendingDeadlineMs = 0;
}

void MeshCoreCadController::decayStats()
{
    for (auto &s : levelStats) {
        s.probes >>= 1;
        s.busy >>= 1;
        s.fp >>= 1;
        s.tp >>= 1;
        s.pre >>= 1;
    }
}

int8_t MeshCoreCadController::pickProbeLevel()
{
    probeRoundRobin++;

    if (!autoOn) {
        // Parked outside the sweep window: probe where the operator put it, or the safety rung never gets evidence there.
        if (operatingOffset < CAD_SWEEP_MIN || operatingOffset > CAD_SWEEP_MAX)
            return operatingOffset;
        // Dry run: an even sweep, so the stats show the whole curve.
        const int span = CAD_SWEEP_MAX - CAD_SWEEP_MIN + 1;
        return (int8_t)(CAD_SWEEP_MIN + (probeRoundRobin % span));
    }

    // Auto: the operating level half the time, each neighbour a quarter, so the staircase reads the slope on both sides.
    // A neighbour out of range falls back to the operating level.
    int8_t level;
    switch (probeRoundRobin & 3) {
    case 1:
        level = (int8_t)(operatingOffset - 1); // more sensitive
        break;
    case 3:
        level = (int8_t)(operatingOffset + 1); // less sensitive
        break;
    default:
        level = operatingOffset;
        break;
    }
    if (level < levelMinEff() || level > levelMaxEff())
        level = operatingOffset;
    return level;
}

void MeshCoreCadController::recordProbe(int8_t level, bool busy)
{
    LevelStats &s = levelStats[level - CAD_LEVEL_MIN];
    if (s.probes >= 0xFFF0)
        decayStats();
    s.probes++;
    if (busy)
        s.busy++;
}

void MeshCoreCadController::resolvePending(ProbeOutcome outcome)
{
    LevelStats &s = levelStats[pendingLevel - CAD_LEVEL_MIN];
    switch (outcome) {
    case PACKET:
        s.tp++;
        break;
    case NOTHING:
        s.fp++;
        break;
    case PREAMBLE_ONLY:
        s.pre++;
        break;
    default:
        // No terminal event: an invented verdict would poison the curve, so withdraw the sample (probe and busy, keeping
        // both rates over the same population).
        if (s.probes)
            s.probes--;
        if (s.busy)
            s.busy--;
        LOG_WARN("MeshCore CAD: probe at %+d unresolved past its deadline, discarded", (int)pendingLevel);
        break;
    }
    pendingLevel = NO_PENDING;
}

// Per-level false-positive rate in permille, or -1 with too few samples.
int MeshCoreCadController::fpRate(int idx) const
{
    if (idx < 0 || idx >= CAD_NUM_LEVELS || levelStats[idx].probes < CAD_STEP_MIN_PROBES)
        return -1;
    return (int)(((uint32_t)levelStats[idx].fp * 1000U) / levelStats[idx].probes);
}

// Per-level total busy (defer) rate in permille: false positives and real traffic.
int MeshCoreCadController::busyRate(int idx) const
{
    if (idx < 0 || idx >= CAD_NUM_LEVELS || levelStats[idx].probes < CAD_STEP_MIN_PROBES)
        return -1;
    return (int)(((uint32_t)levelStats[idx].busy * 1000U) / levelStats[idx].probes);
}

void MeshCoreCadController::stepOffset(int8_t to)
{
    operatingOffset = to;
    hw.setCadPeakOffset(operatingOffset);
}

// Steps toward the knee: the most sensitive level whose false-positive rate has already bottomed out. It reads slopes, so
// the decision does not depend on a site's false-positive floor.
void MeshCoreCadController::staircaseStep()
{
    const int oi = operatingOffset - CAD_LEVEL_MIN;
    const int rOp = fpRate(oi);
    if (rOp < 0)
        return;                     // operating level not warm yet
    const int rUp = fpRate(oi + 1); // one step less sensitive
    const int rDn = fpRate(oi - 1); // the frontier, one step more sensitive
    const int capPermille = (int)busycap * 10;

    // Up when the level above is markedly cleaner: below the knee.
    if (operatingOffset < levelMaxEff() && rUp >= 0 && rOp - rUp >= CAD_KNEE_SLOPE_PERMILLE) {
        stepOffset((int8_t)(operatingOffset + 1));
        LOG_INFO("MeshCore CAD: step up -> offset %d (fp %d, above %d)", (int)operatingOffset, rOp, rUp);
        return;
    }

    // Down only on a flat, already clean plateau, and not into the airtime cap (the hysteresis keeps it from bouncing
    // straight back up).
    const int bDn = busyRate(oi - 1);
    const bool busyOk = capPermille == 0 || bDn <= capPermille - (capPermille * CAD_BUSY_DEFER_HYST_PCT) / 100;
    if (operatingOffset > levelMinEff() && rDn >= 0 && rDn - rOp < CAD_KNEE_SLOPE_PERMILLE && rOp <= CAD_PLATEAU_CLEAN_PERMILLE &&
        busyOk) {
        stepOffset((int8_t)(operatingOffset - 1));
        LOG_INFO("MeshCore CAD: step down -> offset %d (fp %d, below %d, busy %d)", (int)operatingOffset, rOp, rDn, bDn);
    }
    // Otherwise at the knee, or on a noisy plateau: hold.
}

// The proactive half of the TX safety pair: it works off probe statistics, so it acts on a silent mesh too, where
// relaxOnTxStarvation() would wait for our next transmit. Not gated on auto: a safety, not an optimiser.
bool MeshCoreCadController::safetyStep()
{
    if (operatingOffset >= levelMaxEff())
        return false;
    const int oi = operatingOffset - CAD_LEVEL_MIN;
    if (oi < 0 || oi >= CAD_NUM_LEVELS)
        return false;
    const uint16_t probes = levelStats[oi].probes;
    if (probes == 0)
        return false;

    const int bOp = (int)(((uint32_t)levelStats[oi].busy * 1000U) / probes);
    const int capPermille = (int)busycap * 10;
    // Pathological: trips on nearly every probe, so it cannot clear a transmit either. Few samples suffice; the cap is
    // ignored.
    const bool pathological = probes >= CAD_SAFETY_MIN_PROBES && bOp >= CAD_SAFETY_PATHOLOGICAL_PERMILLE;
    // Marginal: over the operator's airtime cap (0 = off).
    const bool overCap = capPermille && probes >= CAD_STEP_MIN_PROBES && bOp > capPermille;
    if (!pathological && !overCap)
        return false;

    stepOffset((int8_t)(operatingOffset + 1));
    if (pathological)
        LOG_WARN("MeshCore CAD: safety step up -> offset %d (busy %d permille over %u probes, auto=%d)", (int)operatingOffset,
                 bOp, (unsigned)probes, (int)autoOn);
    else
        LOG_INFO("MeshCore CAD: step up -> offset %d (airtime, busy %d cap %d)", (int)operatingOffset, bOp, capPermille);
    return true;
}

// Ignores auto, the cap and the stats: the caller has seen the harm directly. One step at a time.
bool MeshCoreCadController::relaxOnTxStarvation()
{
    if (operatingOffset >= levelMaxEff())
        return false;
    stepOffset((int8_t)(operatingOffset + 1));
    LOG_WARN("MeshCore CAD: TX starvation -> offset %d (auto=%d), listen-before-talk was refusing every transmit",
             (int)operatingOffset, (int)autoOn);
    return true;
}
