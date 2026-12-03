// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#pragma once

#include "MeshCoreConfig.h"
#include "MeshCoreDedup.h"
#include "MeshCoreRegionMap.h"
#include "MeshCoreRepeaterNames.h"
#include "configuration.h"
#include <stddef.h>
#include <stdint.h>

#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER

/**
 * Minimal, protocol-agnostic relay for MeshCore (meshcore-dev/MeshCore) LoRa frames.
 *
 * MeshCore frames carry no Meshtastic PacketHeader: the on-air bytes are exactly its own
 * 1-byte packet header (route type in bits 0-1, payload type in bits 2-5, version in bits 6-7),
 * optionally 4 bytes of transport codes, one path_len byte, the path, then the payload. Flood
 * frames are relayed transparently (never decrypted - MeshCore does the same in its own
 * simple_repeater example), with dedup and a hop-count bound. This only makes sense when the
 * Meshtastic node is on the same frequency and spreading factor as the MeshCore network.
 *
 * Known limitation: the two protocols are not fully distinguishable by header bytes alone (both
 * look random). A MeshCore-looking frame that is NOT addressed to/from us could still be a
 * Meshtastic unicast between two other nodes (a few percent of overheard DMs by length); those
 * are sniffed instead of routed. Broadcasts and DMs to/from this node are never misclassified.
 *
 * Scope note: like MeshCore's own repeaters, the relay enforces region scoping through its region map
 * (MeshCoreRegionMap: transport codes vs REGION_DENY_FLOOD); with an empty map it forwards scoped
 * floods too, the same trust model as a MeshCore repeater blind to the MAC. ADVERT signatures are
 * verified before forwarding.
 */
// Direct-neighbour table fed by the ADVERTs the relay hears. With a companion the contact table already holds them, so
// the relay keeps its own only when there is none.
#ifndef MESHTASTIC_ENABLE_MESHCORE_NEIGHBORS
#define MESHTASTIC_ENABLE_MESHCORE_NEIGHBORS (MESHTASTIC_ENABLE_MESHCORE_RELAY && !MESHTASTIC_ENABLE_MESHCORE_COMPANION)
#endif

class MeshCoreRepeater
{
  public:
    static constexpr size_t MAX_FRAME_LEN = 255; // MeshCore MAX_TRANS_UNIT

    /**
     * path_len byte of a flood we originate: no hops yet, path hashes of the configured size (upper bits = hash size - 1).
     * The sender picks the size and every repeater appends hashes of that size, so this is what clients show as the path
     * width. Two bytes unless /mtc MESHCORE PATHSIZE says otherwise.
     */
    static uint8_t ownFloodPathLenByte() { return (uint8_t)((ownPathHashSize - 1) << 6); }
    static uint8_t getOwnPathHashSize() { return ownPathHashSize; }
    static void setOwnPathHashSize(uint8_t bytes)
    {
        if (MeshCoreConfig::validPathHashSize(bytes))
            ownPathHashSize = bytes;
    }

    /** MeshCore MAX_PATH_SIZE: the flood path budget in bytes, shared by every MeshCore node. */
    static constexpr size_t MAX_PATH_SIZE = 64;

    /** Longest name an ADVERT can carry: its app data is one flags byte plus the name (MAX_ADVERT_DATA_SIZE). */
    static constexpr size_t ADVERT_NAME_MAX = 31;

    /** Parsed view of a MeshCore frame header (see MeshCore Dispatcher::tryParsePacket). */
    struct FrameInfo {
        uint8_t route_type;   // 0x00 transport-flood, 0x01 flood, 0x02 direct, 0x03 transport-direct
        uint8_t payload_type; // PAYLOAD_TYPE_* (0x00-0x0B, 0x0F)
        uint8_t payload_ver;  // must be 0 (PAYLOAD_VER_1)
        uint8_t path_hash_size;
        uint8_t path_hash_count;
        uint8_t header_len;  // bytes consumed by header + transport codes + path
        uint8_t payload_len; // remaining bytes
    };

