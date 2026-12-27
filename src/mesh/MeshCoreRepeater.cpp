// SPDX-License-Identifier: AGPL-3.0-only
// Relay timing (slot draw, contention estimate, queue order) adapted from ZephCore 1.19.0 (MIT): LICENSES/MIT-ZephCore.txt.
#include "MeshCoreRepeater.h"

#include "Arduino.h"
#include "Ed25519.h"
#include "MeshCoreNodeStore.h"
#include "MeshCoreSmallOrder.h"
#include "NodeDB.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "meshUtils.h"
#include <SHA256.h>
#include <string.h>

#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER

#include "MeshCoreProtocol.h"

// Domain separator for the relay alias seed: the alias must never collide with the chat key or with any other use of
// the seed.
static const char MC_ALIAS_DOMAIN[] = "meshtastic-meshcore-relay";

static bool isKnownPayloadType(uint8_t type)
{
    return type == MC_PAYLOAD_TYPE_REQ || type == MC_PAYLOAD_TYPE_RESPONSE || type == MC_PAYLOAD_TYPE_TXT_MSG ||
           type == MC_PAYLOAD_TYPE_ACK || type == MC_PAYLOAD_TYPE_ADVERT || type == MC_PAYLOAD_TYPE_GRP_TXT ||
           type == MC_PAYLOAD_TYPE_GRP_DATA || type == MC_PAYLOAD_TYPE_ANON_REQ || type == MC_PAYLOAD_TYPE_PATH ||
           type == MC_PAYLOAD_TYPE_TRACE || type == MC_PAYLOAD_TYPE_MULTIPART || type == MC_PAYLOAD_TYPE_CONTROL ||
           type == MC_PAYLOAD_TYPE_RAW_CUSTOM;
}

// Mesh::onRecvPacket forwards an ADVERT only when its Ed25519 signature over pub_key || timestamp || app_data holds.
static bool ed25519AdvertValid(const uint8_t *payload, size_t payloadLen)
{
    constexpr size_t signedHeadLen = MC_PUB_KEY_SIZE + 4;
    constexpr size_t appDataAt = signedHeadLen + MC_SIGNATURE_SIZE;
    if (payloadLen < appDataAt)
        return false;
    // A small-order key accepts forged signatures (ZephCore 6a5470ab): no advert under one is genuine.
    if (meshCoreIsSmallOrderKey(payload))
        return false;
    size_t appLen = payloadLen - appDataAt;
    if (appLen > MAX_ADVERT_DATA_SIZE)
        appLen = MAX_ADVERT_DATA_SIZE;

    uint8_t message[signedHeadLen + MAX_ADVERT_DATA_SIZE];
    memcpy(message, payload, signedHeadLen);
    memcpy(&message[signedHeadLen], &payload[appDataAt], appLen);
    MeshCoreRepeater::advertSignatureChecks++;
    return Ed25519::verify(&payload[signedHeadLen], payload, message, signedHeadLen + appLen);
}

namespace
{
// The same ADVERT arrives once per route and is checked by the firewall, the companion and the relay queue. An Ed25519
// verify costs tens of ms on an nRF52 with the receiver deaf meanwhile, so a payload proven good is remembered by its
// SHA-256 (truncated, still collision resistant; the 32-bit dedupe hash is not and a forger could match it). A payload
// proven bad is remembered the same way, so a replayed forgery costs one verify, not one per copy and per checker.
class AdvertDigests
{
  public:
    static constexpr size_t DIGEST_LEN = MeshCoreRepeater::ADVERT_DIGEST_LEN;

    bool contains(const uint8_t digest[DIGEST_LEN]) const
    {
        for (const Entry &e : entries) {
            if (e.used && memcmp(e.digest, digest, DIGEST_LEN) == 0)
                return true;
        }
        return false;
    }

    void add(const uint8_t digest[DIGEST_LEN])
    {
        Entry &e = entries[next];
        memcpy(e.digest, digest, DIGEST_LEN);
        e.used = true;
        next = (uint8_t)((next + 1) % CAPACITY);
    }

    void clear()
    {
        for (Entry &e : entries)
            e.used = false;
        next = 0;
    }

    static void digestOf(const uint8_t *payload, size_t len, uint8_t out[DIGEST_LEN])
    {
        SHA256 sha;
        sha.update(payload, len);
        sha.finalize(out, DIGEST_LEN);
    }

  private:
    static constexpr size_t CAPACITY = 8;
    struct Entry {
        uint8_t digest[DIGEST_LEN];
        bool used;
    };
    Entry entries[CAPACITY] = {};
    uint8_t next = 0;
};

AdvertDigests verifiedAdverts;
AdvertDigests rejectedAdverts;
} // namespace

uint32_t MeshCoreRepeater::advertSignatureChecks = 0;

static bool advertSignatureValid(const uint8_t *payload, size_t payloadLen)
{
    uint8_t digest[AdvertDigests::DIGEST_LEN];
    AdvertDigests::digestOf(payload, payloadLen, digest);
    if (verifiedAdverts.contains(digest))
        return true;
    if (rejectedAdverts.contains(digest))
        return false;
    if (!ed25519AdvertValid(payload, payloadLen)) {
        rejectedAdverts.add(digest);
        return false;
    }
    verifiedAdverts.add(digest);
    return true;
}

void MeshCoreRepeater::forgetVerifiedAdverts()
{
    verifiedAdverts.clear();
    rejectedAdverts.clear();
}

uint8_t MeshCoreRepeater::nodeTypeForRole(int role)
{
    switch (role) {
    case meshtastic_Config_DeviceConfig_Role_ROUTER:
    case meshtastic_Config_DeviceConfig_Role_ROUTER_LATE:
    case meshtastic_Config_DeviceConfig_Role_REPEATER:
        return ADV_TYPE_REPEATER;
    default:
        return ADV_TYPE_CHAT;
    }
}

bool MeshCoreRepeater::verifyAdvert(const uint8_t *payload, size_t payloadLen)
{
    return advertSignatureValid(payload, payloadLen);
}

void MeshCoreRepeater::advertDigest(const uint8_t *payload, size_t payloadLen, uint8_t out[ADVERT_DIGEST_LEN])
{
    AdvertDigests::digestOf(payload, payloadLen, out);
}

MeshCoreRepeater::AdvertVerdict MeshCoreRepeater::cachedAdvertVerdict(const uint8_t digest[ADVERT_DIGEST_LEN])
{
    if (verifiedAdverts.contains(digest))
        return AdvertVerdict::GENUINE;
    if (rejectedAdverts.contains(digest))
        return AdvertVerdict::FORGED;
    return AdvertVerdict::UNKNOWN;
}

MeshCoreRepeater::AdvertVerdict MeshCoreRepeater::cachedAdvertVerdict(const uint8_t *payload, size_t payloadLen)
{
    uint8_t digest[ADVERT_DIGEST_LEN];
    advertDigest(payload, payloadLen, digest);
    return cachedAdvertVerdict(digest);
}

