// SPDX-License-Identifier: AGPL-3.0-only
//
// Delivery of what we send: direct messages waiting for their ACK, channel texts waiting for a repeater to echo
// them, and how each outcome is reported back to the client.

#include "MeshCoreCompanion.h"

#if MESHTASTIC_ENABLE_MESHCORE_COMPANION

#include "Channels.h"
#include "MeshCoreCompanionWire.h"
#include "MeshCoreProtocol.h"
#include "NodeDB.h"
#include "PathReport.h"
#include "PingReport.h"
#include "RadioInterface.h"
#include "Router.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "gps/RTC.h"
#include "mesh-pb-constants.h"
#include "meshUtils.h"
#include <AES.h>
#include <Curve25519.h>
#include <SHA256.h>
#include <SHA512.h>
#include <algorithm>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

void MeshCoreCompanion::queueAck(uint32_t hash, const DirectRoute *route)
{
    uint8_t frame[2 + MeshCoreNode::MAX_PATH_HOPS + ACK_LEN];
    const size_t n = encodeAck(hash, frame, sizeof(frame), route);
    RadioInterface *iface = router ? router->getRadioIface() : nullptr;
    if (n == 0 || !iface || !iface->queueMeshCoreFrame(frame, n, TXT_ACK_DELAY_MS))
        LOG_WARN("MeshCore ACK could not be queued");
}

void MeshCoreCompanion::queuePathReturn(const MeshCoreNode &c, const uint8_t *path, uint8_t pathLenByte, const DirectRoute *route,
                                        uint32_t delayMs)
{
    const uint8_t *secret = secretFor(c);
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t n = secret ? encodePathReturn(secret, c.pub[0], identityPub[0], path, pathLenByte, PATH_EXTRA_NONE, nullptr, 0,
                                               route, frame, sizeof(frame))
                            : 0;
    RadioInterface *iface = router ? router->getRadioIface() : nullptr;
    if (n == 0 || !iface || !iface->queueMeshCoreFrame(frame, n, delayMs))
        LOG_WARN("MeshCore path return could not be queued");
}

void MeshCoreCompanion::reportDelivery(uint32_t fromNum, uint32_t packetId, meshtastic_Routing_Error err, int relayNode,
                                       const MeshCoreFrameProof *proof)
{
    meshtastic_Routing r = meshtastic_Routing_init_default;
    r.which_variant = meshtastic_Routing_error_reason_tag;
    r.error_reason = err;

    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    if (!p)
        return;
    p->from = fromNum;
    p->to = nodeDB->getNodeNum();
    p->id = generatePacketId();
    p->channel = 0;
    p->priority = meshtastic_MeshPacket_Priority_ACK;
    p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p->decoded.portnum = meshtastic_PortNum_ROUTING_APP;
    p->decoded.request_id = packetId;
    p->decoded.payload.size =
        pb_encode_to_bytes(p->decoded.payload.bytes, sizeof(p->decoded.payload.bytes), &meshtastic_Routing_msg, &r);
    // The router drops a packet whose hop_start is missing, so the delivery report carries real hop fields.
    p->decoded.has_bitfield = true;
    p->decoded.bitfield = 0;
    const bool measuredHops = proof && proof->flood;
    const uint8_t hops = measuredHops ? proof->pathHashCount : replyRoute(contactByNodeNum(fromNum)).pathHashCount;
    hopFields(hops, &p->hop_start, &p->hop_limit);
    // The same fields a received packet carries, so clients show the confirming frame's signal as they do any other.
    if (proof) {
        p->rx_snr = proof->snr;
        p->has_rx_rssi = true;
        p->rx_rssi = proof->rssi;
        p->rx_frequency_error = proof->freqErr;
        p->rx_coding_rate = proof->codingRate;
        p->relay_node = proof->lastHop;
    }
    if (relayNode >= 0)
        p->relay_node = (uint8_t)relayNode;
    p->transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    deliverReport(p);
}

void MeshCoreCompanion::deliverReport(meshtastic_MeshPacket *p)
{
    // A report in our own name ("a repeater has it") would be dropped as an echo if it came in as received, so it is
    // delivered locally, as the router delivers its implicit ACKs.
    if (!isFromUs(p))
        router->enqueueReceivedMessage(p);
    else if (router->sendLocal(p) == ERRNO_SHOULD_RELEASE)
        packetPool.release(p);
}

