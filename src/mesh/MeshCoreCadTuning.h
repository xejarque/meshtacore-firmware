// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 adapters/radio/radio_tuning.h (MIT): LICENSES/MIT-ZephCore.txt.
#pragma once

#include <cstdint>

// Tuning of the MeshCore listen-before-talk CAD: the noise-floor estimator and the adaptive detPeak controller. Values as
// ZephCore 1.19.0 ships them; its rationale is in its devdocs/lld/03-radio-contract.md §13.
namespace MeshCoreCadTuning
{

// Noise floor: an EMA over medians of idle-RSSI bursts.
constexpr int NOISE_FLOOR_EMA_SHIFT = 3;           // alpha = 1/8; also the warm-up tick count
constexpr int NOISE_FLOOR_SAMPLES_PER_TICK = 8;    // median of 8 reads per tick
constexpr int NOISE_FLOOR_UNGUARDED_INTERVAL = 16; // ticks between unfiltered samples (power of 2)
constexpr int NOISE_FLOOR_SAMPLING_THRESHOLD = 14; // dB above the floor rejected as interference
constexpr int NOISE_FLOOR_CEILING_DBM = -50;       // upper clamp
constexpr int NOISE_FLOOR_UNSEEDED = 0;            // sentinel: seed from the first sample
// A seed, or a reading this far below the floor, is read again after the delay: the instantaneous RSSI reads -127 and then
// ramps up for several ms after any RX entry.
constexpr int NOISE_FLOOR_CONFIRM_DB = 6;
constexpr uint32_t NOISE_FLOOR_CONFIRM_DELAY_MS = 10;

// Adaptive CAD: the detPeak offset from the radio family's base, learnt from probe verdicts.
constexpr int8_t CAD_LEVEL_MIN = -8; // most sensitive probe level
constexpr int8_t CAD_LEVEL_MAX = 12; // least sensitive probe level
constexpr int CAD_NUM_LEVELS = CAD_LEVEL_MAX - CAD_LEVEL_MIN + 1;
constexpr int8_t CAD_SWEEP_MIN = -4; // dry-run sweep window (auto off)
constexpr int8_t CAD_SWEEP_MAX = 4;

constexpr int CAD_KNEE_SLOPE_PERMILLE = 50;    // >= 5 % FP change per level = steep
constexpr int CAD_PLATEAU_CLEAN_PERMILLE = 50; // <= 5 % FP = clean enough to descend
constexpr uint16_t CAD_STEP_MIN_PROBES = 120;  // samples per level before a step call
constexpr int CAD_BUSY_DEFER_HYST_PCT = 40;
constexpr uint16_t CAD_SAFETY_MIN_PROBES = 20;                 // samples before the fast path may act
constexpr int CAD_SAFETY_PATHOLOGICAL_PERMILLE = 900;          // >= 90 % busy = the detector, not the channel
constexpr int CAD_PROBE_RSSI_GUARD = 7;                        // dB above the floor = channel visibly busy, skip the probe
constexpr uint32_t CAD_STATS_DECAY_MS = 6UL * 3600UL * 1000UL; // halve the counters every 6 h

// Defaults of the persisted settings (ZephCore NodePrefs).
constexpr bool CAD_AUTO_DEFAULT = true;
constexpr uint8_t CAD_PROBE_INTERVAL_DEFAULT_S = 15; // one floor sample and one probe per interval; 0 = probing off
constexpr uint8_t CAD_PROBE_INTERVAL_MIN_S = 10;
constexpr uint8_t CAD_BUSYCAP_DEFAULT_PCT = 15;
constexpr uint8_t CAD_BUSYCAP_MAX_PCT = 90;

} // namespace MeshCoreCadTuning