// Every encrypted MeshCore payload is [routing hashes][2-byte MAC][AES-128 blocks], and Utils::encrypt zero-pads the
// last block, so what follows the fixed part is a whole number of 16-byte blocks. A Meshtastic frame that parsed as
// MeshCore by accident has this shape about one time in sixteen.
static bool payloadShapeValid(const MeshCoreRepeater::FrameInfo &info, const uint8_t *payload)
{
    const size_t payloadLen = info.payload_len;
    const bool direct = info.route_type == MC_ROUTE_DIRECT || info.route_type == MC_ROUTE_TRANSPORT_DIRECT;
    constexpr size_t macSize = 2, blockSize = 16;
    size_t fixedLen;
    switch (info.payload_type) {
    case MC_PAYLOAD_TYPE_REQ:
    case MC_PAYLOAD_TYPE_RESPONSE:
    case MC_PAYLOAD_TYPE_TXT_MSG:
    case MC_PAYLOAD_TYPE_PATH:
        fixedLen = 1 + 1 + macSize; // dest hash, src hash
        break;
    case MC_PAYLOAD_TYPE_ANON_REQ:
        fixedLen = 1 + MC_PUB_KEY_SIZE + macSize; // dest hash, sender key
        break;
    case MC_PAYLOAD_TYPE_GRP_TXT:
    case MC_PAYLOAD_TYPE_GRP_DATA:
        fixedLen = 1 + macSize; // channel hash
        break;
    // The rest is not encrypted. Their sizes and routes are what MeshCore's Mesh.cpp builds and accepts: a type accepted
    // whatever its shape would swallow one in some thirty Meshtastic unicasts.
    case MC_PAYLOAD_TYPE_ACK:
        return payloadLen >= 4 && payloadLen <= 8; // CRC, plus up to four bytes that tell repeats apart
    case MC_PAYLOAD_TYPE_ADVERT: {
        constexpr size_t signedLen = MC_PUB_KEY_SIZE + 4 + MC_SIGNATURE_SIZE;
        return payloadLen >= signedLen && payloadLen <= signedLen + MAX_ADVERT_DATA_SIZE;
    }
    case MC_PAYLOAD_TYPE_TRACE:
        return direct && payloadLen >= 4 + 4 + 1; // tag, auth code, flags
    case MC_PAYLOAD_TYPE_MULTIPART:
        return payloadLen >= 5 && payloadLen <= 9 && (payload[0] & 0x0F) == MC_PAYLOAD_TYPE_ACK;
    case MC_PAYLOAD_TYPE_CONTROL:
    case MC_PAYLOAD_TYPE_RAW_CUSTOM:
        return direct && payloadLen > 0;
    default:
        return false;
    }
    return payloadLen > fixedLen && (payloadLen - fixedLen) % blockSize == 0;
}

bool MeshCoreRepeater::looksLikeMeshCoreFrame(const uint8_t *raw, size_t len, uint32_t ourNodeNum, FrameInfo *out)
{
    if (!raw || len < 2 || len > MAX_FRAME_LEN)
        return false;

    FrameInfo info;
    if (!parse(raw, len, &info))
        return false;
    if (!payloadShapeValid(info, &raw[info.header_len]))
        return false;

    // Meshtastic-header veto: bytes 0..3 and 4..7 of a real Meshtastic frame are its to/from
    // NodeNums. A frame addressed to or from us is Meshtastic with near certainty (our NodeNum is
    // crc32 of our public key; a MeshCore header colliding with it is a 2^-32 accident), and it
    // must never be swallowed - or worse, flood-relayed - as foreign traffic. Broadcasts
    // (to == 0xffffffff) never reach here: their first byte fails the payload version check.
    if (ourNodeNum != 0 && len >= MC_MESHTASTIC_HEADER_LEN) {
        uint32_t to = raw[0] | (raw[1] << 8) | (raw[2] << 16) | ((uint32_t)raw[3] << 24);
        uint32_t from = raw[4] | (raw[5] << 8) | (raw[6] << 16) | ((uint32_t)raw[7] << 24);
        if (to == ourNodeNum || from == ourNodeNum)
            return false;
    }

    if (out)
        *out = info;
    return true;
}

bool MeshCoreRepeater::parse(const uint8_t *raw, size_t len, FrameInfo *out)
{
    if (!raw || len < 2)
        return false;

    const uint8_t header = raw[0];
    FrameInfo info;
    info.route_type = header & 0x03;
    info.payload_type = (header >> 2) & 0x0F;
    info.payload_ver = (header >> MC_PAYLOAD_VER_SHIFT) & 0x03;

    if (info.payload_ver != 0) // PAYLOAD_VER_1 only
        return false;
    if (!isKnownPayloadType(info.payload_type))
        return false;

    size_t i = 1;
    if (info.route_type == MC_ROUTE_TRANSPORT_FLOOD || info.route_type == MC_ROUTE_TRANSPORT_DIRECT) {
        i += 4; // two uint16 transport codes
    }

    if (i >= len)
        return false;

    const uint8_t path_len_byte = raw[i++];
    if ((path_len_byte & MC_PATH_MODE_MASK) == MC_PATH_MODE_RESERVED) // path mode 3 reserved
        return false;

    info.path_hash_size = (path_len_byte >> MC_PATH_SIZE_SHIFT) + 1;
    info.path_hash_count = path_len_byte & MC_PATH_COUNT_MASK;
    if (info.path_hash_size < 1 || info.path_hash_size > MAX_PATH_HASH_SIZE)
        return false;
    if (info.path_hash_count > MAX_PATH_HASH_COUNT)
        return false;

    // Dispatcher::checkRecv: a path over MAX_PATH_SIZE or a payload over MAX_PACKET_PAYLOAD is not a MeshCore packet.
    size_t pathBytes = (size_t)info.path_hash_count * info.path_hash_size;
    if (pathBytes > MAX_PATH_SIZE || i + pathBytes > len)
        return false;
    i += pathBytes;
    if (len - i > MC_MAX_PACKET_PAYLOAD)
        return false;

    info.header_len = (uint8_t)i;
    info.payload_len = (uint8_t)(len - i);

    if (out)
        *out = info;
    return true;
}

bool MeshCoreRepeater::handleReceivedFrame(const uint8_t *raw, size_t len, float snr, uint32_t airtimeMs)
{
    FrameInfo info;
    if (parse(raw, len, &info) && frameFiltered(raw, info))
        return false;
    processFrame(raw, len, snr, airtimeMs);
    return true;
}

