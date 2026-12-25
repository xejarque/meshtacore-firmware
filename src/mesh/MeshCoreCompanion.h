// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#pragma once

#include "configuration.h"

#if MESHTASTIC_ENABLE_MESHCORE_COMPANION

#include "Channels.h"
#include "MeshCoreDedup.h"
#include "MeshCoreDeferredAdverts.h"
#include "MeshCoreDmRetry.h"
#include "MeshCoreMacFailThrottle.h"
#include "MeshCoreNodeFile.h"
#include "MeshCoreNodeStore.h"
#include "MeshCoreProtocol.h"
#include "MeshCoreRepeater.h"
#include "MeshCoreRepeaterNames.h"
#include "MeshCoreRouteHold.h"
#include "MeshCoreSecretCache.h"
#include "MeshTypes.h"
#include "concurrency/RecursiveLock.h"
#include "memory/MemClass.h"
#include <memory>
#include <new>
#include <stddef.h>
#include <stdint.h>

class RadioInterface;

/// How a MeshCore frame reached us, carried by the packet that announces the node it came from: the repeaters it crossed
/// and, when it came straight from the node (none crossed), its signal. Without a frame: one hop and no signal.
struct MeshCoreRx {
    uint8_t pathHashCount = 1;
    float snr = 0;
    int32_t rssi = 0;
    // False when snr/rssi were not measured (a stored or inferred route): a 0 dB / 0 dBm reading would be invented.
    bool hasSignal = true;

    MeshCoreRx() = default;
    MeshCoreRx(uint8_t hops, float snrDb, int32_t rssiDbm) : pathHashCount(hops), snr(snrDb), rssi(rssiDbm) {}
    /// A route of `hops` repeaters whose signal was never measured.
    static MeshCoreRx unmeasured(uint8_t hops)
    {
        MeshCoreRx rx(hops, 0, 0);
        rx.hasSignal = false;
        return rx;
    }
};

/// What the radio measured on the frame being handled, copied onto the report of a delivery that frame proves.
struct MeshCoreFrameProof {
    float snr = 0;
    int32_t rssi = 0;
    float freqErr = 0;
    uint8_t codingRate = 0; // raw LoRa header value, 0 when the radio gave none
    uint8_t pathHashCount = 0;
    uint8_t lastHop = 0; // first byte of the last repeater's hash, 0 when the frame crossed none
    bool flood = false;  // only a flood's path tells how far the frame came
};

/**
 * MeshCore group-text bridge for the Meshtastic client.
 *
 * Channels named "MC:..." carry a MeshCore group PSK. Text sent on one is encoded as a MeshCore
 * GRP_TXT flood (timestamp + "name: text", AES-128 + 2-byte HMAC); GRP_TXT frames we can decrypt
 * are injected into the Meshtastic router as a broadcast from PSEUDO_NODE_NUM, so the phone shows
 * them on that channel alongside Meshtastic traffic.
 */
class MeshCoreCompanion
{
  public:
    MeshCoreCompanion();
    ~MeshCoreCompanion();

    /// Node number all bridged MeshCore messages appear to come from: the system bot, shared with the ".path" reports.
    static constexpr uint32_t PSEUDO_NODE_NUM = NODENUM_SYSTEM_BOT;

    /// MeshCore MAX_TEXT_LEN: the encrypted body's limit, including the "name: " prefix.
    static constexpr size_t MAX_TEXT_LEN = 160;

    /// Largest ciphertext a valid GRP_TXT carries: 5-byte header + MAX_TEXT_LEN, padded to the AES block.
    static constexpr size_t MAX_CIPHER_LEN = 176;

    /// Effective secret length (16 or 32): a 32-byte key with an all-zero second half is a 16-byte secret.
    /// Returns 0 for any other key length.
    static size_t normalizedKeyLen(const uint8_t *key, size_t keyLen);

    /// First byte of SHA-256 over the effective secret, MeshCore's GroupChannel::hash.
    static bool channelHash(const uint8_t *key, size_t keyLen, uint8_t *out);

    /**
     * Encode a GRP_TXT flood frame. sender is prefixed as "sender: "; text is truncated to
     * MAX_TEXT_LEN on a UTF-8 boundary; *truncated (optional) reports whether text lost its tail.
     * Returns the frame length, or 0 if it does not fit.
     */
    static size_t encodeGroupText(const uint8_t *key, size_t keyLen, const char *sender, uint32_t timestamp, const char *text,
                                  uint8_t *out, size_t outCap, bool *truncated = nullptr);

    /**
     * Decrypt and validate a GRP_TXT frame for key. textOut receives the decrypted "sender: text"
     * body (NUL-terminated, UTF-8 sanitised). Returns false on a wrong channel hash, bad MAC,
     * malformed ciphertext or unsupported text type.
     */
    static bool decodeGroupText(const uint8_t *key, size_t keyLen, const uint8_t *frame, size_t len,
                                const MeshCoreRepeater::FrameInfo &info, char *textOut, size_t textOutCap,
                                uint32_t *timestampOut);

    /// MeshCore ECDH: our Ed25519 seed and the peer's Ed25519 public key give the 32-byte secret both sides
    /// derive (orlp ed25519_key_exchange: X25519 over the clamped SHA-512 scalar and the key's Montgomery u).
    /// False for a malformed or weak peer key.
    static bool sharedSecret(const uint8_t seed[32], const uint8_t peerPub[32], uint8_t out[32]);

    /// Largest ciphertext a valid TXT_MSG carries: 5-byte header + MAX_TEXT_LEN, padded to the AES block.
    static constexpr size_t MAX_DIRECT_CIPHER_LEN = MAX_CIPHER_LEN;

    /// TXT_MSG flood flags byte: text type in bits 2-7 (0 = plain), send attempt in bits 0-1.
    static constexpr uint8_t TXT_FLAGS_PLAIN = 0;