MeshCoreCompanion::PendingAck &MeshCoreCompanion::claimPendingSlot()
{
    const uint32_t now = Time::getMillis();
    PendingAck *slot = &pending[0];
    for (auto &e : pending) {
        const bool older = (uint32_t)(now - e.sentMs) > (uint32_t)(now - slot->sentMs);
        if (e.keepPriority() < slot->keepPriority() || (e.keepPriority() == slot->keepPriority() && older))
            slot = &e;
    }
    if (slot->isAwaited() && !slot->relayed)
        reportDelivery(slot->contactNum, slot->packetId, meshtastic_Routing_Error_MAX_RETRANSMIT);

    *slot = PendingAck();
    return *slot;
}

bool MeshCoreCompanion::trackGroupText(const uint8_t *frame, size_t len, uint32_t packetId, uint8_t channel)
{
    concurrency::RecursiveLockGuard guard(lock);
    MeshCoreRepeater::FrameInfo info;
    if (!frame || !MeshCoreRepeater::parse(frame, len, &info))
        return false;
    const uint32_t hash = MeshCoreRepeater::hashFrame(frame, len, info);
    PendingAck &e = claimPendingSlot();
    e.ackHashes[0] = hash;
    e.frameHash = hash;
    e.queued = true; // the wait for the echo starts once it is on air, see noteOnAir()
    e.packetId = packetId;
    e.contactNum = PSEUDO_NODE_NUM;
    e.sentMs = Time::getMillis();
    e.group = true;
    e.used = true;
#if MESHTASTIC_MESHCORE_PATH_COMMAND
    noteSentText(packetId, hash, nodeDB->getNodeNum(), channel);
#endif
    return true;
}

void MeshCoreCompanion::settleEcho(uint32_t hash)
{
    for (auto &e : pending) {
        if (e.used && e.group && e.ackHashes[0] == hash) {
            e.release();
            groupEchoed++;
            reportDelivery(e.contactNum, e.packetId, meshtastic_Routing_Error_NONE, -1, &frameProof);
            return;
        }
    }
}

bool MeshCoreCompanion::sendDirectText(uint32_t nodeNum, uint32_t packetId, const char *text, uint32_t now, RadioInterface *iface)
{
    concurrency::RecursiveLockGuard guard(lock);
    storeChanges++;
    MeshCoreNode *c = contactByNodeNum(nodeNum);
    if (!c || !iface || now == 0 || !text || !secretFor(*c))
        return false;

    // Queued before a slot is claimed: a message that cannot be sent must not push an older one out.
    PendingAck draft;
    draft.packetId = packetId;
    draft.contactNum = nodeNum;
    draft.used = true;
    // The ACK hashes the text as the peer will read it, so cut it the way encodeDirectText does.
    const size_t cutLen = utf8PrefixLen(text, MAX_TEXT_LEN);
    draft.text.reset(new (std::nothrow) char[cutLen + 1]);
    if (!draft.text)
        return false;
    memcpy(draft.text.get(), text, cutLen);
    draft.text[cutLen] = 0;
    draft.timestamp = nextTxTimestamp(now);
    if (!sendAttempt(draft, iface))
        return false;
    PendingAck &slot = claimPendingSlot();
    slot = std::move(draft);
#if MESHTASTIC_MESHCORE_PATH_COMMAND
    noteSentText(packetId, slot.frameHash, nodeDB->getNodeNum(), HeardPath::DIRECT_CHANNEL);
#endif
    nodes.touch(c);
    nodes.noteDirectMessage(c);
    dmTx++;
    return true;
}

bool MeshCoreCompanion::sendAttempt(PendingAck &e, RadioInterface *iface)
{
    MeshCoreNode *c = contactByNodeNum(e.contactNum);
    const uint8_t *secret = c ? secretFor(*c) : nullptr;
    if (!secret || !iface)
        return false;
    e.direct = MeshCoreDmRetry::goesDirect(e.attempt, c->hasOutPath());
    const DirectRoute route = routeOf(*c);
    const uint8_t flags = TXT_FLAGS_PLAIN | (e.attempt & 3);
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t frameLen = encodeDirectText(secret, c->pub[0], identityPub[0], e.timestamp, flags, e.text.get(), frame,
                                             sizeof(frame), nullptr, e.direct ? &route : nullptr);
    MeshCoreRepeater::FrameInfo info;
    if (frameLen == 0 || !MeshCoreRepeater::parse(frame, frameLen, &info) || !iface->queueMeshCoreFrame(frame, frameLen))
        return false;
    // The last attempt floods from scratch: the route is forgotten, as the MeshCore app resets the path before it.
    if (!e.direct && c->hasOutPath()) {
        c->clearOutPath();
        routeHold.release(c->pub);
        storeChanges++;
    }

    const uint32_t airtimeMs = iface->getPacketTime((uint32_t)frameLen);
    e.ackHashes[e.attempt] = ackHash(e.timestamp, flags, e.text.get(), identityPub);
    e.frameHash = MeshCoreRepeater::hashFrame(frame, frameLen, info);
    e.routeFp = e.direct ? routeFingerprint(*c) : 0;
    e.waitMs = e.direct ? MeshCoreDmRetry::directTimeoutMs(airtimeMs, c->outPathLen) : MeshCoreDmRetry::floodTimeoutMs(airtimeMs);
    e.sentMs = Time::getMillis();
    e.queued = true;
    LOG_DEBUG("MeshCore DM to %s, attempt %u %s, wait %u ms", c->name, (unsigned)e.attempt + 1, e.direct ? "direct" : "flood",
              (unsigned)e.waitMs);
    return true;
}