void MeshCoreRepeater::processFrame(const uint8_t *raw, size_t len, float snr, uint32_t airtimeMs)
{
    (void)snr;       // only used by the relay half (discovery replies report it)
    (void)airtimeMs; // only used by the relay half
    FrameInfo info;
    if (!parse(raw, len, &info)) {
        rxDropped++;
        return;
    }

    rxSeen++;

    // A zero-hop NODE_DISCOVER_RESP feeds the scan we started. This sits outside the relay half on purpose: a node
    // that does not relay (CLIENT_MUTE, relay OFF) must still be able to search for neighbours.
    const bool directFrame = info.route_type == MC_ROUTE_DIRECT || info.route_type == MC_ROUTE_TRANSPORT_DIRECT;
    if (directFrame && info.payload_type == MC_PAYLOAD_TYPE_CONTROL && info.path_hash_count == 0)
        handleDiscoverResponse(raw, info, snr);

#if MESHTASTIC_ENABLE_MESHCORE_RELAY
#if MESHTASTIC_ENABLE_MESHCORE_NEIGHBORS
    if (info.payload_type == MC_PAYLOAD_TYPE_ADVERT && info.path_hash_count == 0)
        noteDirectAdvert(raw, info, snr);
#endif
    const bool direct = info.route_type == MC_ROUTE_DIRECT || info.route_type == MC_ROUTE_TRANSPORT_DIRECT;
    if (direct) {
        // Zero-hop CONTROL is neighbour discovery (Mesh::onRecvPacket); any other direct frame is forwarded only
        // when we are its next hop, exactly like a MeshCore repeater.
        if (info.payload_type == MC_PAYLOAD_TYPE_CONTROL) {
            if (info.path_hash_count == 0)
                handleControl(raw, len, info, snr, airtimeMs);
        } else {
            handleDirect(raw, len, info, snr, airtimeMs);
        }
        return;
    }
    // Only what MeshCore itself routes on: anything else (TRACE, MULTIPART, CONTROL, RAW_CUSTOM, a truncated packet) is
    // not forwarded by a MeshCore repeater - and is more likely a misparsed Meshtastic frame than real traffic.
    if (!isFloodForwardable(info)) {
        rxDropped++;
        return;
    }
    rxFlood++;

    if (info.route_type == MC_ROUTE_FLOOD) {
        if (regionMap.getWildcard().flags & REGION_DENY_FLOOD) {
            LOG_DEBUG("MeshCore: unscoped flood dropped (wildcard denyf)");
            rxDropped++;
            return;
        }
    } else if (info.route_type == MC_ROUTE_TRANSPORT_FLOOD) {
        if (len < 5) {
            rxDropped++;
            return;
        }
        uint16_t transportCode = (uint16_t)raw[1] | ((uint16_t)raw[2] << 8);
        const uint8_t *payload = (info.header_len <= len) ? &raw[info.header_len] : nullptr;
        if (!regionMap.findMatch(transportCode, info.payload_type, payload, info.payload_len, REGION_DENY_FLOOD)) {
            LOG_DEBUG("MeshCore: transport flood dropped (no allowed region for code 0x%04X)", (unsigned)transportCode);
            rxDropped++;
            return;
        }
    }

    // Every flood reception, duplicates included, backs the twin guard's memory of what we forwarded.
    const bool viaSelf = pathHasSelf(raw, info);
    if (twinGuardOn)
        twinGuard.noteReception(info.payload_type, &raw[info.header_len], info.payload_len, viaSelf, Time::getMillis());

    // A flood that never got its turn is worthless once its dupe window is over: free its slot.
    expireStale();

    // A copy of a flood we forward is contention measured on air, however deep it has travelled since.
    const uint32_t hash = hashFrame(raw, len, info);
    contention.recordDupeIfTracked(hash, Time::getMillis());

    if (const char *tooDeep = floodDepthVerdict(info)) {
        LOG_DEBUG("MeshCore: %s flood past its limit (%u hops), drop", tooDeep, info.path_hash_count);
        rxDropped++;
        return;
    }

    // MeshCore appends its own hash to the path on each hop (Mesh::routeRecvPacket) and refuses
    // to forward when the path would overflow MAX_PATH_SIZE (64 bytes). We append ours too (once we
    // have an identity), so the same budget applies.
    size_t nextPathBytes = ((size_t)info.path_hash_count + 1) * info.path_hash_size;
    if (nextPathBytes > MAX_PATH_SIZE) {
        LOG_DEBUG("MeshCore: flood path full (%u hops), drop", info.path_hash_count);
        rxDropped++;
        return;
    }

    // Our own ADVERT coming back (Mesh::onRecvPacket drops a SELF advert before anything else).
    if (info.payload_type == MC_PAYLOAD_TYPE_ADVERT && isOwnIdentity(&raw[info.header_len], MC_PUB_KEY_SIZE))
        return;

    if (wasRecentlySeen(hash)) {
        rxDup++;
        return;
    }

    if (!canRelay())
        return;

    // A copy a few bits off a payload we just forwarded and heard twice is damaged, not new: LoRa's CRC let the error
    // through. Not forwarded and not remembered, so a clean copy is still handled (ZephCore twin guard).
    if (twinGuardOn) {
        const int bits = twinGuard.twinBits(info.payload_type, &raw[info.header_len], info.payload_len, Time::getMillis());
        if (bits > 0) {
            LOG_DEBUG("MeshCore: damaged twin of a forwarded flood (%d bits off), drop", bits);
            if (twinsRefused != UINT32_MAX)
                twinsRefused++;
            return;
        }
    }

    // With an identity, forward like a MeshCore repeater: our hash goes on the path, so receivers can tell the
    // packet came through us (heard-by, return paths). Without one, the frame is relayed unchanged.
    uint8_t forwarded[MAX_FRAME_LEN];
    const uint8_t *out = raw;
    size_t outLen = len;
    if (hasIdentityKey) {
        outLen = rewritePath(raw, len, info, true, forwarded, sizeof(forwarded));
        if (outLen == 0) {
            rxDropped++;
            return;
        }
        out = forwarded;
    }

    // An ADVERT is only forwarded if its Ed25519 signature holds (Mesh::onRecvPacket). The check takes long enough to
    // deafen the radio, so it waits until the frame is about to go on air (takePendingFrame), with the radio listening.
    // Remembered only once queued: a flood dropped here was never forwarded, so a later copy of it must still be
    // eligible. A forged advert is remembered too, as MeshCore marks it seen first: a forged copy is not checked twice.
    // A flooded ACK or path return goes before other floods already due, as routed traffic does (ZephCore 1.19.0): it is
    // less likely to arrive after the sender has given up. Other floods rank by hop count, fewest first.
    const uint8_t hops = info.path_hash_count < 200 ? info.path_hash_count : 200;
    const bool ackOrPath = info.payload_type == MC_PAYLOAD_TYPE_ACK || info.payload_type == MC_PAYLOAD_TYPE_PATH;
    if (!queueRelay(out, outLen, hash, airtimeMs, forwardDelayMs(), ackOrPath ? PRIORITY_DIRECT : PRIORITY_FLOOD_BASE + hops,
                    info.payload_type == MC_PAYLOAD_TYPE_ADVERT))
        return;
    rememberFrame(hash);
    if (twinGuardOn)
        twinGuard.noteForward(info.payload_type, &raw[info.header_len], info.payload_len, viaSelf, Time::getMillis());
    contention.trackRetransmit(hash, Time::getMillis()); // its copies heard from now on are the contention sample
#endif
}

#if MESHTASTIC_ENABLE_MESHCORE_RELAY
bool MeshCoreRepeater::isNextHopForUs(const uint8_t *raw, const FrameInfo &info) const
{
    if (!hasIdentityKey || info.path_hash_count == 0)
        return false;
    const size_t pathStart = info.header_len - (size_t)info.path_hash_count * info.path_hash_size;
    return isPathHopForUs(&raw[pathStart], info.path_hash_size);
}

size_t MeshCoreRepeater::rewritePath(const uint8_t *raw, size_t len, const FrameInfo &info, bool appendSelf, uint8_t *out,
                                     size_t outLen) const
{
    const size_t hashSize = info.path_hash_size;
    const size_t pathBytes = (size_t)info.path_hash_count * hashSize;
    const size_t pathLenAt = info.header_len - pathBytes - 1; // the path_len byte sits just before the path
    const size_t payloadLen = len - info.header_len;
    const uint8_t newCount = appendSelf ? info.path_hash_count + 1 : info.path_hash_count - 1;
    const size_t newLen = appendSelf ? len + hashSize : len - hashSize;
    constexpr uint8_t MAX_PATH_COUNT = 63; // the count has six bits
    if (newLen > outLen || newLen > MAX_FRAME_LEN || (!appendSelf && info.path_hash_count == 0) ||
        (appendSelf && info.path_hash_count >= MAX_PATH_COUNT))
        return 0;

    memcpy(out, raw, pathLenAt); // header (+ transport codes)
    out[pathLenAt] = (uint8_t)(((hashSize - 1) << MC_PATH_SIZE_SHIFT) | newCount);
    size_t i = pathLenAt + 1;
    if (appendSelf) {
        memcpy(&out[i], &raw[pathLenAt + 1], pathBytes);
        i += pathBytes;
        memcpy(&out[i], pathPub(), hashSize); // a path hash is the public key prefix (Identity::copyHashTo)
        i += hashSize;
    } else {
        memcpy(&out[i], &raw[pathLenAt + 1 + hashSize], pathBytes - hashSize); // drop the first hop: us
        i += pathBytes - hashSize;
    }
    memcpy(&out[i], &raw[info.header_len], payloadLen);
    return newLen;
}

