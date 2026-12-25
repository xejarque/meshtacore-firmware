// Unit tests for src/mesh/MeshCoreRepeater.{h,cpp} - MeshCore frame detection (sniffer) and the
// transparent flood relay.
//
// The code is compile-time gated and the native test build compiles src/ with the flags off, so
// its translation unit is empty there. This suite defines the flags and includes the .cpp
// directly; the flag-off copy contributes no symbols, so nothing collides.
//
// The false-positive half of the suite is the important one: with the sniffer enabled on a real
// node, a Meshtastic frame misread as MeshCore is swallowed instead of routed - and flood-relayed
// as garbage into the MeshCore network. The relay half covers the path-independent dedupe (one
// re-emission per packet, not per path variant) and the ZephCore 1.18.3 relay timing (slot draw sized by contention).
#define MESHTASTIC_ENABLE_MESHCORE_SNIFFER 1
#define MESHTASTIC_ENABLE_MESHCORE_RELAY 1
#define MESHTASTIC_ENABLE_MESHCORE_NEIGHBORS 1
#include "mesh/ContentionStats.h"
#include "mesh/MeshCoreFirewall.cpp"
#include "mesh/MeshCoreRepeater.cpp"

#include "Arduino.h"
#include "TestUtil.h"
#include <unity.h>

// Our NodeNum (crc32 of our public key in real life - arbitrary but fixed here).
static const uint32_t kOurNodeNum = 0x12345678;

// MeshCore payload types used below (mirrors of the MC_PAYLOAD_TYPE_* values in the .cpp).
static const uint8_t kTxtMsg = 0x02;
static const uint8_t kAdvert = 0x04;

// Airtime reported for test frames; the adaptive delay scales with it (see test expectations).
static const uint32_t kAirtimeMs = 100;

void test_stats_command_matches_only_the_bare_command()
{
    TEST_ASSERT_TRUE(isStatsCommand("/stats"));
    TEST_ASSERT_TRUE(isStatsCommand("  /stats \n"));
    TEST_ASSERT_FALSE(isStatsCommand("/stats now"));
    TEST_ASSERT_FALSE(isStatsCommand("/statsx"));
    TEST_ASSERT_FALSE(isStatsCommand("hello /stats"));
    TEST_ASSERT_FALSE(isStatsCommand(""));
    TEST_ASSERT_FALSE(isStatsCommand(nullptr));
}

void test_stats_reply_fits_a_meshcore_text()
{
    ContentionStats s;
    s.mtRxGood = 1234;
    s.mtRxBad = 56;
    s.mtTxGood = 789;
    s.mtCadBusy = 321;
    s.mcSeen = 4321;
    s.mcDup = 2100;
    s.mcRelayed = 987;
    s.mcDropped = 12;
    s.mcDeferChannel = 654;
    s.mcDeferRadio = 32;
    s.mtTxAirtimeMs = 120000;
    s.mtRxAirtimeMs = 900000;
    s.mcTxAirtimeMs = 60000;
    s.mcRxAirtimeMs = 700000;
    s.channelUtilPercent = 12.4f;
    s.txUtilPercent = 3.2f;
    char buf[161];
    const size_t n = formatContentionStats(buf, sizeof(buf), s);
    TEST_ASSERT_GREATER_THAN(0, n);
    TEST_ASSERT_LESS_THAN(161, n);
    TEST_ASSERT_EQUAL_UINT32(strlen(buf), n);
    TEST_ASSERT_NOT_NULL(strstr(buf, "MT rx 1234 bad 56 tx 789 cad 321"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "MC seen 4321 dup 2100 relay 987 drop 12 busy 654+32"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "air s MT 120/900 MC 60/700"));
}

void test_stats_reply_is_cut_to_a_small_buffer()
{
    ContentionStats s;
    char buf[16];
    const size_t n = formatContentionStats(buf, sizeof(buf), s);
    TEST_ASSERT_EQUAL_UINT32(sizeof(buf) - 1, n);
    TEST_ASSERT_EQUAL_UINT32(n, strlen(buf));
}

void setUp(void)
{
    MeshCoreRepeater::setIgnorePredicate(nullptr);
    MeshCoreRepeater::forgetVerifiedAdverts();
    Time::setTestMillis(1000);
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;
}

void tearDown(void)
{
    Time::useRealClock();
}

// --- frame builders ---

// MeshCore flood frame: 1 header byte, 1 path_len byte, hashCount x hashSize path bytes, payload.
// pathFill and payloadFill are independent: MeshCore rewrites the path at every hop, so path
// variants of one packet must hash equal (dedupe) while distinct packets must not.
static size_t makeFloodFrame(uint8_t *buf, uint8_t payloadType, uint8_t hashCount, uint8_t hashSize, uint8_t pathFill,
                             uint8_t payloadFill, uint8_t payloadLen = 8)
{
    size_t i = 0;
    buf[i++] = (payloadType << 2) | 0x01; // ver 0, route FLOOD
    buf[i++] = (uint8_t)(((hashSize - 1) << 6) | hashCount);
    for (uint8_t h = 0; h < hashCount * hashSize; h++)
        buf[i++] = pathFill + h;
    for (uint8_t p = 0; p < payloadLen; p++)
        buf[i++] = (uint8_t)(payloadFill ^ (0x40 + p));
    return i;
}

// MeshCore transport-flood frame: additionally carries two uint16 transport codes after the header.
static size_t makeTransportFloodFrame(uint8_t *buf, uint8_t payloadType, uint8_t hashCount)
{
    size_t i = 0;
    buf[i++] = (payloadType << 2) | 0x00; // ver 0, route TRANSPORT_FLOOD
    buf[i++] = 0x01;
    buf[i++] = 0x00; // transport code 1
    buf[i++] = 0x02;
    buf[i++] = 0x00;               // transport code 2
    buf[i++] = (uint8_t)hashCount; // path_len: mode 0, hash_size 1
    for (uint8_t h = 0; h < hashCount; h++)
        buf[i++] = (uint8_t)(0x80 + h);
    for (uint8_t p = 0; p < 4; p++)
        buf[i++] = (uint8_t)(0xC0 + p);
    return i;
}

// Meshtastic on-air frame: PacketHeader (to/from/id LE, flags, channel, next_hop, relay_node) + payload.
static size_t makeMeshtasticFrame(uint8_t *buf, uint32_t to, uint32_t from, uint32_t id, uint8_t payloadLen = 4)
{
    size_t i = 0;
    buf[i++] = to & 0xFF;
    buf[i++] = (to >> 8) & 0xFF;
    buf[i++] = (to >> 16) & 0xFF;
    buf[i++] = (to >> 24) & 0xFF;
    buf[i++] = from & 0xFF;
    buf[i++] = (from >> 8) & 0xFF;
    buf[i++] = (from >> 16) & 0xFF;
    buf[i++] = (from >> 24) & 0xFF;
    buf[i++] = id & 0xFF;
    buf[i++] = (id >> 8) & 0xFF;
    buf[i++] = (id >> 16) & 0xFF;
    buf[i++] = (id >> 24) & 0xFF;
    buf[i++] = 0x03; // flags: hop limit 3
    buf[i++] = 0x08; // channel hash
    buf[i++] = 0xFF; // next_hop: none
    buf[i++] = 0xFF; // relay_node: none
    for (uint8_t p = 0; p < payloadLen; p++)
        buf[i++] = (uint8_t)(0x50 + p);
    return i;
}

static void giveIdentity(MeshCoreRepeater &repeater); // defined with the identity tests below

// A TXT_MSG payload as MeshCore builds it: dest hash, src hash, 2-byte MAC, one 16-byte AES block.
static const uint8_t kTxtMsgPayloadLen = 1 + 1 + 2 + 16;

// --- parser / detector ---

void test_flood_frame_parses_with_expected_fields()
{
    uint8_t buf[64];
    size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0xAA, 0xAA, kTxtMsgPayloadLen);

    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, len, kOurNodeNum, &info));
    TEST_ASSERT_EQUAL_UINT8(0x01, info.route_type);
    TEST_ASSERT_EQUAL_UINT8(kTxtMsg, info.payload_type);
    TEST_ASSERT_EQUAL_UINT8(0, info.payload_ver);
    TEST_ASSERT_EQUAL_UINT8(1, info.path_hash_size);
    TEST_ASSERT_EQUAL_UINT8(2, info.path_hash_count);
    TEST_ASSERT_EQUAL_UINT8(4, info.header_len); // header + path_len + 2 path bytes
    TEST_ASSERT_EQUAL_UINT8(kTxtMsgPayloadLen, info.payload_len);
}

void test_transport_flood_frame_accounts_for_transport_codes()
{
    uint8_t buf[64];
    constexpr uint8_t kAck = 0x03; // four bytes of payload, as a real one
    size_t len = makeTransportFloodFrame(buf, kAck, 1);

    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, len, kOurNodeNum, &info));
    TEST_ASSERT_EQUAL_UINT8(0x00, info.route_type);
    TEST_ASSERT_EQUAL_UINT8(kAck, info.payload_type);
    TEST_ASSERT_EQUAL_UINT8(7, info.header_len); // header + 4 transport code bytes + path_len + 1 path byte
    TEST_ASSERT_EQUAL_UINT8(4, info.payload_len);
}

void test_malformed_frames_are_rejected()
{
    uint8_t buf[300];
    MeshCoreRepeater::FrameInfo info;

    // Too short / too long.
    buf[0] = (kTxtMsg << 2) | 0x01;
    TEST_ASSERT_FALSE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, 1, kOurNodeNum, &info));
    TEST_ASSERT_FALSE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, 256, kOurNodeNum, &info));

    // Payload version 1 is not MeshCore.
    buf[0] = (1 << 6) | (kTxtMsg << 2) | 0x01;
    buf[1] = 0x00;
    TEST_ASSERT_FALSE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, 8, kOurNodeNum, &info));

    // Unknown payload type (0x0C..0x0E are unused).
    buf[0] = (0x0C << 2) | 0x01;
    TEST_ASSERT_FALSE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, 8, kOurNodeNum, &info));

    // Path mode 3 is reserved.
    buf[0] = (kTxtMsg << 2) | 0x01;
    buf[1] = 0xC0;
    TEST_ASSERT_FALSE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, 8, kOurNodeNum, &info));

    // Path overruns the frame: count 10 x hash_size 3 = 30 bytes into an 8-byte frame.
    buf[1] = (uint8_t)(((3 - 1) << 6) | 10);
    TEST_ASSERT_FALSE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, 8, kOurNodeNum, &info));

    // Transport codes overrun the frame.
    buf[0] = (kAdvert << 2) | 0x00;
    TEST_ASSERT_FALSE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, 4, kOurNodeNum, &info));
}

// --- Meshtastic false positives ---

void test_meshtastic_broadcast_is_never_misread()
{
    uint8_t buf[64];
    // to == 0xffffffff: byte 0 = 0xff fails the MeshCore payload version check outright.
    size_t len = makeMeshtasticFrame(buf, 0xFFFFFFFF, 0x0BADF00D, 0x55667788);
    TEST_ASSERT_FALSE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, len, kOurNodeNum, NULL));
}

// A Meshtastic unicast whose to NodeNum happens to look like a MeshCore header (ver 0, type 1,
// flood route, empty path) would parse as MeshCore without the ourNodeNum veto - and would be
// flood-relayed as garbage. This is the damaging case the veto exists for.
void test_meshtastic_unicast_to_us_is_not_swallowed()
{
    uint8_t buf[64];
    const uint32_t to = 0x20000005; // LE bytes 05 00 00 20: parses as MeshCore flood
    // 6 payload bytes make the MeshCore payload (header 16 + 6 - 2 = 20 bytes) a whole cipher block after dest/src/MAC.
    size_t len = makeMeshtasticFrame(buf, to, 0x0BADF00D, 0x55667788, 6);

    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, len, 0, &info)); // hazard without the veto
    TEST_ASSERT_EQUAL_UINT8(0x01, info.route_type);                                 // ...and it is a flood: would relay

    TEST_ASSERT_FALSE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, len, to, &info)); // veto
}

void test_meshtastic_unicast_from_us_is_not_swallowed()
{
    uint8_t buf[64];
    const uint32_t to = 0x20000005; // parses as MeshCore flood
    size_t len = makeMeshtasticFrame(buf, to, kOurNodeNum, 0x55667788, 6);
    TEST_ASSERT_FALSE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, len, kOurNodeNum, NULL));
}

// Short MeshCore frames have no room for a Meshtastic header and must survive the veto even when
// their first bytes collide with our NodeNum.
void test_short_meshcore_frame_survives_veto()
{
    uint8_t buf[64];
    size_t len = makeFloodFrame(buf, 0x03, 2, 1, 0xAA, 0xAA); // an ACK, 12 bytes < 16
    TEST_ASSERT_LESS_THAN_UINT32(16, (uint32_t)len);
    // Construct the collision: raw[0..3] == ourNodeNum.
    uint32_t collision = buf[0] | (buf[1] << 8) | (buf[2] << 16) | ((uint32_t)buf[3] << 24);
    TEST_ASSERT_TRUE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, len, collision, NULL));
}

// Every encrypted MeshCore payload is routing hashes + 2-byte MAC + whole 16-byte AES blocks. A Meshtastic frame that
// happens to parse as MeshCore almost never has that shape, so it stays with the Meshtastic path instead of being relayed.
void test_encrypted_payload_needs_mac_and_whole_cipher_blocks()
{
    uint8_t buf[MeshCoreRepeater::MAX_FRAME_LEN];
    struct Case {
        uint8_t type;
        uint8_t fixedLen; // bytes before the cipher text: routing hashes + MAC
    };
    static const uint8_t kReq = 0x00, kResponse = 0x01, kAnonReq = 0x07, kPath = 0x08, kGrpTxt = 0x05, kGrpData = 0x06;
    const Case cases[] = {{kReq, 4}, {kResponse, 4}, {kTxtMsg, 4}, {kPath, 4}, {kAnonReq, 35}, {kGrpTxt, 3}, {kGrpData, 3}};
    for (const Case &c : cases) {
        size_t len = makeFloodFrame(buf, c.type, 1, 1, 0x10, 0x10, c.fixedLen + 16);
        TEST_ASSERT_TRUE_MESSAGE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, len, kOurNodeNum, NULL), "one block");
        len = makeFloodFrame(buf, c.type, 1, 1, 0x10, 0x10, c.fixedLen + 48);
        TEST_ASSERT_TRUE_MESSAGE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, len, kOurNodeNum, NULL), "three blocks");
        len = makeFloodFrame(buf, c.type, 1, 1, 0x10, 0x10, c.fixedLen + 15);
        TEST_ASSERT_FALSE_MESSAGE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, len, kOurNodeNum, NULL), "partial block");
        len = makeFloodFrame(buf, c.type, 1, 1, 0x10, 0x10, c.fixedLen); // MAC and nothing to decrypt
        TEST_ASSERT_FALSE_MESSAGE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, len, kOurNodeNum, NULL), "no cipher text");
    }

    // ADVERT is signed rather than block-structured, and an ACK carries whatever length its sender chose.
    size_t len = makeFloodFrame(buf, kAdvert, 1, 1, 0x10, 0x10, 100);
    TEST_ASSERT_TRUE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, len, kOurNodeNum, NULL));
    len = makeFloodFrame(buf, 0x03, 1, 1, 0x10, 0x10, 4);
    TEST_ASSERT_TRUE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, len, kOurNodeNum, NULL));
}