    /**
     * True if the raw LoRa frame looks like a valid MeshCore packet. Conservative on purpose:
     * must be >= 2 bytes, <= 255, payload version 0, a known payload type, and a valid path_len
     * byte (path mode 3 is reserved). Encrypted payloads must also have MeshCore's shape: a MAC and whole 16-byte AES
     * blocks, which every real MeshCore packet has and a Meshtastic frame misread as one almost never does.
     * A frame whose Meshtastic to/from NodeNum equals ourNodeNum
     * is never MeshCore (crc32(pubkey) collision odds are 2^-32), so a Meshtastic unicast to or
     * from this node is kept out of the sniffer even when its bytes happen to parse.
     */
    static bool looksLikeMeshCoreFrame(const uint8_t *raw, size_t len, uint32_t ourNodeNum, FrameInfo *out);

    /** Parse a MeshCore frame header. Returns false if the frame is malformed. */
    static bool parse(const uint8_t *raw, size_t len, FrameInfo *out);

    /** FNV-1a over payload_type + payload only (path variants hash equal). 0 is never returned. */
    static uint32_t hashFrame(const uint8_t *raw, size_t len, const FrameInfo &info);

    /**
     * Handle a received MeshCore frame (raw bytes as demodulated). Sniffs always; relays floods if enabled. airtimeMs is the
     * frame's on-air time (RadioInterface::getPacketTime), used to size the adaptive relay delay.
     *
     * Returns false when the firewall dropped the frame (a /mtc DROP rule, an ignored node, a rate limit): nothing else, the
     * companion included, should see it. True for everything else, even a frame that is not MeshCore at all.
     */
    bool handleReceivedFrame(const uint8_t *raw, size_t len, float snr, uint32_t airtimeMs);

    /** True when at least one raw MeshCore frame is queued for transmission. */
    bool hasPendingFrame() const;

    /** True when one of our own frames (ADVERT, discovery reply, companion text) is still queued. */
    bool hasPendingOwnFrame() const;

    /** True when a queued frame's adaptive delay has elapsed (and the post-TX hold-off is over): it may go out now. */
    bool isRelayDue() const;

    /** Milliseconds until a queued frame can go out (0 when one is due or nothing is queued). */
    uint32_t relayDueInMs() const;

    /**
     * Pick the frame to send next and copy it into buf; returns its length (0 if none). Due frames go first, best
     * priority first (routed traffic, then our own frames, then floods with the fewest hops). An ADVERT is only
     * signature-checked here, as late as possible and with the radio listening; a bad one is dropped and the next
     * frame is tried. The pick stays selected for pendingIsOwn(), markRelayed() and clearPendingFrame().
     */
    size_t takePendingFrame(uint8_t *buf, size_t bufLen);

    /** True when the frame picked by takePendingFrame() is one of ours rather than a relayed flood. */
    bool pendingIsOwn() const;

    /** Remove the picked frame (sent or refused): folds a relayed flood's dupe sample into the contention estimate. */
    void clearPendingFrame();

    /** Drop the picked frame without sending it (TX refused for good): not a contention sample, its hash is forgotten. */
    void dropPendingFrame();

    /** The picked frame went on air: counts it and keeps the contention estimate from going stale. */
    void markRelayed();

    /**
     * Something was transmitted: hold the next MeshCore frame back a few random slots, like Meshtastic's own post-TX
     * delay, and forget the busy-channel backoff.
     */
    void afterTransmit(uint32_t slotMs);

    /**
     * The channel (or the radio) was busy for a due frame: milliseconds to wait before the next attempt. A random number
     * of slots whose range doubles with every consecutive deferral, so repeaters that heard the same packet do not
     * come back together the moment the channel frees up.
     */
    uint32_t busyBackoffMs(uint32_t slotMs);

    /**
     * Install this node's MeshCore identity from its 32-byte Ed25519 seed (public key is derived). Returns false, and
     * installs nothing, for a key MeshCore rejects: a public key starting 0x00 or 0xFF (Identity::validatePrivateKey).
     */
    bool setIdentitySeed(const uint8_t seed[32]);

    /// MeshCore node types an ADVERT can announce (AdvertDataHelpers.h). A chat node is a companion people can message; a
    /// repeater is infrastructure that MeshCore apps will not start a conversation with.
    static constexpr uint8_t ADV_TYPE_CHAT = 0x01;
    static constexpr uint8_t ADV_TYPE_REPEATER = 0x02;
    static constexpr uint8_t ADV_TYPE_ROOM = 0x03;

