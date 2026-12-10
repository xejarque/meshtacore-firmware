// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 adapters/radio/LoRaRadio (triggerNoiseFloorCalibrate, cadMaintenance, setCadParams) (MIT):
// LICENSES/MIT-ZephCore.txt.
#include "MeshCoreAdaptiveCad.h"

#include "MeshCoreCadPeak.h"
#include <stdio.h>

using namespace MeshCoreCadTuning;

namespace
{
// Wrap-safe: has the clock reached `at`?
bool reached(uint32_t nowMs, uint32_t atMs)
{
    return static_cast<int32_t>(nowMs - atMs) >= 0;
}
} // namespace

MeshCoreCadModemWatch::Change MeshCoreCadModemWatch::note(uint8_t spreadingFactor, float bandwidthKHz, uint8_t basePeak)
{
    if (basePeak == 0)
        return SAME;
    const Change change = base == 0                                                         ? FIRST_SEEN
                          : spreadingFactor != sf || bandwidthKHz != bw || basePeak != base ? CHANGED
                                                                                            : SAME;
    sf = spreadingFactor;
    bw = bandwidthKHz;
    base = basePeak;
    return change;
}

MeshCoreAdaptiveCad::MeshCoreAdaptiveCad(MeshCoreCadRadio &radio) : radio(radio), controller(*this) {}

void MeshCoreAdaptiveCad::configure(bool autoEnabled, int8_t offset, uint8_t probeSecs, uint8_t busycapPct, uint8_t storedBase)
{
    // A move not saved yet survives a settings change that leaves the offset alone.
    const bool unsaved = offsetChanged && offset == programmedOffset;
    configured = false; // the configure call programs the offset, which is no change to persist
    controller.configure(autoEnabled, offset, busycapPct, storedBase);
    configured = true;
    // A re-anchored or clamped offset differs from the stored one, and that is worth persisting.
    const uint8_t base = radio.cadBasePeak(); // 0 until the modem is set: nothing is re-anchored against it then
    offsetChanged = unsaved || controller.offset() != offset || (storedBase != 0 && base != 0 && storedBase != base);
    probeIntervalSecs = probeSecs;
}

void MeshCoreAdaptiveCad::setCadPeakOffset(int8_t offset)
{
    programmedOffset = offset;
    if (configured)
        offsetChanged = true;
}

bool MeshCoreAdaptiveCad::takeOffsetChanged()
{
    const bool changed = offsetChanged;
    offsetChanged = false;
    return changed;
}

uint8_t MeshCoreAdaptiveCad::peakAt(int8_t level)
{
    return MeshCoreCadPeak::withOffset(radio.cadBasePeak(), level, radio.cadPeakMin(), radio.cadPeakMax());
}

uint8_t MeshCoreAdaptiveCad::lbtPeak()
{
    return radio.cadBasePeak() ? peakAt(programmedOffset) : 0;
}

void MeshCoreAdaptiveCad::noteProbeOutcome(MeshCoreCadController::ProbeOutcome outcome)
{
    if (awaitingProbeOutcome())
        probeOutcome = outcome;
}

uint32_t MeshCoreAdaptiveCad::tick(uint32_t nowMs)
{
    if (probeIntervalSecs == 0 || radio.cadBasePeak() == 0)
        return IDLE_TICK_MS;

    decayIfDue(nowMs);
    resolveDueProbe(nowMs);

    int rssi;
    if (!sampleFloor(nowMs, &rssi))
        return msUntilNextStep(nowMs);

    // Judged against the floor before this sample is folded in.
    const bool quiet = floorEstimator.isQuiet(rssi);
    floorEstimator.update(rssi, radio.noiseFloorMinDbm());
    // One probe in flight at a time: a second CAD would abort the first one's RX. No CAD-to-RX, no ground truth: an
    // unresolvable busy would read as no false positive at every level and walk the staircase to the sensitive rail.
    if (quiet && !controller.hasPending() && radio.cadProbeRxMs() != 0)
        probe();
    return msUntilNextStep(nowMs);
}

void MeshCoreAdaptiveCad::decayIfDue(uint32_t nowMs)
{
    if (!decayStarted) {
        decayStarted = true;
        lastDecayMs = nowMs;
    } else if (nowMs - lastDecayMs > CAD_STATS_DECAY_MS) {
        controller.decayStats();
        lastDecayMs = nowMs;
    }
}