// The ordinary case the shape check exists for: a Meshtastic unicast between two other nodes, on a channel we hold no key
// for, whose first bytes parse as MeshCore. Without a MeshCore-shaped payload it is left to the Meshtastic path.
void test_meshtastic_unicast_between_others_is_not_misread()
{
    uint8_t buf[64];
    const uint32_t to = 0x20000005;                                    // parses as a MeshCore RESPONSE flood
    size_t len = makeMeshtasticFrame(buf, to, 0x0BADF00D, 0x55667788); // 4-byte payload: 18-byte MeshCore payload
    TEST_ASSERT_FALSE(MeshCoreRepeater::looksLikeMeshCoreFrame(buf, len, kOurNodeNum, NULL));
}

// --- relay policy (Fase B) ---

void test_flood_is_queued_for_relay_once_and_deduped()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];
    size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0xAA, 0xAA);

    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
    TEST_ASSERT_EQUAL_UINT32(0, repeater.txRelayed); // counted when it goes on air, not when queued

    repeater.markRelayed();
    repeater.clearPendingFrame();
    Time::advanceTestMillis(1000);

    // Same frame again: a MeshCore node re-flooded it to us; do not relay twice.
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxDup);
    TEST_ASSERT_EQUAL_UINT32(1, repeater.txRelayed);
}

// The key amplification regression: MeshCore appends a hop hash to the path on every forward, so
// the same packet comes back to us as different bytes. The dedupe keys on type+payload, so path
// variants count as duplicates - one re-emission per packet, not one per variant.
void test_dedupe_is_path_independent()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];

    size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, 0x77);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
    repeater.markRelayed();
    repeater.clearPendingFrame();

    // Same payload, longer path (a MeshCore node re-flooded it one hop further).
    len = makeFloodFrame(buf, kTxtMsg, 3, 1, 0x20, 0x77);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxDup);
    TEST_ASSERT_EQUAL_UINT32(1, repeater.txRelayed);

    // A different payload is still a different packet.
    len = makeFloodFrame(buf, kTxtMsg, 3, 1, 0x20, 0x88);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxDup);
}

void test_direct_frames_are_never_relayed()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];
    size_t i = 0;
    buf[i++] = (kTxtMsg << 2) | 0x02; // route DIRECT
    buf[i++] = 0x01;                  // mode 0, 1 hop
    buf[i++] = 0xAB;
    buf[i++] = 0x11;
    buf[i++] = 0x22;

    repeater.handleReceivedFrame(buf, i, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxSeen); // still sniffed
    TEST_ASSERT_EQUAL_UINT32(0, repeater.rxFlood);
    TEST_ASSERT_EQUAL_UINT32(0, repeater.txRelayed);
}

void test_flood_with_full_path_is_dropped()
{
    MeshCoreRepeater repeater;
    uint8_t buf[200];
    // count 63 x hash_size 2: the next hop would need 128 path bytes, over MeshCore's 64-byte
    // MAX_PATH_SIZE, so real MeshCore nodes could not extend it either.
    size_t len = makeFloodFrame(buf, kTxtMsg, 63, 2, 0x10, 0x10);

    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxDropped);
    TEST_ASSERT_EQUAL_UINT32(0, repeater.txRelayed);
}

// MeshCore flood_max_advert default: ADVERT floods are not forwarded past 8 hops.
// A flood ADVERT with the minimum MeshCore payload (key, timestamp, signature) and a given hop count.
static size_t makeAdvertFlood(uint8_t *buf, uint8_t hashCount, uint8_t fill)
{
    size_t i = 0;
    buf[i++] = (kAdvert << 2) | 0x01;
    buf[i++] = hashCount;
    for (uint8_t h = 0; h < hashCount; h++)
        buf[i++] = (uint8_t)(0x10 + h);
    for (int p = 0; p < 100; p++)
        buf[i++] = (uint8_t)(fill ^ p);
    return i;
}

static void giveIdentity(MeshCoreRepeater &repeater);
static size_t makeSignedAdvertFlood(uint8_t *buf, uint8_t hashCount);

void test_advert_flood_hop_limit()
{
    MeshCoreRepeater repeater;
    uint8_t buf[160];

    size_t len = makeAdvertFlood(buf, 8, 0x10);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxDropped);

    Time::advanceTestMillis(1000);
    len = makeSignedAdvertFlood(buf, 7);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
}

void test_relay_respects_role_and_rebroadcast_mode()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];
    size_t len;

    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE;
    len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0xAA, 0xAA);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());

    Time::advanceTestMillis(1000);
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_NONE;
    len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x50, 0x50); // distinct frame: the dedup ring remembers the first
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());

    Time::advanceTestMillis(1000);
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;
    len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x90, 0x90);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
}

// Nexus's relay mode overrides the role and the rebroadcast policy: OFF keeps a router silent, ON relays as a mute node
// and under AUTO the role decides again.
void test_relay_mode_overrides_role_and_rebroadcast_policy()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];
    size_t len;

    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;
    repeater.setRelayMode(MeshCoreConfig::RELAY_OFF);
    TEST_ASSERT_FALSE(repeater.canRelay());
    len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x11, 0x11);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());

    Time::advanceTestMillis(1000);
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE;
    repeater.setRelayMode(MeshCoreConfig::RELAY_ON);
    TEST_ASSERT_TRUE(repeater.canRelay());
    len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x22, 0x22);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());

    Time::advanceTestMillis(1000);
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_NONE;
    repeater.setRelayMode(MeshCoreConfig::RELAY_AUTO);
    TEST_ASSERT_FALSE(repeater.canRelay());
}

// A flood arriving while another is queued gets its own slot: the old single relay slot dropped it.
void test_second_flood_is_queued_beside_the_first()
{
    MeshCoreRepeater repeater;
    uint8_t first[64], second[64];
    size_t firstLen = makeFloodFrame(first, kTxtMsg, 2, 1, 0x10, 0x10);
    repeater.handleReceivedFrame(first, firstLen, 5, kAirtimeMs);
    size_t secondLen = makeFloodFrame(second, kTxtMsg, 2, 1, 0x10, 0x20);
    repeater.handleReceivedFrame(second, secondLen, 5, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(0, repeater.txDropped);

    Time::advanceTestMillis(3000); // both due
    uint8_t out[64];
    // Same priority: the one due first goes first, and both go.
    size_t n1 = repeater.takePendingFrame(out, sizeof(out));
    TEST_ASSERT_GREATER_THAN_UINT32(0, n1);
    repeater.clearPendingFrame();
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
    size_t n2 = repeater.takePendingFrame(out, sizeof(out));
    TEST_ASSERT_GREATER_THAN_UINT32(0, n2);
    repeater.clearPendingFrame();
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
}

static size_t queueDistinctFlood(MeshCoreRepeater &repeater, uint8_t hops, uint8_t seed)
{
    uint8_t buf[64];
    size_t len = makeFloodFrame(buf, kTxtMsg, hops, 1, 0x10, seed);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    return len;
}

// A sent frame does not hold the next one back (ZephCore has no post-TX hold-off; the next due frame takes its own CAD).
void test_a_relayed_frame_does_not_hold_the_next_one_back()
{
    MeshCoreRepeater repeater;
    queueDistinctFlood(repeater, 2, 0x50);
    queueDistinctFlood(repeater, 2, 0x51);
    Time::advanceTestMillis(3000);
    uint8_t out[64];
    TEST_ASSERT_NOT_EQUAL(0, repeater.takePendingFrame(out, sizeof(out)));
    repeater.markRelayed();
    repeater.clearPendingFrame();
    TEST_ASSERT_TRUE(repeater.isRelayDue());
    TEST_ASSERT_EQUAL_UINT32(0, repeater.relayDueInMs());
}

// A full queue keeps the floods with the fewest hops (ZephCore: the new one expels the worst only if it ranks above it).
void test_full_queue_evicts_the_flood_with_most_hops()
{
    MeshCoreRepeater repeater;
    for (uint8_t n = 0; n < MeshCoreRepeater::QUEUE_SIZE; n++)
        queueDistinctFlood(repeater, 4, (uint8_t)(0x40 + n));
    TEST_ASSERT_EQUAL_UINT32(0, repeater.txDropped);

    // Same hops as the worst queued: does not rank above it, dropped.
    queueDistinctFlood(repeater, 4, 0x70);
    TEST_ASSERT_EQUAL_UINT32(1, repeater.txDropped);

    // Fewer hops: takes the place of one of the 4-hop floods.
    queueDistinctFlood(repeater, 1, 0x71);
    TEST_ASSERT_EQUAL_UINT32(2, repeater.txDropped);

    Time::advanceTestMillis(3000);
    uint8_t out[64];
    TEST_ASSERT_GREATER_THAN_UINT32(0, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8(0x01, out[1]); // the 1-hop flood goes first
}

// A flood dropped (or evicted) for lack of room was never forwarded, so it must not stay remembered as seen:
// a later copy of it still gets relayed.
void test_flood_dropped_for_room_is_relayed_when_heard_again()
{
    MeshCoreRepeater repeater;
    for (uint8_t n = 0; n < MeshCoreRepeater::QUEUE_SIZE; n++)
        queueDistinctFlood(repeater, 4, (uint8_t)(0x40 + n));
    queueDistinctFlood(repeater, 4, 0x70); // dropped: queue full of equal floods
    TEST_ASSERT_EQUAL_UINT32(1, repeater.txDropped);

    // Make room, then hear the dropped one again (one hop further).
    Time::advanceTestMillis(3000);
    uint8_t out[64];
    repeater.takePendingFrame(out, sizeof(out));
    repeater.clearPendingFrame();

    uint8_t buf[64];
    size_t len = makeFloodFrame(buf, kTxtMsg, 5, 1, 0x30, 0x70);
    const uint32_t dupBefore = repeater.rxDup;
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(dupBefore, repeater.rxDup);
}

// An evicted flood is forgotten too: it was remembered when queued, but never went on air.
void test_evicted_flood_is_forgotten()
{
    MeshCoreRepeater repeater;
    uint8_t victim[64];
    size_t victimLen = makeFloodFrame(victim, kTxtMsg, 4, 1, 0x10, 0x40);
    repeater.handleReceivedFrame(victim, victimLen, 5, kAirtimeMs);
    for (uint8_t n = 1; n < MeshCoreRepeater::QUEUE_SIZE; n++)
        queueDistinctFlood(repeater, 4, (uint8_t)(0x40 + n));

    // Every queued flood ties; the one due last is evicted. Push more 1-hop floods until the victim is gone.
    for (uint8_t n = 0; n < MeshCoreRepeater::QUEUE_SIZE; n++)
        queueDistinctFlood(repeater, 1, (uint8_t)(0x80 + n));
    TEST_ASSERT_EQUAL_UINT32(MeshCoreRepeater::QUEUE_SIZE, repeater.txDropped);

    // All the 4-hop floods are gone, so a copy of any of them is a new packet again.
    const uint32_t dupBefore = repeater.rxDup;
    Time::advanceTestMillis(3000);
    uint8_t out[64];
    for (uint8_t n = 0; n < MeshCoreRepeater::QUEUE_SIZE; n++) {
        TEST_ASSERT_GREATER_THAN_UINT32(0, repeater.takePendingFrame(out, sizeof(out)));
        repeater.clearPendingFrame();
    }
    repeater.handleReceivedFrame(victim, victimLen, 5, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(dupBefore, repeater.rxDup);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
}

// A radio event between taking a frame and clearing it (the channel scan dispatches a pending RX) can evict the frame
// and reuse its slot. Clearing must then leave the newcomer alone instead of dropping whatever sits at that index.
void test_clear_after_the_taken_frame_was_evicted_keeps_the_newcomer()
{
    MeshCoreRepeater repeater;
    queueDistinctFlood(repeater, 6, 0x30);
    Time::advanceTestMillis(3000); // the 6-hop flood is due
    for (uint8_t n = 0; n < MeshCoreRepeater::QUEUE_SIZE - 1; n++)
        queueDistinctFlood(repeater, 1, (uint8_t)(0x50 + n)); // better, but not due yet

    uint8_t out[64];
    TEST_ASSERT_GREATER_THAN_UINT32(0, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8(0x06, out[1]);

    queueDistinctFlood(repeater, 1, 0x60); // queue full: the 6-hop flood is the worst, so it is evicted
    TEST_ASSERT_EQUAL_UINT32(1, repeater.txDropped);
    repeater.clearPendingFrame();

    Time::advanceTestMillis(3000);
    for (uint8_t n = 0; n < MeshCoreRepeater::QUEUE_SIZE; n++) {
        TEST_ASSERT_GREATER_THAN_UINT32(0, repeater.takePendingFrame(out, sizeof(out)));
        TEST_ASSERT_EQUAL_HEX8(0x01, out[1]);
        repeater.clearPendingFrame();
    }
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
}

// Routed traffic goes ahead of our own frames, those ahead of floods; a due flood is not held back by a
// better frame that is not due yet.
void test_queue_order_is_direct_then_own_then_floods_by_hops()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    const uint8_t us = repeater.getIdentityPub()[0];

    queueDistinctFlood(repeater, 5, 0x41);
    queueDistinctFlood(repeater, 1, 0x42);

    uint8_t own[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t ownLen = repeater.buildAdvert(own, sizeof(own), "Xavi M1", 1792521507, false);
    TEST_ASSERT_TRUE(repeater.queueOwnFrame(own, ownLen));

    uint8_t direct[16];
    size_t i = 0;
    direct[i++] = (kTxtMsg << 2) | 0x02;
    direct[i++] = 0x01;
    direct[i++] = us;
    for (int p = 0; p < 6; p++)
        direct[i++] = (uint8_t)(0xA0 + p);
    repeater.handleReceivedFrame(direct, i, 5, kAirtimeMs);

    Time::advanceTestMillis(3000);
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_GREATER_THAN_UINT32(0, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8((kTxtMsg << 2) | 0x02, out[0]); // routed
    repeater.clearPendingFrame();

    TEST_ASSERT_GREATER_THAN_UINT32(0, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_TRUE(repeater.pendingIsOwn());
    repeater.clearPendingFrame();

    TEST_ASSERT_GREATER_THAN_UINT32(0, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8(0x02, out[1] & 0x3F); // the 1-hop flood we forwarded, our hash appended: 2 hops
    repeater.clearPendingFrame();

    TEST_ASSERT_GREATER_THAN_UINT32(0, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8(0x06, out[1] & 0x3F);
    repeater.clearPendingFrame();
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
}

void test_due_flood_goes_before_a_better_frame_that_is_not_due()
{
    MeshCoreRepeater repeater;
    queueDistinctFlood(repeater, 5, 0x41); // worse priority
    Time::advanceTestMillis(3000);         // due
    queueDistinctFlood(repeater, 1, 0x42); // better priority, but its jitter has not elapsed

    uint8_t out[64];
    TEST_ASSERT_GREATER_THAN_UINT32(0, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8(0x05, out[1]); // the 5-hop one
}

// Our own frame takes the place of the worst queued flood when the queue is full, but not of routed or own frames.
void test_own_frame_evicts_a_flood_when_the_queue_is_full()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    for (uint8_t n = 0; n < MeshCoreRepeater::QUEUE_SIZE; n++)
        queueDistinctFlood(repeater, 2, (uint8_t)(0x40 + n));

    uint8_t own[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t ownLen = repeater.buildAdvert(own, sizeof(own), "Xavi M1", 1792521507, false);
    TEST_ASSERT_TRUE(repeater.queueOwnFrame(own, ownLen));
    TEST_ASSERT_EQUAL_UINT32(1, repeater.txDropped);
    TEST_ASSERT_TRUE(repeater.hasPendingOwnFrame());
}

void test_own_frames_are_never_evicted_by_each_other()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    uint8_t own[MeshCoreRepeater::MAX_FRAME_LEN];
    for (uint8_t n = 0; n < MeshCoreRepeater::QUEUE_SIZE; n++) {
        size_t ownLen = repeater.buildAdvert(own, sizeof(own), "Xavi M1", 1792521507 + n, false);
        TEST_ASSERT_TRUE(repeater.queueOwnFrame(own, ownLen));
    }
    size_t ownLen = repeater.buildAdvert(own, sizeof(own), "Xavi M1", 1792521600, false);
    TEST_ASSERT_FALSE(repeater.queueOwnFrame(own, ownLen));
    TEST_ASSERT_EQUAL_UINT32(0, repeater.txDropped);
}

// --- listen-before-talk slot draw (ZephCore 1.18.3) ---

// A retry after a busy channel waits a whole number of slots, at least one and at most the window: 10 slots until the
// contention estimate has warmed up.
void test_retry_delay_is_whole_slots_within_the_cold_window()
{
    MeshCoreRepeater repeater;
    repeater.setLbtSlotMs(12);
    TEST_ASSERT_EQUAL_UINT32(10, repeater.lbtWindowSlots());
    for (int trial = 0; trial < 200; trial++) {
        const uint32_t wait = repeater.retryDelayMs();
        TEST_ASSERT_GREATER_OR_EQUAL_UINT32(12, wait);
        TEST_ASSERT_LESS_OR_EQUAL_UINT32(10 * 12, wait);
        TEST_ASSERT_EQUAL_UINT32(0, wait % 12);
    }
}

// Without a modem to size it the slot falls back to 10 ms, so a retry never degenerates into a spin.
void test_retry_delay_uses_the_fallback_slot_when_the_modem_is_unknown()
{
    MeshCoreRepeater repeater;
    TEST_ASSERT_EQUAL_UINT32(MeshCoreLbtBackoff::SLOT_FALLBACK_MS, repeater.getLbtSlotMs());
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(MeshCoreLbtBackoff::SLOT_FALLBACK_MS, repeater.retryDelayMs());
}

// A forward is dated from the end of the reception that carried it: the time spent processing that packet comes off.
void test_forward_delay_counts_from_the_end_of_the_reception()
{
    MeshCoreRepeater repeater;
    repeater.setLbtSlotMs(12);
    repeater.channelAccess().noteRxEnd(Time::getMillis());
    Time::advanceTestMillis(500); // a very slow mesh thread: more than the whole window
    TEST_ASSERT_EQUAL_UINT32(1, repeater.forwardDelayMs());
}

void test_dedup_forget_makes_a_hash_new_again()
{
    MeshCoreDedup<4> dedup;
    dedup.remember(0xAAAA);
    dedup.remember(0xBBBB);
    dedup.forget(0xAAAA);
    TEST_ASSERT_FALSE(dedup.contains(0xAAAA));
    TEST_ASSERT_TRUE(dedup.contains(0xBBBB));
}

// --- relay delay and the contention estimate ---

// A flood is forwarded after one slot draw: with the fallback slot (10 ms) and the cold window (10 slots), within 100 ms.
void test_forward_delay_is_bounded()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];
    size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, 0x10);

    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
    TEST_ASSERT_FALSE(repeater.isRelayDue());

    uint32_t delay = repeater.relayDueInMs();
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(10, delay);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(100, delay);

    Time::advanceTestMillis(delay);
    TEST_ASSERT_TRUE(repeater.isRelayDue());
}

// The copies heard of each forward fold into the estimate once its 10 s window closes. Quiet mesh: the window stays at
// its 10-slot floor. Busy mesh (30 copies per forward): 2 x 30 + 2 = 62 slots.
void test_lbt_window_reflects_observed_contention()
{
    uint8_t buf[64];
    uint8_t variant[64];

    MeshCoreRepeater quiet;
    for (int n = 0; n < 4; n++) {
        size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, (uint8_t)(0x40 + n));
        quiet.handleReceivedFrame(buf, len, 5, kAirtimeMs);
        quiet.clearPendingFrame();
        Time::advanceTestMillis(11000);
    }
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, quiet.contentionEstimate());
    TEST_ASSERT_EQUAL_UINT32(10, quiet.lbtWindowSlots());

    // The four originals differ in one payload byte, which the twin guard (on by default) takes for damaged copies of
    // a forward the 30 variants already back. This test is about the window, so the guard stays out of it.
    MeshCoreRepeater busy;
    busy.setTwinGuard(false);
    for (int n = 0; n < 4; n++) {
        size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, (uint8_t)(0x40 + n));
        busy.handleReceivedFrame(buf, len, 5, kAirtimeMs);
        for (int d = 0; d < 30; d++) {
            size_t vlen = makeFloodFrame(variant, kTxtMsg, 2, 1, (uint8_t)(0x30 + d), (uint8_t)(0x40 + n));
            busy.handleReceivedFrame(variant, vlen, 5, kAirtimeMs);
        }
        busy.clearPendingFrame();
        Time::advanceTestMillis(11000);
    }
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 30.0f, busy.contentionEstimate());
    TEST_ASSERT_EQUAL_UINT32(62, busy.lbtWindowSlots());
}

// Hearing another node forward the queued packet no longer postpones ours (1.18.3 retired extendPendingRetransmit): it
// is counted as contention, and the slot draw does the spreading.
void test_dupe_counts_as_contention_without_moving_the_pending_relay()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];

    size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, 0x10);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    const uint32_t initialDelay = repeater.relayDueInMs();

    len = makeFloodFrame(buf, kTxtMsg, 3, 1, 0x20, 0x10);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxDup);
    TEST_ASSERT_EQUAL_UINT32(initialDelay, repeater.relayDueInMs());
}