    /// What a Meshtastic device role announces itself as: ROUTER, ROUTER_LATE and REPEATER are repeaters, every other role
    /// is a chat node. role is a meshtastic_Config_DeviceConfig_Role value.
    static uint8_t nodeTypeForRole(int role);

    /// Node type our ADVERTs and discovery replies announce. Repeater until set.
    void setNodeType(uint8_t type) { nodeType = type; }
    uint8_t getNodeType() const { return nodeType; }

    bool hasIdentity() const { return hasIdentityKey; }
    const uint8_t *getIdentityPub() const { return identityPub; }
    const uint8_t *getIdentitySeed() const { return identitySeed; }

    /**
     * Relay alias: a second Ed25519 identity derived from the same seed. MeshCore applications only name a path hop
     * from a contact they hold as a repeater, and our chat ADVERT already claims the main key as a chat node. When the
     * node relays while announcing itself as chat, the hash it appends to the path is the alias prefix and its ADVERT is
     * a repeater one, so the hop resolves to this node's name. A repeater-typed main identity needs no alias.
     *
     * aliasEnabled is written by the ADVERT thread and read by the relay thread. A relay that reads it mid-toggle puts
     * either hash on the path, and both are ours, so no synchronisation is needed.
     */
    bool hasAliasIdentity() const { return hasAliasKey; }
    const uint8_t *getAliasPub() const { return aliasPub; }
    void setAliasEnabled(bool on) { aliasEnabled = on; }
    bool usesAlias() const { return aliasEnabled && hasAliasKey; }

    /** Public key whose prefix goes on the path: the alias when enabled, else our main key. */
    const uint8_t *pathPub() const { return usesAlias() ? aliasPub : identityPub; }

    /** True when this node forwards MeshCore frames at all: the relay mode decides, and under AUTO the role and rebroadcast
     * policy. */
    bool canRelay() const;

    /// Relay policy Nexus sets: AUTO follows the role and rebroadcast policy, OFF never relays, ON relays regardless.
    void setRelayMode(MeshCoreConfig::RelayMode mode) { relayMode = mode; }
    MeshCoreConfig::RelayMode getRelayMode() const { return relayMode; }

    /// How many repeaters a flood may have crossed before we stop relaying it: any flood, an unscoped one (no region), an ADVERT.
    void setFloodLimits(uint8_t general, uint8_t unscoped, uint8_t advert)
    {
        floodMax = general;
        floodMaxUnscoped = unscoped;
        floodMaxAdvert = advert;
    }
    uint8_t getFloodMax() const { return floodMax; }
    uint8_t getFloodMaxUnscoped() const { return floodMaxUnscoped; }
    uint8_t getFloodMaxAdvert() const { return floodMaxAdvert; }

    const MeshCoreRegionMap &getRegionMap() const { return regionMap; }
    MeshCoreRegionMap &getRegionMap() { return regionMap; }

    /** Check an ADVERT payload's Ed25519 signature over pub_key || timestamp || app_data. */
    static bool verifyAdvert(const uint8_t *payload, size_t payloadLen);

    /** What the signature caches already know about an ADVERT payload, without running Ed25519. */
    enum class AdvertVerdict : uint8_t { UNKNOWN, GENUINE, FORGED };
    static constexpr size_t ADVERT_DIGEST_LEN = 16;
    /** The digest an ADVERT payload is cached under (truncated SHA-256). */
    static void advertDigest(const uint8_t *payload, size_t payloadLen, uint8_t out[ADVERT_DIGEST_LEN]);
    static AdvertVerdict cachedAdvertVerdict(const uint8_t digest[ADVERT_DIGEST_LEN]);
    static AdvertVerdict cachedAdvertVerdict(const uint8_t *payload, size_t payloadLen);

    /** Ed25519 verifications actually run; a payload already proven good or bad is answered from a small cache instead. */
    static uint32_t advertSignatureChecks;

    /** Empty the caches of verified and rejected ADVERT payloads (tests start from a clean slate). */
    static void forgetVerifiedAdverts();

    /**
     * Encode an ADVERT for this node, signed over pub||timestamp||app_data exactly as MeshCore's Mesh::createAdvert does.
     * flood=false gives a zero-hop advert (route DIRECT, empty path) that only direct neighbours hear, like a MeshCore
     * repeater's local advert. asRepeater signs it with the relay alias and announces ADV_TYPE_REPEATER, whatever
     * nodeType says. Returns the frame length, or 0 if it does not fit or there is no alias to sign with.
     */
    size_t buildAdvert(uint8_t *out, size_t outLen, const char *name, uint32_t timestamp, bool flood, bool asRepeater = false);