    /// A route to send over directly (MeshCore's out_path): its path_len byte and the hashes to walk. Null means flood.
    struct DirectRoute {
        uint8_t pathLenByte;
        const uint8_t *path;
    };

    /**
     * Encode a TXT_MSG flood frame for a peer: dest_hash | src_hash | MAC | AES(timestamp, flags, text). hashes are the
     * first byte of each public key. text is truncated to MAX_TEXT_LEN on a UTF-8 boundary. Returns the frame length,
     * or 0 if it does not fit.
     */
    static size_t encodeDirectText(const uint8_t secret[32], uint8_t destHash, uint8_t srcHash, uint32_t timestamp, uint8_t flags,
                                   const char *text, uint8_t *out, size_t outCap, bool *truncated = nullptr,
                                   const DirectRoute *route = nullptr);

    /**
     * Verify and decrypt a TXT_MSG for secret. textOut gets the NUL-terminated text, the timestamp and flags, all as
     * sent: the ACK hashes those bytes, so sanitise the text only to show it. False on a bad MAC, malformed ciphertext or a
     * non-plain text type.
     */
    static bool decodeDirectText(const uint8_t secret[32], const uint8_t *frame, size_t len,
                                 const MeshCoreRepeater::FrameInfo &info, char *textOut, size_t textOutCap,
                                 uint32_t *timestampOut, uint8_t *flagsOut);

    /// The 4-byte ACK a peer answers a TXT_MSG with: SHA-256(timestamp | flags | text | senderPub)[:4], where
    /// senderPub belongs to whoever wrote the text (BaseChatMesh::onPeerDataRecv).
    static uint32_t ackHash(uint32_t timestamp, uint8_t flags, const char *text, const uint8_t senderPub[32]);

    /// The longest path plus extra a path return carries (Mesh.cpp MAX_COMBINED_PATH), and the filler extra type of one that
    /// carries nothing.
    static constexpr size_t MAX_PATH_RETURN_LEN = 184 - 2 - 16;
    static constexpr uint8_t PATH_EXTRA_NONE = 0xFF;

    /// A decoded path return (MeshCore PATH): the route from its sender to us, which is our route to it, and an extra block.
    struct PathReturn {
        uint8_t pathLenByte = 0;
        uint8_t path[64] = {}; // MeshCore's MAX_PATH_SIZE
        uint8_t extraType = PATH_EXTRA_NONE;
        uint8_t extraLen = 0;
        uint8_t extra[16] = {};
        /// The ACK hash it carries, if its extra is an ACK.
        bool ackHash(uint32_t *hash) const;
    };

    /// Mesh::createPathReturn: tell a contact the route a flood of theirs took to reach us, optionally with an extra block (an
    /// ACK). route is how this frame travels: null floods it. Returns the frame length, or 0 if it does not fit.
    static size_t encodePathReturn(const uint8_t secret[32], uint8_t destHash, uint8_t srcHash, const uint8_t *path,
                                   uint8_t pathLenByte, uint8_t extraType, const uint8_t *extra, size_t extraLen,
                                   const DirectRoute *route, uint8_t *out, size_t outCap);
    /// Read a path return sealed with secret. False on a bad MAC, a malformed path, or an extra other than RESPONSE, ACK or
    /// the filler.
    static bool decodePathReturn(const uint8_t secret[32], const uint8_t *frame, size_t len,
                                 const MeshCoreRepeater::FrameInfo &info, PathReturn *out);

    /// An ACK's payload: the hash, an attempt tail byte and a random byte (BaseChatMesh's 6-byte ACK of a plain text).
    static constexpr size_t ACK_LEN = 6;
    /// BaseChatMesh's TXT_ACK_DELAY, and the delays of Mesh's reciprocal path and of handleReturnPathRetry().
    static constexpr uint32_t TXT_ACK_DELAY_MS = 200;
    static constexpr uint32_t RECIPROCAL_PATH_DELAY_MS = 500;
    static constexpr uint32_t RETURN_PATH_RETRY_DELAY_MS = 3000;
    /// Encode an ACK frame carrying hash, flooded or (route) direct. Returns the frame length, or 0 if it does not fit.
    static size_t encodeAck(uint32_t hash, uint8_t *out, size_t outCap, const DirectRoute *route = nullptr);

    /// Meshtastic hop fields for a frame that crossed pathHashCount repeaters. Clients show hops as
    /// hop_start - hop_limit, so 0 hops stays "direct" and anything beyond HOP_START is capped there.
    static constexpr uint8_t HOP_START = 7;
    static void hopFields(uint8_t pathHashCount, uint8_t *hopStart, uint8_t *hopLimit);

    /// True when an ADVERT position (degrees x 1e6) lies on the globe; only then is x10 into Meshtastic units safe.
    static constexpr bool isValidPositionMicro(int32_t latMicro, int32_t lonMicro)
    {
        return latMicro >= -90000000 && latMicro <= 90000000 && lonMicro >= -180000000 && lonMicro <= 180000000;
    }

#if MESHTASTIC_MESHCORE_PATH_COMMAND
    /// How a bridged text was heard, kept so ".path" can report it. RAM only; a reboot loses it.
    struct HeardPath {
        static constexpr size_t PATH_BYTES = 32; // 32 one-byte hops or 16 two-byte ones: a longer route loses its last names
        static constexpr uint8_t DIRECT_CHANNEL = 0xFF; // channel of a direct message: no MeshCore channel has this index

        uint32_t packetId = 0;  // the id the client sees; a reply points at it
        uint32_t frameHash = 0; // hashFrame(): the same text over another route carries the same hash
        uint32_t fromNum = 0;   // sender node, to find the newest text from a contact
        uint32_t heardMs = 0;
        uint32_t pathHash = 0; // hash of the whole route, to tell routes apart past PATH_BYTES
        float snr = 0;
        int32_t rssi = 0;
        uint8_t channel = 0;
        uint8_t routeType = 0;
        uint8_t hashSize = 0;
        uint8_t hopCount = 0;
        bool own = false;              // our own transmission: the echoes of it borrow its id, but it is no route itself
        uint8_t path[PATH_BYTES] = {}; // first PATH_BYTES of the route; hopCount stays the real length

