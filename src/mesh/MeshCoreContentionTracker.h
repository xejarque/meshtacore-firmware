// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 mesh/ContentionTracker (MIT): LICENSES/MIT-ZephCore.txt.
#pragma once

#include <stdint.h>

/**
 * The contention estimate: an EMA of the duplicate copies heard per forwarded flood. Each forward is tracked for
 * WINDOW_MS from the moment it is queued; the copies of it heard in that window are one sample. The estimate sizes the
 * listen-before-talk slot window (MeshCoreLbtBackoff::windowSlots).
 *
 * There is no maintenance thread: tick() is run by whoever reads the estimate, and finalises what has expired.
 */
class MeshCoreContentionTracker
{
  public:
    MeshCoreContentionTracker();

    /** Start counting the copies of a flood we are about to forward. */
    void trackRetransmit(uint32_t hash32, uint32_t nowMs);

    /** A flood was heard again: true when it matched a tracked forward (one more duplicate counted). */
    bool recordDupeIfTracked(uint32_t hash32, uint32_t nowMs);

    /** Fold the forwards whose window has closed into the estimate, and decay it once the mesh has gone quiet. */
    void tick(uint32_t nowMs);

    float getContentionEstimate() const { return (float)emaX256 / 256.0f; }
    bool isWarmedUp() const { return finalizedCount >= WARMUP_PACKETS; }

    static constexpr int RING_SIZE = 24;              // forwards tracked at once
    static constexpr uint32_t WINDOW_MS = 10000;      // duplicate observation window; covers SF12 over 2 hops
    static constexpr int EMA_SHIFT = 3;               // alpha = 1/8
    static constexpr int WARMUP_PACKETS = 4;          // samples before the estimate is trusted
    static constexpr uint32_t STALE_MS = 300000;      // 5 min without a forward: the estimate starts to decay
    static constexpr uint32_t DECAY_PERIOD_MS = 5000; // one 1/8 decay step per period
    static constexpr int MAX_DECAY_CATCHUP = 8;       // steps one late tick() may apply

  private:
    struct Entry {
        uint32_t hash32;
        uint32_t firstSeenMs;
        uint8_t dupeCount;
        bool active;
    };

    Entry ring[RING_SIZE];
    int nextIdx = 0;
    uint32_t emaX256 = 0;
    uint16_t finalizedCount = 0;
    uint32_t lastRetransmitMs = 0;
    bool anyRetransmit = false;
    uint32_t lastDecayMs = 0;
    bool decaying = false;

    void finalizeEntry(int idx);
    int findEntry(uint32_t hash32) const;
};