void MeshCoreCompanion::retryOrGiveUp(PendingAck &e, RadioInterface *iface)
{
    MeshCoreNode *c = contactByNodeNum(e.contactNum);
    if (e.direct && c && e.refusals == 0)
        routeHold.missed(c->pub, e.routeFp);
    if (e.attempt + 1 < MeshCoreDmRetry::MAX_ATTEMPTS && iface && c && secretFor(*c)) {
        const bool wasDirect = e.direct;
#if MESHTASTIC_MESHCORE_PATH_COMMAND
        const uint32_t oldHash = e.frameHash;
#endif
        e.attempt++;
        if (sendAttempt(e, iface)) {
            e.refusals = 0;
#if MESHTASTIC_MESHCORE_PATH_COMMAND
            heardRekey(oldHash, e.frameHash);
#endif
            return;
        }
        // Not sent, so not an attempt: the message stays as its last one left it and this one is offered again soon.
        e.attempt--;
        e.direct = wasDirect;
        if (++e.refusals < MeshCoreDmRetry::MAX_QUEUE_REFUSALS) {
            e.queued = false;
            e.sentMs = Time::getMillis();
            e.waitMs = MeshCoreDmRetry::QUEUE_RETRY_MS;
            return;
        }
    }
    giveUp(e);
}

void MeshCoreCompanion::giveUp(PendingAck &e)
{
    e.givenUp = true;
    e.queued = false;
    e.sentMs = Time::getMillis();
    e.text.reset();
    e.group ? groupTimedOut++ : dmTimedOut++;
    // A relayed message stops here without a failure, as a Meshtastic one does once its relay has ACKed it.
    if (!e.relayed)
        reportDelivery(e.contactNum, e.packetId, meshtastic_Routing_Error_MAX_RETRANSMIT);
}

MeshCoreNode *MeshCoreCompanion::settleAck(uint32_t hash)
{
    for (auto &e : pending) {
        if (!e.used || e.group)
            continue;
        for (uint8_t a = 0; a <= e.attempt && a < MeshCoreDmRetry::MAX_ATTEMPTS; a++) {
            if (e.ackHashes[a] != hash)
                continue;
            e.release();
            dmAcked++;
            reportDelivery(e.contactNum, e.packetId, meshtastic_Routing_Error_NONE, -1, &frameProof);
            MeshCoreNode *c = contactByNodeNum(e.contactNum);
            // A direct text acknowledged over the route still stored: that route delivered.
            if (c && e.direct && c->hasOutPath() && routeFingerprint(*c) == e.routeFp)
                routeHold.delivered(c->pub, e.routeFp, millis());
            return c;
        }
    }
    return nullptr;
}

void MeshCoreCompanion::settleRelay(uint32_t hash, uint8_t relayHop)
{
    for (auto &e : pending) {
        if (e.used && !e.givenUp && !e.group && !e.relayed && e.frameHash == hash) {
            e.relayed = true;
            const MeshCoreNode *c = e.direct ? contactByNodeNum(e.contactNum) : nullptr;
            if (c && c->hasOutPath() && c->outPathHops() > 0)
                relayHop = c->outPath[0]; // a route's first hop is the one that passed it on
            reportDelivery(nodeDB->getNodeNum(), e.packetId, meshtastic_Routing_Error_NONE, relayHop, &frameProof);
            return;
        }
    }
}

void MeshCoreCompanion::learnRoute(MeshCoreNode &c, const PathReturn &pr)
{
    const uint32_t fresh = meshCoreRouteFingerprint(pr.path, pr.pathLenByte, MeshCoreNode::MAX_PATH_HOPS);
    if (c.hasOutPath() && routeHold.holds(c.pub, routeFingerprint(c)) && fresh != routeFingerprint(c)) {
        LOG_DEBUG("MeshCore route to %s kept: it delivered", c.name);
        return;
    }
    if (!c.setOutPath(pr.path, pr.pathLenByte))
        LOG_DEBUG("MeshCore route to %s too long to keep, flooding", c.name);
    storeChanges++;
}