        /// It came over a route: each repeater takes itself off the path, so the hops it crossed are not known.
        bool routed() const { return routeType != MC_ROUTE_FLOOD && routeType != MC_ROUTE_TRANSPORT_FLOOD; }
    };
    /// One route per copy of a text; ".path" lists them. Fixed array sized by RAM class: SMALL (nRF52 / classic ESP32)
    /// keeps the least.
#if MESHTASTIC_MEM_CLASS >= MEM_CLASS_LARGE
    static constexpr size_t PATH_INCOMING_TEXTS = 24;
    static constexpr size_t PATH_ROUTES_PER_TEXT = 4; // routes kept per received text; the shortest win
    static constexpr size_t PATH_ROUTES_OWN = 16;     // echoes kept of the last text we sent
#elif MESHTASTIC_MEM_CLASS == MEM_CLASS_MEDIUM
    static constexpr size_t PATH_INCOMING_TEXTS = 12;
    static constexpr size_t PATH_ROUTES_PER_TEXT = 4;
    static constexpr size_t PATH_ROUTES_OWN = 8;
#else
    static constexpr size_t PATH_INCOMING_TEXTS = 6;
    static constexpr size_t PATH_ROUTES_PER_TEXT = 3;
    static constexpr size_t PATH_ROUTES_OWN = 4;
#endif
    /// The echoes of the last text we sent are the proof it left, so they get more room than a received text.
    /// Entries in the store: the entry of our last text, its echoes, and the routes of every received text kept.
    static constexpr size_t PATH_MEMORY = 1 + PATH_ROUTES_OWN + PATH_INCOMING_TEXTS * PATH_ROUTES_PER_TEXT;

    /**
     * Record one route by which a bridged text was heard, so ".path" can report it. The same route heard again only
     * refreshes its signal. packetId is the id the client sees on the first copy; a later copy passes 0 and borrows
     * it from the routes already recorded for frameHash.
     */
    void noteHeardRoute(uint32_t packetId, uint32_t frameHash, uint32_t fromNum, uint8_t channel, const uint8_t *path,
                        uint8_t hashSize, uint8_t hopCount, uint8_t routeType, float snr, int32_t rssi);

    /// Hand the client one route of one of its texts, so it can keep and draw every route. It never goes on air.
    void sendRouteReport(uint32_t packetId, uint8_t routeType, uint8_t hashSize, uint8_t hopCount, const uint8_t *path, float snr,
                         int32_t rssi);

    /// Record a text we transmitted, so the repeaters that re-flood it are heard as its routes. Carries no route itself.
    void noteSentText(uint32_t packetId, uint32_t frameHash, uint32_t fromNum, uint8_t channel);

    /// Answer a local ".path"/".ruta" the client sent: true when it was answered here and must not be transmitted.
    /// direct = a text for a MeshCore contact (TXT_MSG), false = a broadcast on a MeshCore channel (GRP_TXT).
    bool handlePathCommand(const meshtastic_MeshPacket *p, bool direct);

    /// Answer a local "..trace" the client sent: true when it was answered here and must not be transmitted as chat.
    bool handleTraceCommand(const meshtastic_MeshPacket *p, bool direct);

    struct ActiveTrace {
        static constexpr size_t MAX_TRACE_HOPS = 16;
        bool active = false;
        bool symmetric = false;
        uint32_t tag = 0;
        uint32_t startMs = 0;
        uint32_t deadlineMs = 0;
        uint32_t replyId = 0;
        uint32_t fromNum = 0;
        uint32_t to = 0;
        uint8_t channel = 0;
        bool direct = false;
        uint8_t totalHops = 0;
        uint8_t hopHashes[MAX_TRACE_HOPS] = {};
        char hopNames[MAX_TRACE_HOPS][MeshCoreNode::NAME_LEN] = {};
    };
    ActiveTrace activeTrace;

    void handleTraceFrame(const uint8_t *raw, size_t len, const MeshCoreRepeater::FrameInfo &info, float snr, int32_t rssi);
    void checkTraceTimeout();

    /// Receives one client-sized piece of the report. Nothing is ever truncated: a report longer than one message is
    /// split into as many pieces as it needs.
    using ReportSink = void (*)(void *ctx, const char *text, size_t len);

    /// Render every known route, shortest first, into client-sized pieces through sink. Names come from the node DB
    /// and the contact table; several candidates for one hash are listed. Public for tests.
    size_t formatPathReport(const HeardPath *const *routes, size_t count, const char *sender, ReportSink sink, void *ctx) const;

    /// How many routes are kept for the text with this frame hash (our own entry is no route).
    size_t heardRouteCount(uint32_t frameHash) const;
    /// Look up a heard route entry by packet id.
    const HeardPath *heardFind(uint32_t packetId) const;

    /// Look up the most recent heard route entry for a given sender node number.
    const HeardPath *heardFindByFrom(uint32_t fromNum) const;

    /// Which signal metrics a route line prints (formatRouteLine's last argument).
    enum : uint8_t { SIGNAL_SNR = 1, SIGNAL_RSSI = 2, SIGNAL_FREQERR = 4, SIGNAL_ALL = 7 };

    /// Format a single route line, unified across .path and MeshCore PPING replies. signal picks the metrics shown, so PPING
    /// can honour its SNR/RSSI/FREQERR toggles and .path can omit the frequency error it does not have. header, when set,
    /// shares the first line with the hop count ("<header> · 📡 N saltos"); the hop names follow one per line.
    bool formatRouteLine(const HeardPath &route, char *out, size_t cap, float freqErr = 0.0f, uint8_t signal = SIGNAL_ALL,
                         const char *header = nullptr) const;