void MeshCoreRepeater::handleDirect(const uint8_t *raw, size_t len, const FrameInfo &info, float snr, uint32_t airtimeMs)
{
    // A TRACE carries its route in the payload; its path field collects SNRs, so the next-hop test below does not apply.
    if (info.payload_type == MC_PAYLOAD_TYPE_TRACE) {
        handleTrace(raw, len, info, snr, airtimeMs);
        return;
    }
    if (!isNextHopForUs(raw, info))
        return;
    if (info.payload_type == MC_PAYLOAD_TYPE_MULTIPART) {
        handleMultipartAck(raw, len, info, airtimeMs);
        return;
    }
    rxDirectForUs++;

    const uint32_t hash = hashFrame(raw, len, info);
    if (wasRecentlySeen(hash)) {
        rxDup++;
        return;
    }
    if (!canRelay())
        return;

    uint8_t forwarded[MAX_FRAME_LEN];
    const size_t outLen = rewritePath(raw, len, info, false, forwarded, sizeof(forwarded));
    if (outLen == 0)
        return;
    if (!queueRelay(forwarded, outLen, hash, airtimeMs, forwardDelayMs(), PRIORITY_DIRECT))
        return;
    rememberFrame(hash);
}

/// MeshCore carries SNR as a signed byte in quarter dB; out-of-range readings saturate instead of wrapping.
static uint8_t snrQuarterDbByte(float snr)
{
    const float x4 = snr * 4;
    return (uint8_t)(int8_t)(x4 > 127.0f ? 127.0f : (x4 < -128.0f ? -128.0f : x4));
}

void MeshCoreRepeater::handleTrace(const uint8_t *raw, size_t len, const FrameInfo &info, float snr, uint32_t airtimeMs)
{
    // Mesh::onRecvPacket, TRACE: payload = tag(4) auth(4) flags(1) then the hashes to visit; the path field holds
    // one SNR byte (x4) per hop already taken, so path_len indexes the hash list. flags&3 is the hash size exponent.
    constexpr size_t traceHeadLen = 4 + 4 + 1;
    if (!hasIdentityKey || info.path_hash_size != 1 || info.path_hash_count >= MC_PATH_COUNT_MASK ||
        info.payload_len < traceHeadLen) // a full path has no room for our SNR: one more would spill into the size bits
        return;

    const uint8_t *payload = &raw[info.header_len];
    const size_t hashSize = (size_t)1 << (payload[8] & 0x03);
    const size_t offset = (size_t)info.path_hash_count * hashSize;
    if (traceHeadLen + offset + hashSize > info.payload_len) // end of the list: we are the destination, nothing to forward
        return;
    if (!isPathHopForUs(&payload[traceHeadLen + offset], hashSize))
        return;
    // Our own trace back at us, the last on its list: it is home, and nobody waits for one more copy.
    if (ownTraceSent && memcmp(payload, ownTraceTag, sizeof(ownTraceTag)) == 0 &&
        traceHeadLen + offset + 2 * hashSize > info.payload_len)
        return;
    // A TRACE whose hash list names us more than TRACE_MAX_VISITS times is not forwarded (ZephCore 1.19.0): a crafted
    // list would otherwise bounce between two repeaters for its whole length.
    const size_t listLen = info.payload_len - traceHeadLen;
    size_t visits = 0;
    for (size_t k = 0; k + hashSize <= listLen; k += hashSize) {
        if (isPathHopForUs(&payload[traceHeadLen + k], hashSize) && ++visits > TRACE_MAX_VISITS)
            return;
    }
    if (len + 1 > MAX_FRAME_LEN)
        return;

    const uint32_t hash = hashFrame(raw, len, info);
    if (wasRecentlySeen(hash)) {
        rxDup++;
        return;
    }
    if (!canRelay())
        return;
    rxDirectForUs++;

    // Copy the frame with one more path byte: our receive SNR (not our hash) after the SNRs already collected.
    const size_t pathLenAt = info.header_len - info.path_hash_count - 1;
    const size_t snrAt = info.header_len;
    uint8_t forwarded[MAX_FRAME_LEN];
    memcpy(forwarded, raw, snrAt);
    forwarded[pathLenAt] = raw[pathLenAt] + 1;
    forwarded[snrAt] = snrQuarterDbByte(snr);
    memcpy(&forwarded[snrAt + 1], &raw[snrAt], len - snrAt);

    if (!queueRelay(forwarded, len + 1, hash, airtimeMs, forwardDelayMs(), PRIORITY_DIRECT))
        return;
    rememberFrame(hash);
}

void MeshCoreRepeater::handleMultipartAck(const uint8_t *raw, size_t len, const FrameInfo &info, uint32_t airtimeMs)
{
    // Mesh::forwardMultipartDirect: only a multipart ACK (type in the low nibble, packets still to come in the high
    // one) is forwarded, as a plain direct ACK with us removed from the path, delayed to follow the rest of the sequence.
    const uint8_t *payload = &raw[info.header_len];
    if (info.payload_len < 5 || (payload[0] & 0x0F) != MC_PAYLOAD_TYPE_ACK)
        return;
    const uint8_t remaining = payload[0] >> 4;

    FrameInfo ackInfo = info;
    ackInfo.header_len++; // dedupe on the ACK body, not on the sequence counter
    const uint32_t hash = hashFrame(raw, len, ackInfo);
    if (wasRecentlySeen(hash)) {
        rxDup++;
        return;
    }
    if (!canRelay())
        return;
    rxDirectForUs++;

    const size_t hashSize = info.path_hash_size;
    const size_t pathBytes = (size_t)info.path_hash_count * hashSize;
    const size_t bodyLen = (size_t)info.payload_len - 1;
    uint8_t forwarded[MAX_FRAME_LEN];
    size_t i = 0;
    forwarded[i++] = (MC_PAYLOAD_TYPE_ACK << 2) | MC_ROUTE_DIRECT;
    forwarded[i++] = (uint8_t)(((hashSize - 1) << MC_PATH_SIZE_SHIFT) | (info.path_hash_count - 1));
    memcpy(&forwarded[i], &raw[info.header_len - pathBytes + hashSize], pathBytes - hashSize); // drop the first hop: us
    i += pathBytes - hashSize;
    memcpy(&forwarded[i], &payload[1], bodyLen);
    i += bodyLen;

    if (!queueRelay(forwarded, i, hash, airtimeMs, forwardDelayMs() + ((uint32_t)remaining + 1) * 300, PRIORITY_DIRECT))
        return;
    rememberFrame(hash);
}

void MeshCoreRepeater::handleControl(const uint8_t *raw, size_t len, const FrameInfo &info, float snr, uint32_t airtimeMs)
{
    // NODE_DISCOVER_REQ (simple_repeater onControlDataRecv): type 0x8_, filter, 4-byte tag, optional 'since'.
    const uint8_t *req = &raw[info.header_len];
    if (!hasIdentityKey || info.payload_len < 6 || (req[0] & 0xF0) != MC_CTL_DISCOVER_REQ)
        return;
    uint32_t since = 0;
    if (info.payload_len >= 10)
        memcpy(&since, &req[6], 4);
    if (since != 0) // we keep no 'modified since' timestamp: answer only the plain "who is there"
        return;
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE)
        return;

    // The filter is a bitmask of node types and every answer carries one key with one type, so we answer with the
    // identity announced as the type asked for: the alias for a repeater request, the main key for our own type. A
    // request covering both gets two answers with the same tag.
    const bool wantAlias = usesAlias() && (req[1] & (1 << ADV_TYPE_REPEATER)) != 0;
    const bool wantMain = (req[1] & (1 << nodeType)) != 0;
    if (!wantAlias && !wantMain)
        return;

    const uint32_t now = Time::getMillis();
    if (!Throttle::isWithinTimespanMs(discoverWindowStartMs, DISCOVER_WINDOW_MS)) {
        discoverWindowStartMs = now;
        discoverRepliesInWindow = 0;
    }

    // The alias goes first: it is the identity that names us in a path.
    const bool prefixOnly = (req[0] & 0x01) != 0;
    if (wantAlias)
        queueDiscoverReply(aliasPub, ADV_TYPE_REPEATER, prefixOnly, snr, &req[2], airtimeMs);
    if (wantMain)
        queueDiscoverReply(identityPub, nodeType, prefixOnly, snr, &req[2], airtimeMs);
}

