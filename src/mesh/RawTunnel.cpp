// SPDX-License-Identifier: AGPL-3.0-only
// The wrapper is "JRAW", version, type, sequence, chunk index, chunk count,
// chunk bytes, in MeshPacket.encrypted.

#include "RawTunnel.h"

#include "MeshService.h"
#include "NodeDB.h"
#include "RadioInterface.h"
#include "Router.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "concurrency/LockGuard.h"
#include "mesh-pb-constants.h"
#include "modules/NexusModule.h"
#include <string.h>

namespace rawtunnel
{
namespace
{
constexpr uint8_t MAGIC[] = {'J', 'R', 'A', 'W'};
constexpr uint32_t REASSEMBLY_TIMEOUT_MS = 5000;

// MeshCore header fields, see MeshCore's Packet.h
constexpr uint8_t ROUTE_TRANSPORT_FLOOD = 0;
constexpr uint8_t ROUTE_TRANSPORT_DIRECT = 3;
constexpr uint8_t PAYLOAD_ADVERT = 0x04;
constexpr uint8_t PAYLOAD_TRACE = 0x09;
constexpr size_t TRANSPORT_CODES_LEN = 4;
constexpr size_t ADVERT_FLAGS_AT = 32 + 4 + 64; // key, timestamp, signature
constexpr uint8_t ADVERT_HAS_POSITION = 0x10;

struct PendingFrame {
    const void *client = nullptr;
    uint8_t sequence = 0;
    uint32_t startedMs = 0;
    uint8_t bytes[CHUNK_SIZE] = {};
} pending;
concurrency::Lock pendingLock;

bool enabled()
{
    return meshtastic::nexusModule && (meshtastic::nexusModule->getNexusFeaturesHex() & meshtastic::FEATURE_RAW_TUNNEL_TO_PHONE);
}

uint8_t nextSequence()
{
    static uint8_t sequence = 0;
    if (++sequence == 0)
        ++sequence;
    return sequence;
}

bool phoneHasRoomFor(size_t packets)
{
    return service->api_state != MeshService::STATE_DISCONNECTED && service->hasRoomForOpaquePackets(packets);
}

constexpr size_t MAX_CHUNKS = (MAX_FRAME_LEN + CHUNK_SIZE - 1) / CHUNK_SIZE;

/// All or nothing: half a frame is no use to the phone.
bool allocatePackets(meshtastic_MeshPacket *(&packets)[MAX_CHUNKS], size_t count)
{
    for (size_t index = 0; index < count; index++) {
        packets[index] = packetPool.allocZeroed();
        if (packets[index])
            continue;
        while (index > 0)
            packetPool.release(packets[--index]);
        return false;
    }
    return true;
}

/// The Meshtastic port whose /mtc OUTDROP rule covers this frame.
bool outputFirewallDrops(meshtastic_PortNum port)
{
    meshtastic_MeshPacket asMeshtastic = meshtastic_MeshPacket_init_zero;
    asMeshtastic.from = nodeDB->getNodeNum();
    asMeshtastic.to = NODENUM_BROADCAST;
    asMeshtastic.channel = UINT8_MAX; // none of ours, so no trusted channel bypass applies
    asMeshtastic.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    asMeshtastic.decoded.portnum = port;
    return meshtastic::nexusModule->shouldDropOutput(asMeshtastic);
}

bool advertCarriesPosition(const uint8_t *frame, size_t len)
{
    const uint8_t route = frame[0] & 0x03;
    size_t at = 1;
    if (route == ROUTE_TRANSPORT_FLOOD || route == ROUTE_TRANSPORT_DIRECT)
        at += TRANSPORT_CODES_LEN;
    if (at >= len)
        return false;
    const uint8_t pathLen = frame[at];
    at += 1 + (size_t)(pathLen & 0x3F) * ((pathLen >> 6) + 1) + ADVERT_FLAGS_AT;
    return at < len && (frame[at] & ADVERT_HAS_POSITION);
}

// Without the MeshCore keys only an ADVERT (node info, position) and a TRACE
// can be told apart.
bool blockedByOutputFirewall(const uint8_t *frame, size_t len)
{
    const uint8_t payloadType = (frame[0] >> 2) & 0x0F;
    if (payloadType == PAYLOAD_TRACE)
        return outputFirewallDrops(meshtastic_PortNum_TRACEROUTE_APP);
    if (payloadType != PAYLOAD_ADVERT)
        return false;
    return outputFirewallDrops(meshtastic_PortNum_NODEINFO_APP) ||
           (advertCarriesPosition(frame, len) && outputFirewallDrops(meshtastic_PortNum_POSITION_APP));
}

void transmit(const uint8_t *frame, size_t len)
{
    if (blockedByOutputFirewall(frame, len)) {
        LOG_INFO("Raw tunnel: output firewall blocked a %u-byte frame", (unsigned)len);
        return;
    }
    // queueMeshCoreFrame() holds the tx_enabled, transparent mode and duty cycle
    // gates.
    RadioInterface *radio = router ? router->getRadioIface() : nullptr;
    if (!radio || !radio->queueMeshCoreFrame(frame, len))
        LOG_WARN("Raw tunnel: radio refused a %u-byte frame", (unsigned)len);
}

void acceptChunk(const meshtastic_MeshPacket &p, const void *client)
{
    const uint8_t *header = p.encrypted.bytes;
    const uint8_t version = header[4], type = header[5], sequence = header[6], index = header[7], count = header[8];
    const uint8_t *chunk = header + HEADER_LEN;
    const size_t len = p.encrypted.size - HEADER_LEN;

    if (version != VERSION || type != TYPE_MESHCORE || len == 0 || count == 0 || count > 2 || index >= count) {
        LOG_WARN("Raw tunnel: bad chunk (version=%u type=%u len=%u index=%u count=%u)", version, type, (unsigned)len, index,
                 count);
        return;
    }
    if (count == 1) {
        if (len <= MAX_FRAME_LEN)
            transmit(chunk, len);
        return;
    }

    // Chunks arrive in order on a phone link: the first is kept whole, the second
    // completes it.
    concurrency::LockGuard guard(&pendingLock);
    if (index == 0) {
        if (len != CHUNK_SIZE)
            return;
        pending.client = client;
        pending.sequence = sequence;
        pending.startedMs = Time::getMillis();
        memcpy(pending.bytes, chunk, CHUNK_SIZE);
        return;
    }
    const bool matches = pending.client == client && pending.sequence == sequence &&
                         Throttle::isWithinTimespanMs(pending.startedMs, REASSEMBLY_TIMEOUT_MS);
    if (!matches || CHUNK_SIZE + len > MAX_FRAME_LEN) {
        LOG_WARN("Raw tunnel: second chunk without its first, or frame too long");
        return;
    }
    uint8_t frame[MAX_FRAME_LEN];
    memcpy(frame, pending.bytes, CHUNK_SIZE);
    memcpy(frame + CHUNK_SIZE, chunk, len);
    pending.client = nullptr;
    transmit(frame, CHUNK_SIZE + len);
}
} // namespace

void forwardToPhone(const uint8_t *frame, size_t len, float snr, int32_t rssi, float freqErr, uint8_t codingRate)
{
    if (!enabled() || !service || !nodeDB || !frame || len == 0 || len > MAX_FRAME_LEN)
        return;
    const size_t count = (len + CHUNK_SIZE - 1) / CHUNK_SIZE;
    meshtastic_MeshPacket *packets[MAX_CHUNKS] = {};
    if (!phoneHasRoomFor(count) || !allocatePackets(packets, count))
        return;

    const uint8_t sequence = nextSequence();
    for (size_t index = 0; index < count; index++) {
        meshtastic_MeshPacket *p = packets[index];
        // From ourselves to broadcast is how the app tells a tunnel packet from
        // traffic heard on air.
        p->from = nodeDB->getNodeNum();
        p->to = NODENUM_BROADCAST;
        p->id = generatePacketId();
        stampRxTime(p);
        p->rx_snr = snr;
        p->rx_rssi = rssi;
        p->has_rx_rssi = true;
        p->rx_frequency_error = freqErr;
        p->rx_coding_rate = codingRate;

        const size_t at = index * CHUNK_SIZE;
        const size_t chunkLen = len - at < CHUNK_SIZE ? len - at : CHUNK_SIZE;
        p->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
        uint8_t *out = p->encrypted.bytes;
        memcpy(out, MAGIC, sizeof(MAGIC));
        out[4] = VERSION;
        out[5] = TYPE_MESHCORE;
        out[6] = sequence;
        out[7] = (uint8_t)index;
        out[8] = (uint8_t)count;
        memcpy(out + HEADER_LEN, frame + at, chunkLen);
        p->encrypted.size = HEADER_LEN + chunkLen;
        service->sendOpaqueToPhone(p);
    }
}

bool handleFromPhone(const meshtastic_MeshPacket &p, const void *client)
{
    if (p.which_payload_variant != meshtastic_MeshPacket_encrypted_tag || p.encrypted.size < sizeof(MAGIC) ||
        memcmp(p.encrypted.bytes, MAGIC, sizeof(MAGIC)) != 0)
        return false;
    if (!enabled())
        LOG_WARN("Raw tunnel: frame dropped, FEATURES RAW is off");
    else if (p.encrypted.size >= HEADER_LEN && nodeDB)
        acceptChunk(p, client);
    return true;
}
} // namespace rawtunnel