    /**
     * Queue one of our own frames (ADVERT, discovery reply, companion text), due after delayMs. Not counted as a relay
     * and not folded into the contention estimate. When the queue is full it takes the place of the worst queued flood;
     * returns false if there is none to give way (the queue holds only routed traffic and our own frames).
     */
    bool queueOwnFrame(const uint8_t *raw, size_t len, uint32_t delayMs = 0);

    /** Frames the relay can hold at once (ZephCore queues 32; floods are redundant, so a handful is enough here). */
    static constexpr size_t QUEUE_SIZE = 8;

    /// One node that answered our NODE_DISCOVER_REQ (MeshCore's discover.neighbors): always a zero-hop peer.
    struct DiscoveredPeer {
        uint8_t pub[32]; // Ed25519 public key, MeshCore's PUB_KEY_SIZE
        uint8_t type;    // ADV_TYPE_* the responder announced
        int8_t snrX4;    // the SNR the responder measured on our request, x4, as it reports it
        float rxSnr;     // the SNR we measured on its answer: the link we actually hear
        uint32_t atMs;   // Time::getMillis() when the answer arrived
    };

    /** One scan collects at most this many peers; the table is static, never on the stack. */
    static constexpr size_t DISCOVER_RESULTS_MAX = 16;
    /** Every MeshCore node type: chat(1), repeater(2), room(3), sensor(4) as a bitmask. */
    static constexpr uint8_t DISCOVER_FILTER_ALL = 0x1E;

    /**
     * Send a zero-hop NODE_DISCOVER_REQ with a fresh random tag and collect the matching answers for windowMs.
     * Asking needs no identity key (only answering does). False when a scan is already running or the request
     * could not be queued.
     */
    bool startDiscover(uint32_t windowMs, uint8_t filterMask = DISCOVER_FILTER_ALL);

    /** True while a scan is accepting answers. */
    bool discoverRunning() const { return discoverActive; }

    /** The tag of the running scan (0 when none); answers carrying another tag are ignored. */
    uint32_t discoverTag() const { return discoverActive ? discoverActiveTag : 0; }

    /** When the running scan stops taking answers (compare with Throttle::deadlinePassed). Meaningless without a scan. */
    uint32_t discoverDeadlineMs() const { return discoverUntilMs; }

    /** Copy the collected peers into out, end the scan and clear the table. Returns how many were copied. */
    size_t finishDiscover(DiscoveredPeer *out, size_t max);

    /**
     * Who is ignored, decided by the caller (Nexus passes its NIGN list). The argument is the node number a key maps to
     * (MeshCoreNodeStore::nodeNumForKey), the same one /mtc NIGN ADD takes. With none set nothing is ignored.
     */
    typedef bool (*IgnorePredicate)(uint32_t nodeNum);
    static void setIgnorePredicate(IgnorePredicate predicate) { ignorePredicate = predicate; }

    /**
     * The firewall (MeshCoreConfig::DROP_*, the advert gap and the hop rate): which frames are dropped before anything else
     * looks at them. Ignored nodes are dropped whatever these say.
     */
#if NEXUS_EXCLUDE_FIREWALL
    void setFirewall(uint8_t, uint8_t, uint8_t) {} // -DNEXUS_EXCLUDE_FIREWALL=1: no firewall in this build
#else
    void setFirewall(uint8_t dropMask, uint8_t advertGapMin, uint8_t hopRatePerMin);
#endif
    uint8_t getDropMask() const { return fwDropMask; }
    uint32_t getRuleDrops(size_t rule) const { return rule < MeshCoreConfig::DROP_RULE_COUNT ? fwRuleDrops[rule] : 0; }

    /// One direct neighbour as the relay heard it: a node whose own ADVERT arrived without crossing any repeater. node points
    /// into the relay's table: read it before the next service tick.
    struct NeighborView {
        const MeshCoreRepeaterName *node;
        uint32_t ageSecs;
    };
    static constexpr size_t NEIGHBOR_MAX = 40; // MeshCore's own repeater remembers 40 neighbours

