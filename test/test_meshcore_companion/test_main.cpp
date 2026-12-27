// Unit tests for src/mesh/MeshCoreCompanion.h and its source files (MeshCoreCompanion*.cpp) - MeshCore GRP_TXT encode/decode.
//
// The native test build compiles src/ with the MeshCore flags off, so those translation units are
// empty there. This suite defines the flags and includes the .cpp files directly, mirroring
// test_meshcore_repeater.
#define MESHTASTIC_ENABLE_MESHCORE_SNIFFER 1
#define MESHTASTIC_ENABLE_MESHCORE_RELAY 0
#define MESHTASTIC_ENABLE_MESHCORE_COMPANION 1
#define MESHTASTIC_MESHCORE_PATH_COMMAND 1
#include "mesh/MeshCoreCompanion.cpp"
#include "mesh/MeshCoreCompanionCodec.cpp"
#include "mesh/MeshCoreCompanionDelivery.cpp"
#include "mesh/MeshCoreCompanionMentions.cpp"
#include "mesh/MeshCoreCompanionNodes.cpp"
#include "mesh/MeshCoreCompanionReports.cpp"
#include "mesh/MeshCoreFirewall.cpp"
#include "mesh/MeshCoreRepeater.cpp"

#include "Arduino.h"
#include "FSCommon.h"
#include "TestUtil.h"
#include "TypeConversions.h"
#include "mesh/RawTunnel.h"
#include "modules/NexusMeshCoreKey.h"
#include "modules/NexusModule.h"
#include "support/MockMeshService.h"
#include <algorithm>
#include <string>
#include <unity.h>

// The three seeded MeshCore channel keys (16-byte PSKs).
static const uint8_t kPublicKey[16] = {0x8b, 0x33, 0x87, 0xe9, 0xc5, 0xcd, 0xea, 0x6a,
                                       0xc9, 0xe5, 0xed, 0xba, 0xa1, 0x15, 0xcd, 0x72};
static const uint8_t kTestKey[16] = {0x9c, 0xd8, 0xfc, 0xf2, 0x2a, 0x47, 0x33, 0x3b,
                                     0x59, 0x1d, 0x96, 0xa2, 0xb8, 0x48, 0xb7, 0x3f};
static const uint8_t kBotKey[16] = {0xeb, 0x50, 0xa1, 0xbc, 0xb3, 0xe4, 0xe5, 0xd7,
                                    0xbf, 0x69, 0xa5, 0x7c, 0x9d, 0xad, 0xa2, 0x11};

// GRP_TXT for Public, timestamp 0x01020304, sender "Alice", text "hello".
static const uint8_t kExpectedFrame[] = {
    0x15, 0x40, 0x11, 0x80, 0x15, 0x2b, 0xe0, 0x79, 0x9d, 0x52, 0xfb, 0xeb, 0x96, 0xb1, 0x5f, 0xcc, 0xf0, 0xe9, 0xfa,
    0x0d, 0x91, 0xa1, 0x0f, 0x37, 0xa2, 0x24, 0xf5, 0x06, 0x4d, 0x77, 0x23, 0x54, 0x63, 0x3c, 0x4c, 0x1f, 0x22,
};

void setUp(void)
{
    MeshCoreRepeater::forgetVerifiedAdverts();
    Time::setTestMillis(1000);
#ifdef FSCom
    // Every fixture builds its own NodeDB, which loads and saves nodes.proto: without this the copies of our own node pile
    // up test after test until the DB is full and a later test cannot add a node.
    FSCom.remove("/prefs/nodes.proto");
#endif
}

void tearDown(void)
{
    Time::useRealClock();
}

void test_channel_hashes(void)
{
    uint8_t hash = 0;
    TEST_ASSERT_TRUE(MeshCoreCompanion::channelHash(kPublicKey, sizeof(kPublicKey), &hash));
    TEST_ASSERT_EQUAL_HEX8(0x11, hash);
    TEST_ASSERT_TRUE(MeshCoreCompanion::channelHash(kTestKey, sizeof(kTestKey), &hash));
    TEST_ASSERT_EQUAL_HEX8(0xd9, hash);
    TEST_ASSERT_TRUE(MeshCoreCompanion::channelHash(kBotKey, sizeof(kBotKey), &hash));
    TEST_ASSERT_EQUAL_HEX8(0xca, hash);
}

// Pins dynamic MeshCore PSK derivation when using Meshtastic default PSK (AQ== or empty):
// MC:Public yields the well-known key, MC:#test / MC:#bot derive from their hashtag room names,
// and custom 16-byte raw keys or 32-char hex ASCII keys are preserved.
void test_meshcore_channel_key_derivation(void)
{
    meshtastic_Channel prev = channels.getByIndex(1);
    meshtastic_Channel &ch = channels.getByIndex(1);
    ch = meshtastic_Channel();
    ch.has_settings = true;
    ch.role = meshtastic_Channel_Role_SECONDARY;

    // Default PSK (AQ==, size=1, byte=1) on MC:Public -> returns kPublicKey
    strncpy(ch.settings.name, "MC:Public", sizeof(ch.settings.name) - 1);
    ch.settings.psk.size = 1;
    ch.settings.psk.bytes[0] = 1;
    TEST_ASSERT_TRUE(channels.isMeshCoreChannel(1));
    uint8_t key[32] = {};
    TEST_ASSERT_EQUAL_UINT32(16, channels.getMeshCoreKey(1, key));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(kPublicKey, key, 16);

    // Default PSK (AQ==) on MC:#test -> derives kTestKey
    strncpy(ch.settings.name, "MC:#test", sizeof(ch.settings.name) - 1);
    memset(key, 0, sizeof(key));
    TEST_ASSERT_EQUAL_UINT32(16, channels.getMeshCoreKey(1, key));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(kTestKey, key, 16);

    // Default PSK (AQ==) on MC:#bot -> derives kBotKey
    strncpy(ch.settings.name, "MC:#bot", sizeof(ch.settings.name) - 1);
    memset(key, 0, sizeof(key));
    TEST_ASSERT_EQUAL_UINT32(16, channels.getMeshCoreKey(1, key));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(kBotKey, key, 16);

    // Empty PSK (size=0) also derives from room name
    ch.settings.psk.size = 0;
    memset(key, 0, sizeof(key));
    TEST_ASSERT_EQUAL_UINT32(16, channels.getMeshCoreKey(1, key));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(kBotKey, key, 16);

    // A private room (no '#') without its MeshCore key has no key: MeshCore never derives one from such a name
    strncpy(ch.settings.name, "MC:Family", sizeof(ch.settings.name) - 1);
    ch.settings.psk.size = 1;
    ch.settings.psk.bytes[0] = 1;
    TEST_ASSERT_TRUE(channels.isMeshCoreChannel(1));
    TEST_ASSERT_EQUAL_UINT32(0, channels.getMeshCoreKey(1, key));
    ch.settings.psk.size = 0;
    TEST_ASSERT_EQUAL_UINT32(0, channels.getMeshCoreKey(1, key));

    // The same name as a hashtag room derives SHA-256("#Family")
    static const uint8_t kFamilyHashtagKey[16] = {0x2a, 0x4d, 0xf0, 0xb7, 0x4b, 0x66, 0xc9, 0x78,
                                                  0xee, 0x48, 0xc6, 0x17, 0x45, 0xd7, 0xf6, 0x17};
    strncpy(ch.settings.name, "MC:#Family", sizeof(ch.settings.name) - 1);
    memset(key, 0, sizeof(key));
    TEST_ASSERT_EQUAL_UINT32(16, channels.getMeshCoreKey(1, key));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(kFamilyHashtagKey, key, 16);

    // Custom 16-byte raw key
    uint8_t customKey[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    strncpy(ch.settings.name, "MC:Privado", sizeof(ch.settings.name) - 1);
    ch.settings.psk.size = 16;
    memcpy(ch.settings.psk.bytes, customKey, 16);
    memset(key, 0, sizeof(key));
    TEST_ASSERT_EQUAL_UINT32(16, channels.getMeshCoreKey(1, key));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(customKey, key, 16);

    // 32-character hex ASCII string in psk
    const char *hexStr = "8b3387e9c5cdea6ac9e5edbaa115cd72";
    ch.settings.psk.size = 32;
    memcpy(ch.settings.psk.bytes, hexStr, 32);
    memset(key, 0, sizeof(key));
    TEST_ASSERT_EQUAL_UINT32(16, channels.getMeshCoreKey(1, key));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(kPublicKey, key, 16);

    channels.getByIndex(1) = prev;
}

// MeshCore shows a private channel's key as 32 hex digits; the Meshtastic app takes it in base64. /mtc MESHCORE KEY
// converts one into the other, so the same private channel can be joined from both apps.
void test_meshcore_key_hex_converts_to_base64(void)
{
    char out[25];
    TEST_ASSERT_TRUE(meshtastic::meshCoreKeyHexToBase64("8b3387e9c5cdea6ac9e5edbaa115cd72", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("izOH6cXN6mrJ5e26oRXNcg==", out);

    // As copied from MeshCore or typed by hand: prefix, case, blanks and separators do not matter
    TEST_ASSERT_TRUE(meshtastic::meshCoreKeyHexToBase64("0x8B3387E9 C5CDEA6A-C9E5EDBA:A115CD72", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("izOH6cXN6mrJ5e26oRXNcg==", out);

    TEST_ASSERT_FALSE(meshtastic::meshCoreKeyHexToBase64("8b3387e9c5cdea6ac9e5edbaa115cd7", out, sizeof(out)));    // 31 digits
    TEST_ASSERT_FALSE(meshtastic::meshCoreKeyHexToBase64("8b3387e9c5cdea6ac9e5edbaa115cd7200", out, sizeof(out))); // 34 digits
    TEST_ASSERT_FALSE(meshtastic::meshCoreKeyHexToBase64("8b3387e9c5cdea6ac9e5edbaa115cdzz", out, sizeof(out)));   // not hex
    TEST_ASSERT_FALSE(meshtastic::meshCoreKeyHexToBase64("", out, sizeof(out)));
    TEST_ASSERT_FALSE(meshtastic::meshCoreKeyHexToBase64("8b3387e9c5cdea6ac9e5edbaa115cd72", out, 24)); // no room
}

void test_encode_matches_meshcore_vector(void)
{
    uint8_t frame[255];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 0x01020304, "hello", frame, sizeof(frame));
    TEST_ASSERT_EQUAL_UINT(sizeof(kExpectedFrame), len);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(kExpectedFrame, frame, len);
}

void test_frame_uses_two_byte_path_hashes(void)
{
    uint8_t frame[255];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 0x01020304, "hello", frame, sizeof(frame));
    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(frame, len, &info));
    TEST_ASSERT_EQUAL_UINT8(2, info.path_hash_size);
    TEST_ASSERT_EQUAL_UINT8(0, info.path_hash_count);
}

void test_hop_fields_report_the_path_length(void)
{
    uint8_t start = 0, limit = 0;
    MeshCoreCompanion::hopFields(0, &start, &limit);
    TEST_ASSERT_EQUAL_UINT8(7, start);
    TEST_ASSERT_EQUAL_UINT8(7, limit); // direct: 0 hops, signal is shown

    MeshCoreCompanion::hopFields(3, &start, &limit);
    TEST_ASSERT_EQUAL_UINT8(3, start - limit);

    MeshCoreCompanion::hopFields(40, &start, &limit); // capped at what hop_start can express
    TEST_ASSERT_EQUAL_UINT8(7, start - limit);
}

// An ADVERT position is degrees x 1e6; Meshtastic wants x 1e7, so anything off the globe would overflow int32 on x10.
void test_advert_position_off_the_globe_is_rejected(void)
{
    TEST_ASSERT_TRUE(MeshCoreCompanion::isValidPositionMicro(41385064, 2173403));
    TEST_ASSERT_TRUE(MeshCoreCompanion::isValidPositionMicro(-90000000, 180000000));
    TEST_ASSERT_FALSE(MeshCoreCompanion::isValidPositionMicro(90000001, 0));
    TEST_ASSERT_FALSE(MeshCoreCompanion::isValidPositionMicro(0, -180000001));
    TEST_ASSERT_FALSE(MeshCoreCompanion::isValidPositionMicro(INT32_MAX, INT32_MIN));
}

void test_round_trip(void)
{
    uint8_t frame[255];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 0x01020304, "hello", frame, sizeof(frame));
    TEST_ASSERT_GREATER_THAN(0, len);

    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(frame, len, &info));

    char text[161];
    uint32_t timestamp = 0;
    TEST_ASSERT_TRUE(
        MeshCoreCompanion::decodeGroupText(kPublicKey, sizeof(kPublicKey), frame, len, info, text, sizeof(text), &timestamp));
    TEST_ASSERT_EQUAL_UINT32(0x01020304, timestamp);
    TEST_ASSERT_EQUAL_STRING("Alice: hello", text);
}

void test_rejects_wrong_channel(void)
{
    uint8_t frame[255];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 0x01020304, "hello", frame, sizeof(frame));
    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(frame, len, &info));

    char text[161];
    TEST_ASSERT_FALSE(
        MeshCoreCompanion::decodeGroupText(kTestKey, sizeof(kTestKey), frame, len, info, text, sizeof(text), nullptr));
}

void test_rejects_tampered_mac(void)
{
    uint8_t frame[255];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 0x01020304, "hello", frame, sizeof(frame));
    frame[3] ^= 0x01; // first MAC byte

    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(frame, len, &info));
    char text[161];
    TEST_ASSERT_FALSE(
        MeshCoreCompanion::decodeGroupText(kPublicKey, sizeof(kPublicKey), frame, len, info, text, sizeof(text), nullptr));
}

void test_utf8_truncation_keeps_boundary(void)
{
    char body[200];
    memset(body, 'a', 154);
    body[154] = 0;
    strcat(body, "\xC3\xA9"); // é, two bytes
    strcat(body, "z");

    uint8_t frame[255];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Ana", 0x01020304, body, frame, sizeof(frame));
    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(frame, len, &info));

    char text[161];
    TEST_ASSERT_TRUE(
        MeshCoreCompanion::decodeGroupText(kPublicKey, sizeof(kPublicKey), frame, len, info, text, sizeof(text), nullptr));
    TEST_ASSERT_EQUAL_UINT(159, strlen(text)); // "Ana: " + 154 ASCII bytes
    TEST_ASSERT_EQUAL_MEMORY("Ana: ", text, 5);
    TEST_ASSERT_EQUAL_CHAR('a', text[158]);
}

void test_zero_padded_32_byte_key_matches_16(void)
{
    uint8_t padded[32] = {};
    memcpy(padded, kPublicKey, sizeof(kPublicKey));

    uint8_t a[255], b[255];
    const size_t aLen = MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 7, "hi", a, sizeof(a));
    const size_t bLen = MeshCoreCompanion::encodeGroupText(padded, sizeof(padded), "Alice", 7, "hi", b, sizeof(b));
    TEST_ASSERT_EQUAL_UINT(aLen, bLen);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(a, b, aLen);

    padded[16] = 1; // a genuine 256-bit secret must hash differently
    uint8_t hash16 = 0, hash32 = 0;
    TEST_ASSERT_TRUE(MeshCoreCompanion::channelHash(kPublicKey, sizeof(kPublicKey), &hash16));
    TEST_ASSERT_TRUE(MeshCoreCompanion::channelHash(padded, sizeof(padded), &hash32));
    TEST_ASSERT_NOT_EQUAL(hash16, hash32);
}

void test_rejects_oversized_ciphertext_with_valid_mac(void)
{
    // 240 bytes of ciphertext with a correct MAC, as a peer holding the well-known Public key could build.
    const size_t cipherLen = 240;
    uint8_t frame[255] = {};
    uint8_t secret[32] = {};
    memcpy(secret, kPublicKey, sizeof(kPublicKey));
    frame[0] = (0x05 << 2) | 0x01;
    frame[1] = 0x00;
    TEST_ASSERT_TRUE(MeshCoreCompanion::channelHash(kPublicKey, sizeof(kPublicKey), &frame[2]));
    SHA256 hmac;
    hmac.resetHMAC(secret, sizeof(secret));
    hmac.update(&frame[5], cipherLen);
    hmac.finalizeHMAC(secret, sizeof(secret), &frame[3], 2);

    // parse() caps the payload at MeshCore's 184 bytes, so hand-build the info decodeGroupText would
    // otherwise never see: the function must defend itself, not rely on its caller.
    const size_t len = 5 + cipherLen;
    MeshCoreRepeater::FrameInfo info;
    info.payload_type = 0x05;
    info.header_len = 2;
    info.payload_len = (uint8_t)(3 + cipherLen);
    char text[161];
    TEST_ASSERT_FALSE(
        MeshCoreCompanion::decodeGroupText(kPublicKey, sizeof(kPublicKey), frame, len, info, text, sizeof(text), nullptr));
}

void test_encode_reports_truncation(void)
{
    char body[200];
    memset(body, 'a', sizeof(body) - 1);
    body[sizeof(body) - 1] = 0;

    uint8_t frame[255];
    bool truncated = false;
    TEST_ASSERT_GREATER_THAN(
        0, MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Ana", 1, body, frame, sizeof(frame), &truncated));
    TEST_ASSERT_TRUE(truncated);

    TEST_ASSERT_GREATER_THAN(
        0, MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Ana", 1, "hi", frame, sizeof(frame), &truncated));
    TEST_ASSERT_FALSE(truncated);
}

void test_tx_timestamp_is_strictly_increasing(void)
{
    MeshCoreCompanion companion;
    TEST_ASSERT_EQUAL_UINT32(100, companion.nextTxTimestamp(100));
    TEST_ASSERT_EQUAL_UINT32(101, companion.nextTxTimestamp(100)); // same second
    TEST_ASSERT_EQUAL_UINT32(102, companion.nextTxTimestamp(90));  // clock stepped back
    TEST_ASSERT_EQUAL_UINT32(200, companion.nextTxTimestamp(200));
}

void test_split_sender_separates_name_and_body(void)
{
    char name[40];
    const char *body = nullptr;
    TEST_ASSERT_TRUE(MeshCoreCompanion::splitSender("Xavi: hola: mundo", name, sizeof(name), &body));
    TEST_ASSERT_EQUAL_STRING("Xavi", name);
    TEST_ASSERT_EQUAL_STRING("hola: mundo", body);
}

void test_split_sender_rejects_missing_or_empty_name(void)
{
    char name[40];
    const char *body = nullptr;
    TEST_ASSERT_FALSE(MeshCoreCompanion::splitSender("sin separador", name, sizeof(name), &body));
    TEST_ASSERT_FALSE(MeshCoreCompanion::splitSender(": vacio", name, sizeof(name), &body));
}

void test_split_sender_cuts_long_name_on_utf8_boundary(void)
{
    char name[5];
    const char *body = nullptr;
    TEST_ASSERT_TRUE(MeshCoreCompanion::splitSender("ab\xC3\xA9\xC3\xA9: x", name, sizeof(name), &body)); // abéé
    TEST_ASSERT_EQUAL_STRING("ab\xC3\xA9", name);
}

void test_sender_node_num_is_stable_and_distinct(void)
{
    const uint32_t a = MeshCoreCompanion::senderNodeNum("Alice");
    TEST_ASSERT_EQUAL_HEX32(a, MeshCoreCompanion::senderNodeNum("Alice"));
    TEST_ASSERT_NOT_EQUAL(a, MeshCoreCompanion::senderNodeNum("Bob"));
    TEST_ASSERT_EQUAL_HEX8(0x4D, a >> 24);
    TEST_ASSERT_NOT_EQUAL(MeshCoreCompanion::PSEUDO_NODE_NUM, a);
}

// Two identities: the seed is the Ed25519 private key, the public key is derived from it.
static const uint8_t kSeedA[32] = {1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16,
                                   17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};
static const uint8_t kSeedB[32] = {32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17,
                                   16, 15, 14, 13, 12, 11, 10, 9,  8,  7,  6,  5,  4,  3,  2,  1};

void test_shared_secret_is_symmetric(void)
{
    uint8_t pubA[32], pubB[32], ab[32], ba[32];
    Ed25519::derivePublicKey(pubA, kSeedA);
    Ed25519::derivePublicKey(pubB, kSeedB);

    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedA, pubB, ab));
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, pubA, ba));
    TEST_ASSERT_EQUAL_MEMORY(ab, ba, 32);

    uint8_t other[32];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedA, pubA, other));
    TEST_ASSERT_NOT_EQUAL(0, memcmp(ab, other, 32));
}

void test_direct_text_round_trip(void)
{
    uint8_t pubA[32], pubB[32], secret[32];
    Ed25519::derivePublicKey(pubA, kSeedA);
    Ed25519::derivePublicKey(pubB, kSeedB);
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedA, pubB, secret));

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = MeshCoreCompanion::encodeDirectText(secret, pubB[0], pubA[0], 0x01020304, 0, "hola", frame, sizeof(frame));
    TEST_ASSERT_GREATER_THAN(0, len);
    TEST_ASSERT_EQUAL_HEX8(0x09, frame[0]); // TXT_MSG, flood
    TEST_ASSERT_EQUAL_HEX8(pubB[0], frame[2]);
    TEST_ASSERT_EQUAL_HEX8(pubA[0], frame[3]);

    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(frame, len, &info));

    // The receiver derives the same secret from its own seed and our public key.
    uint8_t rxSecret[32];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, pubA, rxSecret));
    char text[MeshCoreCompanion::MAX_TEXT_LEN + 1];
    uint32_t ts = 0;
    uint8_t flags = 0xFF;
    TEST_ASSERT_TRUE(MeshCoreCompanion::decodeDirectText(rxSecret, frame, len, info, text, sizeof(text), &ts, &flags));
    TEST_ASSERT_EQUAL_STRING("hola", text);
    TEST_ASSERT_EQUAL_HEX32(0x01020304, ts);
    TEST_ASSERT_EQUAL_HEX8(0, flags);
}

void test_direct_text_rejects_wrong_secret_and_tampering(void)
{
    uint8_t pubA[32], pubB[32], secret[32];
    Ed25519::derivePublicKey(pubA, kSeedA);
    Ed25519::derivePublicKey(pubB, kSeedB);
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedA, pubB, secret));

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = MeshCoreCompanion::encodeDirectText(secret, pubB[0], pubA[0], 1, 0, "hola", frame, sizeof(frame));
    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(frame, len, &info));

    char text[MeshCoreCompanion::MAX_TEXT_LEN + 1];
    uint8_t wrong[32];
    memcpy(wrong, secret, 32);
    wrong[0] ^= 1;
    TEST_ASSERT_FALSE(MeshCoreCompanion::decodeDirectText(wrong, frame, len, info, text, sizeof(text), nullptr, nullptr));

    frame[len - 1] ^= 1;
    TEST_ASSERT_FALSE(MeshCoreCompanion::decodeDirectText(secret, frame, len, info, text, sizeof(text), nullptr, nullptr));
}

void test_ack_hash_depends_on_text_and_sender(void)
{
    uint8_t pubA[32], pubB[32];
    Ed25519::derivePublicKey(pubA, kSeedA);
    Ed25519::derivePublicKey(pubB, kSeedB);

    const uint32_t h = MeshCoreCompanion::ackHash(7, 0, "hola", pubA);
    TEST_ASSERT_EQUAL_HEX32(h, MeshCoreCompanion::ackHash(7, 0, "hola", pubA));
    TEST_ASSERT_NOT_EQUAL(h, MeshCoreCompanion::ackHash(7, 0, "hola!", pubA));
    TEST_ASSERT_NOT_EQUAL(h, MeshCoreCompanion::ackHash(8, 0, "hola", pubA));
    TEST_ASSERT_NOT_EQUAL(h, MeshCoreCompanion::ackHash(7, 0, "hola", pubB));
}

// The sender matches an ACK by this value alone, so it has to be MeshCore's byte for byte: SHA-256 over the little-endian
// timestamp, the flags (the attempt number), the text and the sender's key, first four bytes. Expected values from hashlib.
void test_ack_hash_matches_a_known_answer(void)
{
    uint8_t pub[32];
    for (uint8_t i = 0; i < sizeof(pub); i++)
        pub[i] = i;
    TEST_ASSERT_EQUAL_HEX32(0xa3eaa5ba, MeshCoreCompanion::ackHash(1700000000, 0, "hola", pub));
    TEST_ASSERT_EQUAL_HEX32(0xfa28662a, MeshCoreCompanion::ackHash(1700000000, 1, "hola", pub));
}

void test_ack_frame_layout(void)
{
    uint8_t frame[8];
    TEST_ASSERT_EQUAL(8, MeshCoreCompanion::encodeAck(0x44332211, frame, sizeof(frame)));
    TEST_ASSERT_EQUAL_HEX8(0x0D, frame[0]); // ACK, flood
    TEST_ASSERT_EQUAL_HEX8(MeshCoreRepeater::ownFloodPathLenByte(), frame[1]);
    TEST_ASSERT_EQUAL_HEX8(0x11, frame[2]);
    TEST_ASSERT_EQUAL_HEX8(0x44, frame[5]);
    TEST_ASSERT_EQUAL_HEX8(0x00, frame[6]); // no attempt tail; frame[7] is the random byte
    TEST_ASSERT_EQUAL(0, MeshCoreCompanion::encodeAck(1, frame, 7));
}

// An ACK over a route carries the route in its header, as BaseChatMesh::sendAckTo sends it directly.
void test_direct_ack_frame_carries_its_route(void)
{
    const uint8_t hops[] = {0x11, 0x22};
    const MeshCoreCompanion::DirectRoute route = {2, hops};
    uint8_t frame[16];
    TEST_ASSERT_EQUAL(2 + 2 + 6, MeshCoreCompanion::encodeAck(0x44332211, frame, sizeof(frame), &route));
    TEST_ASSERT_EQUAL_HEX8(0x0E, frame[0]); // ACK, direct
    TEST_ASSERT_EQUAL_HEX8(0x02, frame[1]);
    TEST_ASSERT_EQUAL_HEX8(0x11, frame[2]);
    TEST_ASSERT_EQUAL_HEX8(0x22, frame[3]);
    TEST_ASSERT_EQUAL_HEX8(0x11, frame[4]);
}

static void fillPub(uint8_t pub[32], uint8_t first, uint8_t seed)
{
    for (int i = 0; i < 32; i++)
        pub[i] = seed + i;
    pub[0] = first;
}

void test_contacts_keep_their_node_num_across_a_rename(void)
{
    MeshCoreCompanion c;
    uint8_t pub[32];
    fillPub(pub, 0x10, 1);

    MeshCoreNode *a = c.learnContact(pub, "Alice");
    const uint32_t num = a->nodeNum;
    TEST_ASSERT_EQUAL_HEX8(0x4D, num >> 24);

    // The client files the conversation under the node number: a rename must not open a second one.
    MeshCoreNode *again = c.learnContact(pub, "Alicia");
    TEST_ASSERT_EQUAL_PTR(a, again);
    TEST_ASSERT_EQUAL_STRING("Alicia", again->name);
    TEST_ASSERT_EQUAL_HEX32(num, again->nodeNum);
    TEST_ASSERT_TRUE(c.hasContact(num));
}