// The absolute deadline survives the 32-bit millis() wrap (Throttle::deadlinePassed semantics).
void test_relay_deadline_survives_millis_wrap()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];
    Time::setTestMillis(0xFFFFFF00u); // just before the wrap

    size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, 0x10);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.isRelayDue()); // deadline wrapped to the other side

    Time::advanceTestMillis(300); // crosses 0; deadline is <= 100ms out
    TEST_ASSERT_TRUE(repeater.isRelayDue());
}

// A queued relay that never got its turn (starved radio events) must not wedge the queue: once
// it is older than the dupe window it is dropped when the next frame is heard.
void test_stale_pending_relay_is_dropped_for_new_frame()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];

    size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, 0x10);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());

    Time::advanceTestMillis(11000); // past DUPE_WINDOW_MS, still queued (nobody sent it)
    len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, 0x20);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);

    TEST_ASSERT_EQUAL_UINT32(1, repeater.txDropped); // stale one discarded
    TEST_ASSERT_EQUAL_UINT32(0, repeater.txRelayed); // neither went on air
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());    // the new one is queued
}

// An expired relay never went on air either, so like an evicted one it must not stay remembered as seen.
void test_expired_relay_is_forgotten()
{
    MeshCoreRepeater repeater;
    uint8_t stale[64];
    const size_t staleLen = makeFloodFrame(stale, kTxtMsg, 2, 1, 0x10, 0x10);
    repeater.handleReceivedFrame(stale, staleLen, 5, kAirtimeMs);

    Time::advanceTestMillis(11000); // past DUPE_WINDOW_MS: the next frame heard expires it
    uint8_t other[64];
    const size_t otherLen = makeFloodFrame(other, kTxtMsg, 2, 1, 0x10, 0x20);
    repeater.handleReceivedFrame(other, otherLen, 5, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(1, repeater.txDropped);

    const uint32_t dupBefore = repeater.rxDup;
    repeater.handleReceivedFrame(stale, staleLen, 5, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(dupBefore, repeater.rxDup);
}

// cad.ceiling (15 s by default) is longer than the dupe window: a flood a busy channel refused must still be queued when
// the ceiling lets it out.
void test_refused_relay_outlives_the_dupe_window_until_its_ceiling()
{
    MeshCoreRepeater repeater;
    uint8_t refused[64];
    const size_t refusedLen = makeFloodFrame(refused, kTxtMsg, 2, 1, 0x10, 0x10);
    repeater.handleReceivedFrame(refused, refusedLen, 5, kAirtimeMs);
    Time::advanceTestMillis(1000);
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_TRUE(repeater.takePendingFrame(out, sizeof(out)) > 0);
    repeater.notePendingRefused(Time::getMillis());

    // Hearing it again queues nothing new; it only gives the relay the chance to expire what is stale.
    Time::advanceTestMillis(15000); // the ceiling is reached
    repeater.handleReceivedFrame(refused, refusedLen, 5, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(0, repeater.txDropped);

    Time::advanceTestMillis(MeshCoreRepeater::CEILING_SEND_GRACE_MS - 1000);
    repeater.handleReceivedFrame(refused, refusedLen, 5, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(0, repeater.txDropped);

    Time::advanceTestMillis(2000);
    repeater.handleReceivedFrame(refused, refusedLen, 5, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(1, repeater.txDropped);
}

// A copy too deep to forward is still a node on air that heard our flood: it counts for the contention window.
void test_copies_past_the_hop_limit_count_as_contention()
{
    MeshCoreRepeater repeater;
    repeater.setTwinGuard(false); // the originals differ in one payload byte
    repeater.setFloodLimits(3, 3, 3);
    uint8_t buf[64];

    for (int n = 0; n < 4; n++) {
        size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, (uint8_t)(0x40 + n));
        repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
        for (int d = 0; d < 3; d++) {
            len = makeFloodFrame(buf, kTxtMsg, 5, 1, (uint8_t)(0x30 + d), (uint8_t)(0x40 + n));
            repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
        }
        repeater.clearPendingFrame();
        Time::advanceTestMillis(11000);
    }
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 3.0f, repeater.contentionEstimate());
}

// twin.guard end to end: once a flood has been forwarded and heard again, a copy one bit off is not a new packet.
void test_a_damaged_copy_of_a_forwarded_flood_is_not_relayed()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];
    const size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, 0x10, 32);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    repeater.clearPendingFrame();
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);

    buf[len - 1] ^= 0x01;
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(1, repeater.twinsRefused);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
}

// A signature check accepts forgeries under a small-order key, so such an advert is dropped without running one.
void test_an_advert_under_a_small_order_key_is_not_relayed()
{
    MeshCoreRepeater repeater;
    uint8_t buf[160];
    const size_t len = makeAdvertFlood(buf, 0, 0x10);
    uint8_t *pub = &buf[2];
    memset(pub, 0, 32);
    pub[0] = 0x01; // the identity point
    const uint32_t checksBefore = MeshCoreRepeater::advertSignatureChecks;
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);

    Time::advanceTestMillis(1000);
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_EQUAL_UINT32(0, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_UINT32(checksBefore, MeshCoreRepeater::advertSignatureChecks);
}

// An own frame held back past its due time (duty cycle, busy channel) is not kept for ever: a queue full of them would leave
// no slot to relay in. It goes after OWN_EXPIRY_MS, the next time a frame is heard; before that it stays.
void test_stale_own_frame_is_dropped_after_the_own_expiry()
{
    MeshCoreRepeater repeater;
    uint8_t own[64];
    const size_t ownLen = makeFloodFrame(own, kTxtMsg, 2, 1, 0x10, 0x10);
    TEST_ASSERT_TRUE(repeater.queueOwnFrame(own, ownLen));

    uint8_t other[64];
    Time::advanceTestMillis(10UL * 60 * 1000 - 1000 /* OWN_EXPIRY_MS */);
    size_t otherLen = makeFloodFrame(other, kTxtMsg, 2, 1, 0x10, 0x20);
    repeater.handleReceivedFrame(other, otherLen, 5, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(0, repeater.txDropped); // still fresh enough: it keeps waiting

    Time::advanceTestMillis(2000);
    otherLen = makeFloodFrame(other, kTxtMsg, 2, 1, 0x10, 0x30);
    repeater.handleReceivedFrame(other, otherLen, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingOwnFrame());
}

// A frame refused for good (TX disabled) never went on air: dropping it counts it, forgets its hash and leaves the
// contention estimate alone.
void test_dropped_pending_frame_is_forgotten_and_not_a_contention_sample()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];
    const size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, 0x10);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    const float estimateBefore = repeater.contentionEstimate();

    repeater.dropPendingFrame();
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
    TEST_ASSERT_EQUAL_UINT32(1, repeater.txDropped);
    TEST_ASSERT_EQUAL_FLOAT(estimateBefore, repeater.contentionEstimate());

    const uint32_t dupBefore = repeater.rxDup;
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(dupBefore, repeater.rxDup);
}

void test_take_pending_frame_copies_without_clearing()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];
    size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0xAA, 0xAA);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);

    uint8_t out[64];
    TEST_ASSERT_EQUAL_UINT32(0, repeater.takePendingFrame(out, 4)); // too small
    TEST_ASSERT_EQUAL_UINT32(len, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(buf, out, len);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame()); // still queued until clearPendingFrame()

    repeater.clearPendingFrame();
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
    TEST_ASSERT_EQUAL_UINT32(0, repeater.takePendingFrame(out, sizeof(out)));
}

// --- ADVERT identity (MeshCore Mesh::createAdvert layout) ---