bool MeshCoreRepeater::queueDiscoverReply(const uint8_t pub[32], uint8_t type, bool prefixOnly, float snr, const uint8_t tag[4],
                                          uint32_t airtimeMs)
{
    if (discoverRepliesInWindow >= DISCOVER_MAX_REPLIES)
        return false;

    // NODE_DISCOVER_RESP: type|our node type, request SNR x4, the request tag, then our key (8-byte prefix if asked).
    const size_t keyLen = prefixOnly ? 8 : MC_PUB_KEY_SIZE;
    uint8_t frame[2 + 6 + MC_PUB_KEY_SIZE];
    frame[0] = (MC_PAYLOAD_TYPE_CONTROL << 2) | MC_ROUTE_DIRECT;
    frame[1] = 0x00; // zero hop
    frame[2] = MC_CTL_DISCOVER_RESP | type;
    frame[3] = snrQuarterDbByte(snr);
    memcpy(&frame[4], tag, 4);
    memcpy(&frame[8], pub, keyLen);

    // Several repeaters answer the same request: MeshCore widens its random delay x4 to spread them out (ZephCore keeps
    // this spread, not the slot draw). The request's airtime stands in for the answer's: both are short zero-hop frames.
    const uint32_t delayMs = 4 * (uint32_t)random(0, (long)(5 * airtimeMs / 2) + 1);
    if (!queueOwnFrame(frame, 8 + keyLen, delayMs))
        return false;
    LOG_INFO("MeshCore discover reply queued");
    discoverRepliesInWindow++;
    discoverReplies++;
    return true;
}
#endif

uint32_t MeshCoreRepeater::hashFrame(const uint8_t *raw, size_t len, const FrameInfo &info)
{
    // FNV-1a over payload_type + payload ONLY. MeshCore appends a hop hash to the path at every
    // forward (Mesh.cpp::routeRecvPacket), so a full-frame hash would make every path variant of
    // the same packet look new and the relay would re-broadcast each of them. Keying on the
    // payload dedupes variants, like MeshCore's own Packet::calculatePacketHash.
    uint32_t hash = 2166136261u;
    hash = (hash ^ info.payload_type) * 16777619u;
    if (info.payload_type == MC_PAYLOAD_TYPE_TRACE) {
        // A TRACE grows its path with SNRs at every hop and may pass the same node again on the way back
        // (Packet::calculatePacketHash), so the path length is part of its identity.
        const size_t pathLenAt = info.header_len - (size_t)info.path_hash_count * info.path_hash_size - 1;
        hash = (hash ^ raw[pathLenAt]) * 16777619u;
    }
    for (size_t i = info.header_len; i < len; i++) {
        hash = (hash ^ raw[i]) * 16777619u;
    }
    return hash ? hash : 1; // 0 marks an empty dedupe slot
}

bool MeshCoreRepeater::wasRecentlySeen(uint32_t hash) const
{
    return dedup.contains(hash);
}

void MeshCoreRepeater::rememberFrame(uint32_t hash)
{
    dedup.remember(hash);
}

const char *MeshCoreRepeater::floodDepthVerdict(const FrameInfo &info) const
{
    if (info.path_hash_count >= floodMax)
        return "general";
    if (info.route_type == MC_ROUTE_FLOOD && info.path_hash_count >= floodMaxUnscoped)
        return "unscoped";
    if (info.payload_type == MC_PAYLOAD_TYPE_ADVERT && info.path_hash_count >= floodMaxAdvert)
        return "advert";
    return nullptr;
}

bool MeshCoreRepeater::isFloodForwardable(const FrameInfo &info)
{
    switch (info.payload_type) {
    case MC_PAYLOAD_TYPE_ACK:
        return info.payload_len >= 4; // ack crc
    case MC_PAYLOAD_TYPE_REQ:
    case MC_PAYLOAD_TYPE_RESPONSE:
    case MC_PAYLOAD_TYPE_TXT_MSG:
    case MC_PAYLOAD_TYPE_PATH:
        return info.payload_len > 2 + 2; // dest + src hash, then more than the 2-byte MAC
    case MC_PAYLOAD_TYPE_ANON_REQ:
        return info.payload_len > 1 + MC_PUB_KEY_SIZE + 2; // dest hash + sender key, then more than the MAC
    case MC_PAYLOAD_TYPE_GRP_TXT:
    case MC_PAYLOAD_TYPE_GRP_DATA:
        return info.payload_len > 1 + 2; // channel hash, then more than the MAC
    case MC_PAYLOAD_TYPE_ADVERT:
        return info.payload_len >= MC_PUB_KEY_SIZE + 4 + MC_SIGNATURE_SIZE; // key, timestamp, signature
    default:
        return false;
    }
}

bool MeshCoreRepeater::canRelay() const
{
    if (relayMode == MeshCoreConfig::RELAY_OFF)
        return false;
    if (relayMode == MeshCoreConfig::RELAY_ON)
        return true;
    // Same rebroadcast policy as Meshtastic's own relay (FloodingRouter::isRebroadcaster): a mute
    // node or a node with rebroadcast disabled relays nothing, MeshCore floods included.
    return config.device.role != meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE &&
           config.device.rebroadcast_mode != meshtastic_Config_DeviceConfig_RebroadcastMode_NONE;
}

int MeshCoreRepeater::claimSlot(uint8_t priority)
{
    for (size_t i = 0; i < QUEUE_SIZE; i++) {
        if (queue[i].len == 0)
            return (int)i;
    }

    // Full: the worst queued flood gives way to a better frame (ZephCore: "if the new one is more urgent, expel the
    // worst"). Among equals the one due last goes. Routed traffic and our own frames are never evicted.
    int victim = -1;
    for (size_t i = 0; i < QUEUE_SIZE; i++) {
        const QueuedFrame &f = queue[i];
        if (f.own || f.priority <= priority)
            continue;
        if (victim < 0 || f.priority > queue[victim].priority ||
            (f.priority == queue[victim].priority && (int32_t)(f.deadlineMs - queue[victim].deadlineMs) > 0))
            victim = (int)i;
    }
    if (victim < 0)
        return -1;

    discardUnsent(victim);
    return victim;
}

bool MeshCoreRepeater::queueRelay(const uint8_t *raw, size_t len, uint32_t hash32, uint32_t airtimeMs, uint32_t delayMs,
                                  uint8_t priority, bool needsVerify)
{
    if (len == 0 || len > MAX_FRAME_LEN)
        return false;
    const int slot = claimSlot(priority);
    if (slot < 0) {
        LOG_DEBUG("MeshCore relay queue full, drop");
        txDropped++;
        return false;
    }

    QueuedFrame &f = queue[slot];
    memcpy(f.data, raw, len);
    f.len = (uint8_t)len; // MAX_FRAME_LEN is 255
    f.own = false;
    f.needsVerify = needsVerify;
    f.priority = priority;
    f.hash32 = hash32;
    f.lbtSinceMs = 0;
    f.airtimeMs = airtimeMs;
    f.firstSeenMs = Time::getMillis();
    f.deadlineMs = f.firstSeenMs + delayMs;
    LOG_DEBUG("MeshCore relay queued: len=%u delay=%ums prio=%u", (unsigned)len, (unsigned)delayMs, (unsigned)priority);
    return true;
}

void MeshCoreRepeater::release(int index)
{
    queue[index].len = 0;
    if (selected == index)
        selected = -1;
}

void MeshCoreRepeater::discardUnsent(int index)
{
    // It was remembered when queued, but never forwarded: a later copy must be eligible again.
    dedup.forget(queue[index].hash32);
    release(index);
    txDropped++;
}