    /** Copy the neighbours that are not ignored into out, most recently heard first. Returns how many. */
    size_t copyNeighbors(NeighborView *out, size_t max) const;

    /**
     * Check one waiting ADVERT's signature and file its sender as a neighbour. Called from the service tick, never from
     * the receive path: the check takes long enough to deafen the radio. Skipped while a frame waits to go on air.
     */
    void serviceNeighbors();

    /** Adaptive jitter factor in [0.40, 1.00] (0.5 before warmup), from the observed dupes. */
    float getFloodDelayFactor();

    // Counters for observability
    uint32_t rxSeen = 0, rxFlood = 0, rxDup = 0, rxDropped = 0, txRelayed = 0, txDropped = 0, rxDirectForUs = 0,
             discoverReplies = 0, rxIgnored = 0, rxRateLimited = 0;

    // Contention measurements: attempts that found the radio or the channel busy, and the airtime of MeshCore frames.
    uint32_t deferRadio = 0, deferChannel = 0, txAirtimeMs = 0, rxAirtimeMs = 0;

  private:
    static inline IgnorePredicate ignorePredicate = nullptr;

    // Keys of ignored nodes seen advertising, so their later traffic can be recognised by the path hash alone. A path hash
    // of one byte would name hundreds of innocent nodes, so only two- and three-byte hashes are matched.
    static constexpr size_t IGNORED_CACHE_SIZE = 8;
    static constexpr size_t IGNORED_PREFIX_LEN = 3;
    struct IgnoredPrefix {
        uint8_t prefix[IGNORED_PREFIX_LEN];
        uint32_t nodeNum = 0; // 0 marks a free slot
    };
    IgnoredPrefix ignoredCache[IGNORED_CACHE_SIZE];
    uint8_t ignoredNext = 0;

    uint8_t fwDropMask = 0;
    uint8_t fwAdvertGapMin = 0;
    uint8_t fwHopRatePerMin = 0;
    uint32_t fwRuleDrops[MeshCoreConfig::DROP_RULE_COUNT] = {};

    // Last time a genuine advert of each of the latest keys was kept, and how many frames each neighbouring repeater got
    // through. The firewall never runs Ed25519 itself: an advert not yet proven waits as the key's candidate until the
    // companion or the relay has checked it, and only then opens the gap, dated from when it arrived.
    static constexpr size_t ADVERT_SEEN_SIZE = 16;
    struct AdvertSeen {
        uint32_t key = 0;
        uint32_t atMs = 0;
        bool gapOpen = false;
        bool hasCandidate = false;
        uint32_t candidateAtMs = 0;
        uint8_t candidate[ADVERT_DIGEST_LEN] = {};
    };
    AdvertSeen advertSeen[ADVERT_SEEN_SIZE];
    uint8_t advertSeenNext = 0;
    static constexpr size_t HOP_RATE_SIZE = 8;
    struct HopRate {
        uint8_t prefix[3] = {0};
        uint8_t size = 0;
        uint8_t count = 0;
        uint32_t windowStartMs = 0;
    };
    HopRate hopRates[HOP_RATE_SIZE];
    uint8_t hopRatesNext = 0;

    /** The receive path past the firewall. */
    void processFrame(const uint8_t *raw, size_t len, float snr, uint32_t airtimeMs);

    // The firewall lives in MeshCoreFirewall.cpp. Without it (-DNEXUS_EXCLUDE_FIREWALL=1) nothing is filtered.
#if NEXUS_EXCLUDE_FIREWALL
    bool frameFiltered(const uint8_t *, const FrameInfo &) { return false; }
    static bool nodeIgnored(uint32_t) { return false; }
#else
    /** True when the firewall drops this frame; counts it against the rule that did. */
    bool frameFiltered(const uint8_t *raw, const FrameInfo &info);
    bool rateLimited(const uint8_t *raw, const FrameInfo &info);
    /** True when this key already sent a genuine advert within the gap; files a not-yet-proven one as its candidate. */
    bool advertWithinGap(const uint8_t *payload, size_t payloadLen);
    AdvertSeen &advertSlotFor(uint32_t key);