    /// The PPING answer for a MeshCore route, in ZephCore's shape: "@[sender] N hops", one "↓name" line per hop and the
    /// "(RSSI/SNR)" stuck to the last one; direct: "@[sender] direct (RSSI/SNR)". signal takes SIGNAL_SNR / SIGNAL_RSSI.
    bool formatPingLine(const HeardPath &route, char *out, size_t cap, const char *sender = nullptr,
                        uint8_t signal = SIGNAL_SNR) const;
    bool formatPingForPacket(uint32_t packetId, char *out, size_t cap, const char *sender = nullptr,
                             uint8_t signal = SIGNAL_SNR) const;

    /// Format route for a given packet id into out. Returns true on success.
    bool formatRouteForPacket(uint32_t packetId, char *out, size_t cap, float freqErr = 0.0f, uint8_t signal = SIGNAL_ALL,
                              const char *header = nullptr) const;

    /// Find contact by name, prefix, or !hex number.
    const MeshCoreNode *findContact(const char *nameOrHex) const;

    /// One node of a listing, without its newline.
    using NodeLineSink = void (*)(void *context, const char *line);

    /// How many known nodes match typeFilter (0 for all).
    size_t countListedNodes(uint8_t typeFilter) const;

    /// Hands sink one line for each known node matching typeFilter: contacts first, then repeaters, newest first.
    void listNodes(uint8_t typeFilter, NodeLineSink sink, void *context) const;

    /// Format detail for a single node matching name or !hex.
    bool formatNodeDetail(const char *nameOrHex, char *out, size_t cap) const;

    /// Launch a MeshCore trace route, returning true if queued.
    bool startTrace(const char *args, uint32_t fromNum, uint32_t to, uint8_t channel, uint32_t replyId, bool direct,
                    const MeshCoreNode *c, char *statusReply = nullptr, size_t statusCap = 0);

    static constexpr size_t MAX_MC_DROPS = 4;
    struct DropEntry {
        uint8_t prefix[4] = {};
        uint8_t len = 0;
    };
    bool addDrop(const uint8_t *prefix, uint8_t len);
    bool removeDrop(const uint8_t *prefix, uint8_t len);
    void clearDrops();
    size_t listDrops(char *out, size_t cap) const;
    bool isDropped(const uint8_t *hash, uint8_t hashLen) const;
#endif

    /// Create the synthetic "MeshCore" node if it is missing, so the client has a sender name to render.
    /// It stands in for any text that carries no "name: " prefix.
    void ensurePseudoNode();

    /// Split a decoded "name: text" body at the first ": ". Returns false when there is no usable name
    /// (missing separator or empty name); otherwise nameOut holds the name, cut to nameCap-1 bytes on a
    /// UTF-8 boundary, and *body points at the text after the separator.
    static bool splitSender(const char *text, char *nameOut, size_t nameCap, const char **body);

    /// Node number standing in for a MeshCore sender: 'M' in the top byte, 24 bits hashed from the name.
    static uint32_t senderNodeNum(const char *name);

    /// The node of somebody heard by name: senderNodeNum, moved on while a node under another name holds it.
    uint32_t heardNodeNum(const char *name) const;

    /// How long a heard node keeps its last-heard before the next frame from it is announced again.
    static constexpr uint32_t HEARD_REFRESH_SECS = 10 * 60;
    /// A direct node is announced again once its SNR moves this far (dB); smaller moves are jitter.
    static constexpr float SNR_ANNOUNCE_DELTA_DB = 3.0f;

    /// The user a bridged sender is announced with: long name is the name plus " (MC)", short name its first 4 bytes
    /// (never splitting a UTF-8 character).
    /// messagable=true marks a direct-message contact: the client lets the user write to it. publicKey (32 bytes, the
    /// contact's MeshCore key) goes into the user's key field, because clients only offer a direct message to a node that
    /// has one. The text itself is encrypted by MeshCore, not with that key.
    static meshtastic_User senderUser(const char *name, bool messagable, const uint8_t *publicKey,
                                      meshtastic_Config_DeviceConfig_Role role);

    /// Whether a frame from the node behind lite (null if unknown) is worth announcing: the node is new, was never heard over
    /// the radio, differs from user, hops or signal changed, or was last heard HEARD_REFRESH_SECS ago (now is epoch seconds, 0
    /// when the clock is untrusted).
    static bool needsAnnounce(const meshtastic_NodeInfoLite *lite, const meshtastic_User &user, uint32_t now,
                              const MeshCoreRx *rx = nullptr);

    /// Announce a bridged sender to the router when needsAnnounce says so. The node is born and updated by that packet, as
    /// any Meshtastic node is by the ones it sends; nothing is written to the node DB here. rx is how the frame was heard.
    void ensureSenderNode(uint32_t nodeNum, const char *name, bool messagable = false, const uint8_t *publicKey = nullptr,
                          meshtastic_Config_DeviceConfig_Role role = meshtastic_Config_DeviceConfig_Role_CLIENT,
                          const MeshCoreRx &rx = MeshCoreRx());

    /// Record a node's position from an ADVERT (degrees x 1e6, as MeshCore sends it) and tell the client. Nothing is done
    /// for 0,0 (no position) or a position the node DB already holds.
    void updatePosition(uint32_t nodeNum, int32_t latMicro, int32_t lonMicro, const MeshCoreRx &rx = MeshCoreRx());

    /// Remember who wrote a bridged channel text (by the packet id the client sees), so a reply to it can name them.
    void noteRecentText(uint32_t packetId, const char *sender);
    const char *recentSender(uint32_t packetId) const;

    /// A MeshCore reply opens with "@[name] " naming the text it answers. Returns the packet id of the newest bridged
    /// text by that name and, when rest is not null, points *rest past the tag. Returns 0 and leaves *rest at text when
    /// there is no tag or no recent text.
    uint32_t replyTarget(const char *text, const char **rest) const;