void test_contacts_never_reuse_the_pseudo_node_num(void)
{
    MeshCoreCompanion c;
    for (int i = 0; i < 32; i++) {
        uint8_t pub[32];
        fillPub(pub, i, i * 7);
        MeshCoreNode *n = c.learnContact(pub, "x"); // one name: every contact after the first must move on
        TEST_ASSERT_NOT_EQUAL(MeshCoreCompanion::PSEUDO_NODE_NUM, n->nodeNum);
        TEST_ASSERT_EQUAL_PTR(n, c.nodes.findByNodeNum(n->nodeNum));
    }
}

void test_contacts_image_round_trip_keeps_keys_names_and_numbers(void)
{
    MeshCoreCompanion writer;
    uint8_t a[32], b[32];
    fillPub(a, 1, 10);
    fillPub(b, 2, 20);
    writer.learnContact(a, "Alice");
    writer.learnContact(b, "Bob");

    uint8_t image[MeshCoreNodeFile::IMAGE_MAX];
    const size_t n = writer.exportContacts(image, sizeof(image));
    TEST_ASSERT_EQUAL(MeshCoreNodeFile::HEADER_LEN + 2 * MeshCoreNodeFile::RECORD_LEN, n);

    MeshCoreCompanion reader;
    TEST_ASSERT_EQUAL(2, reader.importContacts(image, n));
    MeshCoreNode *ra = reader.nodes.find(a);
    MeshCoreNode *rb = reader.nodes.find(b);
    TEST_ASSERT_NOT_NULL(ra);
    TEST_ASSERT_NOT_NULL(rb);
    TEST_ASSERT_EQUAL_STRING("Alice", ra->name);
    TEST_ASSERT_EQUAL_STRING("Bob", rb->name);
    TEST_ASSERT_EQUAL_HEX32(writer.nodes.find(a)->nodeNum, ra->nodeNum);
    TEST_ASSERT_TRUE(reader.hasContact(ra->nodeNum));
}

// A flag an earlier build saved and this one dropped (the plain-DM-chat bit) must not survive a load, or it would be written
// back to flash for good and read as a different flag the day its bit is reused.
void test_contacts_file_drops_flag_bits_no_longer_in_use(void)
{
    MeshCoreCompanion writer;
    uint8_t pub[32];
    fillPub(pub, 5, 50);
    writer.learnContact(pub, "Alice")->flags |= MeshCoreNode::FAVORITE;

    uint8_t image[MeshCoreNodeFile::IMAGE_MAX];
    const size_t n = writer.exportContacts(image, sizeof(image));
    constexpr size_t FLAGS_AT = MeshCoreNodeFile::HEADER_LEN + 32 + MeshCoreNode::NAME_LEN + 1;
    image[FLAGS_AT] |= 1 << 3;

    MeshCoreCompanion reader;
    TEST_ASSERT_EQUAL(1, reader.importContacts(image, n));
    TEST_ASSERT_EQUAL_HEX8(MeshCoreNode::FAVORITE, reader.nodes.find(pub)->flags);
}

void test_contacts_file_of_earlier_builds_is_migrated(void)
{
    // The version 1 image: magic, version, count, then public key and a 40-byte name per contact, newest first.
    uint8_t image[5 + 72] = {'M', 'C', 'C', 1, 1};
    uint8_t pub[32];
    fillPub(pub, 0x33, 3);
    memcpy(&image[5], pub, 32);
    strcpy((char *)&image[5 + 32], "Alice");

    MeshCoreCompanion c;
    TEST_ASSERT_EQUAL(1, c.importContacts(image, sizeof(image)));
    const MeshCoreNode *n = c.nodes.find(pub);
    TEST_ASSERT_NOT_NULL(n);
    TEST_ASSERT_EQUAL_STRING("Alice", n->name);
    // The number the contact had before the upgrade, so the client keeps the conversation it already shows.
    TEST_ASSERT_EQUAL_HEX32(MeshCoreCompanion::senderNodeNum("Alice"), n->nodeNum);
    TEST_ASSERT_TRUE(c.hasContact(n->nodeNum));
}

void test_contacts_image_rejects_garbage(void)
{
    MeshCoreCompanion c;
    uint8_t junk[64] = {};
    TEST_ASSERT_EQUAL(0, c.importContacts(junk, sizeof(junk)));

    uint8_t image[MeshCoreNodeFile::IMAGE_MAX];
    uint8_t a[32];
    fillPub(a, 1, 10);
    c.learnContact(a, "Alice");
    const size_t n = c.exportContacts(image, sizeof(image));

    MeshCoreCompanion other;
    TEST_ASSERT_EQUAL(0, other.importContacts(image, n - 1)); // truncated
    image[3] = 99;                                            // unknown version
    TEST_ASSERT_EQUAL(0, other.importContacts(image, n));
}

void test_contacts_fingerprint_follows_the_set_not_the_recency(void)
{
    MeshCoreCompanion c;
    uint8_t a[32], b[32];
    fillPub(a, 1, 10);
    fillPub(b, 2, 20);
    c.learnContact(a, "Alice");
    const uint32_t one = c.contactsFingerprint();

    c.nodes.touch(c.nodes.find(a));
    TEST_ASSERT_EQUAL_HEX32(one, c.contactsFingerprint());

    c.learnContact(b, "Bob");
    TEST_ASSERT_NOT_EQUAL(one, c.contactsFingerprint());
    const uint32_t two = c.contactsFingerprint();

    c.learnContact(a, "Alicia");
    TEST_ASSERT_NOT_EQUAL(two, c.contactsFingerprint());
}

void test_image_keeps_conversations_over_newer_contacts(void)
{
    MeshCoreCompanion c;
    uint8_t chat[32];
    fillPub(chat, 0x01, 0);
    c.nodes.noteDirectMessage(c.learnContact(chat, "friend"));
    for (int i = 0; i < 20; i++) { // all newer than the conversation, and more than the image holds
        uint8_t pub[32];
        fillPub(pub, i + 2, i * 3);
        c.learnContact(pub, "n");
    }
    uint8_t image[MeshCoreNodeFile::IMAGE_MAX];
    const size_t n = c.exportContacts(image, sizeof(image));
    TEST_ASSERT_EQUAL(MeshCoreNodeFile::SAVED_MAX, image[4]);

    MeshCoreCompanion reader;
    reader.importContacts(image, n);
    // Saved by recency alone, the friend would be gone and their next DM undecryptable after a reboot.
    TEST_ASSERT_NOT_NULL(reader.nodes.find(chat));
    uint8_t oldestStranger[32];
    fillPub(oldestStranger, 2, 0);
    TEST_ASSERT_NULL(reader.nodes.find(oldestStranger));
}

void test_direct_send_needs_identity_and_contact(void)
{
    MeshCoreCompanion c;
    uint8_t pub[32];
    fillPub(pub, 1, 10);
    const uint32_t num = c.learnContact(pub, "Alice")->nodeNum;
    TEST_ASSERT_FALSE(c.sendDirectText(num, 1, "hola", 1000, nullptr)); // no identity, no radio
    TEST_ASSERT_FALSE(c.sendDirectText(0x12345678, 1, "hola", 1000, nullptr));
    TEST_ASSERT_TRUE(c.hasContact(num));
    TEST_ASSERT_FALSE(c.hasContact(0x12345678));
}

void test_contact_user_carries_the_meshcore_key_and_is_messagable(void)
{
    uint8_t pub[32];
    fillPub(pub, 0x21, 77);

    const meshtastic_User keyed = MeshCoreCompanion::senderUser("Keyed", true, pub, meshtastic_Config_DeviceConfig_Role_CLIENT);
    TEST_ASSERT_EQUAL_STRING("Keyed (MC)", keyed.long_name);
    TEST_ASSERT_EQUAL(32, keyed.public_key.size);
    TEST_ASSERT_EQUAL_MEMORY(pub, keyed.public_key.bytes, 32);
    TEST_ASSERT_FALSE(keyed.is_unmessagable);

    // A group sender has no key and stays unmessagable.
    const meshtastic_User group =
        MeshCoreCompanion::senderUser("GroupOnly", false, nullptr, meshtastic_Config_DeviceConfig_Role_CLIENT);
    TEST_ASSERT_EQUAL(0, group.public_key.size);
    TEST_ASSERT_TRUE(group.is_unmessagable);
}

void test_a_node_is_announced_until_heard_and_again_when_it_changes_or_goes_stale(void)
{
    uint8_t pub[32];
    fillPub(pub, 0x22, 5);
    const meshtastic_User user = MeshCoreCompanion::senderUser("Rpt", false, pub, meshtastic_Config_DeviceConfig_Role_REPEATER);
    const uint32_t now = 1000000;

    TEST_ASSERT_TRUE(MeshCoreCompanion::needsAnnounce(nullptr, user, now)); // not in the list yet

    meshtastic_NodeInfoLite lite = meshtastic_NodeInfoLite_init_zero;
    TypeConversions::CopyUserToNodeInfoLite(&lite, user);
    lite.last_heard = now;
    TEST_ASSERT_TRUE(MeshCoreCompanion::needsAnnounce(&lite, user, now)); // in the list, never heard over the radio

    nodeInfoLiteSetHeardSlot(&lite, 1);
    TEST_ASSERT_FALSE(MeshCoreCompanion::needsAnnounce(&lite, user, now + 60));

    const meshtastic_User renamed =
        MeshCoreCompanion::senderUser("Rpt2", false, pub, meshtastic_Config_DeviceConfig_Role_REPEATER);
    TEST_ASSERT_TRUE(MeshCoreCompanion::needsAnnounce(&lite, renamed, now + 60));
    TEST_ASSERT_TRUE(MeshCoreCompanion::needsAnnounce(&lite, user, now + MeshCoreCompanion::HEARD_REFRESH_SECS));
    TEST_ASSERT_FALSE(MeshCoreCompanion::needsAnnounce(&lite, user, 0)); // clock untrusted: nothing to compare

    MeshCoreRx rx0(0, 10.0f, -80);
    MeshCoreRx rx2(2, 0, 0);
    TEST_ASSERT_TRUE(MeshCoreCompanion::needsAnnounce(&lite, user, now + 60, &rx0));
    lite.has_hops_away = true;
    lite.hops_away = 0;
    nodeInfoLiteSetBit(&lite, NODEINFO_BITFIELD_HAS_SNR_MASK, true);
    lite.snr = 10.0f;
    TEST_ASSERT_FALSE(MeshCoreCompanion::needsAnnounce(&lite, user, now + 60, &rx0));
    TEST_ASSERT_TRUE(MeshCoreCompanion::needsAnnounce(&lite, user, now + 60, &rx2));
    lite.snr = 8.0f; // jitter inside the band waits for the refresh interval like any other repeat
    TEST_ASSERT_FALSE(MeshCoreCompanion::needsAnnounce(&lite, user, now + 60, &rx0));
    lite.snr = 6.5f; // a real link change is announced at once
    TEST_ASSERT_TRUE(MeshCoreCompanion::needsAnnounce(&lite, user, now + 60, &rx0));
    lite.snr = 12.9f;
    TEST_ASSERT_FALSE(MeshCoreCompanion::needsAnnounce(&lite, user, now + 60, &rx0));
    lite.snr = 13.0f;
    TEST_ASSERT_TRUE(MeshCoreCompanion::needsAnnounce(&lite, user, now + 60, &rx0));
    lite.snr = 8.0f;
    TEST_ASSERT_TRUE(MeshCoreCompanion::needsAnnounce(&lite, user, now + MeshCoreCompanion::HEARD_REFRESH_SECS, &rx0));
}

// A MeshCore path can be far longer than Meshtastic's 3-bit hop fields. The NodeDB keeps the capped value, so a frame that
// crossed 20 repeaters must not look like news every time it is heard.
void test_a_path_longer_than_the_hop_fields_does_not_reannounce_every_frame(void)
{
    uint8_t pub[32];
    fillPub(pub, 0x23, 6);
    const meshtastic_User user = MeshCoreCompanion::senderUser("Far", false, pub, meshtastic_Config_DeviceConfig_Role_REPEATER);
    const uint32_t now = 1000000;

    meshtastic_NodeInfoLite lite = meshtastic_NodeInfoLite_init_zero;
    TypeConversions::CopyUserToNodeInfoLite(&lite, user);
    lite.last_heard = now;
    nodeInfoLiteSetHeardSlot(&lite, 1);
    lite.has_hops_away = true;
    lite.hops_away = MeshCoreCompanion::HOP_START; // what hopFields stores for any longer path

    const MeshCoreRx farAway(20, 0, 0);
    TEST_ASSERT_FALSE(MeshCoreCompanion::needsAnnounce(&lite, user, now + 60, &farAway));
    const MeshCoreRx nearer(3, 0, 0);
    TEST_ASSERT_TRUE(MeshCoreCompanion::needsAnnounce(&lite, user, now + 60, &nearer)); // a real change still announces
}

// A route whose signal was never measured must not announce a made-up 0 dB reading.
void test_an_unmeasured_direct_route_has_no_signal_to_announce(void)
{
    uint8_t pub[32];
    fillPub(pub, 0x24, 7);
    const meshtastic_User user = MeshCoreCompanion::senderUser("Imp", true, pub, meshtastic_Config_DeviceConfig_Role_CLIENT);
    const uint32_t now = 1000000;

    meshtastic_NodeInfoLite lite = meshtastic_NodeInfoLite_init_zero;
    TypeConversions::CopyUserToNodeInfoLite(&lite, user);
    lite.last_heard = now;
    nodeInfoLiteSetHeardSlot(&lite, 1);
    lite.has_hops_away = true;
    lite.hops_away = 0;

    const MeshCoreRx unmeasured = MeshCoreRx::unmeasured(0);
    TEST_ASSERT_FALSE(unmeasured.hasSignal);
    TEST_ASSERT_FALSE(MeshCoreCompanion::needsAnnounce(&lite, user, now + 60, &unmeasured)); // no SNR is not news here
}

void test_contacts_find_a_name_only_when_unique(void)
{
    MeshCoreCompanion comp;
    uint8_t a[32], b[32], c[32];
    fillPub(a, 1, 10);
    fillPub(b, 2, 20);
    fillPub(c, 3, 30);
    comp.learnContact(a, "Alice");
    comp.learnContact(b, "Alice");
    comp.learnContact(c, "Carol");

    TEST_ASSERT_NULL(comp.nodes.findUniqueByName("Alice", MeshCoreNode::CHAT)); // two people share it: it cannot pick one
    TEST_ASSERT_EQUAL_PTR(comp.nodes.find(c), comp.nodes.findUniqueByName("Carol", MeshCoreNode::CHAT));
    TEST_ASSERT_NULL(comp.nodes.findUniqueByName("Nobody", MeshCoreNode::CHAT));
}

static void sharedBetweenTestSeeds(uint8_t secret[32], uint8_t pubA[32], uint8_t pubB[32])
{
    Ed25519::derivePublicKey(pubA, kSeedA);
    Ed25519::derivePublicKey(pubB, kSeedB);
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedA, pubB, secret));
}

void test_path_ack_round_trip(void)
{
    uint8_t secret[32], pubA[32], pubB[32];
    sharedBetweenTestSeeds(secret, pubA, pubB);

    const uint8_t hops[] = {0x11, 0x22};
    uint8_t ack[4] = {0xD4, 0xC3, 0xB2, 0xA1};
    uint8_t frame[64];
    const size_t len = MeshCoreCompanion::encodePathReturn(secret, pubA[0], pubB[0], hops, 2, 0x03, ack, sizeof(ack), nullptr,
                                                           frame, sizeof(frame));
    TEST_ASSERT_GREATER_THAN(0, len);
    TEST_ASSERT_EQUAL_HEX8(0x21, frame[0]); // PATH, flood

    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(frame, len, &info));
    MeshCoreCompanion::PathReturn pr;
    TEST_ASSERT_TRUE(MeshCoreCompanion::decodePathReturn(secret, frame, len, info, &pr));
    TEST_ASSERT_EQUAL_HEX8(2, pr.pathLenByte);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(hops, pr.path, 2);
    uint32_t hash = 0;
    TEST_ASSERT_TRUE(pr.ackHash(&hash));
    TEST_ASSERT_EQUAL_HEX32(0xA1B2C3D4, hash);

    uint8_t wrong[32];
    memcpy(wrong, secret, 32);
    wrong[5] ^= 1;
    TEST_ASSERT_FALSE(MeshCoreCompanion::decodePathReturn(wrong, frame, len, info, &pr));
}

void test_path_ack_skips_the_walked_path(void)
{
    uint8_t secret[32], pubA[32], pubB[32];
    sharedBetweenTestSeeds(secret, pubA, pubB);

    // path_len 0x42: 2-byte hashes, 2 hops (4 bytes of path), then extra type ACK and the hash.
    const uint8_t plain[] = {0x42, 0x11, 0x22, 0x33, 0x44, 0x03, 0x78, 0x56, 0x34, 0x12};
    uint8_t frame[80];
    const size_t len = sealDatagram(secret, 0x08, pubA[0], pubB[0], plain, sizeof(plain), frame, sizeof(frame));
    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(frame, len, &info));

    MeshCoreCompanion::PathReturn pr;
    TEST_ASSERT_TRUE(MeshCoreCompanion::decodePathReturn(secret, frame, len, info, &pr));
    uint32_t hash = 0;
    TEST_ASSERT_TRUE(pr.ackHash(&hash));
    TEST_ASSERT_EQUAL_HEX32(0x12345678, hash);
}

// A path return carries a RESPONSE, an ACK or the 0xFF filler; a text or request relabelled as one is refused (ZephCore
// 1.19.0). The whole byte counts: 0x0F shares the filler's low nibble and is still refused.
void test_path_with_another_extra_is_refused(void)
{
    uint8_t secret[32], pubA[32], pubB[32];
    sharedBetweenTestSeeds(secret, pubA, pubB);

    for (const uint8_t extraType : {0x0F, 0x02, 0x00}) {
        const uint8_t plain[] = {0x00, extraType, 1, 2, 3, 4};
        uint8_t frame[64];
        const size_t len = sealDatagram(secret, 0x08, pubA[0], pubB[0], plain, sizeof(plain), frame, sizeof(frame));
        MeshCoreRepeater::FrameInfo info;
        TEST_ASSERT_TRUE(MeshCoreRepeater::parse(frame, len, &info));
        MeshCoreCompanion::PathReturn pr;
        TEST_ASSERT_FALSE(MeshCoreCompanion::decodePathReturn(secret, frame, len, info, &pr));
    }
}

// A path return with nothing to carry has the filler extra: it is read, and carries no ACK.
void test_path_return_without_extra_has_no_ack(void)
{
    uint8_t secret[32], pubA[32], pubB[32];
    sharedBetweenTestSeeds(secret, pubA, pubB);

    const uint8_t hops[] = {0x33};
    uint8_t frame[64];
    const size_t len =
        MeshCoreCompanion::encodePathReturn(secret, pubA[0], pubB[0], hops, 1, 0, nullptr, 0, nullptr, frame, sizeof(frame));
    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(frame, len, &info));
    MeshCoreCompanion::PathReturn pr;
    TEST_ASSERT_TRUE(MeshCoreCompanion::decodePathReturn(secret, frame, len, info, &pr));
    TEST_ASSERT_EQUAL_HEX8(MeshCoreCompanion::PATH_EXTRA_NONE, pr.extraType);
    uint32_t hash = 0;
    TEST_ASSERT_FALSE(pr.ackHash(&hash));
}

void test_contact_and_channel_sender_share_one_node(void)
{
    MeshCoreCompanion c;
    uint8_t pub[32];
    fillPub(pub, 0x31, 5);
    // The same name gives the same node whether it first spoke in a channel or advertised: one entry in the client.
    TEST_ASSERT_EQUAL_HEX32(MeshCoreCompanion::senderNodeNum("Alice"), c.learnContact(pub, "Alice")->nodeNum);
}

void test_group_text_marks_replies_and_known_mentions(void)
{
    MeshCoreCompanion c;
    uint8_t pub[32];
    fillPub(pub, 0x41, 9);
    c.learnContact(pub, "Carol");
    c.noteRecentText(1234, "Bob Builder");

    char out[200];
    c.prepareGroupText("hi", 1234, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("@[Bob Builder] hi", out);

    c.prepareGroupText("hey @carol and @Bob Builder, @nobody.", 0, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("hey @[Carol] and @[Bob Builder], @[nobody].", out);

    c.prepareGroupText("@Carolina stays", 0, out, sizeof(out)); // "Carol" is not the whole word: one unknown word
    TEST_ASSERT_EQUAL_STRING("@[Carolina] stays", out);

    c.prepareGroupText("mail a@b.com or @ alone", 0, out, sizeof(out)); // not at a word start / no name
    TEST_ASSERT_EQUAL_STRING("mail a@b.com or @ alone", out);

    c.prepareGroupText("already @[Carol]", 99, out, sizeof(out)); // unknown reply id, existing mention
    TEST_ASSERT_EQUAL_STRING("already @[Carol]", out);

    // A body that opens with its own tag (the ping answer) is not tagged twice
    c.prepareGroupText("@[Bob Builder] 2 hops", 1234, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("@[Bob Builder] 2 hops", out);
}

void test_reply_tag_cites_the_newest_text_by_that_name(void)
{
    MeshCoreCompanion c;
    c.noteRecentText(1234, "Bob Builder");
    c.noteRecentText(1235, "Carol");
    c.noteRecentText(1236, "Bob Builder");

    const char *rest = nullptr;
    TEST_ASSERT_EQUAL_UINT32(1236, c.replyTarget("@[Bob Builder] hola", &rest));
    TEST_ASSERT_EQUAL_STRING("hola", rest);

    TEST_ASSERT_EQUAL_UINT32(1235, c.replyTarget("@[Carol] ok", &rest));
    TEST_ASSERT_EQUAL_STRING("ok", rest);
}

void test_reply_tag_leaves_text_without_a_recent_match(void)
{
    MeshCoreCompanion c;
    c.noteRecentText(1234, "Bob");

    const char *rest = nullptr;
    TEST_ASSERT_EQUAL_UINT32(0, c.replyTarget("@[Nobody] hola", &rest)); // no recent text by that name
    TEST_ASSERT_EQUAL_STRING("@[Nobody] hola", rest);

    TEST_ASSERT_EQUAL_UINT32(0, c.replyTarget("@[Bob]hola", &rest)); // no space after the tag: not a reply
    TEST_ASSERT_EQUAL_STRING("@[Bob]hola", rest);

    TEST_ASSERT_EQUAL_UINT32(0, c.replyTarget("hola @[Bob] que tal", &rest)); // a mention in the middle is not a reply
    TEST_ASSERT_EQUAL_STRING("hola @[Bob] que tal", rest);
}

// Our TXT_MSG as a repeater re-floods it: same payload, one more two-byte hop on the path.
static size_t repeaterEcho(const uint8_t *frame, size_t len, uint8_t *echo)
{
    echo[0] = frame[0];
    echo[1] = frame[1] + 1;
    echo[2] = 0xAB; // the repeater's hop hash, the relay the client is told about
    echo[3] = 0xCD;
    memcpy(&echo[4], &frame[2], len - 2);
    return len + 2;
}

static meshtastic_Routing_Error routingError(const meshtastic_MeshPacket &p)
{
    meshtastic_Routing r = meshtastic_Routing_init_default;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, &meshtastic_Routing_msg, &r));
    return r.error_reason;
}

class CaptureRouter : public Router
{
  public:
    ~CaptureRouter()
    {
        iface.release();
        delete cryptLock;
        cryptLock = nullptr;
    }

    void setRadio(RadioInterface *r)
    {
        iface.release();
        iface.reset(r);
    }

    // As Router::perhapsHandleReceived: a received packet carrying our own number is taken for an echo and goes nowhere.
    void enqueueReceivedMessage(meshtastic_MeshPacket *p) override
    {
        if (!isFromUs(p))
            received.push_back(*p);
        packetPool.release(p);
    }

    std::vector<meshtastic_MeshPacket> received;
};

// Stands where RoutingModule stands for what is delivered locally: what reaches it is what reaches the client.
class LocalRoutingCapture : public MeshModule
{
  public:
    explicit LocalRoutingCapture(std::vector<meshtastic_MeshPacket> &into) : MeshModule("localRouting"), into(into)
    {
        isPromiscuous = true;
    }

  protected:
    bool wantPacket(const meshtastic_MeshPacket *p) override { return p->decoded.portnum == meshtastic_PortNum_ROUTING_APP; }

    ProcessMessage handleReceived(const meshtastic_MeshPacket &mp) override
    {
        into.push_back(mp);
        return ProcessMessage::CONTINUE;
    }

  private:
    std::vector<meshtastic_MeshPacket> &into;
};

class CaptureRadio : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }
    uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) override { return 100; }
    bool queueMeshCoreFrame(const uint8_t *bytes, size_t len, uint32_t delayMs = 0) override
    {
        memcpy(frame, bytes, len);
        frameLen = len;
        lastDelayMs = delayMs;
        framesQueued++;
        return !refuses;
    }

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t frameLen = 0;
    uint32_t lastDelayMs = 0;
    size_t framesQueued = 0;
    bool refuses = false; // as over the duty cycle
};

// Our identity (kSeedA) with one contact, Bob (kSeedB), who has a key. Swaps in a node DB and a capturing router for the test.
// A frame as the radio delivers it, then the service ticks that check any advert signature it left waiting: the receive
// path never runs Ed25519 itself.
static void hear(MeshCoreCompanion &c, const uint8_t *raw, size_t len, float snr, int32_t rssi, float freqErr = 0.0f)
{
    c.handleFrame(raw, len, snr, rssi, freqErr);
    while (c.hasDeferredAdverts())
        c.verifyDeferredAdvert();
}

struct DirectSetup {
    // A RadioInterface sizes its slot time from the region in force, which nothing earlier in this suite sets.
    struct RegionReady {
        RegionReady() { initRegion(); }
    } regionReady;
    NodeDB *previousNodeDB = nodeDB;
    Router *previousRouter = router;
    CaptureRouter capture;
    LocalRoutingCapture localRouting{capture.received};
    MeshCoreCompanion c;
    CaptureRadio radio;
    uint8_t pubA[32] = {};
    uint8_t pubB[32] = {};
    uint32_t bobNum = 0;