    /** True when the frame comes from an ignored node: its ADVERT or anonymous request, a message whose one-byte source hash
     * is one's, or a flood whose last hop is one. */
    bool isIgnoredSource(const uint8_t *raw, const FrameInfo &info);
    void rememberIgnored(const uint8_t *pub, uint32_t num);
    static bool nodeIgnored(uint32_t nodeNum) { return ignorePredicate && ignorePredicate(nodeNum); }
#endif

#if MESHTASTIC_ENABLE_MESHCORE_NEIGHBORS
    // ADVERT payload up to the end of the longest app data, enough to check the signature and read the name.
    static constexpr size_t NEIGHBOR_PAYLOAD_MAX = 32 + 4 + 64 + 32;
    static constexpr size_t NEIGHBOR_PENDING_MAX = 4;
    static constexpr uint32_t NEIGHBOR_PENDING_TTL_MS = 120000;
    struct PendingAdvert {
        uint8_t payload[NEIGHBOR_PAYLOAD_MAX];
        uint8_t len = 0; // 0 marks a free slot
        float snr = 0;
        uint32_t atMs = 0;
    };
    PendingAdvert pendingAdverts[NEIGHBOR_PENDING_MAX];
    // The same compact table the companion names repeaters with: key prefix, node number, a short name, how it was heard.
    MeshCoreRepeaterNames<NEIGHBOR_MAX> neighbors;

    /** A zero-hop ADVERT was heard: keep it until serviceNeighbors() has checked its signature. */
    void noteDirectAdvert(const uint8_t *raw, const FrameInfo &info, float snr);
    void storeNeighbor(const PendingAdvert &adv);
#endif

    static constexpr uint8_t MAX_PATH_HASH_SIZE = 3; // MeshCore allows 1..3
    static constexpr uint8_t MAX_PATH_HASH_COUNT = 63;
    // MeshCore SimpleMeshTables: a ring of the last 160 packet hashes, with no time expiry. A copy arriving late (slow SF,
    // many hops) must still be recognised, or it would be relayed a second time.
    static constexpr size_t DEDUP_ENTRIES = 160;

    // MeshCore's flood_max, flood_max_unscoped and flood_max_advert (NodePrefs.h): a flood is not forwarded once it has crossed
    // this many repeaters. The defaults are MeshCore's own; /mtc MESHCORE FLOODMAX changes them.
    uint8_t floodMax = MeshCoreConfig::DEFAULT_FLOOD_MAX;
    uint8_t floodMaxUnscoped = MeshCoreConfig::DEFAULT_FLOOD_MAX_UNSCOPED;
    uint8_t floodMaxAdvert = MeshCoreConfig::DEFAULT_FLOOD_MAX_ADVERT;
    /// Why a flood must not be relayed because of its depth, or nullptr when its depth is fine.
    const char *floodDepthVerdict(const FrameInfo &info) const;

    static inline uint8_t ownPathHashSize = MeshCoreConfig::DEFAULT_PATH_HASH_SIZE;

    // Adaptive relay delay (design follows ZephCore's ContentionTracker / computeAdaptiveFloodDelay,
    // MIT): jitter is 20ms + rand(0, 5 x airtime x factor), capped at 6 x airtime and 2000ms;
    // hearing a duplicate of the pending frame postpones it by 0.2 x airtime per dupe, capped at
    // 12 x airtime / 2000ms cumulative.
    static constexpr uint32_t DELAY_FLOOR_MS = 20;
    static constexpr float JITTER_AIRTIME_MULT = 5.0f;
    static constexpr float JITTER_AIRTIME_CAP = 6.0f;
    static constexpr uint32_t JITTER_CAP_MS = 2000;
    static constexpr float REACTIVE_BACKOFF_AIRTIME = 0.2f;
    static constexpr float REACTIVE_AIRTIME_CAP = 12.0f;
    static constexpr uint32_t REACTIVE_HARD_CAP_MS = 2000;
    static constexpr uint32_t DUPE_WINDOW_MS = 10000;
    // An own frame (advert, reply) that has waited this long past its due time, held back by the duty cycle or a busy channel,
    // is dropped: it is stale by then, and a queue full of them would leave no slot for relaying.
    static constexpr uint32_t OWN_EXPIRY_MS = 10UL * 60 * 1000;