// The companion accepts our ADVERT only if the signature verifies over pub||timestamp||app_data, so check
// the bytes against the same Ed25519 implementation, and the header against what parse() accepts.
void test_advert_is_signed_and_parseable()
{
    MeshCoreRepeater repeater;
    uint8_t seed[32];
    for (int i = 0; i < 32; i++)
        seed[i] = (uint8_t)(0x11 * (i + 1));
    while (!repeater.setIdentitySeed(seed))
        seed[0]++;
    TEST_ASSERT_TRUE(repeater.hasIdentity());

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const uint32_t timestamp = 1792521507;
    size_t len = repeater.buildAdvert(frame, sizeof(frame), "Xavi M1", timestamp, true);
    // header, path_len, pub, ts, sig, app data (type + name)
    TEST_ASSERT_EQUAL_UINT32(2 + 32 + 4 + 64 + 1 + 7, len);

    TEST_ASSERT_EQUAL_HEX8(0x11, frame[0]); // ADVERT, flood, version 0
    TEST_ASSERT_EQUAL_HEX8(0x40, frame[1]); // no hops yet, 2-byte path hashes
    TEST_ASSERT_EQUAL_MEMORY(repeater.getIdentityPub(), &frame[2], 32);

    uint32_t ts;
    memcpy(&ts, &frame[34], 4);
    TEST_ASSERT_EQUAL_UINT32(timestamp, ts);

    const uint8_t *sig = &frame[38];
    const uint8_t *appData = &frame[102];
    TEST_ASSERT_EQUAL_HEX8(0x82, appData[0]); // repeater (2) with the name flag (0x80)
    TEST_ASSERT_EQUAL_MEMORY("Xavi M1", &appData[1], 7);

    uint8_t message[32 + 4 + 8];
    memcpy(message, &frame[2], 32);
    memcpy(message + 32, &frame[34], 4);
    memcpy(message + 36, appData, 8);
    TEST_ASSERT_TRUE(Ed25519::verify(sig, repeater.getIdentityPub(), message, sizeof(message)));

    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(frame, len, &info));
    TEST_ASSERT_EQUAL_UINT8(0x04, info.payload_type);
}

// A device that is not a router announces itself as a chat node, so MeshCore apps let their users message it.
void test_advert_type_follows_the_meshtastic_role()
{
    TEST_ASSERT_EQUAL_HEX8(MeshCoreRepeater::ADV_TYPE_REPEATER,
                           MeshCoreRepeater::nodeTypeForRole(meshtastic_Config_DeviceConfig_Role_ROUTER));
    TEST_ASSERT_EQUAL_HEX8(MeshCoreRepeater::ADV_TYPE_REPEATER,
                           MeshCoreRepeater::nodeTypeForRole(meshtastic_Config_DeviceConfig_Role_ROUTER_LATE));
    TEST_ASSERT_EQUAL_HEX8(MeshCoreRepeater::ADV_TYPE_REPEATER,
                           MeshCoreRepeater::nodeTypeForRole(meshtastic_Config_DeviceConfig_Role_REPEATER));
    TEST_ASSERT_EQUAL_HEX8(MeshCoreRepeater::ADV_TYPE_CHAT,
                           MeshCoreRepeater::nodeTypeForRole(meshtastic_Config_DeviceConfig_Role_CLIENT));
    TEST_ASSERT_EQUAL_HEX8(MeshCoreRepeater::ADV_TYPE_CHAT,
                           MeshCoreRepeater::nodeTypeForRole(meshtastic_Config_DeviceConfig_Role_CLIENT_BASE));

    MeshCoreRepeater repeater;
    uint8_t seed[32];
    for (int i = 0; i < 32; i++)
        seed[i] = (uint8_t)(0x11 * (i + 1));
    while (!repeater.setIdentitySeed(seed))
        seed[0]++;

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    repeater.setNodeType(MeshCoreRepeater::ADV_TYPE_CHAT);
    TEST_ASSERT_GREATER_THAN(0, repeater.buildAdvert(frame, sizeof(frame), "Xavi M1", 1792521507, true));
    TEST_ASSERT_EQUAL_HEX8(0x81, frame[102]); // chat (1) with the name flag

    repeater.setNodeType(MeshCoreRepeater::ADV_TYPE_REPEATER);
    TEST_ASSERT_GREATER_THAN(0, repeater.buildAdvert(frame, sizeof(frame), "Xavi M1", 1792521507, true));
    TEST_ASSERT_EQUAL_HEX8(0x82, frame[102]);
}

// Our own ADVERT goes out on the relay slot without being counted as a relay.
void test_own_advert_is_queued_and_not_a_relay()
{
    MeshCoreRepeater repeater;
    uint8_t seed[32] = {0x42};
    while (!repeater.setIdentitySeed(seed))
        seed[0]++;

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t len = repeater.buildAdvert(frame, sizeof(frame), "Xavi M1", 1792521507, true);
    TEST_ASSERT_TRUE(repeater.queueOwnFrame(frame, len));
    TEST_ASSERT_TRUE(repeater.pendingIsOwn());
    TEST_ASSERT_TRUE(repeater.isRelayDue());

    repeater.clearPendingFrame(); // the radio path skips markRelayed() for own frames, so txRelayed stays 0
    TEST_ASSERT_EQUAL_UINT32(0, repeater.txRelayed);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
}

// --- repeater behaviour once we have an identity (MeshCore Mesh.cpp parity) ---

static void giveIdentity(MeshCoreRepeater &repeater)
{
    uint8_t seed[32];
    for (int i = 0; i < 32; i++)
        seed[i] = (uint8_t)(0x5A ^ i);
    while (!repeater.setIdentitySeed(seed)) // a reserved key: try the next seed
        seed[0]++;
}

// A zero-hop advert is route DIRECT with an empty path (Mesh::sendZeroHop): neighbours hear it, nobody relays it.
void test_zero_hop_advert_header()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t len = repeater.buildAdvert(frame, sizeof(frame), "Xavi M1", 1792521507, false);
    TEST_ASSERT_GREATER_THAN_UINT32(0, len);
    TEST_ASSERT_EQUAL_HEX8((0x04 << 2) | 0x02, frame[0]);
    TEST_ASSERT_EQUAL_HEX8(0x00, frame[1]);
}

// Flood forward appends our path hash (public key prefix), like Mesh::routeRecvPacket, so the sender's app can
// show the repeat as heard through us.
void test_flood_relay_appends_our_hash()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    uint8_t buf[64];
    size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, 0x10); // 2 hops of 1 byte

    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t outLen = repeater.takePendingFrame(out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(len + 1, outLen);
    TEST_ASSERT_EQUAL_HEX8(buf[0], out[0]);
    TEST_ASSERT_EQUAL_HEX8(0x03, out[1]);                         // 3 hops now
    TEST_ASSERT_EQUAL_MEMORY(&buf[2], &out[2], 2);                // previous hops kept in order
    TEST_ASSERT_EQUAL_HEX8(repeater.getIdentityPub()[0], out[4]); // ours appended
    TEST_ASSERT_EQUAL_MEMORY(&buf[4], &out[5], len - 4);          // payload untouched
}

// A direct frame is forwarded only when we are its next hop, with our hop removed (Mesh::removeSelfFromPath).
void test_direct_frame_forwarded_only_as_next_hop()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    const uint8_t us = repeater.getIdentityPub()[0];

    uint8_t buf[16];
    size_t i = 0;
    buf[i++] = (kTxtMsg << 2) | 0x02; // DIRECT
    buf[i++] = 0x02;                  // 2 hops of 1 byte
    buf[i++] = (uint8_t)(us ^ 0xFF);  // first hop is someone else
    buf[i++] = 0x77;
    for (int p = 0; p < 6; p++)
        buf[i++] = (uint8_t)(0xA0 + p);
    repeater.handleReceivedFrame(buf, i, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());

    buf[2] = us; // now we are the next hop
    repeater.handleReceivedFrame(buf, i, 5, kAirtimeMs);
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t outLen = repeater.takePendingFrame(out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(i - 1, outLen);
    TEST_ASSERT_EQUAL_HEX8(0x01, out[1]); // one hop left
    TEST_ASSERT_EQUAL_HEX8(0x77, out[2]); // and it is the next one
    TEST_ASSERT_EQUAL_MEMORY(&buf[4], &out[3], 6);
}

// Neighbour discovery: answer a zero-hop NODE_DISCOVER_REQ for repeaters with our key and the request tag.
void test_discover_request_gets_a_reply()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    uint8_t req[2 + 10];
    req[0] = (0x0B << 2) | 0x02; // CONTROL, DIRECT
    req[1] = 0x00;               // zero hop
    req[2] = 0x80;               // NODE_DISCOVER_REQ, full key
    req[3] = 1 << 2;             // filter: repeaters
    req[4] = 0xDE;
    req[5] = 0xAD;
    req[6] = 0xBE;
    req[7] = 0xEF;
    memset(&req[8], 0, 4); // since = 0

    repeater.handleReceivedFrame(req, sizeof(req), 6.0f, kAirtimeMs);
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t outLen = repeater.takePendingFrame(out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(2 + 6 + 32, outLen);
    TEST_ASSERT_EQUAL_HEX8((0x0B << 2) | 0x02, out[0]);
    TEST_ASSERT_EQUAL_HEX8(0x00, out[1]);
    TEST_ASSERT_EQUAL_HEX8(0x92, out[2]);       // DISCOVER_RESP | repeater
    TEST_ASSERT_EQUAL_INT8(24, (int8_t)out[3]); // SNR x4
    TEST_ASSERT_EQUAL_MEMORY(&req[4], &out[4], 4);
    TEST_ASSERT_EQUAL_MEMORY(repeater.getIdentityPub(), &out[8], 32);
    TEST_ASSERT_TRUE(repeater.pendingIsOwn());
    TEST_ASSERT_EQUAL_UINT32(0, repeater.txRelayed);
}

// SNR x4 travels in a signed byte: a reading past 31.75 dB saturates at 127 instead of wrapping negative.
void test_discover_reply_saturates_a_strong_snr()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    uint8_t req[2 + 10] = {(0x0B << 2) | 0x02, 0x00, 0x80, 1 << 2, 0xDE, 0xAD, 0xBE, 0xEF, 0, 0, 0, 0};

    repeater.handleReceivedFrame(req, sizeof(req), 40.0f, kAirtimeMs);
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_GREATER_THAN(3, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_INT8(127, (int8_t)out[3]);
}

// --- relay alias: the second identity that puts a name on the hop we append ---

// The alias is derived from the chat seed, so it survives reboots with no extra file, and stays unused until the radio
// turns it on (a repeater-typed identity needs none).
void test_relay_alias_is_derived_and_off_until_enabled()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    TEST_ASSERT_TRUE(repeater.hasAliasIdentity());
    TEST_ASSERT_FALSE(repeater.usesAlias());
    TEST_ASSERT_EQUAL_MEMORY(repeater.getIdentityPub(), repeater.pathPub(), 32);
    TEST_ASSERT_TRUE(memcmp(repeater.getIdentityPub(), repeater.getAliasPub(), 32) != 0);
    // MeshCore rejects a key whose 1-byte path hash would be 0x00 or 0xFF.
    TEST_ASSERT_TRUE(repeater.getAliasPub()[0] != 0x00 && repeater.getAliasPub()[0] != 0xFF);

    MeshCoreRepeater again;
    giveIdentity(again);
    TEST_ASSERT_EQUAL_MEMORY(repeater.getAliasPub(), again.getAliasPub(), 32);

    repeater.setAliasEnabled(true);
    TEST_ASSERT_TRUE(repeater.usesAlias());
    TEST_ASSERT_EQUAL_MEMORY(repeater.getAliasPub(), repeater.pathPub(), 32);
}

// The hop we append is the alias prefix: a client that holds it as a repeater can name the path.
void test_flood_relay_appends_the_alias_when_enabled()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    repeater.setAliasEnabled(true);

    uint8_t buf[64];
    size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, 0x10);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t outLen = repeater.takePendingFrame(out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(len + 1, outLen);
    TEST_ASSERT_EQUAL_HEX8(0x03, out[1]); // 3 hops now
    TEST_ASSERT_EQUAL_HEX8(repeater.getAliasPub()[0], out[4]);
}

// A direct frame routed through the alias is still ours to forward (removeSelfFromPath).
void test_direct_frame_addressed_to_the_alias_is_forwarded()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    repeater.setAliasEnabled(true);

    uint8_t buf[16];
    size_t i = 0;
    buf[i++] = (kTxtMsg << 2) | 0x02; // DIRECT
    buf[i++] = 0x02;                  // 2 hops of 1 byte
    buf[i++] = repeater.getAliasPub()[0];
    buf[i++] = 0x77;
    for (int p = 0; p < 6; p++)
        buf[i++] = (uint8_t)(0xB0 + p);
    repeater.handleReceivedFrame(buf, i, 5, kAirtimeMs);

    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_EQUAL_UINT32(i - 1, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8(0x01, out[1]);
    TEST_ASSERT_EQUAL_HEX8(0x77, out[2]);
}

// A hop names us only through an identity we announce: with the alias off nobody can know its prefix, so a frame
// carrying it is somebody else's route and stays untouched.
void test_alias_hop_is_not_ours_while_the_alias_is_off()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    TEST_ASSERT_NOT_EQUAL(repeater.getIdentityPub()[0], repeater.getAliasPub()[0]); // else the hop reads as the main key

    uint8_t buf[16];
    size_t i = 0;
    buf[i++] = (kTxtMsg << 2) | 0x02; // DIRECT
    buf[i++] = 0x02;                  // 2 hops of 1 byte
    buf[i++] = repeater.getAliasPub()[0];
    buf[i++] = 0x77;
    for (int p = 0; p < 6; p++)
        buf[i++] = (uint8_t)(0xB0 + p);

    repeater.handleReceivedFrame(buf, i, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());

    repeater.setAliasEnabled(true); // announced now: the same frame is ours to forward
    repeater.handleReceivedFrame(buf, i, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
}

// The alias ADVERT announces a repeater and is signed by the alias key, so a client keeps it as one (with its name).
void test_alias_advert_is_signed_by_the_alias()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = repeater.buildAdvert(frame, sizeof(frame), "Xavi (relay)", 1792521507, true, true);
    TEST_ASSERT_GREATER_THAN(0, len);
    TEST_ASSERT_EQUAL_HEX8(0x82, frame[102]); // repeater (2) with the name flag
    TEST_ASSERT_EQUAL_MEMORY(repeater.getAliasPub(), &frame[2], 32);

    const size_t appLen = len - 102;
    uint8_t message[32 + 4 + 32];
    memcpy(message, &frame[2], 32);
    memcpy(&message[32], &frame[34], 4);
    memcpy(&message[36], &frame[102], appLen);
    TEST_ASSERT_TRUE(Ed25519::verify(&frame[38], repeater.getAliasPub(), message, 36 + appLen));
    TEST_ASSERT_FALSE(Ed25519::verify(&frame[38], repeater.getIdentityPub(), message, 36 + appLen));
}

// Our own alias ADVERT heard back is ours: not something to relay.
void test_own_alias_advert_echo_is_not_relayed()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    repeater.setAliasEnabled(true);
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = repeater.buildAdvert(frame, sizeof(frame), "Xavi (relay)", 1792521507, true, true);
    repeater.handleReceivedFrame(frame, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
}