    DirectSetup()
    {
        nodeDB = new NodeDB();
        router = &capture;
        Ed25519::derivePublicKey(pubA, kSeedA);
        Ed25519::derivePublicKey(pubB, kSeedB);
        c.setIdentity(kSeedA, pubA);
        bobNum = c.learnContact(pubB, "Bob")->nodeNum;
    }

    ~DirectSetup()
    {
        delete nodeDB;
        nodeDB = previousNodeDB;
        router = previousRouter;
    }
};

// A direct message to a MeshCore contact must reach the client as relayed when a repeater re-floods it, then as delivered when
// the contact's ACK arrives. Regression guard: without the relay report the client stays on "Sending..." until the ACK.
void test_direct_relay_echo_reports_relayed_then_delivered(void)
{
    DirectSetup s;
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));

    uint8_t echo[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t echoLen = repeaterEcho(s.radio.frame, s.radio.frameLen, echo);
    hear(s.c, echo, echoLen, 0, 0);
    TEST_ASSERT_EQUAL_UINT(1, s.capture.received.size());
    const meshtastic_MeshPacket &relayed = s.capture.received[0];
    TEST_ASSERT_EQUAL_UINT32(nodeDB->getNodeNum(), relayed.from);
    TEST_ASSERT_EQUAL_UINT32(42, relayed.decoded.request_id);
    TEST_ASSERT_EQUAL_HEX8(0xAB, relayed.relay_node);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, routingError(relayed));

    hear(s.c, echo, echoLen, 0, 0); // another repeater re-flooding it
    TEST_ASSERT_EQUAL_UINT(1, s.capture.received.size());

    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(s.radio.frame, s.radio.frameLen, &info));
    uint8_t rxSecret[32];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, rxSecret));
    char text[MeshCoreCompanion::MAX_TEXT_LEN + 1];
    uint32_t ts = 0;
    uint8_t flags = 0;
    TEST_ASSERT_TRUE(
        MeshCoreCompanion::decodeDirectText(rxSecret, s.radio.frame, s.radio.frameLen, info, text, sizeof(text), &ts, &flags));

    uint8_t ack[8];
    const size_t ackLen = MeshCoreCompanion::encodeAck(MeshCoreCompanion::ackHash(ts, flags, text, s.pubA), ack, sizeof(ack));
    hear(s.c, ack, ackLen, 0, 0);
    TEST_ASSERT_EQUAL_UINT(2, s.capture.received.size());
    TEST_ASSERT_EQUAL_UINT32(s.bobNum, s.capture.received[1].from);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, routingError(s.capture.received[1]));
}

// Lets the wait of the attempt on air run out, and the companion act on it.
static void letAttemptExpire(DirectSetup &s)
{
    s.c.noteOnAir(s.radio.frame, s.radio.frameLen);
    // CaptureRadio: 100 ms of airtime. Past the longest wait any route of 63 hops could have: one attempt at a time ends.
    Time::setTestMillis(Time::getMillis() + MeshCoreDmRetry::directTimeoutMs(100, 63) + 1);
    s.c.service();
}

static void letEveryAttemptExpire(DirectSetup &s)
{
    for (uint8_t i = 0; i < MeshCoreDmRetry::MAX_ATTEMPTS; i++)
        letAttemptExpire(s);
}

// The text, timestamp and flags of the direct message on air, as Bob reads them.
struct BobReads {
    char text[MeshCoreCompanion::MAX_TEXT_LEN + 1] = {};
    uint32_t timestamp = 0;
    uint8_t flags = 0;
    MeshCoreRepeater::FrameInfo info;
};
static BobReads bobReads(DirectSetup &s)
{
    BobReads r;
    uint8_t secret[32];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, secret));
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(s.radio.frame, s.radio.frameLen, &r.info));
    TEST_ASSERT_TRUE(MeshCoreCompanion::decodeDirectText(secret, s.radio.frame, s.radio.frameLen, r.info, r.text, sizeof(r.text),
                                                         &r.timestamp, &r.flags));
    return r;
}

// Bob tells us the route to him, as his answer to one of our floods: a path return, flooded, with no ACK in it.
static void bobSendsRoute(DirectSetup &s, const uint8_t *hops, uint8_t pathLenByte)
{
    uint8_t secret[32], frame[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, secret));
    const size_t len = MeshCoreCompanion::encodePathReturn(secret, s.pubA[0], s.pubB[0], hops, pathLenByte, 0, nullptr, 0,
                                                           nullptr, frame, sizeof(frame));
    hear(s.c, frame, len, 0, 0);
}

static void bobAcks(DirectSetup &s, const BobReads &r)
{
    uint8_t ack[8];
    const size_t len =
        MeshCoreCompanion::encodeAck(MeshCoreCompanion::ackHash(r.timestamp, r.flags, r.text, s.pubA), ack, sizeof(ack));
    hear(s.c, ack, len, 0, 0);
}

// A relayed direct message whose ACK never comes stops quietly at the relay once every attempt has gone unanswered, as a
// Meshtastic DM does once its relay has ACKed it. Regression guard: reporting a failure after "relayed" turns a
// delivered-to-mesh message into a failed one.
void test_relayed_direct_message_times_out_silently(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    uint8_t echo[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t echoLen = repeaterEcho(s.radio.frame, s.radio.frameLen, echo);
    hear(s.c, echo, echoLen, 0, 0);
    TEST_ASSERT_EQUAL_UINT(1, s.capture.received.size());

    letEveryAttemptExpire(s);
    TEST_ASSERT_EQUAL_UINT(1, s.capture.received.size());
}

// A direct message that nothing relays or acknowledges is reported as failed once its last attempt has gone unanswered.
// Regression guard: the relayed exemption must not swallow the failure for a message that never left the air.
void test_unrelayed_direct_message_times_out_as_failed(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));

    letEveryAttemptExpire(s);
    TEST_ASSERT_EQUAL_UINT(1, s.capture.received.size());
    TEST_ASSERT_EQUAL_UINT32(s.bobNum, s.capture.received[0].from);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_MAX_RETRANSMIT, routingError(s.capture.received[0]));
}

// With no route, a direct message floods up to three times, as the MeshCore app sends it: the same timestamp, the attempt
// number in the flags' low bits, and no failure reported before the last one. Regression guard: one attempt and a 30 s wait.
void test_unanswered_direct_message_floods_three_attempts(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    const BobReads first = bobReads(s);
    TEST_ASSERT_EQUAL_UINT8(0, first.flags);

    for (uint8_t attempt = 1; attempt < MeshCoreDmRetry::MAX_ATTEMPTS; attempt++) {
        letAttemptExpire(s);
        TEST_ASSERT_EQUAL_UINT(0, s.capture.received.size());
        const BobReads again = bobReads(s);
        TEST_ASSERT_EQUAL_UINT8(attempt, again.flags);
        TEST_ASSERT_EQUAL_UINT32(first.timestamp, again.timestamp);
        TEST_ASSERT_EQUAL(MC_ROUTE_FLOOD, again.info.route_type);
    }
    TEST_ASSERT_EQUAL_UINT(MeshCoreDmRetry::MAX_ATTEMPTS, s.radio.framesQueued);
}

// The ACK of an earlier attempt still settles the message: it was only late.
void test_ack_of_an_earlier_attempt_delivers(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    const BobReads first = bobReads(s);
    letAttemptExpire(s);

    bobAcks(s, first);
    TEST_ASSERT_EQUAL_UINT(1, s.capture.received.size());
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, routingError(s.capture.received[0]));
}

// Giving up on a retry is not giving up on the ACK: a distant contact's can take longer than every attempt, and MeshCore
// still takes it. Regression guard: the message was forgotten at the last timeout and stayed "failed" although it arrived.
void test_an_ack_after_the_last_attempt_still_delivers(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    const BobReads first = bobReads(s);
    letEveryAttemptExpire(s);

    bobAcks(s, first);
    TEST_ASSERT_EQUAL_UINT(2, s.capture.received.size());
    TEST_ASSERT_EQUAL_UINT32(42, s.capture.received[1].decoded.request_id);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, routingError(s.capture.received[1]));

    bobAcks(s, first); // a second copy of it
    TEST_ASSERT_EQUAL_UINT(2, s.capture.received.size());
}

// The late ACK is awaited for a while, not for ever.
void test_an_ack_after_the_late_window_is_ignored(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    const BobReads first = bobReads(s);
    letEveryAttemptExpire(s);
    Time::setTestMillis(Time::getMillis() + MeshCoreCompanion::LATE_ACK_WINDOW_MS + 1);
    s.c.service();

    bobAcks(s, first);
    TEST_ASSERT_EQUAL_UINT(1, s.capture.received.size());
}

// A message already given up on makes room for a new one without being reported failed a second time.
void test_a_given_up_message_yields_its_slot_silently(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 1, "hola", 1700000000, &s.radio));
    letEveryAttemptExpire(s);
    for (uint32_t id = 2; id <= 9; id++)
        TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, id, "hola", 1700000000, &s.radio));
    TEST_ASSERT_EQUAL_UINT(1, s.capture.received.size());
}

// A path return teaches the route: the next direct message walks it, and only the last attempt floods, with the route
// forgotten (the MeshCore app resets the path before it). Regression guard: every direct message flooded.
void test_direct_message_walks_the_learnt_route_and_floods_last(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    const uint8_t hops[] = {0x11, 0x22};
    bobSendsRoute(s, hops, 2);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    BobReads r = bobReads(s);
    TEST_ASSERT_EQUAL(MC_ROUTE_DIRECT, r.info.route_type);
    TEST_ASSERT_EQUAL_UINT8(2, r.info.path_hash_count);
    TEST_ASSERT_EQUAL_HEX8(0x11, s.radio.frame[2]);
    TEST_ASSERT_EQUAL_HEX8(0x22, s.radio.frame[3]);

    letAttemptExpire(s);
    TEST_ASSERT_EQUAL(MC_ROUTE_DIRECT, bobReads(s).info.route_type);
    letAttemptExpire(s);
    TEST_ASSERT_EQUAL(MC_ROUTE_FLOOD, bobReads(s).info.route_type);
    TEST_ASSERT_FALSE(s.c.nodes.find(s.pubB)->hasOutPath());
}

// Our direct message passed on by the first hop of its route reaches the client as relayed by that hop, even when the hop
// that is left is the last. Regression guard: no relay report for a direct send, or the next hop named as the relay.
void test_direct_message_passed_on_reports_the_first_hop(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    const uint8_t hops[] = {0x11, 0x22};
    bobSendsRoute(s, hops, 2);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));

    // 0x11 removes itself from the path and sends it on to 0x22.
    uint8_t forwarded[MeshCoreRepeater::MAX_FRAME_LEN];
    forwarded[0] = s.radio.frame[0];
    forwarded[1] = 1;
    forwarded[2] = 0x22;
    memcpy(&forwarded[3], &s.radio.frame[4], s.radio.frameLen - 4);
    hear(s.c, forwarded, s.radio.frameLen - 1, 0, 0);

    TEST_ASSERT_EQUAL_UINT(1, s.capture.received.size());
    TEST_ASSERT_EQUAL_UINT32(42, s.capture.received[0].decoded.request_id);
    TEST_ASSERT_EQUAL_HEX8(0x11, s.capture.received[0].relay_node);
}

// A route that carried an acknowledged message is kept when a later path return brings another one (ZephCore 1.19.0
// RouteHold). Regression guard: every path return replacing a working route.
void test_route_that_delivered_is_kept(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    const uint8_t working[] = {0x11, 0x22};
    bobSendsRoute(s, working, 2);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    bobAcks(s, bobReads(s));

    const uint8_t other[] = {0x33};
    bobSendsRoute(s, other, 1);
    const MeshCoreNode *bob = s.c.nodes.find(s.pubB);
    TEST_ASSERT_EQUAL_UINT8(2, bob->outPathLen);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(working, bob->outPath, 2);
}

// A route that has not delivered is replaced by the next path return, as MeshCore does.
void test_unproven_route_is_replaced(void)
{
    DirectSetup s;
    const uint8_t first[] = {0x11, 0x22};
    bobSendsRoute(s, first, 2);
    const uint8_t other[] = {0x33};
    bobSendsRoute(s, other, 1);
    const MeshCoreNode *bob = s.c.nodes.find(s.pubB);
    TEST_ASSERT_EQUAL_UINT8(1, bob->outPathLen);
    TEST_ASSERT_EQUAL_HEX8(0x33, bob->outPath[0]);
}

// Bob's flooded text is answered with a path return carrying the route his flood took and our ACK, so he learns the
// route back. Regression guard: a bare flooded ACK, which teaches nothing.
void test_flooded_text_is_answered_with_its_route_and_ack(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    uint8_t secret[32], frame[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, secret));
    const size_t len =
        MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], 1700000001, 0, "hola", frame, sizeof(frame));
    uint8_t heard[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t heardLen = repeaterEcho(frame, len, heard); // one repeater on the way: path 0xAB 0xCD
    hear(s.c, heard, heardLen, 0, 0);

    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(s.radio.frame, s.radio.frameLen, &info));
    TEST_ASSERT_EQUAL(MC_PAYLOAD_TYPE_PATH, info.payload_type);
    TEST_ASSERT_EQUAL_UINT32(MeshCoreCompanion::TXT_ACK_DELAY_MS, s.radio.lastDelayMs);
    MeshCoreCompanion::PathReturn pr;
    TEST_ASSERT_TRUE(MeshCoreCompanion::decodePathReturn(secret, s.radio.frame, s.radio.frameLen, info, &pr));
    TEST_ASSERT_EQUAL_HEX8(0x41, pr.pathLenByte); // the frame's own path: one 2-byte hash
    TEST_ASSERT_EQUAL_HEX8(0xAB, pr.path[0]);
    TEST_ASSERT_EQUAL_HEX8(0xCD, pr.path[1]);
    uint32_t hash = 0;
    TEST_ASSERT_TRUE(pr.ackHash(&hash));
    TEST_ASSERT_EQUAL_HEX32(MeshCoreCompanion::ackHash(1700000001, 0, "hola", s.pubB), hash);
}

// A text Bob sends again with the same timestamp means he never saw our ACK: that one floods instead of taking our route,
// and the route is no longer held (ZephCore 1.19.0). The first copy is answered over our route.
void test_repeated_direct_text_floods_its_ack(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    const uint8_t hops[] = {0x11};
    bobSendsRoute(s, hops, 1);
    uint8_t secret[32], frame[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, secret));
    const MeshCoreCompanion::DirectRoute arrived = {0, nullptr}; // a direct frame reaches us with its route walked

    for (uint8_t attempt = 0; attempt < 2; attempt++) {
        const size_t len = MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], 1700000001, attempt, "hola", frame,
                                                               sizeof(frame), nullptr, &arrived);
        hear(s.c, frame, len, 0, 0);
        MeshCoreRepeater::FrameInfo info;
        TEST_ASSERT_TRUE(MeshCoreRepeater::parse(s.radio.frame, s.radio.frameLen, &info));
        TEST_ASSERT_EQUAL(MC_PAYLOAD_TYPE_ACK, info.payload_type);
        TEST_ASSERT_EQUAL(attempt == 0 ? MC_ROUTE_DIRECT : MC_ROUTE_FLOOD, info.route_type);
    }
}

// Bob still floods his ACK though we hold a route to him: he may never have got our path, so it is sent again over our
// route, three seconds later (BaseChatMesh::handleReturnPathRetry).
void test_flooded_ack_over_a_known_route_resends_our_path(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    const uint8_t hops[] = {0x11};
    bobSendsRoute(s, hops, 1);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    const size_t before = s.radio.framesQueued;
    bobAcks(s, bobReads(s));

    TEST_ASSERT_EQUAL_UINT(before + 1, s.radio.framesQueued);
    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(s.radio.frame, s.radio.frameLen, &info));
    TEST_ASSERT_EQUAL(MC_PAYLOAD_TYPE_PATH, info.payload_type);
    TEST_ASSERT_EQUAL(MC_ROUTE_DIRECT, info.route_type);
    TEST_ASSERT_EQUAL_UINT32(3000, s.radio.lastDelayMs);
}

// MeshCore's ACK of a plain text is 6 bytes: the hash, the attempt tail and a random byte. Regression guard: only 4-byte
// ACKs accepted, which drops every ACK a MeshCore contact sends back over a route.
void test_six_byte_ack_settles_the_message(void)
{
    DirectSetup s;
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    const BobReads r = bobReads(s);
    uint8_t ack[8];
    TEST_ASSERT_EQUAL(
        8, MeshCoreCompanion::encodeAck(MeshCoreCompanion::ackHash(r.timestamp, r.flags, r.text, s.pubA), ack, sizeof(ack)));
    hear(s.c, ack, sizeof(ack), 0, 0);
    TEST_ASSERT_EQUAL_UINT(1, s.capture.received.size());
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, routingError(s.capture.received[0]));
}

// Bob's second and third attempts at one text only need our ACK again: the client has the message already.
void test_retried_direct_text_reaches_the_client_once(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    uint8_t secret[32], frame[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, secret));
    for (uint8_t attempt = 0; attempt < 3; attempt++) {
        const size_t queued = s.radio.framesQueued;
        const size_t len = MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], 1700000001, attempt, "hola", frame,
                                                               sizeof(frame), nullptr, nullptr);
        hear(s.c, frame, len, 0, 0);
        TEST_ASSERT_EQUAL_UINT(queued + 1, s.radio.framesQueued); // every attempt is acknowledged
    }
    TEST_ASSERT_EQUAL_UINT32(1, s.c.dmRx);
    size_t texts = 0;
    for (const meshtastic_MeshPacket &p : s.capture.received)
        texts += p.decoded.portnum == meshtastic_PortNum_TEXT_MESSAGE_APP;
    TEST_ASSERT_EQUAL_UINT(1, texts);
}

// The sender hashes the bytes it sent, so our ACK does too, although the client is given valid UTF-8. Regression guard: the
// ACK hashed the repaired text, so a text with a broken character was delivered but never acknowledged.
void test_a_text_with_a_broken_character_is_acknowledged_as_sent(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    const char *sent = "hola \xC3";
    uint8_t secret[32], frame[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, secret));
    for (uint8_t attempt = 0; attempt < 2; attempt++) {
        const MeshCoreCompanion::DirectRoute arrived = {0, nullptr};
        const size_t len = MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], 1700000001, attempt, sent, frame,
                                                               sizeof(frame), nullptr, &arrived);
        hear(s.c, frame, len, 0, 0);

        MeshCoreRepeater::FrameInfo info;
        TEST_ASSERT_TRUE(MeshCoreRepeater::parse(s.radio.frame, s.radio.frameLen, &info));
        TEST_ASSERT_EQUAL(MC_PAYLOAD_TYPE_ACK, info.payload_type);
        uint32_t hash = 0;
        memcpy(&hash, &s.radio.frame[info.header_len], sizeof(hash));
        TEST_ASSERT_EQUAL_HEX32(MeshCoreCompanion::ackHash(1700000001, attempt, sent, s.pubB), hash);
    }
    TEST_ASSERT_EQUAL_UINT32(1, s.c.dmRx);
    size_t texts = 0;
    for (const meshtastic_MeshPacket &p : s.capture.received) {
        if (p.decoded.portnum != meshtastic_PortNum_TEXT_MESSAGE_APP)
            continue;
        texts++;
        TEST_ASSERT_EQUAL_UINT(6, p.decoded.payload.size);
        TEST_ASSERT_EQUAL_MEMORY("hola ?", p.decoded.payload.bytes, 6);
    }
    TEST_ASSERT_EQUAL_UINT(1, texts);
}

// One flooded path return arrives once per repeater: only the first copy is learnt and answered.
void test_copies_of_a_path_return_are_answered_once(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    uint8_t secret[32], frame[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, secret));
    const uint8_t hops[] = {0x11};
    const size_t len =
        MeshCoreCompanion::encodePathReturn(secret, s.pubA[0], s.pubB[0], hops, 1, 0, nullptr, 0, nullptr, frame, sizeof(frame));
    hear(s.c, frame, len, 0, 0);
    hear(s.c, frame, len, 0, 0);
    TEST_ASSERT_EQUAL_UINT(1, s.radio.framesQueued);
}

// The flood copies of one datagram we cannot read cost its source hash one failure, so Bob, who shares that hash, is
// still heard.
void test_copies_of_one_unreadable_datagram_do_not_block_its_source_hash(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    uint8_t secret[32], frame[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, secret));
    uint8_t wrong[32] = {1};
    const size_t foreignLen = MeshCoreCompanion::encodeDirectText(wrong, s.pubA[0], s.pubB[0], 1700000001, 0, "ajeno", frame,
                                                                  sizeof(frame), nullptr, nullptr);
    for (uint8_t copy = 0; copy < MeshCoreMacFailThrottle::BUDGET; copy++)
        hear(s.c, frame, foreignLen, 0, 0);

    const size_t len = MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], 1700000002, 0, "hola", frame,
                                                           sizeof(frame), nullptr, nullptr);
    hear(s.c, frame, len, 0, 0);
    TEST_ASSERT_EQUAL_UINT32(1, s.c.dmRx);
}

// A message the radio refuses must not cost an older one its place: with every slot taken, nothing is reported failed.
void test_refused_direct_message_evicts_no_pending_one(void)
{
    DirectSetup s;
    for (uint32_t id = 1; id <= 8; id++)
        TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, id, "hola", 1700000000, &s.radio));
    s.radio.refuses = true;
    TEST_ASSERT_FALSE(s.c.sendDirectText(s.bobNum, 9, "hola", 1700000000, &s.radio));
    TEST_ASSERT_EQUAL_UINT(0, s.capture.received.size());
}

// An attempt the queue refuses is offered again, not counted. Regression guard: one refusal, as over the duty cycle, reported
// the message failed; and the refused attempt must not leave a zero hash that any ACK of zero would match.
void test_a_refused_retry_is_offered_again(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    s.radio.refuses = true;
    letAttemptExpire(s);
    TEST_ASSERT_EQUAL_UINT(0, s.capture.received.size());

    uint8_t zeroAck[8];
    hear(s.c, zeroAck, MeshCoreCompanion::encodeAck(0, zeroAck, sizeof(zeroAck)), 0, 0);
    TEST_ASSERT_EQUAL_UINT(0, s.capture.received.size());

    s.radio.refuses = false;
    Time::setTestMillis(Time::getMillis() + MeshCoreDmRetry::QUEUE_RETRY_MS + 1);
    s.c.service();
    const BobReads second = bobReads(s);
    TEST_ASSERT_EQUAL_UINT8(1, second.flags);
    bobAcks(s, second);
    TEST_ASSERT_EQUAL_UINT(1, s.capture.received.size());
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, routingError(s.capture.received[0]));
}

// A radio that keeps refusing still ends in a failure the client sees, once.
void test_a_retry_refused_for_good_is_reported_failed(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    s.radio.refuses = true;
    letAttemptExpire(s);
    for (uint8_t i = 0; i < MeshCoreDmRetry::MAX_QUEUE_REFUSALS; i++) {
        Time::setTestMillis(Time::getMillis() + MeshCoreDmRetry::QUEUE_RETRY_MS + 1);
        s.c.service();
    }
    TEST_ASSERT_EQUAL_UINT(1, s.capture.received.size());
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_MAX_RETRANSMIT, routingError(s.capture.received[0]));
}

// A frame the radio can never send (TX disabled) fails its message at once, instead of leaving it on "Sending..." for ever.
void test_a_direct_message_the_radio_drops_is_reported_failed(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    s.c.noteDropped(s.radio.frame, s.radio.frameLen);
    TEST_ASSERT_EQUAL_UINT(1, s.capture.received.size());
    TEST_ASSERT_EQUAL_UINT32(42, s.capture.received[0].decoded.request_id);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_MAX_RETRANSMIT, routingError(s.capture.received[0]));
}

// Each repeater takes itself off a direct frame's path, so one that arrives with an empty path says nothing about how far
// its sender is: the distance a flood measured before stays.
void test_a_routed_text_does_not_turn_its_sender_into_a_neighbour(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    uint8_t secret[32], frame[MeshCoreRepeater::MAX_FRAME_LEN], heard[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, secret));
    size_t len = MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], 1700000001, 0, "lejos", frame, sizeof(frame));
    hear(s.c, heard, repeaterEcho(frame, len, heard), 0, 0); // flooded, through one repeater

    const MeshCoreCompanion::DirectRoute arrived = {0, nullptr};
    len = MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], 1700000002, 0, "sigo lejos", frame, sizeof(frame),
                                              nullptr, &arrived);
    hear(s.c, frame, len, 0, 0);

    const meshtastic_MeshPacket &routed = s.capture.received.back();
    TEST_ASSERT_EQUAL(meshtastic_PortNum_TEXT_MESSAGE_APP, routed.decoded.portnum);
    TEST_ASSERT_EQUAL_UINT8(1, routed.hop_start - routed.hop_limit);
}

// Our route to a contact having no hops does not make theirs to us direct: it can still cross a repeater.
void test_a_routed_text_keeps_the_distance_when_our_route_is_direct(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    MeshCoreNode *bob = s.c.nodes.find(s.pubB);
    bob->setHops(2);
    const uint8_t noHops[1] = {};
    TEST_ASSERT_TRUE(bob->setOutPath(noHops, 0));

    uint8_t secret[32], frame[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, secret));
    const MeshCoreCompanion::DirectRoute arrived = {0, nullptr};
    const size_t len = MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], 1700000002, 0, "sigo lejos", frame,
                                                           sizeof(frame), nullptr, &arrived);
    hear(s.c, frame, len, 0, 0);

    const meshtastic_MeshPacket &routed = s.capture.received.back();
    TEST_ASSERT_EQUAL(meshtastic_PortNum_TEXT_MESSAGE_APP, routed.decoded.portnum);
    TEST_ASSERT_EQUAL_UINT8(2, routed.hop_start - routed.hop_limit);
}

// The client takes the hops of a packet as its sender's distance, so everything written here in a contact's name carries
// the distance already known. Without that, every delivery report and command reply turned the contact into a neighbour.
static void assertEverythingFromBobIsHopsAway(const DirectSetup &s, uint8_t hops)
{
    size_t fromBob = 0;
    for (const meshtastic_MeshPacket &p : s.capture.received) {
        if (p.from != s.bobNum)
            continue;
        fromBob++;
        TEST_ASSERT_EQUAL_UINT8(hops, p.hop_start - p.hop_limit);
    }
    TEST_ASSERT_GREATER_THAN(0, fromBob);
}

void test_a_delivery_report_keeps_the_distance_of_its_contact(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    s.c.nodes.find(s.pubB)->setHops(3);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    s.c.noteDropped(s.radio.frame, s.radio.frameLen);
    assertEverythingFromBobIsHopsAway(s, 3);
}