    // Contention estimate: EMA (x256 fixed point) of the per-relay dupe counts.
    static constexpr int EMA_SHIFT = 3;      // alpha = 1/8
    static constexpr int WARMUP_SAMPLES = 4; // samples before the EMA is trusted
    static constexpr float MIN_FLOOD_FACTOR = 0.40f;
    static constexpr float MAX_FLOOD_FACTOR = 1.00f;
    static constexpr float FLOOD_EST_HALFPOINT = 4.0f; // factor = 0.60 at est = 4
    // The estimate decays when the relay goes idle: one 1/8 step per period once the relay has
    // been quiet for STALE_MS, applied lazily whenever the factor is read (no timer).
    static constexpr uint32_t STALE_MS = 300000;
    static constexpr uint32_t DECAY_PERIOD_MS = 5000;
    static constexpr uint32_t MAX_DECAY_CATCHUP = 8;

    // Queue order: routed traffic first, then our own frames, then floods by hop count (fewest first, as ZephCore).
    static constexpr uint8_t PRIORITY_DIRECT = 0;
    static constexpr uint8_t PRIORITY_OWN = 1;
    static constexpr uint8_t PRIORITY_FLOOD_BASE = 2;

    // Busy-channel backoff and post-TX hold-off are counted in slots; never less than MIN_SLOT_MS, because the fast
    // presets have sub-10 ms slots that would turn the retry into a spin.
    static constexpr uint32_t MIN_SLOT_MS = 20;
    static constexpr uint8_t BUSY_BACKOFF_MAX_EXP = 4; // widest window: 2^4 = 16 slots
    static constexpr uint8_t HOLDOFF_MAX_SLOTS = 3;

    /** One queued frame together with what the contention estimate needs from it: its dupes are the sample. */
    struct QueuedFrame {
        uint8_t data[MAX_FRAME_LEN];
        uint8_t len = 0; // 0 marks a free slot
        bool own = false;
        bool needsVerify = false; // ADVERT whose signature is still to be checked
        uint8_t priority = 0;
        uint8_t dupeCount = 0;
        uint16_t reactiveAddedMs = 0;
        uint32_t hash32 = 0;
        uint32_t firstSeenMs = 0;
        uint32_t deadlineMs = 0;
        uint32_t airtimeMs = 0;
    };

    MeshCoreDedup<DEDUP_ENTRIES> dedup; // hashFrame() never returns 0, the empty-slot marker

    QueuedFrame queue[QUEUE_SIZE];
    int selected = -1;         // index picked by takePendingFrame(), -1 when none
    uint32_t selectedHash = 0; // identity of that pick: a radio event in between may evict it and reuse its slot
    // Start + length rather than an absolute deadline: a deadline is only meaningful for 2^31 ms, so after ~24 days
    // without a transmission it would look like it lies ahead again and block the relay for another ~24 days.
    uint32_t holdoffStartMs = 0;
    uint32_t holdoffLenMs = 0; // 0 = no holdoff armed
    bool holdoffActive() const;
    uint8_t busyAttempts = 0;

    // This node's MeshCore identity (Ed25519). The seed is the secret; the public key is derived from it.
    uint8_t identitySeed[32] = {0};
    uint8_t identityPub[32] = {0};
    bool hasIdentityKey = false;
    uint8_t nodeType = ADV_TYPE_REPEATER;
    // Written by the command thread, read by the relay thread. One byte, so no lock, as with aliasEnabled.
    MeshCoreConfig::RelayMode relayMode = MeshCoreConfig::RELAY_AUTO;
    MeshCoreRegionMap regionMap;

    // Second identity for the path, derived from the same seed (see the public accessors).
    uint8_t aliasSeed[32] = {0};
    uint8_t aliasPub[32] = {0};
    bool hasAliasKey = false;
    bool aliasEnabled = false;

    uint32_t emaX256 = 0;
    uint16_t finalizedSamples = 0;
    uint32_t lastRelayMs = 0;
    uint32_t lastDecayMs = 0;

    bool wasRecentlySeen(uint32_t hash) const;
    void rememberFrame(uint32_t hash);

    // A MeshCore repeater answers neighbour discovery at most 4 times per 2 minutes (simple_repeater discover_limiter).
    static constexpr uint8_t DISCOVER_MAX_REPLIES = 4;
    static constexpr uint32_t DISCOVER_WINDOW_MS = 120000;
    uint32_t discoverWindowStartMs = 0;
    uint8_t discoverRepliesInWindow = 0;

