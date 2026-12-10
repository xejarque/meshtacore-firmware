// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 mesh/MacFailThrottle.h (MIT): LICENSES/MIT-ZephCore.txt.
#pragma once

#include <stdint.h>
#include <string.h>

/**
 * A budget of failed datagrams per one-byte source hash. A datagram addressed to us that no peer with its source hash
 * accepts counts against that hash; a hash that has spent its budget in the current window is not decrypted until the
 * window ends, so the 16-bit MAC cannot be searched fast.
 */
class MeshCoreMacFailThrottle
{
  public:
    static constexpr uint8_t BUDGET = 4;
    static constexpr uint32_t WINDOW_MS = 5UL * 60UL * 1000UL;

    bool blocked(uint8_t srcHash, uint32_t nowMs)
    {
        roll(nowMs);
        return fails[srcHash] >= BUDGET;
    }

    void fail(uint8_t srcHash, uint32_t nowMs)
    {
        roll(nowMs);
        if (fails[srcHash] < BUDGET)
            fails[srcHash]++;
    }

  private:
    void roll(uint32_t nowMs)
    {
        if (nowMs - windowStartMs >= WINDOW_MS) {
            memset(fails, 0, sizeof(fails));
            windowStartMs = nowMs;
        }
    }

    uint8_t fails[256] = {};
    uint32_t windowStartMs = 0;
};
