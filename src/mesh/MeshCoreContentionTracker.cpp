// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 mesh/ContentionTracker (MIT): LICENSES/MIT-ZephCore.txt.
#include "MeshCoreContentionTracker.h"

#include <string.h>

MeshCoreContentionTracker::MeshCoreContentionTracker()
{
    memset(ring, 0, sizeof(ring));
}

int MeshCoreContentionTracker::findEntry(uint32_t hash32) const
{
    for (int i = 0; i < RING_SIZE; i++) {
        if (ring[i].active && ring[i].hash32 == hash32)
            return i;
    }
    return -1;
}

void MeshCoreContentionTracker::finalizeEntry(int idx)
{
    if (!ring[idx].active)
        return;
    const uint32_t sampleX256 = (uint32_t)ring[idx].dupeCount << 8;
    const int32_t diff = (int32_t)sampleX256 - (int32_t)emaX256;
    if (finalizedCount < WARMUP_PACKETS) {
        // Warm-up: seed the estimate and converge fast.
        emaX256 = finalizedCount == 0 ? sampleX256 : (uint32_t)((int32_t)emaX256 + (diff >> 1));
        finalizedCount++; // past warm-up the count only gates it; letting it wrap would restart the warm-up
    } else {
        emaX256 = (uint32_t)((int32_t)emaX256 + (diff >> EMA_SHIFT));
    }
    ring[idx].active = false;
}

void MeshCoreContentionTracker::trackRetransmit(uint32_t hash32, uint32_t nowMs)
{
    lastRetransmitMs = nowMs;
    anyRetransmit = true;
    if (ring[nextIdx].active)
        finalizeEntry(nextIdx); // the oldest forward gives up its slot
    Entry &e = ring[nextIdx];
    e.hash32 = hash32;
    e.firstSeenMs = nowMs;
    e.dupeCount = 0;
    e.active = true;
    nextIdx = (nextIdx + 1) % RING_SIZE;
}

bool MeshCoreContentionTracker::recordDupeIfTracked(uint32_t hash32, uint32_t nowMs)
{
    const int idx = findEntry(hash32);
    if (idx < 0)
        return false;
    Entry &e = ring[idx];
    if (nowMs - e.firstSeenMs > WINDOW_MS) {
        finalizeEntry(idx);
        return false;
    }
    if (e.dupeCount < 255)
        e.dupeCount++;
    return true;
}

void MeshCoreContentionTracker::tick(uint32_t nowMs)
{
    for (int i = 0; i < RING_SIZE; i++) {
        if (ring[i].active && nowMs - ring[i].firstSeenMs > WINDOW_MS)
            finalizeEntry(i);
    }

    // Decay toward 0 once no forward has been queued for STALE_MS, one 1/8 step per DECAY_PERIOD_MS of wall clock, so
    // the rate does not depend on how often tick() runs.
    if (!anyRetransmit || nowMs - lastRetransmitMs <= STALE_MS || emaX256 == 0) {
        decaying = false; // restart the phase next time
        return;
    }
    if (!decaying) {
        lastDecayMs = nowMs - DECAY_PERIOD_MS; // one full period in the past: the first step lands on this call
        decaying = true;
    }
    for (int n = 0; n < MAX_DECAY_CATCHUP; n++) {
        if (nowMs - lastDecayMs < DECAY_PERIOD_MS || emaX256 == 0)
            break;
        const uint32_t step = emaX256 >> EMA_SHIFT;
        emaX256 -= step ? step : 1; // at least 1, or the value sticks below 8 and never rests
        lastDecayMs += DECAY_PERIOD_MS;
    }
}
