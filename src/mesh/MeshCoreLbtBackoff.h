// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 mesh/LbtBackoff.h (MIT): LICENSES/MIT-ZephCore.txt.
#pragma once

#include <stdint.h>

/**
 * The listen-before-talk slot draw of the MeshCore relay: a random whole number of slots, counted from the end of a
 * reception. Every forward and every retry after a busy channel waits one draw. The window grows with the contention
 * estimate (copies heard per forward), which neighbours share, never with this node's own refusals: only the loser would
 * widen, which halves its chance in the next gap.
 */
namespace MeshCoreLbtBackoff
{

/// Smallest window in slots, and the window before the contention estimate has warmed up.
static constexpr uint32_t SLOTS_MIN = 10;
/// Largest window in slots, for dense sites.
static constexpr uint32_t SLOTS_MAX = 64;
/// Slot when the radio cannot say (no symbol time known).
static constexpr uint32_t SLOT_FALLBACK_MS = 10;
/// RX-to-TX turnaround added to the CAD time to make one slot.
static constexpr uint32_t TURNAROUND_US = 3000;

/// Window in slots for a contention estimate: 2 * est + 2, clamped to [SLOTS_MIN, SLOTS_MAX]. est < 0 = not known yet.
inline uint32_t windowSlots(float est)
{
    if (!(est > 0.0f))
        return SLOTS_MIN;
    if (est >= (float)SLOTS_MAX)
        return SLOTS_MAX;
    const uint32_t slots = (uint32_t)(2.0f * est) + 2U;
    if (slots < SLOTS_MIN)
        return SLOTS_MIN;
    return slots > SLOTS_MAX ? SLOTS_MAX : slots;
}

/// One slot: a CAD of cadSymbols at this SF and bandwidth, plus the turnaround, rounded up. 0 when the modem is unknown.
inline uint32_t slotMs(uint8_t cadSymbols, uint8_t sf, uint32_t bwHz)
{
    if (bwHz == 0 || sf < 5 || sf > 12)
        return 0;
    const uint32_t symbolUs = (uint32_t)(((uint64_t)1U << sf) * 1000000U / bwHz);
    return ((uint32_t)cadSymbols * symbolUs + TURNAROUND_US + 999U) / 1000U;
}

/// A delay in [slot, window]. rnd is any uniformly random 32-bit value.
inline uint32_t delayMs(uint32_t windowMs, uint32_t slot, uint32_t rnd)
{
    if (slot == 0)
        slot = SLOT_FALLBACK_MS;
    uint32_t slots = windowMs / slot;
    if (slots < 2)
        slots = 2;
    return slot * (1U + rnd % slots);
}

} // namespace MeshCoreLbtBackoff