// Discovery answers with the identity announced as the type asked for: the alias for a repeater scan (it is the key on
// the path), the main key for a chat scan. A filter covering both gets one answer per identity.
void test_discover_answers_the_identity_of_the_type_asked()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    // What the radio does for a CLIENT-role node: the main key announces chat, the alias speaks for the relay.
    repeater.setNodeType(MeshCoreRepeater::ADV_TYPE_CHAT);
    repeater.setAliasEnabled(true);

    auto makeReq = [](uint8_t *buf, uint8_t filter) {
        buf[0] = (0x0B << 2) | 0x02; // CONTROL, DIRECT
        buf[1] = 0x00;               // zero hop
        buf[2] = 0x80;               // NODE_DISCOVER_REQ, full key
        buf[3] = filter;
        buf[4] = 0xDE;
        buf[5] = 0xAD;
        buf[6] = 0xBE;
        buf[7] = 0xEF;
        memset(&buf[8], 0, 4); // since = 0
        return (size_t)12;
    };

    uint8_t req[12];
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];

    size_t reqLen = makeReq(req, 1 << 2); // repeaters
    repeater.handleReceivedFrame(req, reqLen, 6.0f, kAirtimeMs);
    Time::advanceTestMillis(3000);
    TEST_ASSERT_EQUAL_UINT32(2 + 6 + 32, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8(0x92, out[2]); // DISCOVER_RESP | repeater
    TEST_ASSERT_EQUAL_MEMORY(repeater.getAliasPub(), &out[8], 32);
    repeater.clearPendingFrame();

    Time::advanceTestMillis(121000); // new reply window (4 per 2 minutes)
    reqLen = makeReq(req, 1 << 1);   // chat
    repeater.handleReceivedFrame(req, reqLen, 6.0f, kAirtimeMs);
    Time::advanceTestMillis(3000);
    TEST_ASSERT_EQUAL_UINT32(2 + 6 + 32, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8(0x91, out[2]); // DISCOVER_RESP | chat
    TEST_ASSERT_EQUAL_MEMORY(repeater.getIdentityPub(), &out[8], 32);
    repeater.clearPendingFrame();

    Time::advanceTestMillis(121000);
    reqLen = makeReq(req, (1 << 1) | (1 << 2)); // both
    repeater.handleReceivedFrame(req, reqLen, 6.0f, kAirtimeMs);
    Time::advanceTestMillis(3000);
    bool sawAlias = false, sawChat = false;
    for (int n = 0; n < 2; n++) {
        TEST_ASSERT_GREATER_THAN_UINT32(0, repeater.takePendingFrame(out, sizeof(out)));
        if (out[2] == 0x92) {
            sawAlias = true;
            TEST_ASSERT_EQUAL_MEMORY(repeater.getAliasPub(), &out[8], 32);
        } else if (out[2] == 0x91) {
            sawChat = true;
            TEST_ASSERT_EQUAL_MEMORY(repeater.getIdentityPub(), &out[8], 32);
        }
        repeater.clearPendingFrame();
    }
    TEST_ASSERT_TRUE(sawAlias);
    TEST_ASSERT_TRUE(sawChat);
}

// --- our own neighbour scan: NODE_DISCOVER_REQ out, the zero-hop answers in ---

// The request is a zero-hop CONTROL frame carrying the tag we later match answers against.
void test_start_discover_sends_a_zero_hop_request()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);

    TEST_ASSERT_TRUE(repeater.startDiscover(10000));

    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t outLen = repeater.takePendingFrame(out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(2 + 6 + 4, outLen);
    TEST_ASSERT_EQUAL_HEX8((0x0B << 2) | 0x02, out[0]); // CONTROL, DIRECT
    TEST_ASSERT_EQUAL_HEX8(0x00, out[1]);               // zero hop: only direct neighbours hear it
    TEST_ASSERT_EQUAL_HEX8(0x80, out[2]);               // NODE_DISCOVER_REQ, full key
    TEST_ASSERT_EQUAL_HEX8(MeshCoreRepeater::DISCOVER_FILTER_ALL, out[3]);
    uint32_t sentTag = 0;
    memcpy(&sentTag, &out[4], 4);
    TEST_ASSERT_EQUAL_UINT32(sentTag, repeater.discoverTag());
    TEST_ASSERT_TRUE(repeater.discoverRunning());
    TEST_ASSERT_EQUAL_UINT32(0, out[8] | out[9] | out[10] | out[11]); // since = 0
}

// A scan answers only the running one, only on the right tag, and only from a zero-hop direct frame.
void test_discover_collects_matching_answers_only()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    TEST_ASSERT_TRUE(repeater.startDiscover(10000));
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    repeater.takePendingFrame(out, sizeof(out));
    repeater.clearPendingFrame();
    const uint32_t tag = repeater.discoverTag();

    auto makeResp = [](uint8_t *buf, uint32_t respTag, uint8_t type) {
        buf[0] = (0x0B << 2) | 0x02; // CONTROL, DIRECT
        buf[1] = 0x00;               // zero hop
        buf[2] = 0x90 | type;        // NODE_DISCOVER_RESP | type
        buf[3] = 20;                 // the SNR it measured on our request, x4
        memcpy(&buf[4], &respTag, 4);
        for (size_t i = 0; i < 32; i++)
            buf[8 + i] = (uint8_t)(0xA0 + i); // its key
        return (size_t)(2 + 6 + 32);
    };

    uint8_t buf[2 + 6 + 32];

    // Wrong tag: another node's scan, so it must not land in ours.
    size_t len = makeResp(buf, tag + 1, 2);
    repeater.handleReceivedFrame(buf, len, 7.5f, kAirtimeMs);

    // Right tag: collected, with the SNR we measured on its answer.
    len = makeResp(buf, tag, 2);
    repeater.handleReceivedFrame(buf, len, 7.5f, kAirtimeMs);

    MeshCoreRepeater::DiscoveredPeer peers[MeshCoreRepeater::DISCOVER_RESULTS_MAX];
    TEST_ASSERT_EQUAL_UINT32(1, repeater.finishDiscover(peers, MeshCoreRepeater::DISCOVER_RESULTS_MAX));
    TEST_ASSERT_EQUAL_UINT8(2, peers[0].type);
    TEST_ASSERT_EQUAL_INT8(20, peers[0].snrX4);
    TEST_ASSERT_EQUAL_FLOAT(7.5f, peers[0].rxSnr);
    for (size_t i = 0; i < 32; i++)
        TEST_ASSERT_EQUAL_UINT8((uint8_t)(0xA0 + i), peers[0].pub[i]);
    TEST_ASSERT_FALSE(repeater.discoverRunning());
    TEST_ASSERT_EQUAL_UINT32(0, repeater.discoverTag());
}

// The same peer answering twice takes one slot, not two.
void test_discover_dedupes_a_peer_that_answers_twice()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    TEST_ASSERT_TRUE(repeater.startDiscover(10000));
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    repeater.takePendingFrame(out, sizeof(out));
    repeater.clearPendingFrame();
    const uint32_t tag = repeater.discoverTag();

    uint8_t buf[2 + 6 + 32];
    for (int round = 0; round < 2; round++) {
        buf[0] = (0x0B << 2) | 0x02;
        buf[1] = 0x00;
        buf[2] = 0x92;
        buf[3] = (uint8_t)(4 * (round + 1));
        memcpy(&buf[4], &tag, 4);
        memset(&buf[8], 0x5A, 32);
        repeater.handleReceivedFrame(buf, sizeof(buf), 3.0f, kAirtimeMs);
    }

    MeshCoreRepeater::DiscoveredPeer peers[MeshCoreRepeater::DISCOVER_RESULTS_MAX];
    TEST_ASSERT_EQUAL_UINT32(1, repeater.finishDiscover(peers, MeshCoreRepeater::DISCOVER_RESULTS_MAX));
    TEST_ASSERT_EQUAL_INT8(8, peers[0].snrX4); // the later answer refreshed the record
}

// No scan running: answers are ignored, not buffered for a later call.
void test_discover_ignores_answers_when_no_scan_is_running()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);

    uint8_t buf[2 + 6 + 32];
    buf[0] = (0x0B << 2) | 0x02;
    buf[1] = 0x00;
    buf[2] = 0x92;
    buf[3] = 20;
    const uint32_t anyTag = 0x11223344;
    memcpy(&buf[4], &anyTag, 4);
    memset(&buf[8], 0x5A, 32);
    repeater.handleReceivedFrame(buf, sizeof(buf), 3.0f, kAirtimeMs);

    MeshCoreRepeater::DiscoveredPeer peers[MeshCoreRepeater::DISCOVER_RESULTS_MAX];
    TEST_ASSERT_EQUAL_UINT32(0, repeater.finishDiscover(peers, MeshCoreRepeater::DISCOVER_RESULTS_MAX));
}

// One scan at a time, and a zero window is refused rather than spinning an empty scan.
void test_discover_refuses_a_second_concurrent_scan()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);

    TEST_ASSERT_FALSE(repeater.startDiscover(0));
    TEST_ASSERT_TRUE(repeater.startDiscover(10000));
    TEST_ASSERT_FALSE(repeater.startDiscover(10000));

    MeshCoreRepeater::DiscoveredPeer peers[MeshCoreRepeater::DISCOVER_RESULTS_MAX];
    repeater.finishDiscover(peers, sizeof(peers) / sizeof(peers[0]));
    TEST_ASSERT_TRUE(repeater.startDiscover(5000)); // the first scan is closed, so a new one fits
}

// The scan keeps working when the node does not relay: searching for neighbours is not relaying.
// canRelay() is false for a CLIENT_MUTE-role node, which is exactly the one most likely to scan.
void test_discover_runs_even_when_the_node_does_not_relay()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    // handleReceivedFrame on a DIRECT CONTROL frame with our own scan running is the path under test;
    // the relay half is skipped for CLIENT_MUTE, so the answers must still be collected.
    TEST_ASSERT_TRUE(repeater.startDiscover(10000));
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    repeater.takePendingFrame(out, sizeof(out));
    repeater.clearPendingFrame();
    const uint32_t tag = repeater.discoverTag();

    uint8_t buf[2 + 6 + 32];
    buf[0] = (0x0B << 2) | 0x02;
    buf[1] = 0x00;
    buf[2] = 0x91;
    buf[3] = 12;
    memcpy(&buf[4], &tag, 4);
    memset(&buf[8], 0x33, 32);
    repeater.handleReceivedFrame(buf, sizeof(buf), 5.0f, kAirtimeMs);

    MeshCoreRepeater::DiscoveredPeer peers[MeshCoreRepeater::DISCOVER_RESULTS_MAX];
    TEST_ASSERT_EQUAL_UINT32(1, repeater.finishDiscover(peers, MeshCoreRepeater::DISCOVER_RESULTS_MAX));
    TEST_ASSERT_EQUAL_UINT8(1, peers[0].type); // chat
}

// No identity: relay stays transparent, discovery is ignored.
void test_without_identity_relay_is_transparent()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];
    size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, 0x10);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_EQUAL_UINT32(len, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_MEMORY(buf, out, len);
}

// --- MeshCore parity fixes ---

// RFC 8032 test vector 1: the signature MeshCore verifies must be the standard Ed25519 one, not just one our library
// agrees with itself about.
void test_ed25519_matches_rfc8032()
{
    static const uint8_t seed[32] = {0x9d, 0x61, 0xb1, 0x9d, 0xef, 0xfd, 0x5a, 0x60, 0xba, 0x84, 0x4a,
                                     0xf4, 0x92, 0xec, 0x2c, 0xc4, 0x44, 0x49, 0xc5, 0x69, 0x7b, 0x32,
                                     0x69, 0x19, 0x70, 0x3b, 0xac, 0x03, 0x1c, 0xae, 0x7f, 0x60};
    static const uint8_t pub[32] = {0xd7, 0x5a, 0x98, 0x01, 0x82, 0xb1, 0x0a, 0xb7, 0xd5, 0x4b, 0xfe,
                                    0xd3, 0xc9, 0x64, 0x07, 0x3a, 0x0e, 0xe1, 0x72, 0xf3, 0xda, 0xa6,
                                    0x23, 0x25, 0xaf, 0x02, 0x1a, 0x68, 0xf7, 0x07, 0x51, 0x1a};
    static const uint8_t sig[64] = {0xe5, 0x56, 0x43, 0x00, 0xc3, 0x60, 0xac, 0x72, 0x90, 0x86, 0xe2, 0xcc, 0x80,
                                    0x6e, 0x82, 0x8a, 0x84, 0x87, 0x7f, 0x1e, 0xb8, 0xe5, 0xd9, 0x74, 0xd8, 0x73,
                                    0xe0, 0x65, 0x22, 0x49, 0x01, 0x55, 0x5f, 0xb8, 0x82, 0x15, 0x90, 0xa3, 0x3b,
                                    0xac, 0xc6, 0x1e, 0x39, 0x70, 0x1c, 0xf9, 0xb4, 0x6b, 0xd2, 0x5b, 0xf5, 0xf0,
                                    0x59, 0x5b, 0xbe, 0x24, 0x65, 0x51, 0x41, 0x43, 0x8e, 0x7a, 0x10, 0x0b};
    uint8_t derived[32];
    Ed25519::derivePublicKey(derived, seed);
    TEST_ASSERT_EQUAL_MEMORY(pub, derived, 32);
    uint8_t out[64];
    Ed25519::sign(out, seed, derived, "", 0);
    TEST_ASSERT_EQUAL_MEMORY(sig, out, 64);
}

// MeshCore refuses a key whose 1-byte path hash would be reserved (0x00 / 0xFF).
void test_identity_with_reserved_hash_is_rejected()
{
    uint8_t seed[32] = {0};
    uint8_t pub[32];
    bool sawReserved = false, sawValid = false;
    for (int n = 0; n < 2000 && !(sawReserved && sawValid); n++) {
        seed[0] = (uint8_t)n;
        seed[1] = (uint8_t)(n >> 8);
        Ed25519::derivePublicKey(pub, seed);
        MeshCoreRepeater repeater;
        bool ok = repeater.setIdentitySeed(seed);
        if (pub[0] == 0x00 || pub[0] == 0xFF) {
            TEST_ASSERT_FALSE(ok);
            TEST_ASSERT_FALSE(repeater.hasIdentity());
            sawReserved = true;
        } else {
            TEST_ASSERT_TRUE(ok);
            sawValid = true;
        }
    }
    TEST_ASSERT_TRUE(sawReserved && sawValid);
}