uint32_t MeshCoreRepeater::relayLifetimeMs(const QueuedFrame &f) const
{
    const uint32_t ceilingMs = (uint32_t)channel.getCeilingSecs() * 1000U;
    if (f.lbtSinceMs == 0 || ceilingMs == 0)
        return DUPE_WINDOW_MS;
    const uint32_t forcedSendByMs = (f.lbtSinceMs - f.firstSeenMs) + ceilingMs + CEILING_SEND_GRACE_MS;
    return forcedSendByMs > DUPE_WINDOW_MS ? forcedSendByMs : DUPE_WINDOW_MS;
}

void MeshCoreRepeater::expireStale()
{
    for (size_t i = 0; i < QUEUE_SIZE; i++) {
        const QueuedFrame &f = queue[i];
        if (f.len == 0)
            continue;
        if (!f.own) {
            if (!Throttle::isWithinTimespanMs(f.firstSeenMs, relayLifetimeMs(f)))
                discardUnsent((int)i);
            continue;
        }
        // Counted from the due time, which an own frame may set well after it was queued. It stays remembered in the dedup
        // table: a neighbour re-flooding our own advert must still not be relayed by us.
        if (!Throttle::isWithinTimespanMs(f.firstSeenMs, (f.deadlineMs - f.firstSeenMs) + OWN_EXPIRY_MS)) {
            release((int)i);
            txDropped++;
        }
    }
}

bool MeshCoreRepeater::hasPendingFrame() const
{
    for (const QueuedFrame &f : queue) {
        if (f.len != 0)
            return true;
    }
    return false;
}

bool MeshCoreRepeater::hasPendingOwnFrame() const
{
    for (const QueuedFrame &f : queue) {
        if (f.len != 0 && f.own)
            return true;
    }
    return false;
}

void MeshCoreRepeater::markRelayed()
{
    txRelayed++;
}

void MeshCoreRepeater::notePendingRefused(uint32_t nowMs)
{
    const int pick = selectedIndex();
    if (pick >= 0 && queue[pick].lbtSinceMs == 0)
        queue[pick].lbtSinceMs = nowMs ? nowMs : 1; // 0 means never refused
}

uint32_t MeshCoreRepeater::pendingLbtSinceMs() const
{
    const int pick = selectedIndex();
    return pick >= 0 ? queue[pick].lbtSinceMs : 0;
}

float MeshCoreRepeater::contentionEstimate()
{
    contention.tick(Time::getMillis());
    return contention.isWarmedUp() ? contention.getContentionEstimate() : -1.0f;
}

uint32_t MeshCoreRepeater::lbtWindowSlots()
{
    return MeshCoreLbtBackoff::windowSlots(contentionEstimate());
}

uint32_t MeshCoreRepeater::retryDelayMs()
{
    const uint32_t slot = getLbtSlotMs();
    return MeshCoreLbtBackoff::delayMs(slot * lbtWindowSlots(), slot, (uint32_t)random(0, 0x7FFFFFFF));
}

uint32_t MeshCoreRepeater::forwardDelayMs()
{
    // A forward is released by the reception that carried it, together with every node that heard it end: the same draw
    // as a retry after a busy channel, counted from that end. At least 1 ms, so the relay always schedules a wake.
    const uint32_t d = retryDelayMs();
    const uint32_t lag = channel.msSinceRxEnd(Time::getMillis());
    return d > lag ? d - lag : 1;
}

int MeshCoreRepeater::pickNext() const
{
    int best = -1;
    bool bestDue = false;
    for (size_t i = 0; i < QUEUE_SIZE; i++) {
        const QueuedFrame &f = queue[i];
        if (f.len == 0)
            continue;
        const bool due = Throttle::deadlinePassed(f.deadlineMs);
        bool better;
        if (best < 0)
            better = true;
        else if (due != bestDue)
            better = due; // a due frame beats one that is not
        else if (due && f.priority != queue[best].priority)
            better = f.priority < queue[best].priority;
        else
            better = (int32_t)(f.deadlineMs - queue[best].deadlineMs) < 0;
        if (better) {
            best = (int)i;
            bestDue = due;
        }
    }
    return best;
}

bool MeshCoreRepeater::isRelayDue() const
{
    for (const QueuedFrame &f : queue) {
        if (f.len != 0 && Throttle::deadlinePassed(f.deadlineMs))
            return true;
    }
    return false;
}

uint32_t MeshCoreRepeater::relayDueInMs() const
{
    const uint32_t now = Time::getMillis();
    bool any = false;
    uint32_t soonest = 0;
    for (const QueuedFrame &f : queue) {
        if (f.len == 0)
            continue;
        const uint32_t wait = Throttle::deadlinePassed(f.deadlineMs) ? 0 : f.deadlineMs - now;
        if (!any || wait < soonest)
            soonest = wait;
        any = true;
    }
    return any ? soonest : 0;
}

size_t MeshCoreRepeater::takePendingFrame(uint8_t *buf, size_t bufLen)
{
    bool droppedOne = false;
    for (int pick = pickNext(); pick >= 0; pick = pickNext()) {
        QueuedFrame &f = queue[pick];
        // pickNext() also returns the soonest frame that is not due yet. Once a bad advert has been dropped the
        // caller was woken for that frame, not for this one: taking it now would skip its relay delay.
        if (droppedOne && !Throttle::deadlinePassed(f.deadlineMs))
            return 0;
        if (f.needsVerify) {
            FrameInfo info;
            if (!parse(f.data, f.len, &info) || !advertSignatureValid(&f.data[info.header_len], info.payload_len)) {
                LOG_DEBUG("MeshCore: advert with a bad signature, drop");
                release(pick);
                rxDropped++;
                droppedOne = true;
                continue;
            }
            f.needsVerify = false;
        }
        if (bufLen < f.len)
            return 0;
        memcpy(buf, f.data, f.len);
        selected = pick;
        selectedHash = f.hash32;
        return f.len;
    }
    return 0;
}

int MeshCoreRepeater::selectedIndex() const
{
    if (selectedHash == 0)
        return pickNext(); // nothing taken: the frame that would be taken next
    if (selected >= 0 && queue[selected].len != 0 && queue[selected].hash32 == selectedHash)
        return selected;
    for (size_t i = 0; i < QUEUE_SIZE; i++) {
        if (queue[i].len != 0 && queue[i].hash32 == selectedHash)
            return (int)i;
    }
    return -1;
}

bool MeshCoreRepeater::pendingIsOwn() const
{
    const int pick = selectedIndex();
    return pick >= 0 && queue[pick].own;
}

void MeshCoreRepeater::dropPendingFrame()
{
    const int pick = selectedIndex();
    selected = -1;
    selectedHash = 0;
    if (pick >= 0)
        discardUnsent(pick);
}

void MeshCoreRepeater::clearPendingFrame()
{
    const int pick = selectedIndex();
    selected = -1;
    selectedHash = 0;
    if (pick >= 0)
        release(pick);
}

bool MeshCoreRepeater::setIdentitySeed(const uint8_t seed[32])
{
    uint8_t pub[MC_PUB_KEY_SIZE];
    Ed25519::derivePublicKey(pub, seed);
    // 0x00 and 0xFF are reserved 1-byte path hashes: MeshCore will not use such a key (Identity::validatePrivateKey).
    if (pub[0] == 0x00 || pub[0] == 0xFF)
        return false;
    memcpy(identitySeed, seed, sizeof(identitySeed));
    memcpy(identityPub, pub, sizeof(identityPub));
    hasIdentityKey = true;
    deriveAliasIdentity();
    return true;
}

