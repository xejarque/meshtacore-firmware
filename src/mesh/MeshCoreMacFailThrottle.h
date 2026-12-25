// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 mesh/MacFailThrottle.h (MIT): LICENSES/MIT-ZephCore.txt.
#pragma once

#include <stdint.h>
#include <string.h>

/**
 * A per-window budget of failed datagrams per one-byte source hash; a hash that spends it is decrypted only once every
 * RETRY_MS until the window ends: the 16-bit MAC cannot be searched fast, and a contact sharing the hash can still get through.
 */
class MeshCoreMacFailThrottle
{
  public:
    static constexpr uint8_t BUDGET = 4;
    static constexpr uint32_t WINDOW_MS = 5UL * 60UL * 1000UL;
    static constexpr uint32_t RETRY_MS = 10UL * 1000UL;

    bool blocked(uint8_t srcHash, uint32_t nowMs)
    {
        roll(nowMs);
        return fails[srcHash] >= BUDGET && tickAt(nowMs) - (fails[srcHash] - BUDGET) <= RETRY_MS / TICK_MS;
    }

    void fail(uint8_t srcHash, uint32_t nowMs)
    {
        roll(nowMs);
        if (fails[srcHash] + 1 < BUDGET)
            fails[srcHash]++;
        else
            fails[srcHash] = (uint8_t)(BUDGET + tickAt(nowMs));
    }

  private:
    static constexpr uint32_t TICK_MS = 2000;
    static_assert(BUDGET + WINDOW_MS / TICK_MS <= UINT8_MAX, "the last failure's tick shares the counter's byte");

    uint32_t tickAt(uint32_t nowMs) const { return (nowMs - windowStartMs) / TICK_MS; }

    void roll(uint32_t nowMs)
    {
        if (nowMs - windowStartMs >= WINDOW_MS) {
            memset(fails, 0, sizeof(fails));
            windowStartMs = nowMs;
        }
    }

    uint8_t fails[256] = {}; // below BUDGET a count, from there on BUDGET + the tick of the last failure
    uint32_t windowStartMs = 0;
};