// The wait for an ACK starts when the frame goes on air: while listen-before-talk holds it, no retry is queued.
void test_direct_message_waits_for_its_ack_from_when_it_is_on_air(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    const uint32_t longPastTheWait = MeshCoreDmRetry::directTimeoutMs(100, 63) + 1;
    Time::setTestMillis(Time::getMillis() + longPastTheWait);
    s.c.service();
    TEST_ASSERT_EQUAL_UINT(1, s.radio.framesQueued);

    s.c.noteOnAir(s.radio.frame, s.radio.frameLen);
    s.c.service();
    TEST_ASSERT_EQUAL_UINT(1, s.radio.framesQueued);
    Time::setTestMillis(Time::getMillis() + longPastTheWait);
    s.c.service();
    TEST_ASSERT_EQUAL_UINT(2, s.radio.framesQueued);
}

#if MESHTASTIC_MESHCORE_PATH_COMMAND
// A ".path" reply is answered from RAM: it never reaches the radio, and the report describes the text it answers.
struct GroupSetup {
    struct RegionReady {
        RegionReady() { initRegion(); }
    } regionReady;
    NodeDB *previousNodeDB = nodeDB;
    Router *previousRouter = router;
    meshtastic_Channel previousChannel = {};
    CaptureRouter capture;
    CaptureRadio radio;
    MeshCoreCompanion c;

    GroupSetup()
    {
        capture.setRadio(&radio);
        previousChannel = channels.getByIndex(0);
        nodeDB = new NodeDB();
        router = &capture;
        meshtastic_Channel &ch = channels.getByIndex(0);
        ch = meshtastic_Channel();
        ch.has_settings = true;
        ch.role = meshtastic_Channel_Role_PRIMARY;
        ch.settings.psk.size = sizeof(kPublicKey);
        memcpy(ch.settings.psk.bytes, kPublicKey, sizeof(kPublicKey));
        strncpy(ch.settings.name, "MC:Public", sizeof(ch.settings.name) - 1);
    }

    ~GroupSetup()
    {
        capture.setRadio(nullptr);
        channels.getByIndex(0) = previousChannel;
        delete nodeDB;
        nodeDB = previousNodeDB;
        router = previousRouter;
    }
};

/// What a listing names, one node per line, as the command that pages it would send it.
static std::string listing(const MeshCoreCompanion &companion, uint8_t typeFilter)
{
    std::string lines;
    companion.listNodes(
        typeFilter, [](void *out, const char *line) { static_cast<std::string *>(out)->append(line).append("\n"); }, &lines);
    return lines;
}

// A repeater the node DB knows: name plus the public key its path hash is the prefix of.
static void addRepeater(const uint8_t pub[32], const char *name)
{
    meshtastic_NodeInfoLite *n = nodeDB->getOrCreateMeshNode(MeshCoreNodeStore<1>::nodeNumForKey(pub));
    TEST_ASSERT_NOT_NULL(n);
    strncpy(n->long_name, name, sizeof(n->long_name) - 1);
    n->public_key.size = 32;
    memcpy(n->public_key.bytes, pub, 32);
}

// The same frame with a path spliced in: header, path_len, path, payload (see repeaterEcho).
static size_t withPath(const uint8_t *frame, size_t len, uint8_t *out, uint8_t hashSize, const uint8_t *hops, uint8_t count)
{
    out[0] = frame[0];
    out[1] = (uint8_t)(((hashSize - 1) << 6) | count);
    memcpy(&out[2], hops, (size_t)hashSize * count);
    memcpy(&out[2 + (size_t)hashSize * count], &frame[2], len - 2);
    return len + (size_t)hashSize * count;
}

static meshtastic_MeshPacket textPacket(uint8_t channel, uint32_t replyId, const char *text)
{
    meshtastic_MeshPacket p = {};
    p.id = 0x1234;
    p.channel = channel;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    p.decoded.reply_id = replyId;
    p.decoded.payload.size = strlen(text);
    memcpy(p.decoded.payload.bytes, text, p.decoded.payload.size);
    return p;
}

static const char *reportText(const meshtastic_MeshPacket &p, char *buf, size_t cap)
{
    const size_t n = p.decoded.payload.size < cap - 1 ? p.decoded.payload.size : cap - 1;
    memcpy(buf, p.decoded.payload.bytes, n);
    buf[n] = 0;
    return buf;
}

struct ReportCapture {
    char text[4096] = {};
    size_t len = 0;
    unsigned chunks = 0;
};

static void captureChunk(void *ctx, const char *text, size_t len)
{
    auto *c = static_cast<ReportCapture *>(ctx);
    TEST_ASSERT_TRUE(len <= sizeof(((meshtastic_MeshPacket *)nullptr)->decoded.payload.bytes));
    if (c->chunks++ && c->len + 1 < sizeof(c->text))
        c->text[c->len++] = '\n'; // separate messages in the app
    for (size_t i = 0; i < len && c->len + 1 < sizeof(c->text); i++)
        c->text[c->len++] = text[i];
    c->text[c->len] = 0;
}

static size_t formatOneRoute(MeshCoreCompanion &c, const MeshCoreCompanion::HeardPath &entry, const char *sender, char *out,
                             size_t cap)
{
    const MeshCoreCompanion::HeardPath *routes[] = {&entry};
    ReportCapture capture;
    c.formatPathReport(routes, 1, sender, captureChunk, &capture);
    const size_t n = strlen(capture.text) < cap - 1 ? strlen(capture.text) : cap - 1;
    memcpy(out, capture.text, n);
    out[n] = 0;
    return n;
}

/// Every text injected from index `from` on, i.e. all the pieces of one report.
static void collectReports(const CaptureRouter &capture, size_t from, char *buf, size_t cap)
{
    size_t o = 0;
    for (size_t i = from; i < capture.received.size(); i++) {
        const meshtastic_MeshPacket &p = capture.received[i];
        if (p.which_payload_variant != meshtastic_MeshPacket_decoded_tag ||
            p.decoded.portnum != meshtastic_PortNum_TEXT_MESSAGE_APP)
            continue;
        if (o && o + 1 < cap)
            buf[o++] = '\n';
        for (size_t k = 0; k < p.decoded.payload.size && o + 1 < cap; k++)
            buf[o++] = (char)p.decoded.payload.bytes[k];
    }
    buf[o] = 0;
}

// A routed frame reaches us with its path used up, which is not the same as straight from its sender. Regression guard:
// ".path" and the ping reply called it direct.
void test_a_routed_text_is_not_reported_as_direct(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    uint8_t secret[32], frame[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, secret));
    const MeshCoreCompanion::DirectRoute arrived = {0, nullptr};
    const size_t len = MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], 1700000001, 0, "hola", frame,
                                                           sizeof(frame), nullptr, &arrived);
    hear(s.c, frame, len, 7.5f, -70);
    const uint32_t id = s.capture.received.back().id;

    char out[256];
    TEST_ASSERT_TRUE(s.c.formatPingForPacket(id, out, sizeof(out), "Bob", MeshCoreCompanion::SIGNAL_SNR));
    TEST_ASSERT_NOT_NULL(strstr(out, "via route"));
    TEST_ASSERT_TRUE(s.c.formatRouteForPacket(id, out, sizeof(out), 0.0f, MeshCoreCompanion::SIGNAL_SNR, nullptr));
    TEST_ASSERT_NOT_NULL(strstr(out, "por ruta"));

    const size_t before = s.capture.received.size();
    meshtastic_MeshPacket command = textPacket(0, id, ".path");
    command.to = s.bobNum;
    TEST_ASSERT_TRUE(s.c.handlePathCommand(&command, true));
    char body[1024];
    collectReports(s.capture, before, body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "por ruta"));
    TEST_ASSERT_NULL(strstr(body, "⚡ directo"));
}

// The path on our direct message, passed on by its first hop, is what it has left to walk. Regression guard: ".path" listed
// the next hop as a repeater the message had crossed.
void test_a_passed_on_direct_message_lists_no_hops_still_to_walk(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    const uint8_t hops[] = {0x11, 0x22};
    bobSendsRoute(s, hops, 2);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    uint8_t forwarded[MeshCoreRepeater::MAX_FRAME_LEN];
    forwarded[0] = s.radio.frame[0];
    forwarded[1] = 1;
    forwarded[2] = 0x22;
    memcpy(&forwarded[3], &s.radio.frame[4], s.radio.frameLen - 4);
    hear(s.c, forwarded, s.radio.frameLen - 1, -4.0f, -90);

    const size_t before = s.capture.received.size();
    meshtastic_MeshPacket command = textPacket(0, 42, ".path");
    command.to = s.bobNum;
    TEST_ASSERT_TRUE(s.c.handlePathCommand(&command, true));
    char body[1024];
    collectReports(s.capture, before, body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "por ruta"));
}

// Every attempt is another frame, but the same text to the client. Regression guard: only echoes of the first attempt counted.
void test_echoes_of_a_retry_belong_to_its_text(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    letAttemptExpire(s);
    uint8_t echo[MeshCoreRepeater::MAX_FRAME_LEN];
    hear(s.c, echo, repeaterEcho(s.radio.frame, s.radio.frameLen, echo), -4.0f, -90);

    const MeshCoreCompanion::HeardPath *entry = s.c.heardFind(42);
    TEST_ASSERT_NOT_NULL(entry);
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)s.c.heardRouteCount(entry->frameHash));
}

// A received text keeps at most PATH_ROUTES_PER_TEXT routes, and the shortest are the ones that stay.
void test_heard_routes_keep_the_shortest_per_text(void)
{
    GroupSetup s;
    const uint32_t hash = 0x00A00001;
    const uint32_t from = MeshCoreCompanion::senderNodeNum("Alice");
    // Four routes of 4, 3, 2 and 1 hops: each differs, so none only refreshes another.
    for (uint8_t hopCount = 4; hopCount >= 1; hopCount--) {
        uint8_t path[8] = {hopCount, hopCount, hopCount, hopCount, 9, 9, 9, 9};
        s.c.noteHeardRoute(hopCount == 4 ? 0x100 : 0, hash, from, 0, path, 1, hopCount, 1, -5.0f, -80);
    }
    TEST_ASSERT_EQUAL_UINT32(MeshCoreCompanion::PATH_ROUTES_PER_TEXT, (uint32_t)s.c.heardRouteCount(hash));
    // The 4-hop route was the longest: it is the one that gave way.
    const MeshCoreCompanion::HeardPath *best = s.c.heardFindByFrom(from);
    TEST_ASSERT_NOT_NULL(best);
    TEST_ASSERT_EQUAL_UINT32(0x100, best->packetId);
}

// Only PATH_INCOMING_TEXTS received texts are kept: a newer one pushes the oldest out whole.
void test_heard_routes_forget_the_oldest_text(void)
{
    GroupSetup s;
    const uint32_t from = MeshCoreCompanion::senderNodeNum("Alice");
    const size_t texts = MeshCoreCompanion::PATH_INCOMING_TEXTS;
    for (uint32_t i = 0; i <= texts; i++)
        s.c.noteHeardRoute(0x100 + i, 0x00B00000 + i, from, 0, nullptr, 1, 0, 1, -5.0f, -80);
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)s.c.heardRouteCount(0x00B00000));
    TEST_ASSERT_NULL(s.c.heardFind(0x100));
    for (uint32_t i = 1; i <= texts; i++)
        TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)s.c.heardRouteCount(0x00B00000 + i));
}

// Only the last text we sent keeps its echoes; sending another drops the previous one, and received texts are untouched.
void test_heard_routes_keep_echoes_of_the_last_sent_text_only(void)
{
    GroupSetup s;
    const uint32_t me = nodeDB->getNodeNum();
    const uint32_t from = MeshCoreCompanion::senderNodeNum("Alice");
    s.c.noteHeardRoute(0x300, 0x00C00001, from, 0, nullptr, 1, 0, 1, -5.0f, -80);

    s.c.noteSentText(0x400, 0x00C00002, me, 0);
    for (uint8_t hopCount = 1; hopCount <= MeshCoreCompanion::PATH_ROUTES_OWN + 2; hopCount++) {
        uint8_t path[32];
        memset(path, hopCount, sizeof(path));
        s.c.noteHeardRoute(0, 0x00C00002, 0, 0, path, 1, hopCount, 1, -5.0f, -80);
    }
    TEST_ASSERT_EQUAL_UINT32(MeshCoreCompanion::PATH_ROUTES_OWN, (uint32_t)s.c.heardRouteCount(0x00C00002));

    s.c.noteSentText(0x401, 0x00C00003, me, 0);
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)s.c.heardRouteCount(0x00C00002));
    TEST_ASSERT_NULL(s.c.heardFind(0x400));
    TEST_ASSERT_NOT_NULL(s.c.heardFind(0x401));
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)s.c.heardRouteCount(0x00C00001));
}

// A channel text with two resolvable hops: the reply names them and carries the measured signal.
void test_path_command_answers_locally(void)
{
    GroupSetup s;
    const uint8_t pubA[32] = {0x11, 0x22};
    const uint8_t pubB[32] = {0x33, 0x44};
    addRepeater(pubA, "Alpha");
    addRepeater(pubB, "Bravo");

    const uint32_t packetId = 0x00ABC123;
    const uint8_t hops[] = {0x11, 0x22, 0x33, 0x44};
    const uint32_t fromNum = MeshCoreCompanion::senderNodeNum("Alice");
    s.c.noteHeardRoute(packetId, 0x00A1B2C3, fromNum, 0, hops, 2, 2, 1, -9.0f, -98);

    // The node the report names: the client had it announced with the " (MC)" suffix, which the report drops.
    meshtastic_NodeInfoLite *alice = nodeDB->getOrCreateMeshNode(fromNum);
    alice->bitfield |= NODEINFO_BITFIELD_HAS_USER_MASK;
    strncpy(alice->long_name, "Alice (MC)", sizeof(alice->long_name) - 1);

    const size_t before = s.capture.received.size();
    meshtastic_MeshPacket command = textPacket(0, packetId, ".path");
    TEST_ASSERT_TRUE(s.c.handlePathCommand(&command, false));

    bool delivery = false;
    for (size_t i = before; i < s.capture.received.size(); i++) {
        const meshtastic_MeshPacket &q = s.capture.received[i];
        if (q.which_payload_variant == meshtastic_MeshPacket_decoded_tag && q.decoded.portnum == meshtastic_PortNum_ROUTING_APP &&
            q.decoded.request_id == command.id)
            delivery = true;
    }
    TEST_ASSERT_TRUE(delivery);

    const meshtastic_MeshPacket &report = s.capture.received.back();
    TEST_ASSERT_EQUAL_UINT32(MeshCoreCompanion::PSEUDO_NODE_NUM, report.from);
    TEST_ASSERT_EQUAL_UINT32(NODENUM_BROADCAST, report.to);
    TEST_ASSERT_EQUAL_UINT32(packetId, report.decoded.reply_id);
    TEST_ASSERT_EQUAL_UINT8(0, report.channel);

    char body[256];
    reportText(report, body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "🛰️"));
    TEST_ASSERT_NOT_NULL(strstr(body, "de **Alice**"));
    TEST_ASSERT_NULL(strstr(body, "(MC)"));
    TEST_ASSERT_NOT_NULL(strstr(body, "Alpha"));
    TEST_ASSERT_NOT_NULL(strstr(body, "Bravo"));
    TEST_ASSERT_NOT_NULL(strstr(body, "SNR -9.0 dB"));
    TEST_ASSERT_NOT_NULL(strstr(body, "🛰️ Ruta de **Alice**"));
    TEST_ASSERT_NULL(strstr(body, "rutas")); // a count only when there is more than one route
    // Where and when, as the Meshtastic report says it.
    TEST_ASSERT_NOT_NULL(strstr(body, "Canal MC:Public · hace "));
    // Bold is for the sender only: one pair of markers.
    TEST_ASSERT_NULL(strstr(body, "**Alpha**"));
    TEST_ASSERT_NULL(strstr(strstr(body, "**Alice**") + 9, "**"));
}

// Only a reply is answered: without a reply target the ".path" is an ordinary text, not intercepted or injected.
void test_path_command_plain_path_is_not_intercepted(void)
{
    GroupSetup s;
    const uint8_t hops[] = {0xAB, 0xCD};
    const uint32_t packetId = 0x00ABC456;
    s.c.noteHeardRoute(packetId, 0x00A1B2C4, MeshCoreCompanion::senderNodeNum("Alice"), 0, hops, 2, 1, 1, -5.0f, -80);

    meshtastic_MeshPacket command = textPacket(0, 0, ".path");
    TEST_ASSERT_FALSE(s.c.handlePathCommand(&command, false));
    TEST_ASSERT_TRUE(s.capture.received.empty());
}

// Nothing heard yet: a short local notice, and the command still does not go out.
void test_path_command_without_data_is_a_hint(void)
{
    GroupSetup s;
    meshtastic_MeshPacket command = textPacket(0, 0x00ABC999, ".path");
    TEST_ASSERT_TRUE(s.c.handlePathCommand(&command, false));

    char body[256];
    reportText(s.capture.received.back(), body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "Sin datos"));
}

// Anything that is not exactly the command is left to the normal send path.
void test_path_command_ignores_other_text(void)
{
    GroupSetup s;
    meshtastic_MeshPacket dotted = textPacket(0, 0, ".paths");
    TEST_ASSERT_FALSE(s.c.handlePathCommand(&dotted, false));
    meshtastic_MeshPacket bare = textPacket(0, 0, "path");
    TEST_ASSERT_FALSE(s.c.handlePathCommand(&bare, false));
    meshtastic_MeshPacket withArgs = textPacket(0, 0, ".path foo");
    TEST_ASSERT_FALSE(s.c.handlePathCommand(&withArgs, false));
    meshtastic_MeshPacket otherChannel = textPacket(1, 0, ".path"); // not a MeshCore channel
    TEST_ASSERT_FALSE(s.c.handlePathCommand(&otherChannel, false));
    TEST_ASSERT_TRUE(s.capture.received.empty());
}

// An unknown hop, or one several nodes claim, is shown as hex rather than as a guess.
void test_path_report_uses_hex_for_unknown_and_ambiguous_hops(void)
{
    GroupSetup s;
    const uint8_t twinA[32] = {0x77, 0x01};
    const uint8_t twinB[32] = {0x77, 0x02};
    const uint8_t twinA2[32] = {0x77, 0x03}; // same name as twinA: the same node listed twice must collapse
    addRepeater(twinA, "Twin A");
    addRepeater(twinB, "Twin B");
    addRepeater(twinA2, "Twin A");

    MeshCoreCompanion::HeardPath entry;
    entry.hopCount = 2;
    entry.hashSize = 1;
    entry.routeType = 1;
    entry.snr = -5.0f;
    entry.rssi = -80;
    const uint8_t hops[] = {0x99, 0x77};
    memcpy(entry.path, hops, sizeof(hops));

    char body[256];
    TEST_ASSERT_TRUE(formatOneRoute(s.c, entry, nullptr, body, sizeof(body)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(body, "`99`"));          // no node claims it
    TEST_ASSERT_NOT_NULL(strstr(body, "Twin A|Twin B")); // ambiguous: both candidates, no duplicate
    TEST_ASSERT_NULL(strstr(body, "`77`"));
}

// A hop the node DB no longer holds is still named by the DM contact whose key prefix it is.
void test_path_report_falls_back_to_a_contact_key(void)
{
    GroupSetup s;
    const uint8_t pub[32] = {0xC7, 0xC8};
    s.c.learnContact(pub, "Contact RPT");

    MeshCoreCompanion::HeardPath entry;
    entry.hopCount = 1;
    entry.hashSize = 2;
    entry.routeType = 1;
    entry.snr = -5.0f;
    entry.rssi = -80;
    memcpy(entry.path, pub, 2);

    char body[256];
    TEST_ASSERT_TRUE(formatOneRoute(s.c, entry, nullptr, body, sizeof(body)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(body, "Contact RPT"));
}

// A report longer than one message is split into several: nothing is cut off.
void test_path_report_splits_without_cutting(void)
{
    GroupSetup s;
    MeshCoreCompanion::HeardPath entry;
    entry.hopCount = sizeof(entry.path) / 2; // a full stored path, two bytes per hop
    entry.hashSize = 2;
    entry.routeType = 1;
    entry.snr = -5.0f;
    entry.rssi = -80;
    for (size_t i = 0; i < sizeof(entry.path); i++)
        entry.path[i] = (uint8_t)(0x40 + i);

    const MeshCoreCompanion::HeardPath *routes[] = {&entry};
    ReportCapture capture;
    TEST_ASSERT_TRUE(s.c.formatPathReport(routes, 1, nullptr, captureChunk, &capture) >= 2);

    TEST_ASSERT_NOT_NULL(strstr(capture.text, "`4041`")); // the first hop
    char lastHop[16];
    snprintf(lastHop, sizeof(lastHop), "`%02X%02X`", 0x40 + (unsigned)sizeof(entry.path) - 2,
             0x40 + (unsigned)sizeof(entry.path) - 1);
    TEST_ASSERT_NOT_NULL(strstr(capture.text, lastHop)); // and the last one: nothing was dropped
    TEST_ASSERT_NOT_NULL(strstr(capture.text, "SNR -5.0 dB"));
    TEST_ASSERT_NULL(strstr(capture.text, "…"));
}

static const meshtastic_MeshPacket &receiveFromBob(DirectSetup &s, uint32_t timestamp)
{
    uint8_t secret[32], frame[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, secret));
    const size_t len =
        MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], timestamp, 0, "hola", frame, sizeof(frame));
    const size_t before = s.capture.received.size();
    hear(s.c, frame, len, 0, 0);
    TEST_ASSERT_TRUE(s.capture.received.size() > before);
    return s.capture.received.back();
}

// The client keeps two chats per node, one for PKI messages and one for plain ones, and files an incoming message by the
// PKI mark of the packet that carried it. A contact is always announced with the key its ADVERT signed, so the client
// opens its PKI chat and the user writes from there: the reply must be marked the same way or it lands in a second chat
// with the same name the user cannot answer from. Regression guard: a reply marked plain because the firmware only knew
// which chat the user wrote from last, or no mark at all.
void test_direct_reply_lands_in_the_pki_chat_of_the_contact(void)
{
    DirectSetup s;
    TEST_ASSERT_TRUE(receiveFromBob(s, 1700000001).pki_encrypted);
    TEST_ASSERT_TRUE(receiveFromBob(s, 1700000002).pki_encrypted); // and stays so on the next one
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    TEST_ASSERT_TRUE(receiveFromBob(s, 1700000003).pki_encrypted);
}

// The client opens the PKI chat from the key the node was announced with, and files the reply by the key the reply carries:
// both must be the contact's own, or the two chats part ways.
void test_direct_reply_carries_the_key_the_contact_was_announced_with(void)
{
    DirectSetup s;
    const meshtastic_MeshPacket reply = receiveFromBob(s, 1700000001);

    bool announced = false;
    for (const meshtastic_MeshPacket &p : s.capture.received) {
        if (p.decoded.portnum != meshtastic_PortNum_NODEINFO_APP || p.from != s.bobNum)
            continue;
        meshtastic_User user = meshtastic_User_init_zero;
        TEST_ASSERT_TRUE(pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, &meshtastic_User_msg, &user));
        TEST_ASSERT_EQUAL(32, user.public_key.size);
        TEST_ASSERT_EQUAL_MEMORY(s.pubB, user.public_key.bytes, 32);
        announced = true;
    }
    TEST_ASSERT_TRUE(announced);
    TEST_ASSERT_EQUAL(32, reply.public_key.size);
    TEST_ASSERT_EQUAL_MEMORY(s.pubB, reply.public_key.bytes, 32);
}

// A direct reply from Bob must survive Router's passesRoutingAuthGate and applyRoutingAuthCache
// without stripping pki_encrypted or public_key. Regression guard: Router's decoded ingress gate
// unconditionally cleared pki_encrypted/public_key on decoded packets, which demoted direct
// replies to channel 0 and opened a duplicate chat on the client.
void test_direct_reply_preserves_pki_through_router_auth_gate(void)
{
    DirectSetup s;
    meshtastic_MeshPacket reply = receiveFromBob(s, 1700000001);
    TEST_ASSERT_TRUE(reply.pki_encrypted);
    TEST_ASSERT_EQUAL(32, reply.public_key.size);
    TEST_ASSERT_EQUAL_MEMORY(s.pubB, reply.public_key.bytes, 32);

    TEST_ASSERT_EQUAL(RoutingAuthVerdict::ACCEPT, passesRoutingAuthGate(&reply));
    TEST_ASSERT_TRUE(applyRoutingAuthCache(&reply));
    TEST_ASSERT_TRUE(reply.pki_encrypted);
    TEST_ASSERT_EQUAL(32, reply.public_key.size);
    TEST_ASSERT_EQUAL_MEMORY(s.pubB, reply.public_key.bytes, 32);

    // Also verify untrusted decoded ingress from an unknown node still has PKI stripped
    meshtastic_MeshPacket rogue = reply;
    rogue.id++;
    rogue.from = 0x12345678;
    TEST_ASSERT_EQUAL(RoutingAuthVerdict::ACCEPT, passesRoutingAuthGate(&rogue));
    TEST_ASSERT_TRUE(applyRoutingAuthCache(&rogue));
    TEST_ASSERT_FALSE(rogue.pki_encrypted);
    TEST_ASSERT_EQUAL(0, rogue.public_key.size);

    // Bob's number and key are public: a decoded packet claiming them (e.g. over MQTT) that the bridge did not
    // inject must still have PKI stripped
    meshtastic_MeshPacket forged = reply;
    forged.id += 2;
    TEST_ASSERT_EQUAL(RoutingAuthVerdict::ACCEPT, passesRoutingAuthGate(&forged));
    TEST_ASSERT_TRUE(applyRoutingAuthCache(&forged));
    TEST_ASSERT_FALSE(forged.pki_encrypted);
    TEST_ASSERT_EQUAL(0, forged.public_key.size);
}

// A direct message is answered in the same chat, from the contact and with its key, as a PKI reply.
void test_path_command_answers_a_direct_message(void)
{
    DirectSetup s;
    uint8_t secret[32], frame[MeshCoreRepeater::MAX_FRAME_LEN], path[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, secret)); // Bob writing to us
    const size_t len = MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], 1, 0, "hola", frame, sizeof(frame));
    const uint8_t hops[] = {0xAB, 0xCD};
    const size_t pathLen = withPath(frame, len, path, 2, hops, 1);
    hear(s.c, path, pathLen, -7.5f, -95);

    TEST_ASSERT_TRUE(!s.capture.received.empty());
    const meshtastic_MeshPacket original = s.capture.received.back();
    TEST_ASSERT_EQUAL(meshtastic_PortNum_TEXT_MESSAGE_APP, original.decoded.portnum);

    meshtastic_MeshPacket command = textPacket(0, original.id, ".path");
    command.to = s.bobNum;
    TEST_ASSERT_TRUE(s.c.handlePathCommand(&command, true));

    const meshtastic_MeshPacket &report = s.capture.received.back();
    TEST_ASSERT_EQUAL_UINT32(s.bobNum, report.from);
    TEST_ASSERT_EQUAL_UINT32(nodeDB->getNodeNum(), report.to);
    TEST_ASSERT_TRUE(report.pki_encrypted);
    TEST_ASSERT_EQUAL_UINT32(original.id, report.decoded.reply_id);
    TEST_ASSERT_EQUAL_MEMORY(s.pubB, report.public_key.bytes, 32);

    char body[256];
    reportText(report, body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "🛰️"));
    TEST_ASSERT_NOT_NULL(strstr(body, "SNR -7.5 dB"));
    TEST_ASSERT_NOT_NULL(strstr(body, "Mensaje directo · hace ")); // a DM, not MeshCore channel 0
}