// The types without encrypted blocks are recognised by the sizes and routes MeshCore gives them. Regression guard: any shape
// was accepted, so about one in 25 Meshtastic unicasts was taken for MeshCore and never reached the router.
void test_unencrypted_types_need_the_shape_meshcore_gives_them()
{
    struct Case {
        uint8_t type, route, len, first;
        bool accepted;
    };
    const uint8_t flood = 0x01, direct = 0x02;
    // clang-format off
    const Case cases[] = {
        {0x03, flood, 4, 0, true},    {0x03, flood, 8, 0, true},     {0x03, flood, 3, 0, false},   {0x03, flood, 9, 0, false},
        {0x04, flood, 100, 0, true},  {0x04, flood, 132, 0, true},   {0x04, flood, 99, 0, false},  {0x04, flood, 133, 0, false},
        {0x09, direct, 9, 0, true},   {0x09, direct, 8, 0, false},   {0x09, flood, 9, 0, false},   {0x0A, direct, 5, 0x13, true},
        {0x0A, direct, 5, 0x12, false}, {0x0A, direct, 40, 0x13, false}, {0x0B, direct, 6, 0x80, true}, {0x0B, flood, 6, 0x80, false},
        {0x0F, direct, 6, 0, true},   {0x0F, flood, 6, 0, false},
    };
    // clang-format on
    for (const Case &c : cases) {
        uint8_t buf[160] = {};
        buf[0] = (uint8_t)((c.type << 2) | c.route); // no path
        buf[2] = c.first;
        char what[64];
        snprintf(what, sizeof(what), "type %u route %u len %u", c.type, c.route, c.len);
        TEST_ASSERT_EQUAL_MESSAGE(c.accepted, MeshCoreRepeater::looksLikeMeshCoreFrame(buf, 2 + c.len, 0, nullptr), what);
    }
}

// Types MeshCore never floods, or truncated packets, are not relayed.
void test_only_meshcore_routed_types_are_flooded()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];
    size_t len = makeFloodFrame(buf, 0x0F, 2, 1, 0x10, 0x10); // RAW_CUSTOM
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());

    // A TXT_MSG with only 4 payload bytes (dest, src, 2-byte MAC, no data) is truncated.
    size_t i = 0;
    buf[i++] = (kTxtMsg << 2) | 0x01;
    buf[i++] = 0x00;
    for (int p = 0; p < 4; p++)
        buf[i++] = (uint8_t)(0x30 + p);
    repeater.handleReceivedFrame(buf, i, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
}

// Payloads over MeshCore's 184 bytes and paths over 64 bytes are not MeshCore packets.
void test_parse_enforces_meshcore_limits()
{
    uint8_t buf[MeshCoreRepeater::MAX_FRAME_LEN];
    buf[0] = (kTxtMsg << 2) | 0x01;
    buf[1] = 0x00;
    memset(&buf[2], 0x33, 185);
    TEST_ASSERT_FALSE(MeshCoreRepeater::parse(buf, 2 + 185, NULL));
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(buf, 2 + 184, NULL));

    buf[1] = (uint8_t)((1 << 6) | 33); // 33 hops x 2 bytes = 66 path bytes
    TEST_ASSERT_FALSE(MeshCoreRepeater::parse(buf, 2 + 66 + 10, NULL));
}

// A late copy (well past the old 15 s window) is still a duplicate, like MeshCore's time-unbounded table.
void test_dedupe_has_no_time_expiry()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];
    size_t len = makeFloodFrame(buf, kTxtMsg, 2, 1, 0x10, 0x10);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    repeater.clearPendingFrame();
    Time::advanceTestMillis(10 * 60 * 1000);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxDup);
}

// Our own flood ADVERT echoed back by a neighbour is never relayed.
void test_own_advert_echo_is_not_relayed()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t len = repeater.buildAdvert(frame, sizeof(frame), "Xavi M1", 1792521507, true);
    repeater.handleReceivedFrame(frame, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
}

// A genuine ADVERT from another repeater (own identity, signed), with hashCount path bytes spliced in: the
// signature does not cover the path, which every forwarder rewrites.
static size_t makeSignedAdvertFlood(uint8_t *buf, uint8_t hashCount)
{
    MeshCoreRepeater remote;
    giveIdentity(remote);
    uint8_t advert[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t advertLen = remote.buildAdvert(advert, sizeof(advert), "Remote", 1792521507, true);
    size_t i = 0;
    buf[i++] = advert[0];
    buf[i++] = hashCount;
    for (uint8_t h = 0; h < hashCount; h++)
        buf[i++] = (uint8_t)(0x10 + h);
    memcpy(&buf[i], &advert[2], advertLen - 2);
    return i + advertLen - 2;
}

// Mesh::onRecvPacket drops an ADVERT whose signature does not verify; forwarding it would spread forgeries.
// The check is deferred to takePendingFrame(): it is slow enough to deafen the radio, so it runs with the radio
// listening, just before the frame would go on air.
void test_advert_with_bad_signature_is_not_relayed()
{
    MeshCoreRepeater repeater;
    uint8_t buf[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t len = makeSignedAdvertFlood(buf, 1);

    buf[len - 1] ^= 0x01; // tamper with the advertised name
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame()); // queued unverified...
    TEST_ASSERT_EQUAL_UINT32(0, repeater.rxDropped);

    Time::advanceTestMillis(3000);
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_EQUAL_UINT32(0, repeater.takePendingFrame(out, sizeof(out))); // ...and refused when its turn comes
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxDropped);

    // The forged copy again: remembered, so it is not verified a second time.
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxDup);

    buf[len - 1] ^= 0x01; // restored: the genuine advert is a different packet and is forwarded
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
    Time::advanceTestMillis(3000);
    TEST_ASSERT_EQUAL_UINT32(len, repeater.takePendingFrame(out, sizeof(out)));
}

// A forged advert ahead of a genuine frame must not block it: the pick moves on to the next one.
void test_forged_advert_does_not_block_the_next_frame()
{
    MeshCoreRepeater repeater;
    uint8_t forged[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t forgedLen = makeSignedAdvertFlood(forged, 0); // 0 hops: ranks first
    forged[forgedLen - 1] ^= 0x01;
    repeater.handleReceivedFrame(forged, forgedLen, 5, kAirtimeMs);
    queueDistinctFlood(repeater, 3, 0x41);

    Time::advanceTestMillis(3000);
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_GREATER_THAN_UINT32(0, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8((kTxtMsg << 2) | 0x01, out[0]); // the text, not the advert
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxDropped);
}

void test_advert_with_valid_signature_is_relayed()
{
    MeshCoreRepeater repeater;
    uint8_t buf[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t len = makeSignedAdvertFlood(buf, 1);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
    Time::advanceTestMillis(3000);
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_EQUAL_UINT32(len, repeater.takePendingFrame(out, sizeof(out)));
    TEST_ASSERT_EQUAL_UINT32(0, repeater.rxDropped);
}

// Every route of one advert carries the same payload: the Ed25519 check runs once, later copies are answered from the
// cache. A payload that differs in a single byte is not in it and still fails.
void test_a_verified_advert_is_not_checked_again()
{
    uint8_t buf[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = makeSignedAdvertFlood(buf, 1);
    const size_t payloadAt = 2 + 1;
    const uint32_t before = MeshCoreRepeater::advertSignatureChecks;

    TEST_ASSERT_TRUE(MeshCoreRepeater::verifyAdvert(&buf[payloadAt], len - payloadAt));
    TEST_ASSERT_TRUE(MeshCoreRepeater::verifyAdvert(&buf[payloadAt], len - payloadAt));
    TEST_ASSERT_EQUAL_UINT32(before + 1, MeshCoreRepeater::advertSignatureChecks);

    buf[len - 1] ^= 0x01;
    TEST_ASSERT_FALSE(MeshCoreRepeater::verifyAdvert(&buf[payloadAt], len - payloadAt));
    TEST_ASSERT_EQUAL_UINT32(before + 2, MeshCoreRepeater::advertSignatureChecks);

    // The firewall, the companion and every route of a replayed forgery ask again: the rejection is remembered, so the
    // radio is not kept deaf by repeating one bad advert.
    TEST_ASSERT_FALSE(MeshCoreRepeater::verifyAdvert(&buf[payloadAt], len - payloadAt));
    TEST_ASSERT_FALSE(MeshCoreRepeater::verifyAdvert(&buf[payloadAt], len - payloadAt));
    TEST_ASSERT_EQUAL_UINT32(before + 2, MeshCoreRepeater::advertSignatureChecks);
}

// --- TRACE ---

// Direct TRACE: path holds the SNRs gathered so far; payload = tag, auth, flags (hash size exponent), hashes to visit.
static size_t makeTrace(uint8_t *buf, uint8_t snrCount, const uint8_t *hashes, uint8_t hashCount, uint8_t flags)
{
    size_t i = 0;
    buf[i++] = (0x09 << 2) | 0x02;
    buf[i++] = snrCount;
    for (uint8_t k = 0; k < snrCount; k++)
        buf[i++] = (uint8_t)(0x20 + k);
    const uint8_t head[9] = {0x01, 0x02, 0x03, 0x04, 0xA1, 0xA2, 0xA3, 0xA4, flags};
    memcpy(&buf[i], head, sizeof(head));
    i += sizeof(head);
    memcpy(&buf[i], hashes, (size_t)hashCount << (flags & 3));
    return i + ((size_t)hashCount << (flags & 3));
}

void test_trace_is_forwarded_with_our_snr()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    const uint8_t us = repeater.getIdentityPub()[0];
    const uint8_t hashes[3] = {0x77, us, 0x99};
    uint8_t buf[64];
    size_t len = makeTrace(buf, 1, hashes, 3, 0); // one hop done, we are the second in the list

    repeater.handleReceivedFrame(buf, len, 5.5f, kAirtimeMs);
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t outLen = repeater.takePendingFrame(out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(len + 1, outLen);
    TEST_ASSERT_EQUAL_HEX8(buf[0], out[0]);
    TEST_ASSERT_EQUAL_HEX8(0x02, out[1]);                // two SNRs now
    TEST_ASSERT_EQUAL_HEX8(0x20, out[2]);                // the one already there
    TEST_ASSERT_EQUAL_INT8(22, (int8_t)out[3]);          // our SNR x4
    TEST_ASSERT_EQUAL_MEMORY(&buf[3], &out[4], len - 3); // payload untouched
}

void test_trace_is_ignored_unless_we_are_next()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    const uint8_t us = repeater.getIdentityPub()[0];
    uint8_t buf[64];

    const uint8_t elsewhere[3] = {0x77, (uint8_t)(us ^ 0xFF), 0x99};
    size_t len = makeTrace(buf, 1, elsewhere, 3, 0);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());

    const uint8_t done[2] = {0x77, us};
    len = makeTrace(buf, 2, done, 2, 0); // path as long as the list: the trace ended before us
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
}

void test_trace_needs_an_identity()
{
    MeshCoreRepeater repeater;
    const uint8_t hashes[1] = {0x42};
    uint8_t buf[64];
    size_t len = makeTrace(buf, 0, hashes, 1, 0);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
}

// A route may cross the same repeater twice (out and back): both passes are forwarded.
void test_trace_revisiting_us_is_forwarded_twice()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    const uint8_t us = repeater.getIdentityPub()[0];
    const uint8_t hashes[3] = {us, 0x55, us};
    uint8_t buf[64];

    size_t len = makeTrace(buf, 0, hashes, 3, 0);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
    repeater.clearPendingFrame();

    len = makeTrace(buf, 2, hashes, 3, 0);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
    repeater.clearPendingFrame();

    len = makeTrace(buf, 2, hashes, 3, 0); // the very same frame again is a duplicate
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
}

// A list naming us more than four times would bounce between two repeaters for its whole length (ZephCore 1.19.0).
void test_trace_naming_us_more_than_four_times_is_not_forwarded()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    const uint8_t us = repeater.getIdentityPub()[0];
    const uint8_t hashes[5] = {us, us, us, us, us};
    uint8_t buf[64];

    size_t len = makeTrace(buf, 0, hashes, 5, 0);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());

    len = makeTrace(buf, 0, hashes, 4, 0);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
}

// The path count has 6 bits: a 64th SNR would spill into the hash-size bits, so a full path is not forwarded.
void test_trace_with_a_full_path_is_not_forwarded()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    const uint8_t us = repeater.getIdentityPub()[0];
    uint8_t hashes[64];
    memset(hashes, 0x55, sizeof(hashes));
    hashes[63] = us;
    uint8_t buf[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t len = makeTrace(buf, 63, hashes, 64, 0);

    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
}

void test_trace_with_wider_hashes()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    uint8_t hashes[4 * 2] = {0xEE, 0xEE, 0xEE, 0xEE};
    memcpy(&hashes[4], repeater.getIdentityPub(), 4);
    uint8_t buf[64];
    size_t len = makeTrace(buf, 1, hashes, 2, 2); // flags&3 = 2: 4-byte hashes, we are the second

    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
}

// A round trip we started ends at us, the last hash on its list. Regression guard: the relay sent our own trace out again.
void test_our_own_trace_is_not_forwarded_when_it_comes_home()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    const uint8_t us = repeater.getIdentityPub()[0];
    const uint8_t hashes[2] = {0x77, us};
    uint8_t buf[64];
    size_t len = makeTrace(buf, 0, hashes, 2, 0);
    TEST_ASSERT_TRUE(repeater.queueOwnFrame(buf, len));
    repeater.clearPendingFrame();

    len = makeTrace(buf, 1, hashes, 2, 0);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());

    buf[3] ^= 0xFF; // another tag: someone else's trace, whose last hop is still ours to send
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
    repeater.clearPendingFrame();

    const uint8_t through[3] = {0x77, us, 0x99}; // ours, but with a hop left after us
    len = makeTrace(buf, 1, through, 3, 0);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
}

// --- MULTIPART ---

// Direct MULTIPART ACK: [remaining<<4 | ACK] then the ACK crc. We are the first hop.
static size_t makeMultipart(uint8_t *buf, uint8_t us, uint8_t innerType)
{
    size_t i = 0;
    buf[i++] = (0x0A << 2) | 0x02;
    buf[i++] = 0x02; // two hops
    buf[i++] = us;
    buf[i++] = 0x66;
    buf[i++] = (uint8_t)((2 << 4) | innerType);
    buf[i++] = 0xC1;
    buf[i++] = 0xC2;
    buf[i++] = 0xC3;
    buf[i++] = 0xC4;
    return i;
}

void test_multipart_ack_is_forwarded_as_plain_ack()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    uint8_t buf[32];
    size_t len = makeMultipart(buf, repeater.getIdentityPub()[0], 0x03);

    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    uint8_t out[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t outLen = repeater.takePendingFrame(out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(2 + 1 + 4, outLen);
    TEST_ASSERT_EQUAL_HEX8((0x03 << 2) | 0x02, out[0]); // ACK, direct
    TEST_ASSERT_EQUAL_HEX8(0x01, out[1]);               // we are off the path
    TEST_ASSERT_EQUAL_HEX8(0x66, out[2]);
    const uint8_t crc[4] = {0xC1, 0xC2, 0xC3, 0xC4};
    TEST_ASSERT_EQUAL_MEMORY(crc, &out[3], 4);
}

void test_multipart_other_types_are_not_forwarded()
{
    MeshCoreRepeater repeater;
    giveIdentity(repeater);
    uint8_t buf[32];
    size_t len = makeMultipart(buf, repeater.getIdentityPub()[0], 0x02);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());

    len = makeMultipart(buf, (uint8_t)(repeater.getIdentityPub()[0] ^ 0xFF), 0x03); // not our hop
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
}

// --- direct neighbours and the ignore list ---

static uint32_t gIgnoredNum = 0;
static bool ignoresOnlyOneNode(uint32_t nodeNum)
{
    return gIgnoredNum != 0 && nodeNum == gIgnoredNum;
}

