// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 zephcore/app/CompanionMesh.cpp (MIT): LICENSES/MIT-ZephCore.txt.
#pragma once

#include <cstdint>

/**
 * Retries of a MeshCore direct message, which the Meshtastic app does not drive: same timestamp, attempt number in the
 * flags' low two bits, over the learnt route while one is known and by flood on the last attempt.
 */
namespace MeshCoreDmRetry
{

constexpr uint8_t MAX_ATTEMPTS = 3;
/// An attempt the radio would not queue (duty cycle, full queue) is offered again this often, this many times.
constexpr uint32_t QUEUE_RETRY_MS = 5000;
constexpr uint8_t MAX_QUEUE_REFUSALS = 12;

/// Whether attempt (0-based) goes over the stored route: every one but the last, when there is a route.
constexpr bool goesDirect(uint8_t attempt, bool hasRoute)
{
    return hasRoute && attempt + 1 < MAX_ATTEMPTS;
}

/// The wait for the answer to a flood: 24 airtimes of the message (ZephCore 1.19.0; MeshCore: 16).
constexpr uint32_t floodTimeoutMs(uint32_t airtimeMs)
{
    return 500 + 24 * airtimeMs;
}

/// The wait for the answer over a route: the message and its ACK across every hop, both ways.
constexpr uint32_t directTimeoutMs(uint32_t airtimeMs, uint8_t pathLenByte)
{
    return 500 + (6 * airtimeMs + 250) * ((uint32_t)(pathLenByte & 63) + 1);
}

} // namespace MeshCoreDmRetry