// A channel text we sent, re-flooded by a repeater, is answered with that repeater as its route. Regression guard: our own
// transmission had no entry, so every ".path" on it answered "Sin datos" whatever the repeaters did.
void test_path_command_answers_our_channel_text_with_its_echo(void)
{
    GroupSetup s;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN], echo[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 1700000000, "hola", frame, sizeof(frame));
    TEST_ASSERT_GREATER_THAN(0, len);
    const uint32_t packetId = 0x00ABC777;
    s.c.noteTransmitted(frame, len);
    TEST_ASSERT_TRUE(s.c.trackGroupText(frame, len, packetId, 0));

    const size_t echoLen = repeaterEcho(frame, len, echo);
    hear(s.c, echo, echoLen, -4.0f, -90);
    char texts[256];
    collectReports(s.capture, 0, texts, sizeof(texts));
    TEST_ASSERT_EQUAL_STRING("", texts); // the echo is no new text, only a route

    meshtastic_MeshPacket command = textPacket(0, packetId, ".path");
    TEST_ASSERT_TRUE(s.c.handlePathCommand(&command, false));
    char body[256];
    reportText(s.capture.received.back(), body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "🛰️ Ruta"));
    TEST_ASSERT_NOT_NULL(strstr(body, "SNR -4.0 dB"));
    TEST_ASSERT_NULL(strstr(body, "Sin datos"));
    TEST_ASSERT_NULL(strstr(body, "rutas")); // one echo, one route
}

// A contact keeps its number across renames. Regression guard: whoever still wrote under the old name was shown as them.
void test_channel_text_under_a_contacts_former_name_is_not_theirs(void)
{
    GroupSetup s;
    uint8_t pub[32], namesake[32];
    fillPub(pub, 0x51, 3);
    fillPub(namesake, 0x52, 4);
    s.c.learnContact(pub, "Pepe");
    const uint32_t renamedNum = s.c.learnContact(pub, "Josep")->nodeNum;

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Pepe", 1700000000, "hola", frame, sizeof(frame));
    hear(s.c, frame, len, -4.0f, -90);
    const uint32_t strangerNum = s.capture.received.back().from;

    TEST_ASSERT_NOT_EQUAL(renamedNum, strangerNum);
    // Should they become a contact, they keep the node their texts are already on.
    TEST_ASSERT_EQUAL_HEX32(strangerNum, s.c.learnContact(namesake, "Pepe")->nodeNum);
}

// The wait for a repeater's echo starts when the text goes on air. Regression guard: it started when the text was queued, so on
// a busy channel the client was told it had failed before it was sent.
void test_a_channel_text_waits_for_its_echo_from_the_moment_it_is_on_air(void)
{
    GroupSetup s;
    Time::setTestMillis(1000);
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN], echo[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 1700000000, "hola", frame, sizeof(frame));
    s.c.noteTransmitted(frame, len);
    TEST_ASSERT_TRUE(s.c.trackGroupText(frame, len, 0x00ABC779, 0));

    Time::setTestMillis(1000 + MeshCoreRepeater::OWN_EXPIRY_MS - 1);
    s.c.noteOnAir(frame, len);
    Time::setTestMillis(Time::getMillis() + MeshCoreCompanion::ACK_TIMEOUT_MS - 1);
    s.c.service();
    TEST_ASSERT_EQUAL_UINT(0, s.capture.received.size());

    hear(s.c, echo, repeaterEcho(frame, len, echo), 0, 0);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, routingError(s.capture.received.back()));
}

// The delivery report of a channel text carries what the radio measured on the repeater's echo. Regression guard: it went
// out with no signal and no hops, so clients showed "0,0 dB · 0 hops".
void test_channel_echo_delivery_report_carries_the_echo_signal(void)
{
    GroupSetup s;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN], echo[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 1700000000, "hola", frame, sizeof(frame));
    s.c.noteTransmitted(frame, len);
    TEST_ASSERT_TRUE(s.c.trackGroupText(frame, len, 0x00ABC779, 0));

    const size_t echoLen = repeaterEcho(frame, len, echo);
    s.c.handleFrame(echo, echoLen, -4.0f, -90, 120.0f, 2);

    const meshtastic_MeshPacket &report = s.capture.received.back();
    TEST_ASSERT_EQUAL(meshtastic_PortNum_ROUTING_APP, report.decoded.portnum);
    TEST_ASSERT_EQUAL_UINT32(0x00ABC779, report.decoded.request_id);
    TEST_ASSERT_EQUAL_FLOAT(-4.0f, report.rx_snr);
    TEST_ASSERT_TRUE(report.has_rx_rssi);
    TEST_ASSERT_EQUAL_INT32(-90, report.rx_rssi);
    TEST_ASSERT_EQUAL_FLOAT(120.0f, report.rx_frequency_error);
    TEST_ASSERT_EQUAL_UINT8(2, report.rx_coding_rate);
    TEST_ASSERT_EQUAL_UINT8(1, report.hop_start - report.hop_limit);
    TEST_ASSERT_EQUAL_HEX8(0xAB, report.relay_node);
}

#if MESHTASTIC_MESHCORE_PATH_COMMAND
// Every route a text is heard by reaches the client as a private-port report tied to the id it knows the text by.
void test_each_heard_route_of_our_text_is_reported_to_the_client(void)
{
    GroupSetup s;
    MockMeshService phone;
    phone.api_state = MeshService::STATE_BLE;
    MeshService *previousService = service;
    service = &phone;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN], echo[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 1700000000, "hola", frame, sizeof(frame));
    s.c.noteTransmitted(frame, len);
    TEST_ASSERT_TRUE(s.c.trackGroupText(frame, len, 0x00ABC779, 0));

    const size_t echoLen = repeaterEcho(frame, len, echo);
    s.c.handleFrame(echo, echoLen, -4.25f, -90);

    meshtastic_MeshPacket *report = phone.getForPhone();
    service = previousService;
    TEST_ASSERT_NOT_NULL(report);
    TEST_ASSERT_EQUAL(meshtastic_PortNum_PRIVATE_APP, report->decoded.portnum);
    TEST_ASSERT_EQUAL_UINT32(nodeDB->getNodeNum(), report->from);
    // repeaterEcho adds one two-byte hop, AB CD. RSSI -90 and SNR -4.25 dB travel little endian and in quarter dB.
    const uint8_t expected[] = {'M', 'C', 'R',  'T',  1,    0x79, 0xC7, 0xAB, 0x00, (uint8_t)(echo[0] & 0x03),
                                2,   1,   0xEF, 0xA6, 0xFF, 0xAB, 0xCD};
    TEST_ASSERT_EQUAL_UINT(sizeof(expected), report->decoded.payload.size);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, report->decoded.payload.bytes, sizeof(expected));
    packetPool.release(report);
}

// With no phone connected nothing is queued, so the reports never crowd out what an official app reads later.
void test_heard_routes_are_not_queued_for_an_absent_phone(void)
{
    GroupSetup s;
    MockMeshService phone;
    MeshService *previousService = service;
    service = &phone;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN], echo[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 1700000000, "hola", frame, sizeof(frame));
    s.c.noteTransmitted(frame, len);
    TEST_ASSERT_TRUE(s.c.trackGroupText(frame, len, 0x00ABC779, 0));

    s.c.handleFrame(echo, repeaterEcho(frame, len, echo), -4.25f, -90);

    meshtastic_MeshPacket *report = phone.getForPhone();
    service = previousService;
    TEST_ASSERT_NULL(report);
}
#endif

// A relayed channel text reaches the client with the signal it was heard with and the hops it crossed.
void test_relayed_channel_text_carries_the_signal_it_was_heard_with(void)
{
    GroupSetup s;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN], relayed[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Bob", 1700000000, "hola", frame, sizeof(frame));
    const size_t relayedLen = repeaterEcho(frame, len, relayed);
    s.c.handleFrame(relayed, relayedLen, -4.0f, -90, 120.0f, 2);

    const meshtastic_MeshPacket &text = s.capture.received.back();
    TEST_ASSERT_EQUAL(meshtastic_PortNum_TEXT_MESSAGE_APP, text.decoded.portnum);
    TEST_ASSERT_EQUAL_FLOAT(-4.0f, text.rx_snr);
    TEST_ASSERT_TRUE(text.has_rx_rssi);
    TEST_ASSERT_EQUAL_INT32(-90, text.rx_rssi);
    TEST_ASSERT_EQUAL_UINT8(2, text.rx_coding_rate);
    TEST_ASSERT_EQUAL_UINT8(1, text.hop_start - text.hop_limit);
}

// Our channel text that no repeater has re-flooded yet has no route: ".path" says so, it does not stay silent.
void test_path_command_own_text_without_echo_is_no_data(void)
{
    GroupSetup s;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 1700000000, "hola", frame, sizeof(frame));
    const uint32_t packetId = 0x00ABC778;
    s.c.noteTransmitted(frame, len);
    TEST_ASSERT_TRUE(s.c.trackGroupText(frame, len, packetId, 0));

    meshtastic_MeshPacket command = textPacket(0, packetId, ".path");
    TEST_ASSERT_TRUE(s.c.handlePathCommand(&command, false));
    char body[256];
    reportText(s.capture.received.back(), body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "Sin ecos"));
}

// A direct message we sent, re-flooded by a repeater, is answered with that route, as for any text we heard.
void test_path_command_answers_our_direct_message_with_its_echo(void)
{
    DirectSetup s;
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    uint8_t echo[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t echoLen = repeaterEcho(s.radio.frame, s.radio.frameLen, echo);
    hear(s.c, echo, echoLen, -4.0f, -90);

    meshtastic_MeshPacket command = textPacket(0, 42, ".path");
    command.to = s.bobNum;
    TEST_ASSERT_TRUE(s.c.handlePathCommand(&command, true));
    char body[256];
    reportText(s.capture.received.back(), body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "🛰️ Ruta"));
    TEST_ASSERT_NOT_NULL(strstr(body, "Mensaje directo"));
    TEST_ASSERT_NULL(strstr(body, "Sin datos"));
}

// The same text can reach us by several routes: ".path" lists them all, the shortest first.
void test_path_command_lists_every_route(void)
{
    DirectSetup s;
    uint8_t secret[32], frame[MeshCoreRepeater::MAX_FRAME_LEN], longPath[MeshCoreRepeater::MAX_FRAME_LEN],
        shortPath[MeshCoreRepeater::MAX_FRAME_LEN];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedB, s.pubA, secret)); // Bob writing to us
    const size_t len = MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], 1, 0, "hola", frame, sizeof(frame));

    const uint8_t longHops[] = {0x11, 0x22, 0x33, 0x44};
    const uint8_t shortHops[] = {0x55, 0x66};
    const size_t longLen = withPath(frame, len, longPath, 2, longHops, 2);
    const size_t shortLen = withPath(frame, len, shortPath, 2, shortHops, 1);

    hear(s.c, longPath, longLen, -7.5f, -95); // two repeaters
    TEST_ASSERT_TRUE(!s.capture.received.empty());
    const meshtastic_MeshPacket original = s.capture.received.back();
    const size_t injected = s.capture.received.size();

    hear(s.c, shortPath, shortLen, -4.0f, -70);                  // same text, one repeater
    TEST_ASSERT_EQUAL_UINT(injected, s.capture.received.size()); // a route, not a second message

    meshtastic_MeshPacket command = textPacket(0, original.id, ".path");
    command.to = s.bobNum;
    const size_t beforeReport = s.capture.received.size();
    TEST_ASSERT_TRUE(s.c.handlePathCommand(&command, true));

    char body[1024];
    collectReports(s.capture, beforeReport, body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "2 rutas"));
    TEST_ASSERT_NOT_NULL(strstr(body, "2️⃣")); // the glyph is the hop count of a route
    TEST_ASSERT_NOT_NULL(strstr(body, "1️⃣"));
    TEST_ASSERT_NOT_NULL(strstr(body, "SNR -4.0 dB"));
    TEST_ASSERT_NOT_NULL(strstr(body, "SNR -7.5 dB"));
    const char *shorter = strstr(body, "`5566`");
    const char *longer = strstr(body, "`1122`");
    TEST_ASSERT_NOT_NULL(shorter);
    TEST_ASSERT_NOT_NULL(longer);
    TEST_ASSERT_TRUE(shorter < longer); // the shortest route comes first
}

// A long name is reported whole and the " (MC)" suffix is dropped, so the bold markers always close inside the message.
void test_path_report_keeps_whole_names(void)
{
    GroupSetup s;
    const uint8_t pub[32] = {0x5A, 0x5B};
    addRepeater(pub, "Repetidor Largo (MC)");

    MeshCoreCompanion::HeardPath entry;
    entry.hopCount = 1;
    entry.hashSize = 2;
    entry.routeType = 1;
    entry.snr = -5.0f;
    entry.rssi = -80;
    memcpy(entry.path, pub, 2);

    char body[256];
    TEST_ASSERT_TRUE(formatOneRoute(s.c, entry, "Sender Largo Sin Sufijo", body, sizeof(body)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(body, "de **Sender Largo Sin Sufijo**"));
    TEST_ASSERT_NOT_NULL(strstr(body, " Repetidor Largo"));
    TEST_ASSERT_NULL(strstr(body, "**Repetidor Largo**"));
    TEST_ASSERT_NULL(strstr(body, "(MC)"));
    // The glyph carries the hop count; match the two forms the text would take, not a bare " salto" that a node name
    // could contain.
    TEST_ASSERT_NULL(strstr(body, "1 salto"));
    TEST_ASSERT_NULL(strstr(body, " saltos"));
}

// A name carrying markdown delimiters or control bytes cannot break the report's formatting.
void test_path_report_sanitizes_node_names(void)
{
    GroupSetup s;
    const uint8_t pub[32] = {0x42, 0x43};
    addRepeater(pub, "Bad*Name\n[with] `tricks`");

    MeshCoreCompanion::HeardPath entry;
    entry.hopCount = 1;
    entry.hashSize = 2;
    entry.routeType = 1;
    entry.snr = -5.0f;
    entry.rssi = -80;
    const uint8_t hops[] = {0x42, 0x43};
    memcpy(entry.path, hops, sizeof(hops));

    char body[256];
    TEST_ASSERT_TRUE(formatOneRoute(s.c, entry, nullptr, body, sizeof(body)) > 0);
    TEST_ASSERT_NULL(strstr(body, "Bad*"));
    TEST_ASSERT_NULL(strstr(body, "[with]"));
    TEST_ASSERT_NOT_NULL(strstr(body, "BadName"));
}

// A repeater's ADVERT lands in the MeshCore node store, numbered from its key as repeater nodes always were (so the client
// keeps the node it shows), and ".path" names its hop from there even when the node DB does not hold it. Regression guard:
// repeaters kept only in the node DB lose their name the moment a busy Meshtastic mesh evicts them.
void test_repeater_advert_is_stored_and_names_its_hop()
{
    GroupSetup s;
    uint8_t seed[32];
    for (int i = 0; i < 32; i++)
        seed[i] = (uint8_t)(0x5A ^ i);
    uint8_t ourPub[32];
    Ed25519::derivePublicKey(ourPub, seed);
    s.c.setIdentity(seed, ourPub);

    MeshCoreRepeater other;
    uint8_t otherSeed[32];
    for (int i = 0; i < 32; i++)
        otherSeed[i] = (uint8_t)(0xC3 ^ i);
    while (!other.setIdentitySeed(otherSeed))
        otherSeed[0]++;
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = other.buildAdvert(frame, sizeof(frame), "Montjuic RPT", 1792521507, true, true);
    TEST_ASSERT_GREATER_THAN(0, len);
    hear(s.c, frame, len, 5, -60);

    // A repeater is remembered as a key prefix and a short name in its own table, never in the contact table.
    TEST_ASSERT_NULL(s.c.nodes.find(other.getAliasPub()));
    TEST_ASSERT_EQUAL_UINT32(0, s.c.nodes.count());
    const MeshCoreRepeaterName *r = nullptr;
    TEST_ASSERT_EQUAL_UINT32(1, s.c.repeaterNames().findByPrefix(other.getAliasPub(), 3, &r, 1));
    char name[MeshCoreRepeaterName::NAME_LEN + 1];
    r->copyName(name);
    char expected[MeshCoreRepeaterName::NAME_LEN + 1];
    MeshCoreRepeaterLabel::make("Montjuic RPT", expected); // as wide as this build keeps names
    TEST_ASSERT_EQUAL_STRING(expected, name);
    TEST_ASSERT_EQUAL_UINT32(0, strncmp(name, "Montjuic", 8));
    TEST_ASSERT_EQUAL_FLOAT(5.0f, r->snr());
    TEST_ASSERT_EQUAL_UINT8(0, r->hops()); // a flood from the node itself: no repeater crossed

    const uint32_t num = MeshCoreNodeStore<1>::nodeNumForKey(other.getAliasPub());
    TEST_ASSERT_FALSE(s.c.hasContact(num));     // a repeater is listed, not messaged
    TEST_ASSERT_NULL(nodeDB->getMeshNode(num)); // the capturing router never filed the announce

    MeshCoreCompanion::HeardPath entry;
    entry.hopCount = 1;
    entry.hashSize = 2;
    entry.routeType = 1;
    memcpy(entry.path, other.getAliasPub(), 2);
    char body[256];
    TEST_ASSERT_TRUE(formatOneRoute(s.c, entry, nullptr, body, sizeof(body)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(body, "Montjuic"));
}

// The companion marks the node DB copies of its MeshCore peers so a full DB gives them up first (NodeDB eviction is tested in
// test_nodedb_blocked). Only keyed peers: a channel sender has no key and is evicted early anyway, and a Meshtastic node
// sharing the number reports hardware and is left alone. Regression guard: unmarked copies competing with Meshtastic nodes.
void test_meshcore_copies_in_the_node_db_are_marked()
{
    GroupSetup s;
    const uint8_t pub[32] = {0x61, 0x62};
    const uint32_t num = s.c.learnContact(pub, "Dana")->nodeNum;
    const uint32_t eveNum = MeshCoreCompanion::senderNodeNum("Eve");
    const uint32_t otherNum = 0x4D777777;
    // As the router would have filed the announces. Each creation may move the DB, so nodes are looked up again below.
    nodeDB->getOrCreateMeshNode(num);
    nodeDB->getOrCreateMeshNode(eveNum);
    nodeDB->getOrCreateMeshNode(otherNum)->hw_model = meshtastic_HardwareModel_HELTEC_V3;

    s.c.ensureSenderNode(num, "Dana", true, pub);
    s.c.ensureSenderNode(eveNum, "Eve");
    TEST_ASSERT_TRUE(nodeInfoLiteIsMeshCore(nodeDB->getMeshNode(num)));
    TEST_ASSERT_TRUE(nodeInfoLiteIsMeshCore(nodeDB->getMeshNode(eveNum)));

    nodeInfoLiteSetBit(nodeDB->getMeshNode(num), NODEINFO_BITFIELD_IS_MESHCORE_MASK, false);
    s.c.contactsFingerprint(); // the save sweep marks whatever the announce created since
    TEST_ASSERT_TRUE(nodeInfoLiteIsMeshCore(nodeDB->getMeshNode(num)));
    TEST_ASSERT_FALSE(nodeInfoLiteIsMeshCore(nodeDB->getMeshNode(otherNum)));
}

// A client that syncs only gets the node DB, which gives MeshCore nodes up first. nextReplayNode() walks the store for the
// ones the sync left out, so the client keeps listing and mapping them (PhoneAPI's MeshCore replay phase sends them).
// Regression guard: replaying nodes the sync already sent, or stopping at the first one, or skipping repeaters.
void test_replay_walks_the_nodes_the_node_db_left_out()
{
    GroupSetup s;
    const uint8_t inDb[32] = {0x71}, gone[32] = {0x72}, rpt[32] = {0x73};
    const uint32_t inDbNum = s.c.learnContact(inDb, "Kept")->nodeNum;
    s.c.learnContact(gone, "Evicted");
    s.c.learnRepeater(rpt, "Tower RPT");
    nodeDB->getOrCreateMeshNode(inDbNum);

    size_t cursor = 0;
    MeshCoreNode n;
    size_t found = 0;
    bool sawContact = false, sawRepeater = false;
    while (s.c.nextReplayNode(cursor, n)) {
        found++;
        TEST_ASSERT_NOT_EQUAL(inDbNum, n.nodeNum);
        sawContact |= strcmp(n.name, "Evicted") == 0;
        sawRepeater |= strcmp(n.name, "Tower RPT") == 0;
    }
    TEST_ASSERT_EQUAL_UINT32(1, found); // the contact the sync left out; the repeater has its own table and is not replayed
    TEST_ASSERT_TRUE(sawContact);
    TEST_ASSERT_FALSE(sawRepeater);
    TEST_ASSERT_FALSE(s.c.nextReplayNode(cursor, n)); // a finished walk stays finished
}

// On an nRF52 the node DB no longer saves MeshCore nodes, so after a reboot a starred contact comes back into the node DB
// without its star. The store remembers it: the first time the companion sees the new node DB copy it stars it again,
// instead of copying the missing star back and forgetting the favourite (which also decides which 16 contacts are saved).
// Regression guard: a reboot silently unstarring every MeshCore contact.
void test_a_fresh_node_db_copy_gets_the_star_back()
{
    GroupSetup s;
    const uint8_t pub[32] = {0x81, 0x82};
    MeshCoreNode *n = s.c.learnContact(pub, "Fav");
    s.c.nodes.setFavorite(n, true);
    const uint32_t num = n->nodeNum;
    nodeDB->getOrCreateMeshNode(num); // the announce after a reboot: no star

    s.c.contactsFingerprint(); // the save sweep
    TEST_ASSERT_TRUE(nodeInfoLiteIsFavorite(nodeDB->getMeshNode(num)));
    TEST_ASSERT_TRUE(s.c.nodes.find(pub)->isFavorite());
}

// Once the node DB copy has been seen, the client is the one that stars: an unstar there is followed by the store, and a
// node DB that lost the node (a reboot, an eviction) makes the next copy a fresh one again. Regression guard: the store
// re-starring a node the user just unstarred.
void test_the_client_star_wins_after_the_first_sight()
{
    GroupSetup s;
    const uint8_t pub[32] = {0x83, 0x84};
    MeshCoreNode *n = s.c.learnContact(pub, "Fav");
    s.c.nodes.setFavorite(n, true);
    const uint32_t num = n->nodeNum;
    nodeDB->getOrCreateMeshNode(num);
    s.c.contactsFingerprint();

    nodeInfoLiteSetBit(nodeDB->getMeshNode(num), NODEINFO_BITFIELD_IS_FAVORITE_MASK, false); // unstarred in the client
    s.c.contactsFingerprint();
    TEST_ASSERT_FALSE(s.c.nodes.find(pub)->isFavorite());
    TEST_ASSERT_FALSE(nodeInfoLiteIsFavorite(nodeDB->getMeshNode(num)));

    s.c.nodes.setFavorite(s.c.nodes.find(pub), true);
    delete nodeDB; // a reboot whose node DB did not keep the node (GroupSetup deletes whichever is current)
    nodeDB = new NodeDB();
    s.c.contactsFingerprint();
    TEST_ASSERT_FALSE(s.c.nodes.find(pub)->flags & MeshCoreNode::IN_NODE_DB);
    nodeDB->getOrCreateMeshNode(num); // announced again
    s.c.contactsFingerprint();
    TEST_ASSERT_TRUE(nodeInfoLiteIsFavorite(nodeDB->getMeshNode(num)));
}

// The save check only fingerprints the store when its revision moved, so a star set in the client (which reaches the store
// through the node DB sync) must move it, and a sync that changes nothing must not. Regression guard: a favourite starred
// in the app never written to flash because the save check thought nothing had changed.
void test_a_client_star_moves_the_store_revision_and_an_idle_sync_does_not()
{
    GroupSetup s;
    const uint8_t pub[32] = {0x85, 0x86};
    const uint32_t num = s.c.learnContact(pub, "Estrella")->nodeNum;
    nodeDB->getOrCreateMeshNode(num);
    s.c.syncWithNodeDB();

    uint32_t revision = s.c.storeRevision();
    s.c.syncWithNodeDB();
    TEST_ASSERT_EQUAL_UINT32(revision, s.c.storeRevision());

    nodeInfoLiteSetBit(nodeDB->getMeshNode(num), NODEINFO_BITFIELD_IS_FAVORITE_MASK, true); // starred in the client
    s.c.syncWithNodeDB();
    TEST_ASSERT_TRUE(s.c.nodes.find(pub)->isFavorite());
    TEST_ASSERT_NOT_EQUAL_UINT32(revision, s.c.storeRevision());
}

// A repeater heard now carries its node number, its type and when it was heard, which the neighbour listing reads to date it
// and to tell it apart from the node DB copy of the same repeater.
void test_a_learned_repeater_is_dated_and_numbered()
{
    GroupSetup s;
    const uint8_t pub[32] = {0x91, 0x92, 0x93};
    const MeshCoreRepeaterName *e = s.c.learnRepeater(pub, "Cim", -2.0f, 0);
    TEST_ASSERT_EQUAL_HEX32(MeshCoreNodeStore<1>::nodeNumForKey(pub), e->nodeNum);
    TEST_ASSERT_EQUAL_UINT8(MeshCoreRepeaterName::TYPE_REPEATER, e->type);
    TEST_ASSERT_TRUE(e->heardThisBoot());
    TEST_ASSERT_EQUAL_UINT8(0, e->hops());
}

// A Meshtastic node whose key happens to start with a MeshCore hop hash is not that hop: its key is a Curve25519 key of
// another network. Regression guard: naming MeshCore hops from every keyed node in the node DB.
void test_path_report_ignores_meshtastic_keys()
{
    GroupSetup s;
    const uint8_t pub[32] = {0x5D, 0x6E};
    meshtastic_NodeInfoLite *n = nodeDB->getOrCreateMeshNode(0x12345678);
    strncpy(n->long_name, "Meshtastic node", sizeof(n->long_name) - 1);
    n->hw_model = meshtastic_HardwareModel_HELTEC_V3;
    n->public_key.size = 32;
    memcpy(n->public_key.bytes, pub, 32);

    MeshCoreCompanion::HeardPath entry;
    entry.hopCount = 1;
    entry.hashSize = 2;
    entry.routeType = 1;
    memcpy(entry.path, pub, 2);
    char body[256];
    TEST_ASSERT_TRUE(formatOneRoute(s.c, entry, nullptr, body, sizeof(body)) > 0);
    TEST_ASSERT_NULL(strstr(body, "Meshtastic node"));
    TEST_ASSERT_NOT_NULL(strstr(body, "`5D6E`"));
}
#endif

// The relay alias is this node, not another repeater: hearing its own repeater-typed ADVERT back must not add a node.
void test_own_alias_advert_is_not_learned_as_a_contact()
{
    struct AliasSetup {
        NodeDB *previousNodeDB = nodeDB;
        Router *previousRouter = router;
        CaptureRouter capture;
        MeshCoreCompanion c;
        MeshCoreRepeater repeater;

        AliasSetup()
        {
            nodeDB = new NodeDB();
            router = &capture;
            uint8_t seed[32];
            for (int i = 0; i < 32; i++)
                seed[i] = (uint8_t)(0x33 ^ i);
            while (!repeater.setIdentitySeed(seed))
                seed[0]++;
            c.setIdentity(seed, repeater.getIdentityPub());
            c.setRelayAliasPub(repeater.getAliasPub());
        }

        ~AliasSetup()
        {
            delete nodeDB;
            nodeDB = previousNodeDB;
            router = previousRouter;
        }
    } s;

    TEST_ASSERT_TRUE(s.repeater.hasAliasIdentity());
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = s.repeater.buildAdvert(frame, sizeof(frame), "Xavi (relay)", 1792521507, true, true);
    TEST_ASSERT_GREATER_THAN(0, len);

    const size_t nodesBefore = nodeDB->getNumMeshNodes();
    hear(s.c, frame, len, 5, -60);
    TEST_ASSERT_EQUAL_UINT32(nodesBefore, nodeDB->getNumMeshNodes());
    TEST_ASSERT_NULL(s.c.nodes.find(s.repeater.getAliasPub()));
}

void test_a_path_reply_keeps_the_distance_of_its_contact(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    s.c.nodes.find(s.pubB)->setHops(3);
    TEST_ASSERT_TRUE(s.c.sendDirectText(s.bobNum, 42, "hola", 1700000000, &s.radio));
    uint8_t echo[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t echoLen = repeaterEcho(s.radio.frame, s.radio.frameLen, echo);
    hear(s.c, echo, echoLen, -4.0f, -90); // our own text, one repeater away: not Bob's distance

    meshtastic_MeshPacket command = textPacket(0, 42, ".path");
    command.to = s.bobNum;
    TEST_ASSERT_TRUE(s.c.handlePathCommand(&command, true));
    assertEverythingFromBobIsHopsAway(s, 3);
}

// The trace's final report comes later, from what the trace remembered: it must still find the contact whose chat asked.
void test_a_trace_reply_stays_in_the_chat_and_keeps_the_distance(void)
{
    DirectSetup s;
    s.capture.setRadio(&s.radio);
    s.c.nodes.find(s.pubB)->setHops(3);
    meshtastic_MeshPacket command = textPacket(0, 0x1234, "..trace @Bob");
    command.to = s.bobNum;
    TEST_ASSERT_TRUE(s.c.handleTraceCommand(&command, true));

    // The reply to our trace: one hop's SNR on the path, then our own payload back.
    uint8_t reply[MeshCoreRepeater::MAX_FRAME_LEN] = {s.radio.frame[0], 1, 20};
    memcpy(&reply[3], &s.radio.frame[2], s.radio.frameLen - 2);
    const size_t before = s.capture.received.size();
    hear(s.c, reply, s.radio.frameLen + 1, -4.0f, -90);

    TEST_ASSERT_GREATER_THAN(before, s.capture.received.size());
    TEST_ASSERT_TRUE(s.capture.received.back().pki_encrypted);
    assertEverythingFromBobIsHopsAway(s, 3);
}

void test_trace_command_syntax_help(void)
{
    GroupSetup s;
    meshtastic_MeshPacket command = textPacket(0, 0x1234, "..trace");
    TEST_ASSERT_TRUE(s.c.handleTraceCommand(&command, false));
    TEST_ASSERT_FALSE(s.capture.received.empty());
    char body[256];
    reportText(s.capture.received.back(), body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "Uso"));
    TEST_ASSERT_NOT_NULL(strstr(body, "..trace @nodo1"));
}

void test_trace_command_unknown_node_reports_error(void)
{
    GroupSetup s;
    meshtastic_MeshPacket command = textPacket(0, 0x1234, "..trace @NoExiste");
    TEST_ASSERT_TRUE(s.c.handleTraceCommand(&command, false));
    TEST_ASSERT_FALSE(s.capture.received.empty());
    char body[256];
    reportText(s.capture.received.back(), body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "Nodo no encontrado"));
    TEST_ASSERT_NOT_NULL(strstr(body, "NoExiste"));
}

void test_trace_command_parses_nodes_and_symmetric_return(void)
{
    GroupSetup s;
    uint8_t pubA[32] = {0xAA};
    uint8_t pubB[32] = {0xBB};
    uint8_t selfPub[32] = {0x11};
    s.c.setIdentity(pubA, selfPub);
    s.c.learnContact(pubA, "Alpha");
    s.c.learnContact(pubB, "Bravo");

    meshtastic_MeshPacket command = textPacket(0, 0x1234, "..trace @Alpha @Bravo ...");
    TEST_ASSERT_TRUE(s.c.handleTraceCommand(&command, false));
    TEST_ASSERT_TRUE(s.c.activeTrace.active);
    TEST_ASSERT_TRUE(s.c.activeTrace.symmetric);
    TEST_ASSERT_EQUAL_UINT8(4, s.c.activeTrace.totalHops);
    TEST_ASSERT_EQUAL_HEX8(0xAA, s.c.activeTrace.hopHashes[0]);
    TEST_ASSERT_EQUAL_HEX8(0xBB, s.c.activeTrace.hopHashes[1]);
    TEST_ASSERT_EQUAL_HEX8(0xAA, s.c.activeTrace.hopHashes[2]);
    TEST_ASSERT_EQUAL_HEX8(0x11, s.c.activeTrace.hopHashes[3]);

    TEST_ASSERT_GREATER_THAN(0, s.radio.frameLen);
    TEST_ASSERT_EQUAL_HEX8((0x09 << 2) | 0x02, s.radio.frame[0]);
    TEST_ASSERT_EQUAL_HEX8(0, s.radio.frame[1]);
}

void test_trace_command_without_symmetric_dots(void)
{
    GroupSetup s;
    uint8_t pubA[32] = {0xAA};
    uint8_t pubB[32] = {0xBB};
    uint8_t selfPub[32] = {0x11};
    s.c.setIdentity(pubA, selfPub);
    s.c.learnContact(pubA, "Alpha");
    s.c.learnContact(pubB, "Bravo");

    meshtastic_MeshPacket command = textPacket(0, 0x1234, "..trace @Alpha @Bravo");
    TEST_ASSERT_TRUE(s.c.handleTraceCommand(&command, false));
    TEST_ASSERT_TRUE(s.c.activeTrace.active);
    TEST_ASSERT_FALSE(s.c.activeTrace.symmetric);
    TEST_ASSERT_EQUAL_UINT8(2, s.c.activeTrace.totalHops);
    TEST_ASSERT_EQUAL_HEX8(0xAA, s.c.activeTrace.hopHashes[0]);
    TEST_ASSERT_EQUAL_HEX8(0xBB, s.c.activeTrace.hopHashes[1]);
}

// A second ..trace while one is running is refused: it would otherwise take over the first one's tag and hop
// names, and its report would never come
void test_trace_command_refused_while_one_is_running(void)
{
    GroupSetup s;
    uint8_t pubA[32] = {0xAA};
    uint8_t pubB[32] = {0xBB};
    uint8_t selfPub[32] = {0x11};
    s.c.setIdentity(pubA, selfPub);
    s.c.learnContact(pubA, "Alpha");
    s.c.learnContact(pubB, "Bravo");

    meshtastic_MeshPacket first = textPacket(0, 0x1234, "..trace @Alpha");
    TEST_ASSERT_TRUE(s.c.handleTraceCommand(&first, false));
    const uint32_t tag = s.c.activeTrace.tag;
    const size_t frameLen = s.radio.frameLen;
    s.radio.frameLen = 0;

    meshtastic_MeshPacket second = textPacket(0, 0x1235, "..trace @Bravo");
    TEST_ASSERT_TRUE(s.c.handleTraceCommand(&second, false));
    TEST_ASSERT_EQUAL_UINT32(0, s.radio.frameLen);
    TEST_ASSERT_EQUAL_UINT32(tag, s.c.activeTrace.tag);
    TEST_ASSERT_EQUAL_HEX8(0xAA, s.c.activeTrace.hopHashes[0]);
    TEST_ASSERT_GREATER_THAN(0, frameLen);

    char body[256];
    reportText(s.capture.received.back(), body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "Trace en curso"));
}