// Past the chip's own deadline the RX has ended one way or another, so the answer is read once.
void MeshCoreAdaptiveCad::resolveDueProbe(uint32_t nowMs)
{
    if (!controller.hasPending() || !reached(nowMs, controller.pendingDeadline()))
        return;
    controller.resolvePending(probeOutcome);
    probeOutcome = MeshCoreCadController::UNRESOLVED;
    controller.adapt();
}

bool MeshCoreAdaptiveCad::sampleFloor(uint32_t nowMs, int *rssi)
{
    if (nextSampleMs != 0 && !reached(nowMs, nextSampleMs))
        return false;

    // Due. A blocked attempt retries soon, a bounded number of times, so the schedule never spins on "due now".
    if (sampleRetries >= MAX_RETRIES) {
        sampleRetries = 0;
        nextSampleMs = nowMs + probeIntervalSecs * 1000UL;
        return false;
    }
    sampleRetries++;
    nextSampleMs = nowMs + RETRY_MS;

    int16_t median;
    if (!radio.idleForNoiseSample() || !readMedian(&median))
        return false;
    // A seed, or a reading well below the floor, is read again once the RSSI start-up dip is over.
    if (floorEstimator.wantsConfirm(median)) {
        radio.pauseMs(NOISE_FLOOR_CONFIRM_DELAY_MS);
        if (!radio.idleForNoiseSample() || !readMedian(&median))
            return false;
    }
    // Below thermal noise: not a channel reading, and neither the floor nor the probe may see it.
    if (median < radio.noiseFloorMinDbm())
        return false;

    nextSampleMs = nowMs + probeIntervalSecs * 1000UL;
    sampleRetries = 0;
    *rssi = median;
    return true;
}

// The median of a burst: it rejects glitches and bad reads; a reception starting mid-burst abandons it.
bool MeshCoreAdaptiveCad::readMedian(int16_t *median)
{
    int16_t samples[NOISE_FLOOR_SAMPLES_PER_TICK];
    if (radio.readRssiBurst(samples, NOISE_FLOOR_SAMPLES_PER_TICK) != NOISE_FLOOR_SAMPLES_PER_TICK)
        return false;
    *median = meshCoreSortAndMedian(samples, NOISE_FLOOR_SAMPLES_PER_TICK);
    return true;
}

void MeshCoreAdaptiveCad::probe()
{
    const int8_t level = controller.pickProbeLevel();
    const MeshCoreCadRadio::ProbeResult result = radio.cadProbe(peakAt(level));
    if (result == MeshCoreCadRadio::PROBE_FAILED)
        return;
    const bool busy = result == MeshCoreCadRadio::PROBE_BUSY;
    controller.recordProbe(level, busy);
    if (busy) {
        probeOutcome = MeshCoreCadController::UNRESOLVED;
        controller.setPending(level, radio.clockMs() + radio.cadProbeRxMs() + PROBE_SLACK_MS);
        return;
    }
    controller.adapt();
}

uint32_t MeshCoreAdaptiveCad::msUntilNextStep(uint32_t nowMs) const
{
    uint32_t wait = reached(nowMs, nextSampleMs) ? 0 : nextSampleMs - nowMs;
    if (controller.hasPending()) {
        const uint32_t deadline = controller.pendingDeadline();
        const uint32_t toDeadline = reached(nowMs, deadline) ? 0 : deadline - nowMs;
        if (toDeadline < wait)
            wait = toDeadline;
    }
    return wait;
}

size_t MeshCoreAdaptiveCad::formatStatus(char *buf, size_t len)
{
    if (len == 0)
        return 0;
    int n = snprintf(buf, len, "o:%d b:%u peak:%u a:%d p:%us cap:%u%% nf:%d", (int)controller.offset(),
                     (unsigned)radio.cadBasePeak(), (unsigned)lbtPeak(), controller.autoEnabled() ? 1 : 0,
                     (unsigned)probeIntervalSecs, (unsigned)controller.busycapPct(), floorEstimator.floor());
    // Per level with probes: level probes/busy/fp/tp/pre.
    for (int level = CAD_LEVEL_MIN; level <= CAD_LEVEL_MAX && n > 0 && (size_t)n < len; level++) {
        const auto &s = controller.stats(level);
        if (s.probes == 0)
            continue;
        n += snprintf(buf + n, len - n, " %+d:%u/%u/%u/%u/%u", level, (unsigned)s.probes, (unsigned)s.busy, (unsigned)s.fp,
                      (unsigned)s.tp, (unsigned)s.pre);
    }
    if (n < 0)
        return 0;
    return (size_t)n < len ? (size_t)n : len - 1;
}