    // The scan we started (MeshCore simple_repeater's discover.neighbors). One at a time; the answers are kept in
    // a member table rather than a local, so the buffer never lands on a thread stack.
    bool discoverActive = false;
    uint32_t discoverActiveTag = 0;
    uint32_t discoverUntilMs = 0;
    DiscoveredPeer discoverTable[DISCOVER_RESULTS_MAX] = {};
    uint8_t discoverCount = 0;

    /** Note a NODE_DISCOVER_RESP that matches the running scan. Never consumes the frame. */
    void handleDiscoverResponse(const uint8_t *raw, const FrameInfo &info, float snr);

    /** Our path hash (prefix of the public key) is the first hop of this direct frame's path. */
    bool isNextHopForUs(const uint8_t *raw, const FrameInfo &info) const;

    /**
     * Copy raw into out with its path rewritten: append our path hash (flood forward, Mesh::routeRecvPacket) or
     * drop the first hop (direct forward, Mesh::removeSelfFromPath). Returns the new length, 0 if it does not fit.
     */
    size_t rewritePath(const uint8_t *raw, size_t len, const FrameInfo &info, bool appendSelf, uint8_t *out, size_t outLen) const;

    /** MeshCore floods only these payload types, each with a minimum payload (Mesh::onRecvPacket). */
    static bool isFloodForwardable(const FrameInfo &info);

    /** Zero-hop CONTROL frame: answer a NODE_DISCOVER_REQ for repeaters with our public key. */
    void handleControl(const uint8_t *raw, size_t len, const FrameInfo &info, float snr, uint32_t airtimeMs);
    void handleDirect(const uint8_t *raw, size_t len, const FrameInfo &info, float snr, uint32_t airtimeMs);
    /** TRACE: when the next hash in its payload list is ours, append our receive SNR to the path and forward it. */
    void handleTrace(const uint8_t *raw, size_t len, const FrameInfo &info, float snr, uint32_t airtimeMs);
    /** MULTIPART ACK for us as next hop: forward it as a plain direct ACK. */
    void handleMultipartAck(const uint8_t *raw, size_t len, const FrameInfo &info, uint32_t airtimeMs);
    static uint32_t directDelayMs(uint32_t airtimeMs);
    void onDupeHeard(uint32_t hash);

    /** Derive the relay alias from the installed seed (deterministic: nothing extra to persist). */
    void deriveAliasIdentity();

    /** True when pub starts with any identity we ever held: an ADVERT of ours that came back, even across a role change. */
    bool isOwnIdentity(const uint8_t *pub, size_t len) const;

    /** True when hash is a path hop that names us: the main key, plus the alias once we announce it. */
    bool isPathHopForUs(const uint8_t *hash, size_t len) const;

    /** Queue one NODE_DISCOVER_RESP for one of our identities, subject to the discovery rate limit. */
    bool queueDiscoverReply(const uint8_t pub[32], uint8_t type, bool prefixOnly, float snr, const uint8_t tag[4],
                            uint32_t airtimeMs);

    /** Queue a frame to relay; false (and nothing remembered) when the queue is full of better frames. */
    bool queueRelay(const uint8_t *raw, size_t len, uint32_t hash32, uint32_t airtimeMs, uint32_t delayMs, uint8_t priority,
                    bool needsVerify = false);
    /** Index of a free slot, evicting the worst queued flood that ranks below `priority` if none is free; -1 if none. */
    int claimSlot(uint8_t priority);
    /** Index of the frame to send next: best priority among the due ones, else the soonest to become due. -1 if empty. */
    int pickNext() const;
    void release(int index);
    /** Drop a frame that never went on air: forget its hash so a later copy may be relayed, and count it dropped. */
    void discardUnsent(int index);
    /** Index of the frame takePendingFrame() picked (or would pick), -1 if it is gone from the queue. */
    int selectedIndex() const;
    /** Drop floods that waited longer than a copy of them could still matter (they were never forwarded). */
    void expireStale();
    void foldContentionSample(const QueuedFrame &f);
    void applyLazyDecay();
    uint32_t adaptiveDelayMs(uint32_t airtimeMs);
};

#endif // MESHTASTIC_ENABLE_MESHCORE_SNIFFER