void test_trace_response_formats_snr_report(void)
{
    GroupSetup s;
    uint8_t pubA[32] = {0xAA};
    uint8_t pubB[32] = {0xBB};
    uint8_t selfPub[32] = {0x11};
    s.c.setIdentity(pubA, selfPub);
    s.c.learnContact(pubA, "Alpha");
    s.c.learnContact(pubB, "Bravo");

    meshtastic_MeshPacket command = textPacket(0, 0x1234, "..trace @Alpha @Bravo ...");
    TEST_ASSERT_TRUE(s.c.handleTraceCommand(&command, false));
    const uint32_t tag = s.c.activeTrace.tag;

    uint8_t rxFrame[64];
    size_t i = 0;
    rxFrame[i++] = (0x09 << 2) | 0x02;
    rxFrame[i++] = 3;
    rxFrame[i++] = (int8_t)(8.5f * 4);
    rxFrame[i++] = (int8_t)(5.0f * 4);
    rxFrame[i++] = (int8_t)(-2.0f * 4);
    memcpy(&rxFrame[i], &tag, 4);
    i += 4;
    uint32_t auth = 0;
    memcpy(&rxFrame[i], &auth, 4);
    i += 4;
    rxFrame[i++] = 0;
    rxFrame[i++] = 0xAA;
    rxFrame[i++] = 0xBB;
    rxFrame[i++] = 0xAA;
    rxFrame[i++] = 0x11;

    hear(s.c, rxFrame, i, 9.25f, -70);
    TEST_ASSERT_FALSE(s.c.activeTrace.active);

    char body[512];
    reportText(s.capture.received.back(), body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "Trace completado"));
    TEST_ASSERT_NOT_NULL(strstr(body, "Nosotros › Alpha: SNR 8.5 dB"));
    TEST_ASSERT_NOT_NULL(strstr(body, "Alpha › Bravo: SNR 5.0 dB"));
    TEST_ASSERT_NOT_NULL(strstr(body, "Bravo › Alpha: SNR -2.0 dB"));
    TEST_ASSERT_NOT_NULL(strstr(body, "Alpha › Nosotros: SNR 9.2 dB"));
}

// The longest round trip takes several messages. Regression guard: one message, cut after the third hop or so.
void test_a_long_trace_report_lists_every_hop(void)
{
    GroupSetup s;
    uint8_t seed[32] = {0xAA};
    uint8_t selfPub[32] = {0x11};
    s.c.setIdentity(seed, selfPub);
    std::string typed = "..trace";
    for (uint8_t i = 0; i < 8; i++) {
        uint8_t pub[32] = {(uint8_t)(0xA0 + i)};
        const std::string name = std::string("Montjuic repetidor ") + (char)('A' + i);
        s.c.learnContact(pub, name.c_str());
        typed += " @[" + name + "]";
    }
    typed += " ...";
    meshtastic_MeshPacket command = textPacket(0, 0x1234, typed.c_str());
    TEST_ASSERT_TRUE(s.c.handleTraceCommand(&command, false));
    TEST_ASSERT_EQUAL_UINT8(16, s.c.activeTrace.totalHops);

    // Back from the last repeater: 15 SNRs on the path, then our own payload.
    uint8_t reply[MeshCoreRepeater::MAX_FRAME_LEN] = {s.radio.frame[0], 15};
    memset(&reply[2], 20, 15);
    memcpy(&reply[17], &s.radio.frame[2], s.radio.frameLen - 2);
    const size_t before = s.capture.received.size();
    hear(s.c, reply, s.radio.frameLen + 15, 9.25f, -70);

    char body[4096];
    collectReports(s.capture, before, body, sizeof(body));
    size_t lines = 0;
    for (const char *at = body; (at = strstr(at, ": SNR ")) != nullptr; at++)
        lines++;
    TEST_ASSERT_EQUAL_UINT(16, lines);
    TEST_ASSERT_NOT_NULL(strstr(body, "Montjuic repetidor A › Nosotros: SNR 9.2 dB"));
}

void test_trace_timeout_handling(void)
{
    GroupSetup s;
    uint8_t pubA[32] = {0xAA};
    uint8_t selfPub[32] = {0x11};
    s.c.setIdentity(pubA, selfPub);
    s.c.learnContact(pubA, "Alpha");

    meshtastic_MeshPacket command = textPacket(0, 0x1234, "..trace @Alpha ...");
    TEST_ASSERT_TRUE(s.c.handleTraceCommand(&command, false));
    TEST_ASSERT_TRUE(s.c.activeTrace.active);

    Time::setTestMillis(s.c.activeTrace.deadlineMs + 100);
    s.c.service();
    TEST_ASSERT_FALSE(s.c.activeTrace.active);

    char body[256];
    reportText(s.capture.received.back(), body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "Trace sin respuesta"));
}

void test_meshcore_drops_filter(void)
{
    GroupSetup s;
    const uint8_t badPrefix[2] = {0xDE, 0xAD};
    TEST_ASSERT_TRUE(s.c.addDrop(badPrefix, 2));
    TEST_ASSERT_TRUE(s.c.isDropped(badPrefix, 2));

    const uint8_t frameHash[4] = {0xDE, 0xAD, 0x12, 0x34};
    TEST_ASSERT_TRUE(s.c.isDropped(frameHash, 4));

    const uint8_t goodHash[4] = {0xCA, 0xFE, 0x12, 0x34};
    TEST_ASSERT_FALSE(s.c.isDropped(goodHash, 4));

    char list[128];
    s.c.listDrops(list, sizeof(list));
    TEST_ASSERT_NOT_NULL(strstr(list, "dead"));

    TEST_ASSERT_TRUE(s.c.removeDrop(badPrefix, 2));
    TEST_ASSERT_FALSE(s.c.isDropped(badPrefix, 2));

    s.c.clearDrops();
}

// --- repeaters live in their own table: a key prefix and a short name, enough to name a hop ---

struct RepeaterAdvert {
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t len = 0;
    uint8_t pub[32] = {};
};

// The ADVERT a repeater with the identity derived from seedByte floods, and the key it carries.
static RepeaterAdvert makeRepeaterAdvert(const char *name, uint8_t seedByte, uint32_t timestamp = 1792521507)
{
    RepeaterAdvert a;
    MeshCoreRepeater other;
    uint8_t seed[32];
    for (int i = 0; i < 32; i++)
        seed[i] = (uint8_t)(seedByte ^ i);
    while (!other.setIdentitySeed(seed))
        seed[0]++;
    a.len = other.buildAdvert(a.frame, sizeof(a.frame), name, timestamp, true, true);
    memcpy(a.pub, other.getAliasPub(), 32);
    return a;
}

static void giveIdentity(MeshCoreCompanion &c)
{
    uint8_t seed[32];
    for (int i = 0; i < 32; i++)
        seed[i] = (uint8_t)(0x5A ^ i);
    uint8_t pub[32];
    Ed25519::derivePublicKey(pub, seed);
    c.setIdentity(seed, pub);
}

// A mountain full of repeaters must not push the people the user writes to out of the contact table, which is why the
// repeaters were moved out of it. Regression guard: repeater adverts taking contact slots again.
void test_repeater_adverts_never_take_a_contact_slot()
{
    GroupSetup s;
    giveIdentity(s.c);
    const uint8_t friendKey[32] = {0x71};
    s.c.learnContact(friendKey, "Friend");
    for (uint8_t i = 0; i < 6; i++) {
        const RepeaterAdvert a = makeRepeaterAdvert("Rpt", (uint8_t)(0x10 + i * 7));
        hear(s.c, a.frame, a.len, 5, -60);
    }
    TEST_ASSERT_EQUAL_UINT32(1, s.c.nodes.count());
    TEST_ASSERT_EQUAL_UINT32(6, s.c.repeaterNames().count());
}

// With only a prefix of the key kept, nothing but the signature proves who sent a repeater advert: a forged one under the
// name and prefix of a known repeater must neither refresh it nor add one. Regression guard: trusting a known name and prefix.
void test_repeater_advert_with_a_bad_signature_is_ignored()
{
    GroupSetup s;
    giveIdentity(s.c);
    RepeaterAdvert good = makeRepeaterAdvert("Tower", 0x30);
    hear(s.c, good.frame, good.len, 5, -60);
    TEST_ASSERT_EQUAL_UINT32(1, s.c.repeaterNames().count());

    RepeaterAdvert forged = makeRepeaterAdvert("Tower", 0x30, 1792521999);
    forged.frame[46] ^= 0xFF; // a byte of the signature (2-byte header, 32-byte key, 4-byte time, then the signature)
    hear(s.c, forged.frame, forged.len, 9, -40);
    TEST_ASSERT_EQUAL_UINT32(1, s.c.repeaterNames().count());
    TEST_ASSERT_EQUAL_FLOAT(5.0f, s.c.repeaterNames().nthNewest(0)->snr()); // not refreshed by the forgery

    RepeaterAdvert other = makeRepeaterAdvert("Tower", 0x61);
    other.frame[46] ^= 0xFF;
    hear(s.c, other.frame, other.len, 5, -60);
    TEST_ASSERT_EQUAL_UINT32(1, s.c.repeaterNames().count()); // and a forged stranger is not added
}

// The same advert flood reaches the node once per route: a copy that is no closer is dropped before the signature check, and
// a newer advert from the same repeater refreshes how it was heard.
void test_repeater_advert_copy_is_dropped_and_a_new_advert_refreshes()
{
    GroupSetup s;
    giveIdentity(s.c);
    const RepeaterAdvert first = makeRepeaterAdvert("Tower", 0x30);
    hear(s.c, first.frame, first.len, 5, -60);
    hear(s.c, first.frame, first.len, 9, -40); // the same flood by another route
    TEST_ASSERT_EQUAL_FLOAT(5.0f, s.c.repeaterNames().nthNewest(0)->snr());

    const RepeaterAdvert later = makeRepeaterAdvert("Tower", 0x30, 1792521507 + 3600);
    hear(s.c, later.frame, later.len, 9, -40);
    TEST_ASSERT_EQUAL_UINT32(1, s.c.repeaterNames().count());
    TEST_ASSERT_EQUAL_FLOAT(9.0f, s.c.repeaterNames().nthNewest(0)->snr());
}

// MeshCore drops an advert older than the last one it took from that key as a possible replay. A validly signed old advert of a
// repeater must not rename it or refresh how it was heard. Regression guard: the repeater branch had no replay check.
void test_old_signed_repeater_advert_is_a_replay_and_changes_nothing()
{
    GroupSetup s;
    giveIdentity(s.c);
    const RepeaterAdvert later = makeRepeaterAdvert("Tower", 0x30, 1792521507 + 3600);
    hear(s.c, later.frame, later.len, 5, -60);
    TEST_ASSERT_EQUAL_UINT32(1, s.c.repeaterNames().count());

    const RepeaterAdvert replay = makeRepeaterAdvert("Hacked", 0x30, 1792521507 + 60);
    hear(s.c, replay.frame, replay.len, 9, -40);
    TEST_ASSERT_EQUAL_UINT32(1, s.c.repeaterNames().count());
    const MeshCoreRepeaterName *e = s.c.repeaterNames().nthNewest(0);
    TEST_ASSERT_EQUAL_FLOAT(5.0f, e->snr());
    TEST_ASSERT_EQUAL_UINT8('T', (uint8_t)e->name[0]);
}

// The table keeps the timestamp of the last advert it took from a repeater, and only ever moves it forward.
void test_repeater_advert_timestamp_only_moves_forward()
{
    GroupSetup s;
    giveIdentity(s.c);
    const RepeaterAdvert first = makeRepeaterAdvert("Tower", 0x30, 1792521507);
    const RepeaterAdvert newer = makeRepeaterAdvert("Tower", 0x30, 1792521507 + 3600);
    hear(s.c, first.frame, first.len, 5, -60);
    TEST_ASSERT_EQUAL_UINT32(1792521507, s.c.repeaterNames().nthNewest(0)->lastAdvert);
    hear(s.c, newer.frame, newer.len, 7, -50);
    TEST_ASSERT_EQUAL_UINT32(1792521507 + 3600, s.c.repeaterNames().nthNewest(0)->lastAdvert);
}

