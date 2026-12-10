// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 helpers/TwinGuard (MIT): LICENSES/MIT-ZephCore.txt.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifndef MESHCORE_TWIN_GUARD_SLOTS
#define MESHCORE_TWIN_GUARD_SLOTS 16
#endif

/**
 * Recognises a damaged copy ("twin") of a flood the relay already forwarded, so the damaged copy is not flooded again as a
 * new packet. LoRa's CRC lets some errors in the last bytes of a frame through; such a copy hashes as a new packet, and the
 * whole mesh used to re-flood it.
 *
 * A twin has the payload type and length of a payload forwarded in the last WINDOW_MS and differs from it in 1..MAX_BITS
 * bits, and the forwarded version was received at least MIN_SUPPORT times on paths without this node. Encrypted payload
 * types only (2-byte MAC and AES blocks: two genuine packets are never that close). Pure logic, no I/O.
 */
class MeshCoreTwinGuard
{
  public:
    static constexpr int SLOTS = MESHCORE_TWIN_GUARD_SLOTS;
    static constexpr uint32_t WINDOW_MS = 60000;
    static constexpr int MAX_BITS = 24;
    static constexpr uint8_t MIN_SUPPORT = 2;
    static constexpr size_t MAX_PAYLOAD = 184; // MeshCore MAX_PACKET_PAYLOAD

    /** A flood of a payload type the rule covers. */
    static bool appliesTo(bool flood, uint8_t payloadType, size_t payloadLen);

    /** Every flood reception, duplicates included: an exact copy of a remembered payload adds support unless it came back
     * through us. */
    void noteReception(uint8_t payloadType, const uint8_t *payload, size_t len, bool viaSelf, uint32_t nowMs);

    /** Bits by which this payload differs from a remembered forward it is a twin of, 0 when it is not a twin. */
    int twinBits(uint8_t payloadType, const uint8_t *payload, size_t len, uint32_t nowMs) const;

    /** This payload is being forwarded: remember it. */
    void noteForward(uint8_t payloadType, const uint8_t *payload, size_t len, bool viaSelf, uint32_t nowMs);

  private:
    struct Slot {
        uint32_t atMs;
        uint8_t type;
        uint8_t len; // 0 = empty
        uint8_t support;
        uint8_t payload[MAX_PAYLOAD];
    };

    bool live(const Slot &s, uint32_t nowMs) const { return s.len != 0 && (uint32_t)(nowMs - s.atMs) < WINDOW_MS; }

    Slot slots[SLOTS] = {};
    uint8_t next = 0;
};
