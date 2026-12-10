// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 adapters/radio/NoiseFloorEstimator.h (MIT): LICENSES/MIT-ZephCore.txt.
#pragma once

#include "MeshCoreCadTuning.h"
#include <cstdint>

/** Sorts `s` in place and returns its median (the mean of the two middle values for an even n). Insertion sort: n is 8. */
inline int16_t meshCoreSortAndMedian(int16_t *s, int n)
{
    for (int i = 1; i < n; i++) {
        const int16_t key = s[i];
        int j = i - 1;
        while (j >= 0 && s[j] > key) {
            s[j + 1] = s[j];
            j--;
        }
        s[j + 1] = key;
    }
    return static_cast<int16_t>((s[n / 2 - 1] + s[n / 2]) / 2);
}

/**
 * The idle channel's noise floor, an EMA over idle-RSSI medians. The sampler (when to read, the idle-RX guards, the
 * median of a burst) belongs to the radio; this is only the arithmetic.
 */
class MeshCoreNoiseFloorEstimator
{
  public:
    enum Result { SEEDED, REJECTED, UPDATED };

    /** NOISE_FLOOR_UNSEEDED (0) until the first sample. */
    int floor() const { return floorDbm; }
    bool seeded() const { return floorDbm != MeshCoreCadTuning::NOISE_FLOOR_UNSEEDED; }
    /** Ticks since seeding (wraps at 255; only the low bits matter). */
    uint8_t tick() const { return unguarded; }

    /** Is `rssi` at the floor? Judged against the floor before the sample is folded in; unseeded, everything is quiet. */
    bool isQuiet(int rssi) const { return !seeded() || rssi <= floorDbm + MeshCoreCadTuning::CAD_PROBE_RSSI_GUARD; }

    /** Read again before feeding `rssi` in? Yes for a seed and for a reading NOISE_FLOOR_CONFIRM_DB or more below the
     *  floor: the likely cause is the RSSI start-up dip, not a quieter channel. */
    bool wantsConfirm(int rssi) const { return !seeded() || rssi <= floorDbm - MeshCoreCadTuning::NOISE_FLOOR_CONFIRM_DB; }

    /**
     * Fold a sample in, clamped to the ceiling; one below floorMin (thermal noise) is rejected. A running mean while warming
     * up, then an EMA that takes readings far above the floor only every Pth tick.
     */
    Result update(int rssi, int floorMin)
    {
        using namespace MeshCoreCadTuning;
        if (rssi < floorMin)
            return REJECTED;
        if (!seeded()) {
            floorDbm = clamp(rssi, floorMin);
            unguarded = 0;
            return SEEDED;
        }

        constexpr int W = 1 << NOISE_FLOOR_EMA_SHIFT;
        constexpr int P = NOISE_FLOOR_UNGUARDED_INTERVAL;
        const bool warmup = unguarded < W;
        const bool periodic = !warmup && (unguarded & (P - 1)) == 0;
        const int div = (warmup && unguarded + 2 < W) ? unguarded + 2 : W;
        unguarded++;

        if (!warmup && !periodic && rssi >= floorDbm + NOISE_FLOOR_SAMPLING_THRESHOLD)
            return REJECTED;

        // floor += round_nearest((sample - floor) / div), symmetric in sign: a plain >> biases down and a plain / has a
        // +-(div-1) dead zone.
        const int diff = rssi - floorDbm;
        const int half = div / 2;
        floorDbm = clamp(floorDbm + (diff + (diff > 0 ? half : -half)) / div, floorMin);
        return UPDATED;
    }

  private:
    static int clamp(int v, int floorMin)
    {
        if (v < floorMin)
            v = floorMin;
        if (v > MeshCoreCadTuning::NOISE_FLOOR_CEILING_DBM)
            v = MeshCoreCadTuning::NOISE_FLOOR_CEILING_DBM;
        return v;
    }

    int floorDbm = MeshCoreCadTuning::NOISE_FLOOR_UNSEEDED;
    uint8_t unguarded = 0;
};