void MeshCoreRepeater::deriveAliasIdentity()
{
    // SHA256(domain || seed || attempt): deterministic, so the alias survives reboots with the chat key and needs no
    // file of its own. The attempt counter only moves on the ~1/128 chance that MeshCore rejects the derived public key.
    for (uint8_t attempt = 0; attempt < 8; attempt++) {
        SHA256 sha;
        sha.reset();
        sha.update(MC_ALIAS_DOMAIN, sizeof(MC_ALIAS_DOMAIN) - 1);
        sha.update(identitySeed, sizeof(identitySeed));
        sha.update(&attempt, 1);
        sha.finalize(aliasSeed, sizeof(aliasSeed));
        Ed25519::derivePublicKey(aliasPub, aliasSeed);
        if (aliasPub[0] != 0x00 && aliasPub[0] != 0xFF) {
            hasAliasKey = true;
            return;
        }
    }
    // Every attempt was rejected: wipe the last derived seed and key so nothing reads them as an alias.
    memset(aliasSeed, 0, sizeof(aliasSeed));
    memset(aliasPub, 0, sizeof(aliasPub));
    hasAliasKey = false;
}

bool MeshCoreRepeater::isOwnIdentity(const uint8_t *pub, size_t len) const
{
    if (!hasIdentityKey || len == 0 || len > MC_PUB_KEY_SIZE)
        return false;
    return memcmp(pub, identityPub, len) == 0 || (hasAliasKey && memcmp(pub, aliasPub, len) == 0);
}

bool MeshCoreRepeater::pathHasSelf(const uint8_t *raw, const FrameInfo &info) const
{
    const size_t hashSize = info.path_hash_size;
    const size_t pathStart = info.header_len - (size_t)info.path_hash_count * hashSize;
    for (size_t n = 0; n < info.path_hash_count; n++) {
        if (isPathHopForUs(&raw[pathStart + n * hashSize], hashSize))
            return true;
    }
    return false;
}

bool MeshCoreRepeater::isPathHopForUs(const uint8_t *hash, size_t len) const
{
    if (!hasIdentityKey || len == 0 || len > MC_PUB_KEY_SIZE)
        return false;
    // The chat contact a peer holds names us by the main key, the repeater one by the alias: accept both prefixes, but
    // only while the alias is announced, so a disabled alias cannot claim somebody else's 1-byte hop.
    if (memcmp(hash, identityPub, len) == 0)
        return true;
    return usesAlias() && memcmp(hash, aliasPub, len) == 0;
}

size_t MeshCoreRepeater::buildAdvert(uint8_t *out, size_t outLen, const char *name, uint32_t timestamp, bool flood,
                                     bool asRepeater)
{
    if (!hasIdentityKey || (asRepeater && !hasAliasKey))
        return 0;

    // A repeater advert speaks for the relay alias; the main identity keeps announcing whatever type it is given.
    const uint8_t *pub = asRepeater ? aliasPub : identityPub;
    const uint8_t *seed = asRepeater ? aliasSeed : identitySeed;
    const uint8_t type = asRepeater ? ADV_TYPE_REPEATER : nodeType;

    // App data: type byte (our node type, with the name flag when there is a name), then the UTF-8 name.
    uint8_t appData[MAX_ADVERT_DATA_SIZE];
    size_t appLen = 1;
    appData[0] = type;
    if (name && name[0] != 0) {
        size_t nameLen = strlen(name);
        if (nameLen > MAX_ADVERT_DATA_SIZE - 1)
            nameLen = MAX_ADVERT_DATA_SIZE - 1;
        // Never cut a multi-byte character in half: back off to a UTF-8 lead byte.
        while (nameLen > 0 && nameLen < strlen(name) && ((uint8_t)name[nameLen] & 0xC0) == 0x80)
            nameLen--;
        appData[0] |= MC_ADV_NAME_MASK;
        memcpy(&appData[appLen], name, nameLen);
        appLen += nameLen;
    }

    const RegionEntry *defRegion = flood ? regionMap.getDefaultRegion() : nullptr;
    MeshCoreTransportKey defKey;
    const bool scoped = (defRegion && regionMap.getTransportKeysFor(*defRegion, &defKey, 1) > 0);
    const size_t prefixLen = scoped ? 6 : 2;
    const size_t total = prefixLen + MC_PUB_KEY_SIZE + 4 + MC_SIGNATURE_SIZE + appLen;
    if (outLen < total)
        return 0;

    // Header: payload type ADVERT, version 0. Flood (scoped or unscoped), or zero-hop (route DIRECT).
    uint8_t routeType = MC_ROUTE_DIRECT;
    if (flood)
        routeType = scoped ? MC_ROUTE_TRANSPORT_FLOOD : MC_ROUTE_FLOOD;

    out[0] = (MC_PAYLOAD_TYPE_ADVERT << 2) | routeType;
    size_t i = 1;
    if (scoped) {
        out[i++] = 0; // Transport code 0 (filled below)
        out[i++] = 0;
        out[i++] = 0; // Transport code 1
        out[i++] = 0;
    }
    out[i++] = flood ? ownFloodPathLenByte() : 0x00;

    const size_t payloadStart = i;
    memcpy(&out[i], pub, MC_PUB_KEY_SIZE);
    i += MC_PUB_KEY_SIZE;
    memcpy(&out[i], &timestamp, 4); // little-endian, as MeshCore writes it
    i += 4;
    uint8_t *signature = &out[i];
    i += MC_SIGNATURE_SIZE;
    memcpy(&out[i], appData, appLen);

    // Signed message: pub || timestamp || app_data, the same bytes MeshCore verifies.
    uint8_t message[MC_PUB_KEY_SIZE + 4 + MAX_ADVERT_DATA_SIZE];
    size_t msgLen = 0;
    memcpy(&message[msgLen], pub, MC_PUB_KEY_SIZE);
    msgLen += MC_PUB_KEY_SIZE;
    memcpy(&message[msgLen], &timestamp, 4);
    msgLen += 4;
    memcpy(&message[msgLen], appData, appLen);
    msgLen += appLen;
    Ed25519::sign(signature, seed, pub, message, msgLen);

    if (scoped) {
        const size_t payloadLen = MC_PUB_KEY_SIZE + 4 + MC_SIGNATURE_SIZE + appLen;
        uint16_t code = defKey.calcTransportCode(MC_PAYLOAD_TYPE_ADVERT, &out[payloadStart], payloadLen);
        out[1] = (uint8_t)code;
        out[2] = (uint8_t)(code >> 8);
    }

    return total;
}

bool MeshCoreRepeater::queueOwnFrame(const uint8_t *raw, size_t len, uint32_t delayMs)
{
    if (len == 0 || len > MAX_FRAME_LEN)
        return false;

    FrameInfo info;
    if (!parse(raw, len, &info))
        return false;
    const uint32_t hash = hashFrame(raw, len, info);

    const int slot = claimSlot(PRIORITY_OWN);
    if (slot < 0)
        return false;

    QueuedFrame &f = queue[slot];
    memcpy(f.data, raw, len);
    f.len = (uint8_t)len;
    f.own = true;
    f.needsVerify = false;
    f.priority = PRIORITY_OWN;
    f.hash32 = hash;
    f.lbtSinceMs = 0;
    f.airtimeMs = 0;
    f.firstSeenMs = Time::getMillis();
    f.deadlineMs = f.firstSeenMs + delayMs;
    rememberFrame(hash); // a neighbour re-flooding our own ADVERT must not make us relay it again
    if (info.payload_type == MC_PAYLOAD_TYPE_TRACE && info.payload_len >= sizeof(ownTraceTag)) {
        memcpy(ownTraceTag, &raw[info.header_len], sizeof(ownTraceTag));
        ownTraceSent = true;
    }
    return true;
}