    /// Rewrite an outgoing channel text the way MeshCore apps expect: "@[name] " in front of a reply (replyId is the packet
    /// id of the text answered, 0 if none) and "@name" as "@[name]" (a known name whole, otherwise the next word). Returns the
    /// length.
    size_t prepareGroupText(const char *text, uint32_t replyId, char *out, size_t cap);

    /// Wait for a repeater to echo the channel text frame we just queued, then tell the client packetId was delivered; if
    /// nobody does within ACK_TIMEOUT_MS it is reported as failed. False if frame is not a MeshCore frame.
    bool trackGroupText(const uint8_t *frame, size_t len, uint32_t packetId, uint8_t channel);

    /// Timestamp for the next outgoing text: strictly increasing, so two texts sent within the same
    /// second still encrypt differently and are not dropped as duplicates by repeaters.
    uint32_t nextTxTimestamp(uint32_t now);

    /// Consume a received MeshCore frame: GRP_TXT on any MC: channel and TXT_MSG for us are injected into the
    /// router, an ACK settles a pending direct message, an ADVERT teaches us a contact. freqErr is the frequency
    /// error the radio measured for the frame, carried onto the injected packet so PPING reports a real Δf.
    /// codingRate is the frame's, reported with the delivery it may prove.
    void handleFrame(const uint8_t *raw, size_t len, float snr, int32_t rssi, float freqErr = 0.0f, uint8_t codingRate = 0);

    /// Install our MeshCore identity (Ed25519 seed and public key); direct messages need it.
    void setIdentity(const uint8_t seed[32], const uint8_t pub[32]);
    /// The relay alias belongs to this node too: its ADVERT is ours coming back, not a repeater to learn.
    void setRelayAliasPub(const uint8_t pub[32]);
    bool hasIdentity() const { return identityReady; }

    /// True when node is a direct-message contact we hold a public key for.
    bool hasContact(uint32_t nodeNum)
    {
        concurrency::RecursiveLockGuard guard(lock);
        return contactByNodeNum(nodeNum) != nullptr;
    }
    /// True when nodeNum is a known CHAT contact and matches the provided 32-byte public key.
    bool isMeshCoreContact(uint32_t nodeNum, const uint8_t pubKey[32]) const;
    /// True when p is a direct text this companion injected for a contact, carrying that contact's key. The router keeps
    /// the PKI marking of such a packet only: a contact's key is public, so a match on it alone could be forged.
    bool injectedDirectText(const meshtastic_MeshPacket &p) const;

    /// Learn or refresh a chat contact, numbered from its name the first time and keeping that number afterwards.
    MeshCoreNode *learnContact(const uint8_t pub[32], const char *name);
    /// The next node, from slot cursor on, that a client which just synced has not been told about: in the store but no
    /// longer in the node DB. The copy is taken under storeLock(), so a write from the radio thread cannot tear it; cursor
    /// moves past it. False when the walk is done.
    bool nextReplayNode(size_t &cursor, MeshCoreNode &out) const;

    /// Remember a repeater heard now: the start of its key, its node number, a short name and how and when it was heard, which
    /// is all a path needs to name a hop and the neighbour listing to show it. Repeaters are not contacts, so they never take
    /// a slot of the contact table.
    const MeshCoreRepeaterName *learnRepeater(const uint8_t pub[32], const char *name, float snr = 0.0f,
                                              uint8_t hops = MeshCoreRepeaterName::HOPS_UNKNOWN, uint32_t advertTime = 0);

    using RepeaterTable = MeshCoreRepeaterNames<MESHCORE_REPEATER_NAMES_MAX>;
    const RepeaterTable &repeaterNames() const { return repeaters; }
    /// Restore one saved repeater record laid out as `tail` says. False when it names nothing.
    bool restoreRepeater(const uint8_t *record, const MeshCoreNodeFile::RepeaterTail &tail)
    {
        concurrency::RecursiveLockGuard guard(lock);
        storeChanges++;
        return MeshCoreNodeFile::readRepeaterRecord(repeaters, record, tail);
    }
    /// Changes when the set of repeaters or a name does, not when one is heard again.
    uint32_t repeatersFingerprint() const
    {
        concurrency::RecursiveLockGuard guard(lock);
        return repeaters.fingerprint();
    }

    /// Queue a TXT_MSG to nodeNum (cut to MAX_TEXT_LEN on a UTF-8 boundary) and retry it per MeshCoreDmRetry until it is
    /// ACKed or reported failed to packetId. False if not queued.
    bool sendDirectText(uint32_t nodeNum, uint32_t packetId, const char *text, uint32_t now, RadioInterface *iface);

    /// How long a channel text waits for a repeater to echo it before the client is told it failed.
    static constexpr uint32_t ACK_TIMEOUT_MS = 30000;

    /// How long a direct message stays known after its last attempt, so an ACK that took longer still delivers it.
    static constexpr uint32_t LATE_ACK_WINDOW_MS = 10 * 60 * 1000;

    /// Run periodically: send again or report the direct messages whose ACK never came, and check one deferred ADVERT's
    /// signature. Returns the milliseconds until a direct message is next due, at most ACK_TIMEOUT_MS.
    uint32_t service();

    /// Check the signature of the oldest ADVERT waiting for one and, if it holds, take the advert in. The receive path never
    /// runs Ed25519 (the radio would be deaf meanwhile): an advert the signature caches do not know yet waits for this.
    void verifyDeferredAdvert();
    bool hasDeferredAdverts() const
    {
        concurrency::RecursiveLockGuard guard(lock);
        return !deferredAdverts.empty();
    }

    /// The MeshCore nodes worth keeping across a reboot as a flash image (MeshCoreNodeFile): favourites, then
    /// conversations, then the rest. Returns the image length, 0 if cap is below MeshCoreNodeFile::IMAGE_MAX.
    size_t exportContacts(uint8_t *buf, size_t cap);