// A repeater the node DB still holds is named by its whole name, not also by the short form the table keeps of it: that would
// list one hop as two candidates ("Tetuan Repeater|Tetuan R").
void test_path_hop_prefers_the_node_db_whole_name_over_the_short_one()
{
    GroupSetup s;
    uint8_t pub[32];
    memset(pub, 0x44, sizeof(pub));
    pub[0] = 0xA1;
    pub[1] = 0xB2;
    s.c.learnRepeater(pub, "Tetuan Repeater");
    meshtastic_NodeInfoLite *n = nodeDB->getOrCreateMeshNode(MeshCoreNodeStore<1>::nodeNumForKey(pub));
    strncpy(n->long_name, "Tetuan Repeater", sizeof(n->long_name) - 1);
    n->public_key.size = 32;
    memcpy(n->public_key.bytes, pub, 32);

    MeshCoreCompanion::HeardPath entry;
    entry.hopCount = 1;
    entry.hashSize = 2;
    entry.routeType = 1;
    memcpy(entry.path, pub, 2);
    char body[256];
    TEST_ASSERT_TRUE(formatOneRoute(s.c, entry, nullptr, body, sizeof(body)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(body, "Tetuan Rep"));
    TEST_ASSERT_NULL(strstr(body, "|"));
}

// A one-byte hash shared by two repeaters names both, as for contacts.
void test_path_hop_lists_the_repeaters_that_share_a_hash()
{
    GroupSetup s;
    uint8_t a[32] = {0xA1, 0x01, 0x01};
    uint8_t b[32] = {0xA1, 0x02, 0x02};
    s.c.learnRepeater(a, "Nord");
    s.c.learnRepeater(b, "Sud");
    MeshCoreCompanion::HeardPath entry;
    entry.hopCount = 1;
    entry.hashSize = 1;
    entry.routeType = 1;
    entry.path[0] = 0xA1;
    char body[256];
    TEST_ASSERT_TRUE(formatOneRoute(s.c, entry, nullptr, body, sizeof(body)) > 0);
    TEST_ASSERT_NOT_NULL(strstr(body, "Nord"));
    TEST_ASSERT_NOT_NULL(strstr(body, "Sud"));
}

// A repeater named by what is kept of its name: the long name, or the first letters, finds its first key byte.
void test_trace_names_a_repeater_by_its_short_name()
{
    GroupSetup s;
    uint8_t pub[32] = {0xAB, 0xCD, 0xEF};
    s.c.learnRepeater(pub, "Montseny Nord");
    meshtastic_MeshPacket command = textPacket(0, 0x1234, "..trace @Montseny");
    TEST_ASSERT_TRUE(s.c.handleTraceCommand(&command, false));
    TEST_ASSERT_TRUE(s.c.activeTrace.active);
    TEST_ASSERT_EQUAL_UINT8(1, s.c.activeTrace.totalHops);
    TEST_ASSERT_EQUAL_HEX8(0xAB, s.c.activeTrace.hopHashes[0]);
}

// What is typed can also be the start of the key in hex: 2, 4 or 6 digits.
void test_trace_names_a_repeater_by_the_start_of_its_key()
{
    uint8_t pub[32] = {0xAB, 0xCD, 0xEF};
    const char *typed[] = {"..trace @ab", "..trace @abcd", "..trace @abcdef"};
    for (const char *text : typed) {
        GroupSetup s;
        s.c.learnRepeater(pub, "Montseny Nord");
        meshtastic_MeshPacket command = textPacket(0, 0x1234, text);
        TEST_ASSERT_TRUE(s.c.handleTraceCommand(&command, false));
        TEST_ASSERT_TRUE(s.c.activeTrace.active);
        TEST_ASSERT_EQUAL_HEX8(0xAB, s.c.activeTrace.hopHashes[0]);
    }
}

// A trace carries only the first byte of each hop, so two repeaters that share it are one target by hex, but two with the
// same letters and different bytes are a guess the user is asked to settle: nothing is sent.
void test_trace_asks_which_repeater_when_a_name_fits_several()
{
    GroupSetup s;
    uint8_t a[32] = {0xAB, 0x01, 0x01};
    uint8_t b[32] = {0xAC, 0x02, 0x02};
    s.c.learnRepeater(a, "Montseny Nord");
    s.c.learnRepeater(b, "Montseny Sud");

    meshtastic_MeshPacket command = textPacket(0, 0x1234, "..trace @Montseny");
    TEST_ASSERT_TRUE(s.c.handleTraceCommand(&command, false));
    TEST_ASSERT_FALSE(s.c.activeTrace.active);
    char body[256];
    reportText(s.capture.received.back(), body, sizeof(body));
    TEST_ASSERT_NOT_NULL(strstr(body, "Nombre ambiguo"));
    TEST_ASSERT_NOT_NULL(strstr(body, "[ab0101]"));
    TEST_ASSERT_NOT_NULL(strstr(body, "[ac0202]"));
}

void test_trace_by_a_hex_byte_two_repeaters_share_uses_that_byte()
{
    GroupSetup s;
    uint8_t a[32] = {0xAB, 0x01, 0x01};
    uint8_t b[32] = {0xAB, 0x02, 0x02};
    s.c.learnRepeater(a, "Montseny Nord");
    s.c.learnRepeater(b, "Montseny Sud");
    meshtastic_MeshPacket command = textPacket(0, 0x1234, "..trace @ab");
    TEST_ASSERT_TRUE(s.c.handleTraceCommand(&command, false));
    TEST_ASSERT_TRUE(s.c.activeTrace.active);
    TEST_ASSERT_EQUAL_HEX8(0xAB, s.c.activeTrace.hopHashes[0]);
}

// The hex shortcut names a first byte, so it works however many repeaters start with it: only the names listed in an
// ambiguity message are capped, not the targets a trace can reach. Regression guard: more than four matches were "ambiguous".
void test_trace_by_a_hex_byte_many_repeaters_share_still_uses_that_byte()
{
    GroupSetup s;
    for (uint8_t i = 1; i <= 6; i++) {
        uint8_t key[32] = {0xAB, i, i};
        char name[16];
        snprintf(name, sizeof(name), "Montseny %u", (unsigned)i);
        s.c.learnRepeater(key, name);
    }
    meshtastic_MeshPacket command = textPacket(0, 0x1234, "..trace @ab");
    TEST_ASSERT_TRUE(s.c.handleTraceCommand(&command, false));
    TEST_ASSERT_TRUE(s.c.activeTrace.active);
    TEST_ASSERT_EQUAL_HEX8(0xAB, s.c.activeTrace.hopHashes[0]);
}

// ".mcl REPEATERS" and "NODE" read the repeater table: its names, a key prefix instead of a node number, the signal and
// the hops, newest first.
void test_repeater_listing_and_detail_come_from_the_repeater_table()
{
    GroupSetup s;
    uint8_t older[32] = {0x55, 0x01};
    uint8_t newer[32] = {0x55, 0x02};
    s.c.learnRepeater(older, "OldTower", 1.0f, 3);
    s.c.learnRepeater(newer, "NewTower", 4.5f, 2);

    const std::string list = listing(s.c, MeshCoreNode::REPEATER);
    TEST_ASSERT_EQUAL_UINT32(2, s.c.countListedNodes(MeshCoreNode::REPEATER));
    TEST_ASSERT_NOT_NULL(strstr(list.c_str(), "NewTower [550200] 2h SNR:4.5"));
    TEST_ASSERT_TRUE(list.find("NewTower") < list.find("OldTower")); // newest first

    TEST_ASSERT_EQUAL_UINT32(0, s.c.countListedNodes(MeshCoreNode::CHAT));
    TEST_ASSERT_EQUAL_STRING("", listing(s.c, MeshCoreNode::CHAT).c_str());

    char detail[128];
    TEST_ASSERT_TRUE(s.c.formatNodeDetail("NewTower", detail, sizeof(detail)));
    TEST_ASSERT_NOT_NULL(strstr(detail, "REPEATER"));
    TEST_ASSERT_NOT_NULL(strstr(detail, "hops:2"));
    TEST_ASSERT_FALSE(s.c.formatNodeDetail("Nobody", detail, sizeof(detail)));
}

// A listing is longer than one reply: every known node gets its own line, however many there are, so the caller can page it.
void test_listing_names_every_contact_past_one_reply(void)
{
    GroupSetup s;
    constexpr size_t contactCount = 12;
    for (size_t i = 0; i < contactCount; i++) {
        const uint8_t pub[32] = {0x60, (uint8_t)i};
        char name[24];
        snprintf(name, sizeof(name), "Contact number %02u", (unsigned)i);
        s.c.learnContact(pub, name);
    }

    const std::string list = listing(s.c, MeshCoreNode::CHAT);

    TEST_ASSERT_EQUAL_UINT32(contactCount, s.c.countListedNodes(MeshCoreNode::CHAT));
    TEST_ASSERT_TRUE(list.size() > meshtastic::NEXUS_MAX_REPLY);
    TEST_ASSERT_NOT_NULL(strstr(list.c_str(), "Contact number 11"));
    TEST_ASSERT_EQUAL_UINT32(contactCount, (size_t)std::count(list.begin(), list.end(), '\n'));
}

void test_meshcore_node_listing(void)
{
    GroupSetup s;
    const uint8_t pubA[32] = {0x55, 0x01};
    const uint8_t pubB[32] = {0x55, 0x02};
    s.c.learnContact(pubA, "UserOne");
    s.c.learnRepeater(pubB, "TowerRpt");

    const std::string list = listing(s.c, 0);
    TEST_ASSERT_NOT_NULL(strstr(list.c_str(), "UserOne"));
    TEST_ASSERT_NOT_NULL(strstr(list.c_str(), "TowerRpt"));

    const std::string contacts = listing(s.c, MeshCoreNode::CHAT);
    TEST_ASSERT_NOT_NULL(strstr(contacts.c_str(), "UserOne"));
    TEST_ASSERT_NULL(strstr(contacts.c_str(), "TowerRpt"));

    char detail[256];
    TEST_ASSERT_TRUE(s.c.formatNodeDetail("UserOne", detail, sizeof(detail)));
    TEST_ASSERT_NOT_NULL(strstr(detail, "CHAT"));
}

void test_meshcore_heard_find_by_from(void)
{
    GroupSetup s;
    const uint8_t hops[] = {0x11, 0x22};
    const uint32_t aliceNum = MeshCoreCompanion::senderNodeNum("Alice");
    s.c.noteHeardRoute(0x100, 0x200, aliceNum, 0, hops, 2, 1, 1, 6.0f, -70);

    const MeshCoreCompanion::HeardPath *h = s.c.heardFindByFrom(aliceNum);
    TEST_ASSERT_NOT_NULL(h);
    TEST_ASSERT_EQUAL_UINT32(0x100, h->packetId);
    TEST_ASSERT_NULL(s.c.heardFindByFrom(0x99999999));
}

void test_meshcore_format_route_line_bounds(void)
{
    GroupSetup s;
    MeshCoreCompanion::HeardPath route;
    route.hopCount = 8;
    route.hashSize = 1;
    for (size_t i = 0; i < 8; i++)
        route.path[i] = (uint8_t)(0x10 + i);
    route.snr = 9.5f;
    route.rssi = -75;

    char tiny[32];
    s.c.formatRouteLine(route, tiny, sizeof(tiny), 125.0f);
    TEST_ASSERT_EQUAL('\0', tiny[sizeof(tiny) - 1]);

    char full[256];
    TEST_ASSERT_TRUE(s.c.formatRouteLine(route, full, sizeof(full), 125.0f));
    TEST_ASSERT_NOT_NULL(strstr(full, "Δf 125Hz"));
}
static size_t buildAdvertWithPos(uint8_t *out, const uint8_t *seed, const uint8_t *pub, const char *name, int32_t latMicro,
                                 int32_t lonMicro, uint32_t timestamp)
{
    uint8_t appData[64];
    size_t appLen = 1;
    appData[0] = MeshCoreRepeater::ADV_TYPE_CHAT | 0x10;
    appData[appLen++] = (uint8_t)latMicro;
    appData[appLen++] = (uint8_t)(latMicro >> 8);
    appData[appLen++] = (uint8_t)(latMicro >> 16);
    appData[appLen++] = (uint8_t)(latMicro >> 24);
    appData[appLen++] = (uint8_t)lonMicro;
    appData[appLen++] = (uint8_t)(lonMicro >> 8);
    appData[appLen++] = (uint8_t)(lonMicro >> 16);
    appData[appLen++] = (uint8_t)(lonMicro >> 24);
    if (name && name[0]) {
        appData[0] |= 0x80;
        size_t nlen = strlen(name);
        memcpy(&appData[appLen], name, nlen);
        appLen += nlen;
    }

    out[0] = (0x04 << 2) | 0x01; // ADVERT, FLOOD
    out[1] = 0x00;
    size_t i = 2;
    memcpy(&out[i], pub, 32);
    i += 32;
    out[i++] = (uint8_t)timestamp;
    out[i++] = (uint8_t)(timestamp >> 8);
    out[i++] = (uint8_t)(timestamp >> 16);
    out[i++] = (uint8_t)(timestamp >> 24);
    uint8_t *sig = &out[i];
    i += 64;
    memcpy(&out[i], appData, appLen);
    i += appLen;

    uint8_t msg[32 + 4 + 64];
    size_t msgLen = 0;
    memcpy(&msg[msgLen], pub, 32);
    msgLen += 32;
    msg[msgLen++] = (uint8_t)timestamp;
    msg[msgLen++] = (uint8_t)(timestamp >> 8);
    msg[msgLen++] = (uint8_t)(timestamp >> 16);
    msg[msgLen++] = (uint8_t)(timestamp >> 24);
    memcpy(&msg[msgLen], appData, appLen);
    msgLen += appLen;
    Ed25519::sign(sig, seed, pub, msg, msgLen);

    return i;
}

// A contact's key and name are public, so an advert claiming to be a known contact proves nothing until its signature
// holds. Regression guard: the old shortcut that skipped the check for a known contact under the same name, which let
// anyone move that contact on the map; and an older genuine advert replayed over a newer one (MeshCore drops those).
// Ed25519 takes tens of ms on an nRF52 with the radio deaf meanwhile, so a new advert is not checked where it is received:
// the companion holds it and takes it in on the next service tick, once its signature holds. Copies of it wait in one slot.
void test_advert_signature_is_checked_on_the_service_tick_not_on_receive(void)
{
    MeshCoreRepeater::forgetVerifiedAdverts();
    GroupSetup s;
    uint8_t seed[32];
    for (int i = 0; i < 32; i++)
        seed[i] = (uint8_t)(0x35 ^ i);
    uint8_t pub[32];
    Ed25519::derivePublicKey(pub, seed);
    s.c.setIdentity(seed, pub);

    uint8_t remoteSeed[32];
    for (int i = 0; i < 32; i++)
        remoteSeed[i] = (uint8_t)(0x46 ^ i);
    uint8_t remotePub[32];
    Ed25519::derivePublicKey(remotePub, remoteSeed);
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = buildAdvertWithPos(frame, remoteSeed, remotePub, "Diferido", 41387900, 2169900, 1792521507);

    const uint32_t checksBefore = MeshCoreRepeater::advertSignatureChecks;
    s.c.handleFrame(frame, len, 6.5f, -70);
    s.c.handleFrame(frame, len, 4.0f, -80); // the same advert by another route
    TEST_ASSERT_EQUAL_UINT32(checksBefore, MeshCoreRepeater::advertSignatureChecks);
    TEST_ASSERT_EQUAL_UINT32(0, s.c.contactsLearned);
    TEST_ASSERT_TRUE(s.c.hasDeferredAdverts());

    s.c.service();
    TEST_ASSERT_EQUAL_UINT32(checksBefore + 1, MeshCoreRepeater::advertSignatureChecks);
    TEST_ASSERT_EQUAL_UINT32(1, s.c.contactsLearned);
    TEST_ASSERT_FALSE(s.c.hasDeferredAdverts());
}

void test_known_contact_advert_must_be_signed_and_newer(void)
{
    GroupSetup s;
    uint8_t remoteSeed[32];
    for (int i = 0; i < 32; i++)
        remoteSeed[i] = (uint8_t)(0x44 ^ i);
    uint8_t remotePub[32];
    Ed25519::derivePublicKey(remotePub, remoteSeed);

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t len = buildAdvertWithPos(frame, remoteSeed, remotePub, "Friend", 41387900, 2169900, 1792521507);
    hear(s.c, frame, len, 6.5f, -70);
    const MeshCoreNode *n = s.c.nodes.find(remotePub);
    TEST_ASSERT_NOT_NULL(n);
    TEST_ASSERT_EQUAL_INT32(41387900, n->latitudeMicro);

    len = buildAdvertWithPos(frame, remoteSeed, remotePub, "Friend", 10000000, 10000000, 1792521600);
    frame[2 + 32 + 4] ^= 0x01; // break the signature
    hear(s.c, frame, len, 6.5f, -70);
    TEST_ASSERT_EQUAL_INT32(41387900, n->latitudeMicro);

    len = buildAdvertWithPos(frame, remoteSeed, remotePub, "Friend", 42000000, 2000000, 1792521600);
    hear(s.c, frame, len, 6.5f, -70);
    TEST_ASSERT_EQUAL_INT32(42000000, n->latitudeMicro); // a newer genuine advert moves it

    len = buildAdvertWithPos(frame, remoteSeed, remotePub, "Friend", 41387900, 2169900, 1792521507);
    hear(s.c, frame, len, 6.5f, -70);
    TEST_ASSERT_EQUAL_INT32(42000000, n->latitudeMicro); // the older one replayed does not
}

// MeshCore nodes (repeaters and chat contacts) include positions in their adverts.
// An earlier implementation hardcoded hopFields(1) in announcePosition(), which overwrote
// the true hop distance with 1 in NodeDB and on client map/node lists.
// Regression guard: ensure direct (0 hops) and multi-hop adverts announce their real hop count
// for both the node info and position packets.
void test_advert_with_position_announces_real_hops(void)
{
    GroupSetup s;
    uint8_t seed[32];
    for (int i = 0; i < 32; i++)
        seed[i] = (uint8_t)(0x33 ^ i);
    uint8_t pub[32];
    Ed25519::derivePublicKey(pub, seed);
    s.c.setIdentity(seed, pub);

    uint8_t remoteSeed[32];
    for (int i = 0; i < 32; i++)
        remoteSeed[i] = (uint8_t)(0x44 ^ i);
    uint8_t remotePub[32];
    Ed25519::derivePublicKey(remotePub, remoteSeed);

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = buildAdvertWithPos(frame, remoteSeed, remotePub, "DirectNode", 41387900, 2169900, 1792521507);
    TEST_ASSERT_GREATER_THAN(0, len);

    hear(s.c, frame, len, 6.5f, -70);
    TEST_ASSERT_GREATER_OR_EQUAL(2, s.capture.received.size());

    meshtastic_MeshPacket *nodeInfoPkt = nullptr;
    meshtastic_MeshPacket *posPkt = nullptr;
    for (auto &p : s.capture.received) {
        if (p.decoded.portnum == meshtastic_PortNum_NODEINFO_APP)
            nodeInfoPkt = &p;
        else if (p.decoded.portnum == meshtastic_PortNum_POSITION_APP)
            posPkt = &p;
    }
    TEST_ASSERT_NOT_NULL(nodeInfoPkt);
    TEST_ASSERT_NOT_NULL(posPkt);
    TEST_ASSERT_EQUAL_INT8(0, getHopsAway(*nodeInfoPkt));
    TEST_ASSERT_EQUAL_INT8(0, getHopsAway(*posPkt));
    TEST_ASSERT_TRUE(nodeInfoPkt->has_rx_rssi);
    TEST_ASSERT_TRUE(posPkt->has_rx_rssi);

    s.capture.received.clear();
    uint8_t remoteSeed2[32];
    for (int i = 0; i < 32; i++)
        remoteSeed2[i] = (uint8_t)(0x55 ^ i);
    uint8_t remotePub2[32];
    Ed25519::derivePublicKey(remotePub2, remoteSeed2);

    uint8_t frame2[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len2 = buildAdvertWithPos(frame2, remoteSeed2, remotePub2, "RelayedNode", 41387900, 2169900, 1792521507);
    TEST_ASSERT_GREATER_THAN(0, len2);

    uint8_t hops[2] = {0x11, 0x22};
    uint8_t relayedFrame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t relayedLen = withPath(frame2, len2, relayedFrame, 1, hops, 2);
    hear(s.c, relayedFrame, relayedLen, 0.0f, -90);

    nodeInfoPkt = nullptr;
    posPkt = nullptr;
    for (auto &p : s.capture.received) {
        if (p.decoded.portnum == meshtastic_PortNum_NODEINFO_APP)
            nodeInfoPkt = &p;
        else if (p.decoded.portnum == meshtastic_PortNum_POSITION_APP)
            posPkt = &p;
    }
    TEST_ASSERT_NOT_NULL(nodeInfoPkt);
    TEST_ASSERT_NOT_NULL(posPkt);
    TEST_ASSERT_EQUAL_INT8(2, getHopsAway(*nodeInfoPkt));
    TEST_ASSERT_EQUAL_INT8(2, getHopsAway(*posPkt));
}

/**
 * Pins the plain formatting for direct neighbors in /mtc VECINOS and MESHCORE VECINOS: "name SNRdB ago", no emojis
 * or markdown (dropped to fit more neighbours per message), and UTF-8 safe truncation for long names.
 */
void test_unified_vecinos_formatting(void)
{
    meshtastic::NexusModule::DirectNeighborEntry entry = {};
    strncpy(entry.name, "Repeater-Sud", sizeof(entry.name) - 1);
    entry.snr = 5.2f;
    entry.lastHeard = 900;
    entry.nodeNum = 0x12345678;

    char line[96];
    size_t len = meshtastic::NexusModule::formatNeighborLine(entry, 1020, line, sizeof(line));
    TEST_ASSERT_TRUE(len > 0);
    TEST_ASSERT_EQUAL_STRING("Repeater-Sud 5.2dB 2m\n", line);

    meshtastic::NexusModule::DirectNeighborEntry longEntry = {};
    strncpy(longEntry.name, "SuperLongNodeName12345", sizeof(longEntry.name) - 1);
    longEntry.snr = -3.5f;
    longEntry.lastHeard = 1010;
    longEntry.nodeNum = 0x87654321;

    len = meshtastic::NexusModule::formatNeighborLine(longEntry, 1020, line, sizeof(line));
    TEST_ASSERT_TRUE(len > 0);
    TEST_ASSERT_NOT_NULL(strstr(line, ".. -3.5dB"));
    TEST_ASSERT_NULL(strstr(line, "*"));
}

/**
 * Pins the PPING answer of a MeshCore route in ZephCore's shape (zephtacore ping_tests.cpp):
 * "@[sender] N hops", one "↓name" line per hop, the "(RSSI/SNR)" stuck to the last hop, hex for hops nobody claims,
 * "direct" when there are none, and the signal metrics that are off left out.
 */
void test_meshcore_ping_formatting(void)
{
    GroupSetup s;
    const char *arrow = "\xE2\x86\x93";
    uint8_t pub[32];
    memset(pub, 0x44, sizeof(pub));
    pub[0] = 0xA1;
    s.c.learnRepeater(pub, "Montjuic");

    MeshCoreCompanion::HeardPath direct;
    direct.hopCount = 0;
    direct.snr = 7.5f;
    direct.rssi = -92;
    char out[160];
    TEST_ASSERT_TRUE(s.c.formatPingLine(direct, out, sizeof(out), "Ana", MeshCoreCompanion::SIGNAL_SNR));
    TEST_ASSERT_EQUAL_STRING("@[Ana] direct (+7.5)", out);
    TEST_ASSERT_TRUE(
        s.c.formatPingLine(direct, out, sizeof(out), "Ana", MeshCoreCompanion::SIGNAL_SNR | MeshCoreCompanion::SIGNAL_RSSI));
    TEST_ASSERT_EQUAL_STRING("@[Ana] direct (-92/+7.5)", out);
    TEST_ASSERT_TRUE(s.c.formatPingLine(direct, out, sizeof(out), nullptr, MeshCoreCompanion::SIGNAL_RSSI));
    TEST_ASSERT_EQUAL_STRING("direct (-92)", out);
    TEST_ASSERT_TRUE(s.c.formatPingLine(direct, out, sizeof(out), "Ana", 0));
    TEST_ASSERT_EQUAL_STRING("@[Ana] direct", out);

    MeshCoreCompanion::HeardPath hops;
    hops.hopCount = 3;
    hops.hashSize = 1;
    hops.path[0] = 0xA1; // Montjuic
    hops.path[1] = 0x77; // nobody
    hops.path[2] = 0x3F; // nobody
    hops.snr = -2.5f;
    hops.rssi = -88;
    char expected[160];
    snprintf(expected, sizeof(expected), "@[Ana] 3 hops\n%sMontjuic\n%s77\n%s3f(-88/-2.5)", arrow, arrow, arrow);
    TEST_ASSERT_TRUE(
        s.c.formatPingLine(hops, out, sizeof(out), "Ana", MeshCoreCompanion::SIGNAL_SNR | MeshCoreCompanion::SIGNAL_RSSI));
    TEST_ASSERT_EQUAL_STRING(expected, out);

    // A single hop is singular, and a route the packet did not carry (no hashes) is the count and the signal.
    MeshCoreCompanion::HeardPath one;
    one.hopCount = 1;
    one.hashSize = 1;
    one.path[0] = 0x3F;
    one.snr = 7.5f;
    TEST_ASSERT_TRUE(s.c.formatPingLine(one, out, sizeof(out), "Ana", MeshCoreCompanion::SIGNAL_SNR));
    snprintf(expected, sizeof(expected), "@[Ana] 1 hop\n%s3f(+7.5)", arrow);
    TEST_ASSERT_EQUAL_STRING(expected, out);
    MeshCoreCompanion::HeardPath unnamed;
    unnamed.hopCount = 2;
    unnamed.snr = 7.5f;
    TEST_ASSERT_TRUE(s.c.formatPingLine(unnamed, out, sizeof(out), "Ana", MeshCoreCompanion::SIGNAL_SNR));
    TEST_ASSERT_EQUAL_STRING("@[Ana] 2 hops (+7.5)", out);

    // A long route is cut with ".." and keeps its signal; a small buffer is never overrun.
    MeshCoreCompanion::HeardPath longRoute;
    longRoute.hopCount = 20;
    longRoute.hashSize = 1;
    for (int i = 0; i < 20; i++)
        longRoute.path[i] = (uint8_t)(0x50 + i);
    longRoute.snr = 7.5f;
    char small[60];
    TEST_ASSERT_TRUE(s.c.formatPingLine(longRoute, small, sizeof(small), "Ana", MeshCoreCompanion::SIGNAL_SNR));
    TEST_ASSERT_TRUE(strlen(small) < sizeof(small));
    TEST_ASSERT_NOT_NULL(strstr(small, "\n.."));
    TEST_ASSERT_EQUAL_STRING("(+7.5)", small + strlen(small) - 6);
    char tiny[12];
    s.c.formatPingLine(hops, tiny, sizeof(tiny), "Ana", MeshCoreCompanion::SIGNAL_SNR);
    TEST_ASSERT_TRUE(strlen(tiny) < sizeof(tiny));
}

/**
 * The route line .path prints, with the header some layers put on its first line:
 * the hop count on the first line, one hop name per line, direct bolt + emojis, delta frequency error.
 */
void test_route_line_formatting(void)
{
    GroupSetup s;
    MeshCoreCompanion::HeardPath directRoute;
    directRoute.hopCount = 0;
    directRoute.snr = 8.5f;
    directRoute.rssi = -70;

    char directOut[128];
    TEST_ASSERT_TRUE(s.c.formatRouteLine(directRoute, directOut, sizeof(directOut), 50.0f));
    TEST_ASSERT_NOT_NULL(strstr(directOut, "⚡ directo\n"));
    TEST_ASSERT_NOT_NULL(strstr(directOut, "📶 SNR: 8.5 dB · RSSI: -70 dBm · 🔬 Δf 50Hz"));

    MeshCoreCompanion::HeardPath hopRoute;
    hopRoute.hopCount = 2;
    hopRoute.hashSize = 1;
    hopRoute.path[0] = 0xAA;
    hopRoute.path[1] = 0xBB;
    hopRoute.snr = -3.2f;
    hopRoute.rssi = -88;

    char hopOut[128];
    TEST_ASSERT_TRUE(s.c.formatRouteLine(hopRoute, hopOut, sizeof(hopOut), -12.0f));
    // The hop count opens the line; the names keep their own lines and the metrics close the block.
    TEST_ASSERT_NOT_NULL(strstr(hopOut, "📡 2 saltos\n"));
    TEST_ASSERT_NULL(strstr(hopOut, "2 hops:"));
    TEST_ASSERT_NOT_NULL(strstr(hopOut, "\n`AA`\n`BB`\n"));
    TEST_ASSERT_NOT_NULL(strstr(hopOut, "SNR: -3.2 dB · RSSI: -88 dBm · Δf -12Hz"));

    // A header, when the layer has one, shares the first line with the hop count; with none the line is the counter alone.
    char headOut[128];
    TEST_ASSERT_TRUE(
        s.c.formatRouteLine(hopRoute, headOut, sizeof(headOut), -12.0f, MeshCoreCompanion::SIGNAL_ALL, "🤖MeshCore Ping🤖"));
    TEST_ASSERT_TRUE(strncmp(headOut, "🤖MeshCore Ping🤖 · 📡 2 saltos\n", strlen("🤖MeshCore Ping🤖 · 📡 2 saltos\n")) == 0);
    char directHead[128];
    TEST_ASSERT_TRUE(s.c.formatRouteLine(directRoute, directHead, sizeof(directHead), 50.0f, MeshCoreCompanion::SIGNAL_ALL, "T"));
    TEST_ASSERT_TRUE(strncmp(directHead, "T · ⚡ directo\n", strlen("T · ⚡ directo\n")) == 0);
}

// PPING's SNR / RSSI / FREQERR toggles choose which metrics the route line prints.
void test_route_line_prints_only_the_requested_metrics(void)
{
    GroupSetup s;
    MeshCoreCompanion::HeardPath direct;
    direct.hopCount = 0;
    direct.snr = 8.5f;
    direct.rssi = -70;
    char out[128];

    TEST_ASSERT_TRUE(s.c.formatRouteLine(direct, out, sizeof(out), 50.0f, MeshCoreCompanion::SIGNAL_SNR));
    TEST_ASSERT_NOT_NULL(strstr(out, "SNR: 8.5 dB"));
    TEST_ASSERT_NULL(strstr(out, "RSSI"));
    TEST_ASSERT_NULL(strstr(out, "Δf"));

    TEST_ASSERT_TRUE(
        s.c.formatRouteLine(direct, out, sizeof(out), 50.0f, MeshCoreCompanion::SIGNAL_RSSI | MeshCoreCompanion::SIGNAL_FREQERR));
    TEST_ASSERT_NULL(strstr(out, "SNR"));
    TEST_ASSERT_NOT_NULL(strstr(out, "RSSI: -70 dBm · 🔬 Δf 50Hz"));

    MeshCoreCompanion::HeardPath hops;
    hops.hopCount = 2;
    hops.hashSize = 1;
    hops.path[0] = 0xAA;
    hops.path[1] = 0xBB;
    hops.snr = -3.2f;
    hops.rssi = -88;
    TEST_ASSERT_TRUE(
        s.c.formatRouteLine(hops, out, sizeof(out), 0.0f, MeshCoreCompanion::SIGNAL_SNR | MeshCoreCompanion::SIGNAL_RSSI));
    TEST_ASSERT_NOT_NULL(strstr(out, "SNR: -3.2 dB · RSSI: -88 dBm"));
    TEST_ASSERT_NULL(strstr(out, "Δf"));
}

// On a long route the signal line is kept and the hop names give way, not the other way round.
void test_a_long_route_keeps_its_signal_line(void)
{
    GroupSetup s;
    MeshCoreCompanion::HeardPath route;
    route.hopCount = 8;
    route.hashSize = 1;
    for (size_t i = 0; i < 8; i++)
        route.path[i] = (uint8_t)(0x10 + i);
    route.snr = 9.5f;
    route.rssi = -75;

    char out[60];
    TEST_ASSERT_TRUE(s.c.formatRouteLine(route, out, sizeof(out), 125.0f));
    TEST_ASSERT_NOT_NULL(strstr(out, "📡 8 saltos\n"));
    TEST_ASSERT_NOT_NULL(strstr(out, "SNR: 9.5 dB · RSSI: -75 dBm · Δf 125Hz"));
    TEST_ASSERT_LESS_THAN(sizeof(out), strlen(out)); // fits, NUL included
}

/**
 * The frequency error the radio measured must reach the injected packet, or PPING's Δf reads 0Hz on every MeshCore reply.
 * Regression guard: the bridge built its synthetic packet with allocZeroed() and only copied SNR/RSSI, so the field the
 * reply formats stayed at zero on both the heard-route and the fallback paths.
 */
void test_handle_frame_carries_the_frequency_error(void)
{
    GroupSetup s;
    uint8_t frame[255];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 0x01020304, "ping", frame, sizeof(frame));
    TEST_ASSERT_GREATER_THAN(0, len);

    const size_t before = s.capture.received.size();
    hear(s.c, frame, len, -3.5f, -90, -12.0f);
    TEST_ASSERT_TRUE(s.capture.received.size() > before);
    TEST_ASSERT_EQUAL_FLOAT(-12.0f, s.capture.received.back().rx_frequency_error);

    // A second, distinct text carries its own value: the field is per frame, not a leftover of the first one.
    uint8_t other[255];
    const size_t otherLen =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 0x01020305, "ping2", other, sizeof(other));
    TEST_ASSERT_GREATER_THAN(0, otherLen);
    hear(s.c, other, otherLen, -3.5f, -90, 47.0f);
    TEST_ASSERT_EQUAL_FLOAT(47.0f, s.capture.received.back().rx_frequency_error);
}