// A sender with its own key whose flood ADVERT (no hops yet) is what a direct neighbour puts on air.
static size_t makeNeighborAdvert(MeshCoreRepeater &sender, uint8_t seedByte, const char *name, uint8_t *frame)
{
    uint8_t seed[32];
    memset(seed, seedByte, sizeof(seed));
    while (!sender.setIdentitySeed(seed))
        seed[0]++;
    return sender.buildAdvert(frame, MeshCoreRepeater::MAX_FRAME_LEN, name, 1792521507, true);
}

static size_t listNeighbors(MeshCoreRepeater &repeater, MeshCoreRepeater::NeighborView *out)
{
    repeater.serviceNeighbors();
    return repeater.copyNeighbors(out, MeshCoreRepeater::NEIGHBOR_MAX);
}

static void drainQueue(MeshCoreRepeater &repeater)
{
    while (repeater.hasPendingFrame())
        repeater.clearPendingFrame();
}

void test_direct_advert_becomes_a_neighbor_after_the_service_tick()
{
    MeshCoreRepeater repeater, sender;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = makeNeighborAdvert(sender, 0x31, "Cima Nord", frame);

    repeater.handleReceivedFrame(frame, len, -6.5f, kAirtimeMs);
    MeshCoreRepeater::NeighborView view[MeshCoreRepeater::NEIGHBOR_MAX];
    TEST_ASSERT_EQUAL(0, repeater.copyNeighbors(view, MeshCoreRepeater::NEIGHBOR_MAX)); // not checked yet

    // The relay half queued the advert too; the signature check waits until nothing is waiting to go out.
    drainQueue(repeater);
    Time::advanceTestMillis(5000);
    TEST_ASSERT_EQUAL(1, listNeighbors(repeater, view));
    char name[MeshCoreRepeaterName::NAME_LEN + 1];
    view[0].node->copyName(name);
    TEST_ASSERT_EQUAL_STRING("Cima Nord", name);
    TEST_ASSERT_EQUAL_MEMORY(sender.getIdentityPub(), view[0].node->prefix, MeshCoreRepeaterName::PREFIX_LEN);
    TEST_ASSERT_EQUAL_HEX32(MeshCoreNodeStore<1>::nodeNumForKey(sender.getIdentityPub()), view[0].node->nodeNum);
    TEST_ASSERT_EQUAL_FLOAT(-6.5f, view[0].node->snr());
    TEST_ASSERT_EQUAL_UINT32(5, view[0].ageSecs); // dated from when it was heard, not from the signature check
}

void test_forged_advert_is_never_a_neighbor()
{
    MeshCoreRepeater repeater, sender;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = makeNeighborAdvert(sender, 0x32, "Falso", frame);
    frame[2 + 32 + 4 + 3] ^= 0xFF; // a byte of the signature

    repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs);
    drainQueue(repeater);
    MeshCoreRepeater::NeighborView view[MeshCoreRepeater::NEIGHBOR_MAX];
    TEST_ASSERT_EQUAL(0, listNeighbors(repeater, view));
}

void test_advert_that_crossed_a_repeater_is_not_a_neighbor()
{
    MeshCoreRepeater repeater;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = makeSignedAdvertFlood(frame, 1);
    repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs);
    drainQueue(repeater);
    MeshCoreRepeater::NeighborView view[MeshCoreRepeater::NEIGHBOR_MAX];
    TEST_ASSERT_EQUAL(0, listNeighbors(repeater, view));
}

void test_neighbor_advertising_again_is_one_entry_with_the_newest_snr()
{
    MeshCoreRepeater repeater, sender;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = makeNeighborAdvert(sender, 0x33, "Cima", frame);
    MeshCoreRepeater::NeighborView view[MeshCoreRepeater::NEIGHBOR_MAX];

    repeater.handleReceivedFrame(frame, len, -9.0f, kAirtimeMs);
    drainQueue(repeater);
    TEST_ASSERT_EQUAL(1, listNeighbors(repeater, view));

    repeater.handleReceivedFrame(frame, len, 4.0f, kAirtimeMs);
    drainQueue(repeater);
    TEST_ASSERT_EQUAL(1, listNeighbors(repeater, view));
    TEST_ASSERT_EQUAL_FLOAT(4.0f, view[0].node->snr());
}

// 40 neighbours fit; the 41st takes the place of the one heard longest ago, and the list reads newest first.
void test_forty_neighbors_rotate_by_last_heard_and_list_newest_first()
{
    MeshCoreRepeater repeater;
    MeshCoreRepeater::NeighborView view[MeshCoreRepeater::NEIGHBOR_MAX];
    uint32_t nums[MeshCoreRepeater::NEIGHBOR_MAX + 1];
    for (size_t i = 0; i <= MeshCoreRepeater::NEIGHBOR_MAX; i++) {
        MeshCoreRepeater sender;
        uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
        const size_t len = makeNeighborAdvert(sender, (uint8_t)(0x40 + i), "N", frame);
        nums[i] = MeshCoreNodeStore<1>::nodeNumForKey(sender.getIdentityPub());
        repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs);
        drainQueue(repeater);
        Time::advanceTestMillis(2000);
        repeater.serviceNeighbors();
    }
    TEST_ASSERT_EQUAL(MeshCoreRepeater::NEIGHBOR_MAX, repeater.copyNeighbors(view, MeshCoreRepeater::NEIGHBOR_MAX));
    TEST_ASSERT_EQUAL_HEX32(nums[MeshCoreRepeater::NEIGHBOR_MAX], view[0].node->nodeNum); // newest first
    TEST_ASSERT_EQUAL_HEX32(nums[1], view[MeshCoreRepeater::NEIGHBOR_MAX - 1].node->nodeNum);
    for (size_t i = 1; i < MeshCoreRepeater::NEIGHBOR_MAX; i++)
        TEST_ASSERT_TRUE(view[i - 1].ageSecs <= view[i].ageSecs);
    for (size_t i = 0; i < MeshCoreRepeater::NEIGHBOR_MAX; i++)
        TEST_ASSERT_NOT_EQUAL_UINT32(nums[0], view[i].node->nodeNum); // the oldest gave way
}

void test_ignored_node_advert_is_dropped_and_never_listed()
{
    MeshCoreRepeater repeater, sender;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = makeNeighborAdvert(sender, 0x34, "Spammer", frame);
    gIgnoredNum = MeshCoreNodeStore<1>::nodeNumForKey(sender.getIdentityPub());
    MeshCoreRepeater::setIgnorePredicate(ignoresOnlyOneNode);

    repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxIgnored);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame()); // not relayed either
    MeshCoreRepeater::NeighborView view[MeshCoreRepeater::NEIGHBOR_MAX];
    TEST_ASSERT_EQUAL(0, listNeighbors(repeater, view));
}

void test_neighbor_disappears_from_the_list_once_ignored()
{
    MeshCoreRepeater repeater, sender;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = makeNeighborAdvert(sender, 0x35, "Cima", frame);
    repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs);
    drainQueue(repeater);
    MeshCoreRepeater::NeighborView view[MeshCoreRepeater::NEIGHBOR_MAX];
    TEST_ASSERT_EQUAL(1, listNeighbors(repeater, view));

    gIgnoredNum = MeshCoreNodeStore<1>::nodeNumForKey(sender.getIdentityPub());
    MeshCoreRepeater::setIgnorePredicate(ignoresOnlyOneNode);
    TEST_ASSERT_EQUAL(0, listNeighbors(repeater, view));

    gIgnoredNum = 0; // taken off the list: back again
    TEST_ASSERT_EQUAL(1, listNeighbors(repeater, view));
}

// After its advert was seen, what an ignored node forwards is recognised by the last path hash and not relayed.
void test_traffic_forwarded_by_an_ignored_node_is_dropped_by_its_path_hash()
{
    MeshCoreRepeater repeater, sender;
    uint8_t advert[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t advertLen = makeNeighborAdvert(sender, 0x36, "Spammer", advert);
    gIgnoredNum = MeshCoreNodeStore<1>::nodeNumForKey(sender.getIdentityPub());
    MeshCoreRepeater::setIgnorePredicate(ignoresOnlyOneNode);
    repeater.handleReceivedFrame(advert, advertLen, -6.0f, kAirtimeMs);

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t len = makeFloodFrame(frame, kTxtMsg, 2, 2, 0x70, 0x10, kTxtMsgPayloadLen);
    memcpy(&frame[2 + 2], sender.getIdentityPub(), 2); // last hop = the ignored node (2-byte hashes)
    repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(2, repeater.rxIgnored);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());

    // The same prefix as a middle hop is somebody else's traffic.
    len = makeFloodFrame(frame, kTxtMsg, 2, 2, 0x70, 0x20, kTxtMsgPayloadLen);
    memcpy(&frame[2], sender.getIdentityPub(), 2);
    repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(2, repeater.rxIgnored);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
}

// A direct message carries the sender's one-byte hash in the clear; after the advert it is enough to cut the node's messages.
void test_direct_message_from_an_ignored_node_is_cut_by_its_source_hash()
{
    MeshCoreRepeater repeater, sender;
    uint8_t advert[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t advertLen = makeNeighborAdvert(sender, 0x39, "Spammer", advert);
    gIgnoredNum = MeshCoreNodeStore<1>::nodeNumForKey(sender.getIdentityPub());
    MeshCoreRepeater::setIgnorePredicate(ignoresOnlyOneNode);
    repeater.setFirewall(MeshCoreConfig::DROP_SOURCE, 0, 0);
    repeater.handleReceivedFrame(advert, advertLen, -6.0f, kAirtimeMs);

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t len = makeFloodFrame(frame, kTxtMsg, 0, 2, 0, 0x10, kTxtMsgPayloadLen);
    frame[2 + 1] = sender.getIdentityPub()[0]; // payload: destination hash, then source hash
    repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(2, repeater.rxIgnored);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());

    len = makeFloodFrame(frame, kTxtMsg, 0, 2, 0, 0x20, kTxtMsgPayloadLen);
    frame[2 + 1] = (uint8_t)(sender.getIdentityPub()[0] ^ 0x01);
    repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(2, repeater.rxIgnored);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
}

// An anonymous request carries the whole sender key, so it is matched exactly, with no advert needed first.
void test_anonymous_request_from_an_ignored_node_is_dropped_on_its_key()
{
    MeshCoreRepeater repeater, sender;
    uint8_t advert[MeshCoreRepeater::MAX_FRAME_LEN];
    makeNeighborAdvert(sender, 0x3A, "Spammer", advert);
    gIgnoredNum = MeshCoreNodeStore<1>::nodeNumForKey(sender.getIdentityPub());
    MeshCoreRepeater::setIgnorePredicate(ignoresOnlyOneNode);

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = makeFloodFrame(frame, 0x07, 0, 2, 0, 0x10, 1 + 32 + 2 + 16);
    memcpy(&frame[2 + 1], sender.getIdentityPub(), 32);
    TEST_ASSERT_FALSE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs)); // the companion is not handed it either
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxIgnored);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
}

// The one-byte source hash also names 1 in 256 innocent senders, so cutting on it is a rule that starts off.
void test_source_hash_cut_is_off_unless_the_rule_is_on()
{
    MeshCoreRepeater repeater, sender;
    uint8_t advert[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t advertLen = makeNeighborAdvert(sender, 0x3B, "Spammer", advert);
    gIgnoredNum = MeshCoreNodeStore<1>::nodeNumForKey(sender.getIdentityPub());
    MeshCoreRepeater::setIgnorePredicate(ignoresOnlyOneNode);
    repeater.handleReceivedFrame(advert, advertLen, -6.0f, kAirtimeMs);

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = makeFloodFrame(frame, kTxtMsg, 0, 2, 0, 0x10, kTxtMsgPayloadLen);
    frame[2 + 1] = sender.getIdentityPub()[0];
    TEST_ASSERT_TRUE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs));
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxIgnored); // only the advert
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
}

// A /mtc DROP rule drops its frame types before the relay or the companion see them, and counts them.
void test_drop_rule_silences_its_payload_types_only()
{
    MeshCoreRepeater repeater;
    repeater.setFirewall(MeshCoreConfig::DROP_TEXT | MeshCoreConfig::DROP_GROUP, 0, 0);
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];

    size_t len = makeFloodFrame(frame, kTxtMsg, 1, 2, 0x70, 0x10, kTxtMsgPayloadLen);
    TEST_ASSERT_FALSE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs));
    len = makeFloodFrame(frame, 0x05, 1, 2, 0x70, 0x20, 1 + 2 + 16); // GRP_TXT
    TEST_ASSERT_FALSE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs));
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());
    for (size_t i = 0; i < MeshCoreConfig::DROP_RULE_COUNT; i++) {
        const uint8_t bit = MeshCoreConfig::DROP_RULES[i].bit;
        TEST_ASSERT_EQUAL_UINT32(bit == MeshCoreConfig::DROP_TEXT || bit == MeshCoreConfig::DROP_GROUP ? 1 : 0,
                                 repeater.getRuleDrops(i));
    }

    len = makeFloodFrame(frame, 0x00, 1, 2, 0x70, 0x30, 1 + 1 + 2 + 16); // REQ: its rule is off
    TEST_ASSERT_TRUE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs));
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
}

// The firewall never runs Ed25519 on the receive path: the companion or the relay proves the signature later, from the
// service tick. This stands in for that check.
static void proveAdvertSignature(const uint8_t *frame, size_t len)
{
    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(frame, len, &info));
    MeshCoreRepeater::verifyAdvert(&frame[info.header_len], info.payload_len);
}

void test_advert_gap_keeps_one_advert_per_key_per_window()
{
    MeshCoreRepeater::forgetVerifiedAdverts();
    MeshCoreRepeater repeater, sender;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = makeNeighborAdvert(sender, 0x3C, "Cima", frame);
    repeater.setFirewall(0, 10, 0); // ten minutes

    const uint32_t checksBefore = MeshCoreRepeater::advertSignatureChecks;
    TEST_ASSERT_TRUE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs));
    TEST_ASSERT_EQUAL_UINT32(checksBefore, MeshCoreRepeater::advertSignatureChecks); // nothing verified on the RX path
    proveAdvertSignature(frame, len);
    Time::advanceTestMillis(9 * 60 * 1000UL);
    TEST_ASSERT_FALSE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs));
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxRateLimited);
    Time::advanceTestMillis(2 * 60 * 1000UL);
    TEST_ASSERT_TRUE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs));

    MeshCoreRepeater other;
    uint8_t otherFrame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t otherLen = makeNeighborAdvert(other, 0x3D, "Otra", otherFrame);
    TEST_ASSERT_TRUE(repeater.handleReceivedFrame(otherFrame, otherLen, -6.0f, kAirtimeMs)); // another key: own window
}