    /// Restore nodes from an exportContacts() image, or from the contacts file of earlier builds. Returns how many loaded.
    size_t importContacts(const uint8_t *buf, size_t len);

    /// Checksum of the saved set (not its order), to save only when it changed. Syncs with the node DB first.
    uint32_t contactsFingerprint();

    /// Moves on whenever the nodes or the repeater names may have changed: while it stays put, the fingerprints (a pass
    /// over every stored node) cannot have changed either and need not be computed.
    uint32_t storeRevision() const
    {
        concurrency::RecursiveLockGuard guard(lock);
        return storeChanges + nodes.getRevision() + repeaters.getRevision();
    }
    /// For code that writes a node field straight through a pointer, under storeLock(): the stores cannot see that.
    void noteStoreChanged() { storeChanges++; }

    /// Mark our nodes in the node DB as MeshCore (evicted early) and copy back the client's favourite stars, which it sets
    /// there. One node DB lookup per stored node: run it on a slow cadence, not every housekeeping tick.
    void syncWithNodeDB();

    /// Mark one of our own transmitted frames seen, so hearing it back does not inject it.
    void noteTransmitted(const uint8_t *raw, size_t len);
    /// The radio started sending this frame: a direct message's wait for its ACK starts here.
    void noteOnAir(const uint8_t *raw, size_t len);
    /// The radio dropped this frame unsent, for good: a direct message waiting in it has failed.
    void noteDropped(const uint8_t *raw, size_t len);

    uint32_t rxSeen = 0, rxDecoded = 0, rxDup = 0, rxIgnored = 0, txSent = 0;
    uint32_t contactsLearned = 0, dmRx = 0, dmTx = 0, dmAcked = 0, dmTimedOut = 0, groupEchoed = 0, groupTimedOut = 0;

    /// Every MeshCore node we know, kept apart from the Meshtastic node DB. Code outside this class holds storeLock() while
    /// it touches it; the public members of this class take the lock themselves. Never taken inside a radio sequence.
    MeshCoreNodeStore<MESHCORE_NODES_MAX> nodes;

    /// Guards nodes, repeaters and the pending/heard tables. Recursive: the entry points call one another.
    concurrency::RecursiveLock &storeLock() const { return lock; }

  private:
    mutable concurrency::RecursiveLock lock;
    /// Bumped by every entry point that may write a node field directly, which the stores' own revisions cannot see.
    uint32_t storeChanges = 0;

    static constexpr size_t DEDUP_ENTRIES = 64;

    /// Cached channelHash() per channel slot, recomputed when the key bytes change.
    struct HashCacheEntry {
        uint8_t key[32] = {};
        size_t keyLen = 0;
        uint8_t hash = 0;
    };

    MeshCoreDedup<DEDUP_ENTRIES> dedup; // hashFrame() never returns 0, the empty-slot marker
    HashCacheEntry hashCache[MAX_NUM_CHANNELS];
    uint32_t lastTxTimestamp = 0;

    uint8_t identitySeed[32] = {};
    uint8_t identityPub[32] = {};
    bool identityReady = false;
    uint8_t aliasPub[32] = {};
    bool aliasReady = false;

    /// A direct message on air whose ACK we are waiting for, or a channel text waiting to be heard back.
    struct PendingAck {
        uint32_t ackHashes[MeshCoreDmRetry::MAX_ATTEMPTS] = {}; // per attempt sent; a channel text: its frame hash
        uint32_t frameHash = 0; // the TXT_MSG as last sent: a repeater re-flooding it is the relay echo
        uint32_t packetId = 0;
        uint32_t contactNum = 0;
        uint32_t sentMs = 0;
        uint32_t waitMs = ACK_TIMEOUT_MS; // the answer's wait for this attempt
        uint32_t timestamp = 0;           // a direct text's, the same on every attempt
        uint32_t routeFp = 0;             // the route the attempt went over, when direct
        uint8_t attempt = 0;
        uint8_t refusals = 0; // times in a row the radio would not queue the next attempt
        bool used = false;
        bool group = false;           // a channel text waiting to be heard back, not a direct message waiting for an ACK
        bool relayed = false;         // a repeater re-flooded it: the client has been told, the ACK is still awaited
        bool direct = false;          // this attempt went over the contact's route
        bool queued = false;          // this attempt has not gone on air yet, so its wait has not started
        bool givenUp = false;         // no attempt is left: kept only for a late ACK, since sentMs
        std::unique_ptr<char[]> text; // a direct text, cut as sent, for the next attempt; null once settled

        /// Still owed an answer: neither settled nor given up.
        bool isAwaited() const { return used && !givenUp; }
        /// Which slot a new message takes: a free one, else one given up on, else one still awaited.
        uint8_t keepPriority() const { return isAwaited() ? 2 : used ? 1 : 0; }

        void release()
        {
            used = false;
            text.reset();
        }
    };
    static constexpr size_t PENDING_ACKS = 8;
    PendingAck pending[PENDING_ACKS];

