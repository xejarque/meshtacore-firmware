// SPDX-License-Identifier: AGPL-3.0-only
// Channel access of the MeshCore relay, adapted from ZephCore 1.19.0 Dispatcher::checkSend / onLbtRefused (MIT):
// LICENSES/MIT-ZephCore.txt.
#pragma once

#include <stddef.h>
#include <stdint.h>

/**
 * When the MeshCore relay may transmit, as ZephCore's dispatcher decides it:
 *
 *  - A busy channel or a radio that is receiving holds every MeshCore transmit (a global hold), not only the frame that
 *    found it busy: otherwise every node that waited out the same packet would send the instant it ends.
 *  - That hold is then moved to one slot draw after the end of the reception it deferred to, counted from the end itself
 *    and not from when the relay noticed it.
 *  - cad.ceiling: a frame held back by a busy channel for that long goes out without listening (a reception in progress
 *    still holds it).
 *  - The LBT streak and counters behind `/mtcl LBT`.
 *
 * Holds are kept as start + length, never as an absolute deadline, so no stamp can age into the wrong half of the 32-bit
 * clock (ZephCore's "silent after 25 days" bug). Meshtastic frames keep their own contention window and never touch it.
 */
class MeshCoreChannelAccess
{
  public:
    /// Receptions that ended longer ago than this are not used to date a retry: the stamp is stale.
    static constexpr uint32_t RX_END_MAX_LAG_MS = 2000;
    /// A streak of nothing but refusals this long is starvation (the adaptive CAD relaxes one step).
    static constexpr uint32_t TX_STARVATION_MS = 60000;
    /// cad.ceiling range and default, in seconds. 0 turns it off.
    static constexpr uint8_t CEILING_MIN_SECS = 5;
    static constexpr uint8_t CEILING_MAX_SECS = 59;
    static constexpr uint8_t CEILING_DEFAULT_SECS = 15;

    // --- receptions ---

    /** A reception ended at endMs, with a frame or a damaged one. */
    void noteRxEnd(uint32_t endMs);
    uint32_t rxEndSeq() const { return rxSeq; }
    /** How long ago the last reception ended, 0 when there was none or it is older than RX_END_MAX_LAG_MS. */
    uint32_t msSinceRxEnd(uint32_t nowMs) const;

    // --- the global hold ---

    /** Hold every MeshCore transmit for lenMs from startMs. */
    void holdTxUntil(uint32_t startMs, uint32_t lenMs);
    /** True while a hold is in force; a hold that has been reached ends here. */
    bool txHeld(uint32_t nowMs);
    /** What is left of the hold, 0 when none. */
    uint32_t holdRemainingMs(uint32_t nowMs) const;

    /** A deferral: re-date the hold once the reception now on the channel ends. */
    void waitForRxEnd()
    {
        waitRxEnd = true;
        rxSeqSeen = rxSeq;
    }
    /** True (once) when the reception a deferral waited for has ended since. */
    bool takeRxEnd();
    bool waitingForRxEnd() const { return waitRxEnd; }

    // --- listen-before-talk outcomes ---

    /** The channel was found busy for a frame. busyWindowMs: how long a reception that follows still counts as its cause. */
    void onRefused(uint32_t nowMs, uint32_t busyWindowMs);
    /** The radio could not take a transmit (receiving, not ready): the gate held it. */
    void onGateHeld() { bump(gateHeld); }
    /** The channel scan itself failed. */
    void onCadError() { bump(cadErrors); }
    /** A frame went on air; forced = sent by cad.ceiling, which does not end the streak. */
    void onSent(uint32_t nowMs, bool forced);
    /** The queue went empty: the streak ends. */
    void onQueueEmpty();

    /** Starvation: refusals and nothing else for TX_STARVATION_MS. Restarts the count when it says so. */
    bool takeStarvation(uint32_t nowMs);

    // --- cad.ceiling ---

    void setCeilingSecs(uint8_t secs) { ceilingSecs = secs; }
    uint8_t getCeilingSecs() const { return ceilingSecs; }
    /** A frame first refused at lbtSinceMs (0 = never refused) has waited out the ceiling. */
    bool ceilingReached(uint32_t nowMs, uint32_t lbtSinceMs) const;

    // --- statistics ---

    /** `streak:… max:… ref:… ceil:… clr:… busy:…(…%) rx:… err:… gate:… slot:…ms cad:…s`; returns its length. */
    size_t formatStatus(char *buf, size_t len, uint32_t nowMs, uint32_t slotMs, uint8_t cadSymbols) const;
    void resetStats();

  private:
    uint32_t rxSeq = 0;
    uint32_t rxEndMs = 0;
    bool haveRxEnd = false;
    bool waitRxEnd = false;
    uint32_t rxSeqSeen = 0;

    bool hold = false;
    uint32_t holdStartMs = 0;
    uint32_t holdLenMs = 0;

    uint8_t ceilingSecs = CEILING_DEFAULT_SECS;

    bool inStreak = false;
    uint32_t streakStartMs = 0;
    uint32_t streakMaxMs = 0;
    uint32_t refusals = 0;
    uint32_t forced = 0;

    uint32_t clear = 0, busy = 0, rxAfterBusy = 0, cadErrors = 0, gateHeld = 0;
    bool busyWindowOpen = false;
    uint32_t busyAtMs = 0, busyWindowMs = 0;

    static void bump(uint32_t &counter)
    {
        if (counter != UINT32_MAX)
            counter++;
    }
};