bool MeshCoreRepeater::startDiscover(uint32_t windowMs, uint8_t filterMask)
{
    if (discoverActive || windowMs == 0)
        return false;

    // NODE_DISCOVER_REQ (simple_repeater sendNodeDiscoverReq): type, type filter, random tag, then 'since'. The low
    // bit of the type byte stays 0, so we ask for the full 32-byte key rather than its 8-byte prefix.
    uint8_t frame[2 + 6 + 4];
    frame[0] = (MC_PAYLOAD_TYPE_CONTROL << 2) | MC_ROUTE_DIRECT;
    frame[1] = 0x00; // zero hop: only direct neighbours hear it and answer
    frame[2] = MC_CTL_DISCOVER_REQ;
    frame[3] = filterMask;
    const uint32_t tag = (uint32_t)random() ^ ((uint32_t)random() << 16);
    memcpy(&frame[4], &tag, 4);
    const uint32_t since = 0; // we have no 'modified since' to offer; 0 asks "who is there"
    memcpy(&frame[8], &since, 4);

    if (!queueOwnFrame(frame, sizeof(frame), 0))
        return false;

    discoverActive = true;
    discoverActiveTag = tag;
    discoverUntilMs = Time::getMillis() + windowMs;
    discoverCount = 0;
    LOG_INFO("MeshCore discover scan started (%lums, filter 0x%02X)", (unsigned long)windowMs, (unsigned)filterMask);
    return true;
}

size_t MeshCoreRepeater::finishDiscover(DiscoveredPeer *out, size_t max)
{
    size_t copied = 0;
    if (out) {
        for (size_t i = 0; i < discoverCount && copied < max; i++)
            out[copied++] = discoverTable[i];
    }
    discoverActive = false;
    discoverActiveTag = 0;
    discoverUntilMs = 0;
    discoverCount = 0;
    return copied;
}

void MeshCoreRepeater::handleDiscoverResponse(const uint8_t *raw, const FrameInfo &info, float snr)
{
    if (!discoverActive || Throttle::deadlinePassed(discoverUntilMs)) {
        if (discoverActive) { // the window ran out with nobody closing the scan: end it here
            discoverActive = false;
            discoverActiveTag = 0;
        }
        return;
    }

    // NODE_DISCOVER_RESP: type|node type, the request SNR x4, the request tag, then the responder key.
    const uint8_t *resp = &raw[info.header_len];
    if (info.payload_len < 6 || (resp[0] & 0xF0) != MC_CTL_DISCOVER_RESP)
        return;
    uint32_t tag = 0;
    memcpy(&tag, &resp[2], 4);
    if (tag != discoverActiveTag)
        return;

    const size_t keyLen = (size_t)info.payload_len - 6;
    if (keyLen < MC_PUB_KEY_SIZE)
        return; // a prefix is not enough to know who answered; MeshCore's own initiator drops those too

    uint8_t pub[MC_PUB_KEY_SIZE];
    memcpy(pub, &resp[6], MC_PUB_KEY_SIZE);
    if ((hasIdentityKey && memcmp(pub, identityPub, MC_PUB_KEY_SIZE) == 0) ||
        (hasAliasKey && memcmp(pub, aliasPub, MC_PUB_KEY_SIZE) == 0))
        return; // our own answer heard back

    DiscoveredPeer *slot = nullptr;
    for (size_t i = 0; i < discoverCount; i++) {
        if (memcmp(discoverTable[i].pub, pub, MC_PUB_KEY_SIZE) == 0) {
            slot = &discoverTable[i]; // same peer answering again: refresh in place
            break;
        }
    }
    if (!slot) {
        if (discoverCount >= DISCOVER_RESULTS_MAX)
            return;
        slot = &discoverTable[discoverCount++];
        memcpy(slot->pub, pub, MC_PUB_KEY_SIZE);
    }
    slot->type = resp[0] & 0x0F;
    slot->snrX4 = (int8_t)resp[1];
    slot->rxSnr = snr;
    slot->atMs = Time::getMillis();
}

#if MESHTASTIC_ENABLE_MESHCORE_NEIGHBORS
void MeshCoreRepeater::noteDirectAdvert(const uint8_t *raw, const FrameInfo &info, float snr)
{
    constexpr size_t appDataAt = MC_PUB_KEY_SIZE + 4 + MC_SIGNATURE_SIZE;
    if (info.payload_len <= appDataAt)
        return;
    const uint8_t *payload = &raw[info.header_len];
    if (isOwnIdentity(payload, MC_PUB_KEY_SIZE))
        return;

    PendingAdvert *target = nullptr;
    for (PendingAdvert &p : pendingAdverts) {
        if (p.len != 0 && memcmp(p.payload, payload, MC_PUB_KEY_SIZE) == 0) {
            target = &p; // same sender again: the newest copy replaces the waiting one
            break;
        }
        if (p.len == 0 && !target)
            target = &p;
    }
    if (!target)
        return; // all four busy: the sender advertises again within hours
    size_t n = info.payload_len;
    if (n > NEIGHBOR_PAYLOAD_MAX)
        n = NEIGHBOR_PAYLOAD_MAX;
    memcpy(target->payload, payload, n);
    target->len = (uint8_t)n;
    target->snr = snr;
    target->atMs = Time::getMillis();
}

void MeshCoreRepeater::serviceNeighbors()
{
    if (hasPendingFrame())
        return;
    for (PendingAdvert &p : pendingAdverts) {
        if (p.len == 0)
            continue;
        const PendingAdvert adv = p;
        p.len = 0;
        if (Throttle::isWithinTimespanMs(adv.atMs, NEIGHBOR_PENDING_TTL_MS) && advertSignatureValid(adv.payload, adv.len))
            storeNeighbor(adv);
        return; // one signature check per tick
    }
}

void MeshCoreRepeater::storeNeighbor(const PendingAdvert &adv)
{
    // App data: flags (type in the low nibble, 0x10 position, 0x20/0x40 reserved features, 0x80 name), then those fields.
    constexpr size_t appDataAt = MC_PUB_KEY_SIZE + 4 + MC_SIGNATURE_SIZE;
    const uint8_t flags = adv.payload[appDataAt];
    size_t at = appDataAt + 1;
    if (flags & 0x10)
        at += 8;
    if (flags & 0x20)
        at += 2;
    if (flags & 0x40)
        at += 2;

    char name[MeshCoreNode::NAME_LEN] = {};
    if ((flags & 0x80) && at < adv.len) {
        size_t nameLen = adv.len - at;
        if (nameLen > sizeof(name) - 1)
            nameLen = sizeof(name) - 1;
        memcpy(name, &adv.payload[at], nameLen);
        sanitizeUtf8(name, sizeof(name));
    }

    // Dated from when the advert arrived, not from when its signature was checked.
    const uint32_t waitedSecs = (Time::getMillis() - adv.atMs) / 1000;
    const uint32_t uptime = Time::getUptimeSecs();
    MeshCoreHeard how;
    how.snr = adv.snr;
    how.hops = 0;
    how.type = flags & 0x0F;
    how.uptimeSecs = uptime > waitedSecs ? uptime - waitedSecs : 0;
    neighbors.learn(adv.payload, name, how);
}

size_t MeshCoreRepeater::copyNeighbors(NeighborView *out, size_t max) const
{
    const MeshCoreRepeaterName *newest[NEIGHBOR_MAX];
    const size_t heard = neighbors.newestFirst(newest, NEIGHBOR_MAX);
    const uint32_t uptime = Time::getUptimeSecs();
    size_t count = 0;
    for (size_t i = 0; i < heard && count < max; i++) {
        if (nodeIgnored(newest[i]->nodeNum))
            continue;
        out[count++] = {newest[i], newest[i]->ageSecs(uptime)};
    }
    return count;
}
#else
void MeshCoreRepeater::serviceNeighbors() {}
size_t MeshCoreRepeater::copyNeighbors(NeighborView *, size_t) const
{
    return 0;
}
#endif

#endif // MESHTASTIC_ENABLE_MESHCORE_SNIFFER