void test_advert_gap_is_not_opened_by_a_forged_advert()
{
    MeshCoreRepeater::forgetVerifiedAdverts();
    MeshCoreRepeater repeater, sender;
    uint8_t genuine[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = makeNeighborAdvert(sender, 0x3E, "Cima", genuine);
    uint8_t forged[MeshCoreRepeater::MAX_FRAME_LEN];
    memcpy(forged, genuine, len);
    forged[len - 1] ^= 0x01; // the victim's key, a name the signature does not cover
    repeater.setFirewall(0, 10, 0);

    TEST_ASSERT_TRUE(repeater.handleReceivedFrame(forged, len, -6.0f, kAirtimeMs));
    proveAdvertSignature(forged, len); // rejected
    Time::advanceTestMillis(60 * 1000UL);
    TEST_ASSERT_TRUE(repeater.handleReceivedFrame(genuine, len, -6.0f, kAirtimeMs)); // the real node still gets through
    TEST_ASSERT_EQUAL_UINT32(0, repeater.rxRateLimited);
}

// Regression guard: with more neighbours than slots, the oldest slot gave way and a flooding repeater started from zero.
void test_hop_rate_still_caps_a_noisy_repeater_among_many()
{
    MeshCoreRepeater repeater;
    repeater.setFirewall(0, 0, 3);
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    for (int i = 0; i < 3; i++) {
        const size_t len = makeFloodFrame(frame, kTxtMsg, 1, 2, 0x70, (uint8_t)(0x10 + i), kTxtMsgPayloadLen);
        TEST_ASSERT_TRUE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs));
    }
    for (int i = 0; i < 8; i++) {
        const size_t len = makeFloodFrame(frame, kTxtMsg, 1, 2, (uint8_t)(0x80 + 2 * i), (uint8_t)(0x20 + i), kTxtMsgPayloadLen);
        TEST_ASSERT_TRUE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs));
    }
    const size_t len = makeFloodFrame(frame, kTxtMsg, 1, 2, 0x70, 0x40, kTxtMsgPayloadLen);
    TEST_ASSERT_FALSE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs));
}

// A refused ADVERT waits its whole minute, also across the clock's wrap, unless one is asked for by hand. Regression guard:
// the service tick, every 5 s at most, tried again at once and used up the alias's three attempts in seconds.
void test_a_refused_advert_is_held_back()
{
    MeshCoreAdvertHold hold;
    TEST_ASSERT_EQUAL_UINT32(0, hold.leftMs(1000));
    hold.start(1000, 60000);
    TEST_ASSERT_EQUAL_UINT32(55000, hold.leftMs(6000));
    TEST_ASSERT_EQUAL_UINT32(0, hold.leftMs(61000));

    hold.start(UINT32_MAX - 1000, 60000);
    TEST_ASSERT_EQUAL_UINT32(55000, hold.leftMs(UINT32_MAX - 1000 + 5000));
    hold.clear();
    TEST_ASSERT_EQUAL_UINT32(0, hold.leftMs(UINT32_MAX - 1000 + 5000));
}

// With no regions configured, a scoped flood matches none and is not relayed; the same payload unscoped is.
void test_scoped_flood_is_not_relayed_with_an_empty_region_map()
{
    MeshCoreRepeater repeater;
    uint8_t buf[64];
    constexpr uint8_t kAck = 0x03;
    size_t len = makeTransportFloodFrame(buf, kAck, 1);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_FALSE(repeater.hasPendingFrame());

    len = makeFloodFrame(buf, kAck, 1, 1, 0x80, 0x11, 4);
    repeater.handleReceivedFrame(buf, len, 5, kAirtimeMs);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
}

void test_hop_rate_caps_what_one_neighbouring_repeater_forwards_a_minute()
{
    MeshCoreRepeater repeater;
    repeater.setFirewall(0, 0, 3);
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    for (int i = 0; i < 3; i++) {
        const size_t len = makeFloodFrame(frame, kTxtMsg, 1, 2, 0x70, (uint8_t)(0x10 + i), kTxtMsgPayloadLen);
        TEST_ASSERT_TRUE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs));
    }
    size_t len = makeFloodFrame(frame, kTxtMsg, 1, 2, 0x70, 0x40, kTxtMsgPayloadLen);
    TEST_ASSERT_FALSE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs));
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxRateLimited);

    // Another repeater has its own count, and the window starts over after a minute.
    len = makeFloodFrame(frame, kTxtMsg, 1, 2, 0x90, 0x50, kTxtMsgPayloadLen);
    TEST_ASSERT_TRUE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs));
    Time::advanceTestMillis(61000);
    len = makeFloodFrame(frame, kTxtMsg, 1, 2, 0x70, 0x60, kTxtMsgPayloadLen);
    TEST_ASSERT_TRUE(repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs));
}

void test_one_byte_path_hashes_are_never_matched_against_the_ignore_list()
{
    MeshCoreRepeater repeater, sender;
    uint8_t advert[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t advertLen = makeNeighborAdvert(sender, 0x37, "Spammer", advert);
    gIgnoredNum = MeshCoreNodeStore<1>::nodeNumForKey(sender.getIdentityPub());
    MeshCoreRepeater::setIgnorePredicate(ignoresOnlyOneNode);
    repeater.handleReceivedFrame(advert, advertLen, -6.0f, kAirtimeMs);

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = makeFloodFrame(frame, kTxtMsg, 1, 1, 0x70, 0x10, kTxtMsgPayloadLen);
    frame[2] = sender.getIdentityPub()[0];
    repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxIgnored);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
}

void test_taking_a_node_off_the_ignore_list_lets_its_traffic_through_again()
{
    MeshCoreRepeater repeater, sender;
    uint8_t advert[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t advertLen = makeNeighborAdvert(sender, 0x38, "Spammer", advert);
    gIgnoredNum = MeshCoreNodeStore<1>::nodeNumForKey(sender.getIdentityPub());
    MeshCoreRepeater::setIgnorePredicate(ignoresOnlyOneNode);
    repeater.handleReceivedFrame(advert, advertLen, -6.0f, kAirtimeMs);

    gIgnoredNum = 0;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = makeFloodFrame(frame, kTxtMsg, 1, 2, 0x70, 0x10, kTxtMsgPayloadLen);
    memcpy(&frame[2], sender.getIdentityPub(), 2);
    repeater.handleReceivedFrame(frame, len, -6.0f, kAirtimeMs);
    TEST_ASSERT_EQUAL_UINT32(1, repeater.rxIgnored);
    TEST_ASSERT_TRUE(repeater.hasPendingFrame());
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_flood_frame_parses_with_expected_fields);
    RUN_TEST(test_transport_flood_frame_accounts_for_transport_codes);
    RUN_TEST(test_malformed_frames_are_rejected);
    RUN_TEST(test_meshtastic_broadcast_is_never_misread);
    RUN_TEST(test_meshtastic_unicast_to_us_is_not_swallowed);
    RUN_TEST(test_meshtastic_unicast_from_us_is_not_swallowed);
    RUN_TEST(test_short_meshcore_frame_survives_veto);
    RUN_TEST(test_encrypted_payload_needs_mac_and_whole_cipher_blocks);
    RUN_TEST(test_unencrypted_types_need_the_shape_meshcore_gives_them);
    RUN_TEST(test_meshtastic_unicast_between_others_is_not_misread);
    RUN_TEST(test_flood_is_queued_for_relay_once_and_deduped);
    RUN_TEST(test_dedupe_is_path_independent);
    RUN_TEST(test_direct_frames_are_never_relayed);
    RUN_TEST(test_flood_with_full_path_is_dropped);
    RUN_TEST(test_advert_flood_hop_limit);
    RUN_TEST(test_relay_respects_role_and_rebroadcast_mode);
    RUN_TEST(test_relay_mode_overrides_role_and_rebroadcast_policy);
    RUN_TEST(test_second_flood_is_queued_beside_the_first);
    RUN_TEST(test_a_relayed_frame_does_not_hold_the_next_one_back);
    RUN_TEST(test_full_queue_evicts_the_flood_with_most_hops);
    RUN_TEST(test_flood_dropped_for_room_is_relayed_when_heard_again);
    RUN_TEST(test_evicted_flood_is_forgotten);
    RUN_TEST(test_clear_after_the_taken_frame_was_evicted_keeps_the_newcomer);
    RUN_TEST(test_queue_order_is_direct_then_own_then_floods_by_hops);
    RUN_TEST(test_due_flood_goes_before_a_better_frame_that_is_not_due);
    RUN_TEST(test_own_frame_evicts_a_flood_when_the_queue_is_full);
    RUN_TEST(test_own_frames_are_never_evicted_by_each_other);
    RUN_TEST(test_retry_delay_is_whole_slots_within_the_cold_window);
    RUN_TEST(test_retry_delay_uses_the_fallback_slot_when_the_modem_is_unknown);
    RUN_TEST(test_forward_delay_counts_from_the_end_of_the_reception);
    RUN_TEST(test_dedup_forget_makes_a_hash_new_again);
    RUN_TEST(test_forward_delay_is_bounded);
    RUN_TEST(test_lbt_window_reflects_observed_contention);
    RUN_TEST(test_dupe_counts_as_contention_without_moving_the_pending_relay);
    RUN_TEST(test_relay_deadline_survives_millis_wrap);
    RUN_TEST(test_stale_pending_relay_is_dropped_for_new_frame);
    RUN_TEST(test_expired_relay_is_forgotten);
    RUN_TEST(test_refused_relay_outlives_the_dupe_window_until_its_ceiling);
    RUN_TEST(test_copies_past_the_hop_limit_count_as_contention);
    RUN_TEST(test_a_damaged_copy_of_a_forwarded_flood_is_not_relayed);
    RUN_TEST(test_an_advert_under_a_small_order_key_is_not_relayed);
    RUN_TEST(test_stale_own_frame_is_dropped_after_the_own_expiry);
    RUN_TEST(test_dropped_pending_frame_is_forgotten_and_not_a_contention_sample);
    RUN_TEST(test_take_pending_frame_copies_without_clearing);
    RUN_TEST(test_advert_is_signed_and_parseable);
    RUN_TEST(test_advert_type_follows_the_meshtastic_role);
    RUN_TEST(test_own_advert_is_queued_and_not_a_relay);
    RUN_TEST(test_zero_hop_advert_header);
    RUN_TEST(test_flood_relay_appends_our_hash);
    RUN_TEST(test_direct_frame_forwarded_only_as_next_hop);
    RUN_TEST(test_discover_request_gets_a_reply);
    RUN_TEST(test_discover_reply_saturates_a_strong_snr);
    RUN_TEST(test_relay_alias_is_derived_and_off_until_enabled);
    RUN_TEST(test_flood_relay_appends_the_alias_when_enabled);
    RUN_TEST(test_direct_frame_addressed_to_the_alias_is_forwarded);
    RUN_TEST(test_alias_hop_is_not_ours_while_the_alias_is_off);
    RUN_TEST(test_alias_advert_is_signed_by_the_alias);
    RUN_TEST(test_own_alias_advert_echo_is_not_relayed);
    RUN_TEST(test_discover_answers_the_identity_of_the_type_asked);
    RUN_TEST(test_start_discover_sends_a_zero_hop_request);
    RUN_TEST(test_discover_collects_matching_answers_only);
    RUN_TEST(test_discover_dedupes_a_peer_that_answers_twice);
    RUN_TEST(test_discover_ignores_answers_when_no_scan_is_running);
    RUN_TEST(test_discover_refuses_a_second_concurrent_scan);
    RUN_TEST(test_discover_runs_even_when_the_node_does_not_relay);
    RUN_TEST(test_without_identity_relay_is_transparent);
    RUN_TEST(test_ed25519_matches_rfc8032);
    RUN_TEST(test_identity_with_reserved_hash_is_rejected);
    RUN_TEST(test_only_meshcore_routed_types_are_flooded);
    RUN_TEST(test_parse_enforces_meshcore_limits);
    RUN_TEST(test_dedupe_has_no_time_expiry);
    RUN_TEST(test_own_advert_echo_is_not_relayed);
    RUN_TEST(test_advert_with_bad_signature_is_not_relayed);
    RUN_TEST(test_forged_advert_does_not_block_the_next_frame);
    RUN_TEST(test_advert_with_valid_signature_is_relayed);
    RUN_TEST(test_a_verified_advert_is_not_checked_again);
    RUN_TEST(test_trace_is_forwarded_with_our_snr);
    RUN_TEST(test_trace_is_ignored_unless_we_are_next);
    RUN_TEST(test_trace_needs_an_identity);
    RUN_TEST(test_trace_revisiting_us_is_forwarded_twice);
    RUN_TEST(test_our_own_trace_is_not_forwarded_when_it_comes_home);
    RUN_TEST(test_trace_naming_us_more_than_four_times_is_not_forwarded);
    RUN_TEST(test_trace_with_a_full_path_is_not_forwarded);
    RUN_TEST(test_trace_with_wider_hashes);
    RUN_TEST(test_multipart_ack_is_forwarded_as_plain_ack);
    RUN_TEST(test_multipart_other_types_are_not_forwarded);
    RUN_TEST(test_stats_command_matches_only_the_bare_command);
    RUN_TEST(test_stats_reply_fits_a_meshcore_text);
    RUN_TEST(test_stats_reply_is_cut_to_a_small_buffer);
    RUN_TEST(test_direct_advert_becomes_a_neighbor_after_the_service_tick);
    RUN_TEST(test_forged_advert_is_never_a_neighbor);
    RUN_TEST(test_advert_that_crossed_a_repeater_is_not_a_neighbor);
    RUN_TEST(test_neighbor_advertising_again_is_one_entry_with_the_newest_snr);
    RUN_TEST(test_forty_neighbors_rotate_by_last_heard_and_list_newest_first);
    RUN_TEST(test_ignored_node_advert_is_dropped_and_never_listed);
    RUN_TEST(test_neighbor_disappears_from_the_list_once_ignored);
    RUN_TEST(test_traffic_forwarded_by_an_ignored_node_is_dropped_by_its_path_hash);
    RUN_TEST(test_direct_message_from_an_ignored_node_is_cut_by_its_source_hash);
    RUN_TEST(test_anonymous_request_from_an_ignored_node_is_dropped_on_its_key);
    RUN_TEST(test_source_hash_cut_is_off_unless_the_rule_is_on);
    RUN_TEST(test_drop_rule_silences_its_payload_types_only);
    RUN_TEST(test_advert_gap_keeps_one_advert_per_key_per_window);
    RUN_TEST(test_advert_gap_is_not_opened_by_a_forged_advert);
    RUN_TEST(test_hop_rate_caps_what_one_neighbouring_repeater_forwards_a_minute);
    RUN_TEST(test_hop_rate_still_caps_a_noisy_repeater_among_many);
    RUN_TEST(test_a_refused_advert_is_held_back);
    RUN_TEST(test_scoped_flood_is_not_relayed_with_an_empty_region_map);
    RUN_TEST(test_one_byte_path_hashes_are_never_matched_against_the_ignore_list);
    RUN_TEST(test_taking_a_node_off_the_ignore_list_lets_its_traffic_through_again);
    exit(UNITY_END());
}

void loop() {}