    /// The route the store holds for n: its last measured hops and signal, else its learned out-path length, else one hop
    /// with no signal. What an unsigned frame naming n is shown with, so it cannot rewrite n's route.
    static MeshCoreRx storedRoute(const MeshCoreNode &n);
    /// For a packet written here in contact's name (a delivery report, a command reply): the client takes its hops as the
    /// contact's distance, so it carries the stored route. No hops when it speaks for no contact.
    static MeshCoreRx replyRoute(const MeshCoreNode *contact);
    /// How far away the sender of a direct text is, as far as this reception can tell.
    static MeshCoreRx directTextRoute(const MeshCoreNode &c, const MeshCoreRepeater::FrameInfo &info, float snr, int32_t rssi);
    void handleGroupText(const uint8_t *raw, size_t len, const MeshCoreRepeater::FrameInfo &info, float snr, int32_t rssi,
                         float freqErr);
    void handleAdvert(const uint8_t *raw, size_t len, const MeshCoreRepeater::FrameInfo &info, float snr, int32_t rssi);
    /// True when the advert's signature is already proven. An advert not checked yet is deferred, a forged one refused.
    bool advertProven(const uint8_t *raw, size_t len, const MeshCoreRepeater::FrameInfo &info, float snr, int32_t rssi);
    MeshCoreDeferredAdverts deferredAdverts;
    void handleDirectText(const uint8_t *raw, size_t len, const MeshCoreRepeater::FrameInfo &info, float snr, int32_t rssi,
                          float freqErr);
    void handleAck(const uint8_t *raw, size_t len, const MeshCoreRepeater::FrameInfo &info);
    void handlePathReturn(const uint8_t *raw, size_t len, const MeshCoreRepeater::FrameInfo &info);
    /// A datagram for us that no contact with its source hash could read: it counts once against that hash.
    void noteUnreadableDatagram(uint8_t srcHash, uint32_t frameHash, uint32_t nowMs);
    /// BaseChatMesh::onContactPathRecv: take the route a path return brings, unless the stored one has delivered (RouteHold).
    void learnRoute(MeshCoreNode &c, const PathReturn &pr);
    /// Answer a text: a flooded one with a path return carrying the ACK, a repeat with a flooded ACK, else the ACK over our
    /// route to the sender (BaseChatMesh::onPeerDataRecv).
    void acknowledgeText(MeshCoreNode &c, uint32_t ackHash, const uint8_t *raw, const MeshCoreRepeater::FrameInfo &info,
                         bool repeated);
    /// Send c a path return carrying the route in path, over route (null floods it), after delayMs.
    void queuePathReturn(const MeshCoreNode &c, const uint8_t *path, uint8_t pathLenByte, const DirectRoute *route,
                         uint32_t delayMs);
    /// Send one attempt of a direct message: over the contact's route while attempts remain, else by flood.
    bool sendAttempt(PendingAck &e, RadioInterface *iface);
    /// An attempt went unanswered: send the next one, or tell the client it failed.
    void retryOrGiveUp(PendingAck &e, RadioInterface *iface);
    /// No attempt is left: tell the client, and keep the message for LATE_ACK_WINDOW_MS in case its ACK still comes.
    void giveUp(PendingAck &e);
    /// An ACK with this hash arrived (plain or inside a PATH): report the matching direct message delivered. Returns the
    /// contact it came from, null when it was none of ours.
    MeshCoreNode *settleAck(uint32_t hash);
    /// A repeater re-flooded the direct message with this frame hash: report it relayed, through the hop with this hash byte.
    void settleRelay(uint32_t hash, uint8_t relayHop);

    /// Drop the unmessagable node an earlier channel text created for this name, now that the name is a contact.
    void retireGroupNode(const char *name);
    /// Drop the node an earlier build made for this contact under a public-key-derived number.
    void retireKeyedNode(const uint8_t pub[32], uint32_t keepNum);

    /// Peers a 1-byte MeshCore hash can stand for: the MAC picks the right one.
    static constexpr size_t HASH_CANDIDATES_MAX = 8;
    /// Datagrams for us that no peer with their one-byte source hash accepted, per hash (ZephCore 1.19.0): a hash past its
    /// budget is decrypted only now and then until the window ends, so the 16-bit MAC cannot be searched fast.
    MeshCoreMacFailThrottle macFails;
    static constexpr size_t SECRETS_MAX = 32;
    MeshCoreSecretCache<SECRETS_MAX> secrets;

    RepeaterTable repeaters;

    /// The ECDH secret shared with n, derived on a cache miss; null without an identity or for a bad key.
    const uint8_t *secretFor(const MeshCoreNode &n);
    MeshCoreNode *contactByPub(const uint8_t pub[32]);
    MeshCoreNode *contactByNodeNum(uint32_t nodeNum);
    /// Keep what an ADVERT says about n: its timestamp, position, and RF reception metrics.
    void noteAdvert(MeshCoreNode *n, uint32_t advertTime, int32_t latMicro, int32_t lonMicro, float snr, int32_t rssi,
                    uint8_t hops);
    /// Inject a bridged text as received: the one place that builds the synthetic packet, for both channels and DMs.
    /// contact is the sender when direct; rx is the hop count and signal the client is shown.
    uint32_t injectText(uint32_t fromNum, uint32_t to, uint8_t channel, const char *text, uint32_t replyId, bool direct,
                        const MeshCoreNode *contact, const MeshCoreRx &rx, float freqErr = 0.0f, bool heardOnAir = false);
    /// Inject a received direct text; returns the packet id the client sees, or 0 when it could not be injected.
    uint32_t injectDirectText(const MeshCoreNode &c, const char *text, const MeshCoreRx &rx, float freqErr);
#if MESHTASTIC_MESHCORE_PATH_COMMAND
    HeardPath heard[PATH_MEMORY];
    uint32_t heardIncoming[PATH_INCOMING_TEXTS] = {}; // frame hashes of the received texts kept, 0 = free; replaced in turn
    size_t heardIncomingNext = 0;
    uint32_t heardOwn = 0; // frame hash of the last text we sent, 0 = none

    /// Free every entry of the text with this frame hash.
    void heardForget(uint32_t frameHash);
    /// The last text we sent went out again as another frame: its routes, and the echoes to come, go by the new hash.
    void heardRekey(uint32_t oldHash, uint32_t newHash);
    /// The slot for one more route of a text that already has routes, or null when it is full of routes at least as short.
    HeardPath *heardRouteSlot(uint32_t frameHash, uint8_t hopCount, size_t maxRoutes);
    /// Names behind a path hash: the node DB first (repeaters live there), then the MeshCore node store, whose keys outlive
    /// a node DB eviction. Duplicates (the same node listed twice) collapse, so an ambiguous hash still shows names.
    /// Returns the total found; up to max names are written to out.
    size_t pathHopNames(const uint8_t *hash, uint8_t size, const char **out, size_t max) const;
    /// Terminated copies of the repeater names pathHopNames() returns: valid until its next call, which is how they are used.
    mutable char hopNameScratch[3][MeshCoreRepeaterName::NAME_LEN + 1];

