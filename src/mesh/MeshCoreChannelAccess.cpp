// SPDX-License-Identifier: AGPL-3.0-only
// Channel access of the MeshCore relay, adapted from ZephCore 1.19.0 Dispatcher (MIT): LICENSES/MIT-ZephCore.txt.
#include "MeshCoreChannelAccess.h"

#include <stdio.h>

namespace
{
/// Elapsed from start to now, valid across the 32-bit wrap for spans under 2^31 ms.
inline uint32_t elapsed(uint32_t startMs, uint32_t nowMs)
{
    return nowMs - startMs;
}

inline bool isBefore(uint32_t aMs, uint32_t bMs)
{
    return static_cast<int32_t>(aMs - bMs) < 0;
}
} // namespace

void MeshCoreChannelAccess::noteRxEnd(uint32_t endMs)
{
    rxEndMs = endMs;
    haveRxEnd = true;
    rxSeq++;
    if (busyWindowOpen && !isBefore(endMs, busyAtMs)) {
        busyWindowOpen = false;
        if (elapsed(busyAtMs, endMs) <= busyWindowMs)
            bump(rxAfterBusy); // the busy verdict was a packet we then received
    }
}

uint32_t MeshCoreChannelAccess::msSinceRxEnd(uint32_t nowMs) const
{
    if (!haveRxEnd)
        return 0;
    const uint32_t lag = elapsed(rxEndMs, nowMs);
    return lag > RX_END_MAX_LAG_MS ? 0 : lag;
}

void MeshCoreChannelAccess::holdTxUntil(uint32_t startMs, uint32_t lenMs)
{
    hold = true;
    holdStartMs = startMs;
    holdLenMs = lenMs;
}

bool MeshCoreChannelAccess::txHeld(uint32_t nowMs)
{
    if (hold && elapsed(holdStartMs, nowMs) >= holdLenMs)
        hold = false; // reached exactly = may send
    return hold;
}

uint32_t MeshCoreChannelAccess::holdRemainingMs(uint32_t nowMs) const
{
    if (!hold)
        return 0;
    const uint32_t done = elapsed(holdStartMs, nowMs);
    return done >= holdLenMs ? 0 : holdLenMs - done;
}

bool MeshCoreChannelAccess::takeRxEnd()
{
    if (!waitRxEnd || rxSeq == rxSeqSeen)
        return false;
    rxSeqSeen = rxSeq;
    if (isBefore(rxEndMs, waitSinceMs))
        return false;
    waitRxEnd = false;
    return true;
}

void MeshCoreChannelAccess::onRefused(uint32_t nowMs, uint32_t windowMs)
{
    bump(busy);
    bump(refusals);
    busyWindowOpen = true;
    busyAtMs = nowMs;
    busyWindowMs = windowMs;
    if (!inStreak) {
        inStreak = true;
        streakStartMs = nowMs;
    } else if (elapsed(streakStartMs, nowMs) > streakMaxMs) {
        streakMaxMs = elapsed(streakStartMs, nowMs);
    }
}

void MeshCoreChannelAccess::onSent(uint32_t nowMs, bool wasForced)
{
    waitRxEnd = false;
    if (wasForced) {
        bump(forced); // not a clear channel: the streak, and its starvation count, go on
        return;
    }
    bump(clear);
    if (inStreak && elapsed(streakStartMs, nowMs) > streakMaxMs)
        streakMaxMs = elapsed(streakStartMs, nowMs);
    inStreak = false;
    refusals = 0;
}

void MeshCoreChannelAccess::onQueueEmpty()
{
    inStreak = false;
    refusals = 0;
    waitRxEnd = false;
}

bool MeshCoreChannelAccess::takeStarvation(uint32_t nowMs)
{
    if (!inStreak || elapsed(streakStartMs, nowMs) <= TX_STARVATION_MS)
        return false;
    streakStartMs = nowMs;
    return true;
}

bool MeshCoreChannelAccess::ceilingReached(uint32_t nowMs, uint32_t lbtSinceMs) const
{
    return ceilingSecs != 0 && lbtSinceMs != 0 && elapsed(lbtSinceMs, nowMs) >= (uint32_t)ceilingSecs * 1000U;
}

size_t MeshCoreChannelAccess::formatStatus(char *buf, size_t len, uint32_t nowMs, uint32_t slotMs, uint8_t cadSymbols) const
{
    if (!buf || len == 0)
        return 0;
    const uint32_t streak = inStreak ? elapsed(streakStartMs, nowMs) : 0;
    const uint32_t tries = clear + busy;
    const unsigned busyPct = tries ? (unsigned)(((uint64_t)busy * 100U + tries / 2U) / tries) : 0;
    const int n =
        snprintf(buf, len,
                 "streak:%lums max:%lums ref:%lu ceil:%lu clr:%lu busy:%lu(%u%%) rx:%lu err:%lu gate:%lu slot:%lums "
                 "cad:%us",
                 (unsigned long)streak, (unsigned long)(streak > streakMaxMs ? streak : streakMaxMs), (unsigned long)refusals,
                 (unsigned long)forced, (unsigned long)clear, (unsigned long)busy, busyPct, (unsigned long)rxAfterBusy,
                 (unsigned long)cadErrors, (unsigned long)gateHeld, (unsigned long)slotMs, (unsigned)cadSymbols);
    if (n < 0)
        return 0;
    return (size_t)n < len ? (size_t)n : len - 1;
}

void MeshCoreChannelAccess::resetStats()
{
    streakMaxMs = 0;
    forced = 0;
    clear = busy = rxAfterBusy = cadErrors = gateHeld = 0;
    busyWindowOpen = false;
}