void MeshCoreCompanion::handlePathReturn(const uint8_t *raw, size_t len, const MeshCoreRepeater::FrameInfo &info)
{
    // PATH payload: dest hash (1), source hash (1), MAC (2), ciphertext. Only ours, from a contact we hold a secret for.
    if (!identityReady || info.header_len >= len || info.payload_len < 1 + 1 + 2 + 16)
        return;
    const uint8_t *payload = &raw[info.header_len];
    if (payload[0] != identityPub[0])
        return;

    const uint32_t frameHash = MeshCoreRepeater::hashFrame(raw, len, info);
    if (wasRecentlySeen(frameHash)) {
        rxDup++; // a later flood copy: the first one's route stands, and it has been answered
        return;
    }

    MeshCoreNode *candidates[HASH_CANDIDATES_MAX];
    const uint32_t now = millis();
    const size_t n = macFails.blocked(payload[1], now) ? 0 : nodes.findByPrefix(&payload[1], 1, candidates, HASH_CANDIDATES_MAX);
    bool tried = false;
    for (size_t i = 0; i < n && i < HASH_CANDIDATES_MAX; i++) {
        MeshCoreNode &c = *candidates[i];
        PathReturn pr;
        const uint8_t *secret = c.type == MeshCoreNode::CHAT ? secretFor(c) : nullptr;
        if (!secret)
            continue;
        tried = true;
        if (!decodePathReturn(secret, raw, len, info, &pr))
            continue;
        rememberFrame(frameHash);
        learnRoute(c, pr);
        uint32_t hash = 0;
        if (pr.ackHash(&hash))
            settleAck(hash);
        // Mesh::onRecvPacket: a flooded path return is answered with ours, sent over the route it just brought.
        // Sent over any valid route, longer ones than we would keep included.
        if (isRouteFlood(info)) {
            const DirectRoute back = {pr.pathLenByte, pr.path};
            queuePathReturn(c, pathOf(raw, info), pathLenByteOf(info), &back, RECIPROCAL_PATH_DELAY_MS);
        }
        return;
    }
    if (tried)
        noteUnreadableDatagram(payload[1], frameHash, now);
}

void MeshCoreCompanion::handleAck(const uint8_t *raw, size_t len, const MeshCoreRepeater::FrameInfo &info)
{
    if (info.payload_len < 4 || info.header_len + 4 > len)
        return;
    MeshCoreNode *c = settleAck(readLe32(&raw[info.header_len]));
    // BaseChatMesh::handleReturnPathRetry: we have a route, yet the contact still floods its ACKs, so it may never have
    // got our path; send it again over our route.
    if (c && isRouteFlood(info) && c->hasOutPath()) {
        const DirectRoute route = routeOf(*c);
        queuePathReturn(*c, pathOf(raw, info), pathLenByteOf(info), &route, RETURN_PATH_RETRY_DELAY_MS);
    }
}

void MeshCoreCompanion::acknowledgeText(MeshCoreNode &c, uint32_t hash, const uint8_t *raw,
                                        const MeshCoreRepeater::FrameInfo &info, bool repeated)
{
    if (isRouteFlood(info)) {
        // Tell the sender the route its flood took to here, so it can send directly, with the ACK inside.
        const uint8_t *secret = secretFor(c);
        uint8_t ack[ACK_LEN];
        uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
        writeLe32(ack, hash);
        ack[4] = 0;
        ack[5] = (uint8_t)random(0, 256);
        const size_t n = secret ? encodePathReturn(secret, c.pub[0], identityPub[0], pathOf(raw, info), pathLenByteOf(info),
                                                   MC_PATH_EXTRA_ACK, ack, sizeof(ack), nullptr, frame, sizeof(frame))
                                : 0;
        RadioInterface *iface = router ? router->getRadioIface() : nullptr;
        if (n == 0 || !iface || !iface->queueMeshCoreFrame(frame, n, TXT_ACK_DELAY_MS))
            LOG_WARN("MeshCore path ACK could not be queued");
        return;
    }
    // Our ACK of the first copy was lost (ZephCore 1.19.0): this one floods.
    const DirectRoute route = routeOf(c);
    queueAck(hash, (repeated || !c.hasOutPath()) ? nullptr : &route);
}

#endif // MESHTASTIC_ENABLE_MESHCORE_COMPANION