    /// Who a trace target names: all a trace needs of it is the first byte of its key and a name to report.
    struct TraceTarget {
        uint8_t hash = 0;
        char name[MeshCoreNode::NAME_LEN] = {};
    };
    enum class TargetLookup : uint8_t { FOUND, NOT_FOUND, AMBIGUOUS };
    /// A contact by name or number, a repeater by name, or a repeater by the start of its key in hex (2, 4 or 6 digits). When
    /// several repeaters answer to it, they are listed in candidates and nothing is chosen for the user.
    TargetLookup resolveTraceTarget(const char *typed, TraceTarget &out, char *candidates, size_t candidatesCap) const;

    /// Everything injectReportChunk() needs to send one report piece as a text from the right sender.
    struct ReportInject {
        MeshCoreCompanion *self;
        uint32_t fromNum, to, replyId;
        uint8_t channel;
        bool direct;
        const MeshCoreNode *contact;
        MeshCoreRx rx;
    };
    static void injectReportChunk(void *ctx, const char *text, size_t len);
    DropEntry drops[MAX_MC_DROPS] = {};
#endif
    void queueAck(uint32_t hash, const DirectRoute *route = nullptr);
    /// The contacts whose route delivered, and the texts already received (ZephCore 1.19.0 RouteHold, TextRepeats).
    MeshCoreRouteHold routeHold;
    MeshCoreTextRepeats textRepeats;
    static DirectRoute routeOf(const MeshCoreNode &c) { return {c.outPathLen, c.outPath}; }
    static uint32_t routeFingerprint(const MeshCoreNode &c)
    {
        return meshCoreRouteFingerprint(c.outPath, c.outPathLen, MeshCoreNode::MAX_PATH_HOPS);
    }
    /// Tell the client how a direct message ended, as if the contact itself had answered. relayNode >= 0 marks a relay.
    /// proof is the frame heard on air that shows the delivery, null when none does.
    void reportDelivery(uint32_t fromNum, uint32_t packetId, meshtastic_Routing_Error err, int relayNode = -1,
                        const MeshCoreFrameProof *proof = nullptr);
    MeshCoreFrameProof frameProof; // of the frame handleFrame() is working on
    /// Hand a delivery report to the client, whoever it speaks for.
    static void deliverReport(meshtastic_MeshPacket *p);
    /// An empty slot to wait in; when all are taken the oldest one gives way and is reported failed.
    PendingAck &claimPendingSlot();
    /// A repeater re-flooded the channel text with this frame hash: report it delivered.
    void settleEcho(uint32_t hash);
    void announcePosition(uint32_t nodeNum, int32_t latitudeI, int32_t longitudeI, const MeshCoreRx &rx);

    struct RecentText {
        uint32_t packetId = 0;
        char sender[MeshCoreNode::NAME_LEN] = {};
    };
    static constexpr size_t RECENT_TEXTS = 32;
    RecentText recent[RECENT_TEXTS];
    size_t recentNext = 0;

    /// The direct texts injected last, by sender and packet id, so the router can tell them from forged ones.
    struct InjectedDirect {
        uint32_t from = 0;
        uint32_t id = 0;
    };
    static constexpr size_t INJECTED_DIRECTS = 8;
    InjectedDirect injectedDirect[INJECTED_DIRECTS];
    size_t injectedDirectNext = 0;

    /// What a contact's star needs once syncFavorite() has run: nothing more, or to be set on its node DB copy.
    enum class FavoriteSync : uint8_t { NOTHING_TO_PUSH, PUSH_TO_NODE_DB };
    /// Keep a contact's star in step with its node DB copy (see syncWithNodeDB). Never writes the node DB itself: setting
    /// a favourite may re-sort it, which would break the walk over it.
    FavoriteSync syncFavorite(MeshCoreNode &n, const meshtastic_NodeInfoLite *lite);

    /// The stored nodes sorted by node number, rebuilt for each syncWithNodeDB(): one walk over the node DB then finds each
    /// of its MeshCore nodes by binary search, instead of one node DB scan per stored node.
    struct SyncSlot {
        MeshCoreNode *node;
        bool inNodeDb;
    };
    SyncSlot syncIndex[MESHCORE_NODES_MAX];
    size_t indexStoreByNodeNum();
    SyncSlot *findIndexed(uint32_t nodeNum, size_t indexed);
    /// Stars a single sync sets on node DB copies; any beyond wait for the next sync.
    static constexpr size_t STARS_PUSHED_PER_SYNC = 8;

    /// Tell the router, and through it the client, about a node: a NODEINFO packet from it carrying how the frame was heard.
    /// That packet is what puts the node in the node DB with its name, last-heard, signal, hops and the LoRa slot it was
    /// heard on, exactly as for a Meshtastic node.
    void announceUser(uint32_t nodeNum, const meshtastic_User &user, const MeshCoreRx &rx);
    void announceIfNeeded(uint32_t nodeNum, const meshtastic_User &user, const MeshCoreRx &rx);

    bool cachedChannelHash(ChannelIndex ch, const uint8_t *key, size_t keyLen, uint8_t *out);
    bool wasRecentlySeen(uint32_t hash) const { return dedup.contains(hash); }
    void rememberFrame(uint32_t hash) { dedup.remember(hash); }
};

extern MeshCoreCompanion meshCoreCompanion;

#endif // MESHTASTIC_ENABLE_MESHCORE_COMPANION
