// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 helpers/TwinGuard (MIT): LICENSES/MIT-ZephCore.txt.
#include "MeshCoreTwinGuard.h"

#include "MeshCoreProtocol.h"
#include <string.h>

bool MeshCoreTwinGuard::appliesTo(bool flood, uint8_t payloadType, size_t payloadLen)
{
    if (!flood)
        return false;
    switch (payloadType) {
    case MC_PAYLOAD_TYPE_REQ:
    case MC_PAYLOAD_TYPE_RESPONSE:
    case MC_PAYLOAD_TYPE_TXT_MSG:
    case MC_PAYLOAD_TYPE_GRP_TXT:
    case MC_PAYLOAD_TYPE_GRP_DATA:
    case MC_PAYLOAD_TYPE_ANON_REQ:
    case MC_PAYLOAD_TYPE_PATH:
        return payloadLen > 0 && payloadLen <= MAX_PAYLOAD;
    default:
        return false;
    }
}

void MeshCoreTwinGuard::noteReception(uint8_t payloadType, const uint8_t *payload, size_t len, bool viaSelf, uint32_t nowMs)
{
    if (viaSelf || !appliesTo(true, payloadType, len))
        return;
    for (Slot &s : slots) {
        if (live(s, nowMs) && s.type == payloadType && s.len == len && memcmp(s.payload, payload, len) == 0) {
            if (s.support < 255)
                s.support++;
            return;
        }
    }
}

int MeshCoreTwinGuard::twinBits(uint8_t payloadType, const uint8_t *payload, size_t len, uint32_t nowMs) const
{
    if (!appliesTo(true, payloadType, len))
        return 0;
    for (const Slot &s : slots) {
        if (!live(s, nowMs) || s.support < MIN_SUPPORT || s.type != payloadType || s.len != len)
            continue;
        int bits = 0;
        for (size_t i = 0; i < s.len && bits <= MAX_BITS; i++)
            bits += __builtin_popcount((unsigned)(s.payload[i] ^ payload[i]));
        if (bits > 0 && bits <= MAX_BITS)
            return bits;
    }
    return 0;
}

void MeshCoreTwinGuard::noteForward(uint8_t payloadType, const uint8_t *payload, size_t len, bool viaSelf, uint32_t nowMs)
{
    if (!appliesTo(true, payloadType, len))
        return;
    Slot &s = slots[next];
    s.atMs = nowMs;
    s.type = payloadType;
    s.len = (uint8_t)len;
    s.support = viaSelf ? 0 : 1;
    memcpy(s.payload, payload, len);
    next = (uint8_t)((next + 1) % SLOTS);
}