/*
 * A channel text signed "Alice: ..." is shown on the node of the contact called Alice, but the prefix is not signed: anyone
 * holding the channel key can write it. Regression guard for the review of 2026-11-17: such a text rewrote the contact's
 * hops, SNR, RSSI, last-heard and recency, so a forger on MC:Public could make a verified contact look one hop away.
 */
void test_group_text_naming_a_contact_does_not_touch_its_metadata(void)
{
    GroupSetup s;
    uint8_t pub[32];
    memset(pub, 0xA5, sizeof(pub));
    MeshCoreNode *alice = s.c.learnContact(pub, "Alice");
    TEST_ASSERT_NOT_NULL(alice);
    alice->setHops(3);
    alice->snr = 5.0f;
    alice->rssi = -80;
    alice->lastHeard = 1234;
    const uint32_t aliceNum = alice->nodeNum;
    const MeshCoreNode before = *alice;

    uint8_t frame[255];
    const size_t len =
        MeshCoreCompanion::encodeGroupText(kPublicKey, sizeof(kPublicKey), "Alice", 0x01020304, "soy yo", frame, sizeof(frame));
    TEST_ASSERT_GREATER_THAN(0, len);
    hear(s.c, frame, len, -15.0f, -120);

    // Still one node per person: the text lands on Alice's node...
    TEST_ASSERT_FALSE(s.capture.received.empty());
    TEST_ASSERT_EQUAL_UINT32(aliceNum, s.capture.received.back().from);
    // ...but her stored route and signal are what her signed advert gave, not the forger's frame.
    const MeshCoreNode *after = s.c.nodes.findByNodeNum(aliceNum);
    TEST_ASSERT_NOT_NULL(after);
    TEST_ASSERT_EQUAL_UINT8(3, after->hops());
    TEST_ASSERT_EQUAL_FLOAT(5.0f, after->snr);
    TEST_ASSERT_EQUAL_INT32(-80, after->rssi);
    TEST_ASSERT_EQUAL_UINT32(1234, after->lastHeard);
    TEST_ASSERT_EQUAL_UINT32(before.lastMod, after->lastMod);
}

// One Meshtastic node in 256 draws a number in the companion's 0x4D range. Regression guard for the review of
// 2026-11-17: the range alone made such a node "MeshCore", hiding it from the neighbour list and matching it by name.
void test_meshtastic_node_in_meshcore_range_is_not_a_peer(void)
{
    meshtastic_NodeInfoLite real = meshtastic_NodeInfoLite_init_zero;
    real.num = 0x4D123456;
    real.hw_model = meshtastic_HardwareModel_HELTEC_V3;
    TEST_ASSERT_TRUE(inMeshCoreNodeNumRange(real.num));
    TEST_ASSERT_FALSE(nodeInfoLiteIsMeshCorePeer(&real));

    meshtastic_NodeInfoLite announced = meshtastic_NodeInfoLite_init_zero;
    announced.num = MeshCoreNodeStore<4>::nodeNumForName("Alice");
    TEST_ASSERT_TRUE(nodeInfoLiteIsMeshCorePeer(&announced)); // just announced, mark not set yet

    meshtastic_NodeInfoLite marked = meshtastic_NodeInfoLite_init_zero;
    marked.num = 0x12345678;
    nodeInfoLiteSetBit(&marked, NODEINFO_BITFIELD_IS_MESHCORE_MASK, true);
    TEST_ASSERT_TRUE(nodeInfoLiteIsMeshCorePeer(&marked));
    TEST_ASSERT_FALSE(nodeInfoLiteIsMeshCorePeer(nullptr));
}

// Raw tunnel (src/mesh/RawTunnel.h). These pin the JRAW wire format the app parses, that nothing reaches the phone or the
// air with FEATURES RAW off, and that the phone queue keeps its last quarter for the official apps' own traffic.
struct RawTunnelSetup {
    GroupSetup group;
    MockMeshService phone;
    MeshService *previousService = service;
    meshtastic::NexusModule nexus;
    meshtastic::NexusModule *previousNexus = meshtastic::nexusModule;

    RawTunnelSetup()
    {
        phone.api_state = MeshService::STATE_BLE;
        service = &phone;
        nexus.setNexusFeaturesHex(meshtastic::FEATURE_RAW_TUNNEL_TO_PHONE);
        meshtastic::nexusModule = &nexus;
    }
    ~RawTunnelSetup()
    {
        while (meshtastic_MeshPacket *p = phone.getForPhone())
            packetPool.release(p);
        service = previousService;
        meshtastic::nexusModule = previousNexus;
    }
};

static void fillFrame(uint8_t *frame, size_t len, uint8_t payloadType)
{
    for (size_t i = 0; i < len; i++)
        frame[i] = (uint8_t)i;
    frame[0] = (uint8_t)((payloadType << 2) | 1); // flood
    frame[1] = 0;                                 // empty path
}

static meshtastic_MeshPacket rawWrapper(const uint8_t *chunk, size_t len, uint8_t sequence, uint8_t index, uint8_t count)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    const uint8_t header[] = {'J', 'R', 'A', 'W', 1, 1, sequence, index, count};
    memcpy(p.encrypted.bytes, header, sizeof(header));
    memcpy(p.encrypted.bytes + sizeof(header), chunk, len);
    p.encrypted.size = sizeof(header) + len;
    return p;
}

void test_raw_tunnel_hands_a_heard_frame_to_the_phone_in_the_app_format(void)
{
    RawTunnelSetup s;
    uint8_t frame[20];
    fillFrame(frame, sizeof(frame), 0x05);

    rawtunnel::forwardToPhone(frame, sizeof(frame), -4.25f, -90, 120.0f, 2);

    meshtastic_MeshPacket *p = s.phone.getForPhone();
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_UINT32(nodeDB->getNodeNum(), p->from);
    TEST_ASSERT_EQUAL_UINT32(NODENUM_BROADCAST, p->to);
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_encrypted_tag, p->which_payload_variant);
    TEST_ASSERT_EQUAL_INT32(-90, p->rx_rssi);
    TEST_ASSERT_EQUAL_FLOAT(-4.25f, p->rx_snr);
    TEST_ASSERT_EQUAL_FLOAT(120.0f, p->rx_frequency_error);
    TEST_ASSERT_EQUAL_UINT8(2, p->rx_coding_rate);
    TEST_ASSERT_EQUAL_UINT(rawtunnel::HEADER_LEN + sizeof(frame), p->encrypted.size);
    TEST_ASSERT_EQUAL_HEX8_ARRAY("JRAW\x01\x01", p->encrypted.bytes, 6);
    TEST_ASSERT_NOT_EQUAL(0, p->encrypted.bytes[6]);
    TEST_ASSERT_EQUAL_UINT8(0, p->encrypted.bytes[7]);
    TEST_ASSERT_EQUAL_UINT8(1, p->encrypted.bytes[8]);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(frame, p->encrypted.bytes + rawtunnel::HEADER_LEN, sizeof(frame));
    packetPool.release(p);
}

void test_raw_tunnel_cuts_a_long_frame_in_two_chunks(void)
{
    RawTunnelSetup s;
    uint8_t frame[rawtunnel::MAX_FRAME_LEN];
    fillFrame(frame, sizeof(frame), 0x05);

    rawtunnel::forwardToPhone(frame, sizeof(frame), 0, -90, 0, 0);

    meshtastic_MeshPacket *first = s.phone.getForPhone();
    meshtastic_MeshPacket *second = s.phone.getForPhone();
    TEST_ASSERT_NOT_NULL(first);
    TEST_ASSERT_NOT_NULL(second);
    TEST_ASSERT_EQUAL_UINT8(first->encrypted.bytes[6], second->encrypted.bytes[6]);
    TEST_ASSERT_EQUAL_UINT8(1, second->encrypted.bytes[7]);
    TEST_ASSERT_EQUAL_UINT8(2, second->encrypted.bytes[8]);
    TEST_ASSERT_EQUAL_UINT(256, first->encrypted.size);
    TEST_ASSERT_EQUAL_UINT(rawtunnel::HEADER_LEN + sizeof(frame) - rawtunnel::CHUNK_SIZE, second->encrypted.size);
    packetPool.release(first);
    packetPool.release(second);
}

void test_raw_tunnel_queues_nothing_when_off_absent_or_nearly_full(void)
{
    RawTunnelSetup s;
    uint8_t frame[20];
    fillFrame(frame, sizeof(frame), 0x05);

    s.nexus.setNexusFeaturesHex(0);
    rawtunnel::forwardToPhone(frame, sizeof(frame), 0, -90, 0, 0);
    TEST_ASSERT_NULL(s.phone.getForPhone());

    s.nexus.setNexusFeaturesHex(meshtastic::FEATURE_RAW_TUNNEL_TO_PHONE);
    s.phone.api_state = MeshService::STATE_DISCONNECTED;
    rawtunnel::forwardToPhone(frame, sizeof(frame), 0, -90, 0, 0);
    TEST_ASSERT_NULL(s.phone.getForPhone());

    s.phone.api_state = MeshService::STATE_BLE;
    const size_t moreThanTheQueueTakes = s.phone.phoneQueue().budget() / sizeof(frame);
    for (size_t i = 0; i < moreThanTheQueueTakes; i++)
        rawtunnel::forwardToPhone(frame, sizeof(frame), 0, -90, 0, 0);
    const size_t queued = s.phone.phoneQueue().count();
    TEST_ASSERT_GREATER_THAN_UINT(0, queued);
    TEST_ASSERT_LESS_OR_EQUAL_UINT(s.phone.phoneQueue().budget() / 4 * 3, s.phone.phoneQueue().bytesUsed());

    rawtunnel::forwardToPhone(frame, sizeof(frame), 0, -90, 0, 0);
    TEST_ASSERT_EQUAL_UINT(queued, s.phone.phoneQueue().count());
}

void test_raw_tunnel_sends_the_phones_frame_only_while_enabled(void)
{
    RawTunnelSetup s;
    uint8_t frame[20];
    fillFrame(frame, sizeof(frame), 0x05);
    const meshtastic_MeshPacket wrapper = rawWrapper(frame, sizeof(frame), 7, 0, 1);

    s.nexus.setNexusFeaturesHex(0);
    TEST_ASSERT_TRUE(rawtunnel::handleFromPhone(wrapper, &s));
    TEST_ASSERT_EQUAL_UINT(0, s.group.radio.framesQueued);

    s.nexus.setNexusFeaturesHex(meshtastic::FEATURE_RAW_TUNNEL_TO_PHONE);
    TEST_ASSERT_TRUE(rawtunnel::handleFromPhone(wrapper, &s));
    TEST_ASSERT_EQUAL_UINT(1, s.group.radio.framesQueued);
    TEST_ASSERT_EQUAL_UINT(sizeof(frame), s.group.radio.frameLen);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(frame, s.group.radio.frame, sizeof(frame));

    meshtastic_MeshPacket ordinary = wrapper;
    ordinary.encrypted.bytes[0] = 'X';
    TEST_ASSERT_FALSE(rawtunnel::handleFromPhone(ordinary, &s));
}

void test_raw_tunnel_joins_two_chunks_of_the_same_client_only(void)
{
    RawTunnelSetup s;
    uint8_t frame[rawtunnel::MAX_FRAME_LEN];
    fillFrame(frame, sizeof(frame), 0x05);
    const meshtastic_MeshPacket first = rawWrapper(frame, rawtunnel::CHUNK_SIZE, 9, 0, 2);
    const meshtastic_MeshPacket second =
        rawWrapper(frame + rawtunnel::CHUNK_SIZE, sizeof(frame) - rawtunnel::CHUNK_SIZE, 9, 1, 2);
    int otherClient = 0;

    rawtunnel::handleFromPhone(first, &s);
    rawtunnel::handleFromPhone(second, &otherClient);
    TEST_ASSERT_EQUAL_UINT(0, s.group.radio.framesQueued);

    rawtunnel::handleFromPhone(second, &s);
    TEST_ASSERT_EQUAL_UINT(1, s.group.radio.framesQueued);
    TEST_ASSERT_EQUAL_UINT(sizeof(frame), s.group.radio.frameLen);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(frame, s.group.radio.frame, sizeof(frame));
}

void test_raw_tunnel_obeys_the_output_firewall(void)
{
    RawTunnelSetup s;
    uint8_t advert[110];
    fillFrame(advert, sizeof(advert), 0x04);
    s.nexus.setNexusOutDropHex(1); // OUTDROP NI

    rawtunnel::handleFromPhone(rawWrapper(advert, sizeof(advert), 3, 0, 1), &s);

    TEST_ASSERT_EQUAL_UINT(0, s.group.radio.framesQueued);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_channel_hashes);
    RUN_TEST(test_meshcore_channel_key_derivation);
    RUN_TEST(test_meshcore_key_hex_converts_to_base64);
    RUN_TEST(test_encode_matches_meshcore_vector);
    RUN_TEST(test_frame_uses_two_byte_path_hashes);
    RUN_TEST(test_hop_fields_report_the_path_length);
    RUN_TEST(test_advert_position_off_the_globe_is_rejected);
    RUN_TEST(test_round_trip);
    RUN_TEST(test_rejects_wrong_channel);
    RUN_TEST(test_rejects_tampered_mac);
    RUN_TEST(test_utf8_truncation_keeps_boundary);
    RUN_TEST(test_zero_padded_32_byte_key_matches_16);
    RUN_TEST(test_rejects_oversized_ciphertext_with_valid_mac);
    RUN_TEST(test_encode_reports_truncation);
    RUN_TEST(test_tx_timestamp_is_strictly_increasing);
    RUN_TEST(test_reply_tag_cites_the_newest_text_by_that_name);
    RUN_TEST(test_reply_tag_leaves_text_without_a_recent_match);
    RUN_TEST(test_split_sender_separates_name_and_body);
    RUN_TEST(test_split_sender_rejects_missing_or_empty_name);
    RUN_TEST(test_split_sender_cuts_long_name_on_utf8_boundary);
    RUN_TEST(test_sender_node_num_is_stable_and_distinct);
    RUN_TEST(test_shared_secret_is_symmetric);
    RUN_TEST(test_direct_text_round_trip);
    RUN_TEST(test_direct_text_rejects_wrong_secret_and_tampering);
    RUN_TEST(test_ack_hash_depends_on_text_and_sender);
    RUN_TEST(test_ack_hash_matches_a_known_answer);
    RUN_TEST(test_ack_frame_layout);
    RUN_TEST(test_direct_ack_frame_carries_its_route);
    RUN_TEST(test_contacts_keep_their_node_num_across_a_rename);
    RUN_TEST(test_contacts_never_reuse_the_pseudo_node_num);
    RUN_TEST(test_contacts_image_round_trip_keeps_keys_names_and_numbers);
    RUN_TEST(test_contacts_file_drops_flag_bits_no_longer_in_use);
    RUN_TEST(test_contacts_file_of_earlier_builds_is_migrated);
    RUN_TEST(test_contacts_image_rejects_garbage);
    RUN_TEST(test_contacts_fingerprint_follows_the_set_not_the_recency);
    RUN_TEST(test_own_alias_advert_is_not_learned_as_a_contact);
    RUN_TEST(test_image_keeps_conversations_over_newer_contacts);
    RUN_TEST(test_direct_send_needs_identity_and_contact);
    RUN_TEST(test_contact_user_carries_the_meshcore_key_and_is_messagable);
    RUN_TEST(test_a_node_is_announced_until_heard_and_again_when_it_changes_or_goes_stale);
    RUN_TEST(test_contacts_find_a_name_only_when_unique);
    RUN_TEST(test_path_ack_round_trip);
    RUN_TEST(test_path_ack_skips_the_walked_path);
    RUN_TEST(test_path_with_another_extra_is_refused);
    RUN_TEST(test_path_return_without_extra_has_no_ack);
    RUN_TEST(test_contact_and_channel_sender_share_one_node);
    RUN_TEST(test_group_text_marks_replies_and_known_mentions);
    RUN_TEST(test_direct_relay_echo_reports_relayed_then_delivered);
    RUN_TEST(test_channel_echo_delivery_report_carries_the_echo_signal);
    RUN_TEST(test_a_channel_text_waits_for_its_echo_from_the_moment_it_is_on_air);
    RUN_TEST(test_relayed_channel_text_carries_the_signal_it_was_heard_with);
    RUN_TEST(test_relayed_direct_message_times_out_silently);
    RUN_TEST(test_unrelayed_direct_message_times_out_as_failed);
    RUN_TEST(test_unanswered_direct_message_floods_three_attempts);
    RUN_TEST(test_ack_of_an_earlier_attempt_delivers);
    RUN_TEST(test_an_ack_after_the_last_attempt_still_delivers);
    RUN_TEST(test_an_ack_after_the_late_window_is_ignored);
    RUN_TEST(test_a_given_up_message_yields_its_slot_silently);
    RUN_TEST(test_direct_message_walks_the_learnt_route_and_floods_last);
    RUN_TEST(test_direct_message_passed_on_reports_the_first_hop);
    RUN_TEST(test_route_that_delivered_is_kept);
    RUN_TEST(test_unproven_route_is_replaced);
    RUN_TEST(test_flooded_text_is_answered_with_its_route_and_ack);
    RUN_TEST(test_repeated_direct_text_floods_its_ack);
    RUN_TEST(test_flooded_ack_over_a_known_route_resends_our_path);
    RUN_TEST(test_six_byte_ack_settles_the_message);
    RUN_TEST(test_retried_direct_text_reaches_the_client_once);
    RUN_TEST(test_a_text_with_a_broken_character_is_acknowledged_as_sent);
    RUN_TEST(test_a_refused_retry_is_offered_again);
    RUN_TEST(test_a_retry_refused_for_good_is_reported_failed);
    RUN_TEST(test_copies_of_a_path_return_are_answered_once);
    RUN_TEST(test_copies_of_one_unreadable_datagram_do_not_block_its_source_hash);
    RUN_TEST(test_refused_direct_message_evicts_no_pending_one);
    RUN_TEST(test_a_direct_message_the_radio_drops_is_reported_failed);
    RUN_TEST(test_a_routed_text_does_not_turn_its_sender_into_a_neighbour);
    RUN_TEST(test_a_routed_text_keeps_the_distance_when_our_route_is_direct);
    RUN_TEST(test_a_delivery_report_keeps_the_distance_of_its_contact);
    RUN_TEST(test_a_path_reply_keeps_the_distance_of_its_contact);
    RUN_TEST(test_a_trace_reply_stays_in_the_chat_and_keeps_the_distance);
    RUN_TEST(test_direct_message_waits_for_its_ack_from_when_it_is_on_air);
#if MESHTASTIC_MESHCORE_PATH_COMMAND
    RUN_TEST(test_path_command_answers_locally);
    RUN_TEST(test_heard_routes_keep_the_shortest_per_text);
    RUN_TEST(test_a_routed_text_is_not_reported_as_direct);
    RUN_TEST(test_a_passed_on_direct_message_lists_no_hops_still_to_walk);
    RUN_TEST(test_echoes_of_a_retry_belong_to_its_text);
    RUN_TEST(test_each_heard_route_of_our_text_is_reported_to_the_client);
    RUN_TEST(test_heard_routes_are_not_queued_for_an_absent_phone);
    RUN_TEST(test_heard_routes_forget_the_oldest_text);
    RUN_TEST(test_heard_routes_keep_echoes_of_the_last_sent_text_only);
    RUN_TEST(test_path_command_plain_path_is_not_intercepted);
    RUN_TEST(test_path_command_without_data_is_a_hint);
    RUN_TEST(test_path_command_ignores_other_text);
    RUN_TEST(test_path_report_uses_hex_for_unknown_and_ambiguous_hops);
    RUN_TEST(test_path_report_falls_back_to_a_contact_key);
    RUN_TEST(test_path_report_splits_without_cutting);
    RUN_TEST(test_direct_reply_lands_in_the_pki_chat_of_the_contact);
    RUN_TEST(test_direct_reply_carries_the_key_the_contact_was_announced_with);
    RUN_TEST(test_direct_reply_preserves_pki_through_router_auth_gate);
    RUN_TEST(test_path_command_answers_a_direct_message);
    RUN_TEST(test_path_command_answers_our_channel_text_with_its_echo);
    RUN_TEST(test_channel_text_under_a_contacts_former_name_is_not_theirs);
    RUN_TEST(test_path_command_own_text_without_echo_is_no_data);
    RUN_TEST(test_path_command_answers_our_direct_message_with_its_echo);
    RUN_TEST(test_path_command_lists_every_route);
    RUN_TEST(test_path_report_keeps_whole_names);
    RUN_TEST(test_path_report_sanitizes_node_names);
    RUN_TEST(test_repeater_advert_is_stored_and_names_its_hop);
    RUN_TEST(test_path_report_ignores_meshtastic_keys);
    RUN_TEST(test_meshcore_copies_in_the_node_db_are_marked);
    RUN_TEST(test_replay_walks_the_nodes_the_node_db_left_out);
    RUN_TEST(test_a_fresh_node_db_copy_gets_the_star_back);
    RUN_TEST(test_the_client_star_wins_after_the_first_sight);
    RUN_TEST(test_a_client_star_moves_the_store_revision_and_an_idle_sync_does_not);
    RUN_TEST(test_a_learned_repeater_is_dated_and_numbered);
    RUN_TEST(test_trace_command_syntax_help);
    RUN_TEST(test_trace_command_unknown_node_reports_error);
    RUN_TEST(test_trace_command_parses_nodes_and_symmetric_return);
    RUN_TEST(test_trace_command_without_symmetric_dots);
    RUN_TEST(test_trace_command_refused_while_one_is_running);
    RUN_TEST(test_trace_response_formats_snr_report);
    RUN_TEST(test_a_long_trace_report_lists_every_hop);
    RUN_TEST(test_trace_timeout_handling);
    RUN_TEST(test_meshcore_drops_filter);
    RUN_TEST(test_meshcore_node_listing);
    RUN_TEST(test_listing_names_every_contact_past_one_reply);
    RUN_TEST(test_repeater_adverts_never_take_a_contact_slot);
    RUN_TEST(test_repeater_advert_with_a_bad_signature_is_ignored);
    RUN_TEST(test_repeater_advert_copy_is_dropped_and_a_new_advert_refreshes);
    RUN_TEST(test_path_hop_prefers_the_node_db_whole_name_over_the_short_one);
    RUN_TEST(test_path_hop_lists_the_repeaters_that_share_a_hash);
    RUN_TEST(test_trace_names_a_repeater_by_its_short_name);
    RUN_TEST(test_trace_names_a_repeater_by_the_start_of_its_key);
    RUN_TEST(test_trace_asks_which_repeater_when_a_name_fits_several);
    RUN_TEST(test_trace_by_a_hex_byte_two_repeaters_share_uses_that_byte);
    RUN_TEST(test_trace_by_a_hex_byte_many_repeaters_share_still_uses_that_byte);
    RUN_TEST(test_old_signed_repeater_advert_is_a_replay_and_changes_nothing);
    RUN_TEST(test_repeater_advert_timestamp_only_moves_forward);
    RUN_TEST(test_repeater_listing_and_detail_come_from_the_repeater_table);
    RUN_TEST(test_meshcore_heard_find_by_from);
    RUN_TEST(test_meshcore_format_route_line_bounds);
    RUN_TEST(test_a_path_longer_than_the_hop_fields_does_not_reannounce_every_frame);
    RUN_TEST(test_an_unmeasured_direct_route_has_no_signal_to_announce);
    RUN_TEST(test_route_line_prints_only_the_requested_metrics);
    RUN_TEST(test_a_long_route_keeps_its_signal_line);
    RUN_TEST(test_advert_with_position_announces_real_hops);
    RUN_TEST(test_known_contact_advert_must_be_signed_and_newer);
    RUN_TEST(test_advert_signature_is_checked_on_the_service_tick_not_on_receive);
    RUN_TEST(test_unified_vecinos_formatting);
    RUN_TEST(test_meshcore_ping_formatting);
    RUN_TEST(test_route_line_formatting);
    RUN_TEST(test_handle_frame_carries_the_frequency_error);
    RUN_TEST(test_group_text_naming_a_contact_does_not_touch_its_metadata);
    RUN_TEST(test_meshtastic_node_in_meshcore_range_is_not_a_peer);
#endif
    RUN_TEST(test_raw_tunnel_hands_a_heard_frame_to_the_phone_in_the_app_format);
    RUN_TEST(test_raw_tunnel_cuts_a_long_frame_in_two_chunks);
    RUN_TEST(test_raw_tunnel_queues_nothing_when_off_absent_or_nearly_full);
    RUN_TEST(test_raw_tunnel_sends_the_phones_frame_only_while_enabled);
    RUN_TEST(test_raw_tunnel_joins_two_chunks_of_the_same_client_only);
    RUN_TEST(test_raw_tunnel_obeys_the_output_firewall);
    exit(UNITY_END());
}

void loop() {}
