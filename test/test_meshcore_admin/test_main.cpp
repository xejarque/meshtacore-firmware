// Unit tests for src/mesh/MeshCoreAdmin.{h,cpp} and MeshCoreAdminFile.h - saved repeater/room passwords and the login
// + CLI exchange Nexus drives.
//
// Why it matters: a wrong login frame is silently ignored by the repeater, and a wrong PATH parsing means the command
// is never sent. Both look like an unreachable node from the operator's side. The file format also carries plaintext
// passwords across reboots, so a corrupt image must load nothing rather than half of itself.
//
// Regressions guarded: a login frame whose path_len/pubkey/HMAC/password layout differs from MeshCore's ANON_REQ; a
// login response read as a different payload type (PATH is 0x08, RESPONSE is the extra type 0x01); a CLI reply with
// the text type in the wrong bits; a command timeout that never retries (or retries forever); a persisted image that
// loses names, types or passwords; a target resolved by a prefix that matches more than one node; a resend that logs in
// again (its timestamp would then be older than the repeater's last, and it would be dropped as a replay); an ADMIN
// listing that shows a password; a save that rewrites the file when nothing changed.
#define MESHTASTIC_ENABLE_MESHCORE_SNIFFER 1
#define MESHTASTIC_ENABLE_MESHCORE_RELAY 0
#define MESHTASTIC_ENABLE_MESHCORE_COMPANION 1
#define MESHTASTIC_ENABLE_MESHCORE_ADMIN 1
#define MESHTASTIC_MESHCORE_PATH_COMMAND 0
#include "mesh/MeshCoreAdmin.cpp"
#include "mesh/MeshCoreCompanion.cpp"
#include "mesh/MeshCoreCompanionCodec.cpp"
#include "mesh/MeshCoreCompanionDelivery.cpp"
#include "mesh/MeshCoreCompanionMentions.cpp"
#include "mesh/MeshCoreCompanionNodes.cpp"
#include "mesh/MeshCoreCompanionReports.cpp"
#include "mesh/MeshCoreFirewall.cpp"
#include "mesh/MeshCoreRepeater.cpp"

#include "Arduino.h"
#include "TestUtil.h"
#include "TypeConversions.h"
#include "UptimeClock.h"
#include "gps/RTC.h"
#include "modules/NexusModule.h"
#include <ctime>
#include <unity.h>

static const uint8_t kSeedA[32] = {1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16,
                                   17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};
static const uint8_t kSeedB[32] = {32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17,
                                   16, 15, 14, 13, 12, 11, 10, 9,  8,  7,  6,  5,  4,  3,  2,  1};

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

    void enqueueReceivedMessage(meshtastic_MeshPacket *p) override { packetPool.release(p); }
};

class CaptureRadio : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }
    uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) override
    {
        (void)totalPacketLen;
        (void)received;
        return 100;
    }
    bool queueMeshCoreFrame(const uint8_t *bytes, size_t len) override
    {
        memcpy(frame, bytes, len);
        frameLen = len;
        return true;
    }

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    size_t frameLen = 0;
};

// Our identity (kSeedA) with one admin target (kSeedB), heard the way a verified ADVERT makes it heard. The admin path never
// needs a NodeDB row or a contact slot, only the full key, name and type.
struct AdminSetup {
    struct RegionReady {
        RegionReady() { initRegion(); }
    } regionReady;

    Router *previousRouter = router;
    CaptureRouter capture;
    CaptureRadio radio;
    uint8_t pubA[32] = {};
    uint8_t pubB[32] = {};
    AdminSetup(uint8_t type = MeshCoreNode::REPEATER, const char *name = "Repeater")
    {
        router = &capture;
        capture.setRadio(&radio);
        Ed25519::derivePublicKey(pubA, kSeedA);
        Ed25519::derivePublicKey(pubB, kSeedB);
        meshCoreCompanion.setIdentity(kSeedA, pubA);

        meshCoreAdmin.noteHeard(pubB, type, name);
    }
    ~AdminSetup()
    {
        meshCoreAdmin.abort();
        router = previousRouter;
    }
};

static void clearAdminState()
{
    uint8_t empty[MeshCoreAdminFile::IMAGE_MAX];
    const size_t len = MeshCoreAdminFile::encode(nullptr, 0, empty, sizeof(empty));
    meshCoreAdmin.importFile(empty, len);
    meshCoreAdmin.abort();
    meshCoreAdmin.forgetHeard();
    Time::setTestMillis(1000);
}

static char gReply[meshtastic::NEXUS_MAX_REPLY];

static MeshCoreAdmin::Outcome run(const char *args)
{
    memset(gReply, 0, sizeof(gReply));
    return meshCoreAdmin.handleCommand(args, gReply, sizeof(gReply));
}

static void hear(uint8_t first, uint8_t type, const char *name)
{
    uint8_t pub[32] = {};
    pub[0] = first;
    pub[1] = 0xFA;
    pub[31] = 0xFE;
    meshCoreAdmin.noteHeard(pub, type, name);
}

static void setTestEpoch()
{
    resetRTCStateForTests();
    struct timeval tv = {(time_t)(time(nullptr) + SEC_PER_DAY), 0}; // beyond BUILD_EPOCH on any host
    TEST_ASSERT_EQUAL_INT(RTCSetResultSuccess, perhapsSetRTC(RTCQualityFromNet, &tv));
}

static size_t makePathResponse(const uint8_t secret[32], uint8_t destHash, uint8_t srcHash, const uint8_t *extra, size_t extraLen,
                               uint8_t *out, size_t cap)
{
    uint8_t plain[2 + 96] = {};
    plain[0] = 0x00; // path_len: no hops
    plain[1] = 0x01; // extra type: RESPONSE
    TEST_ASSERT_TRUE(extraLen <= sizeof(plain) - 2);
    memcpy(&plain[2], extra, extraLen);
    return sealDatagram(secret, 0x08, destHash, srcHash, plain, 2 + extraLen, out, cap);
}

// The answer of a repeater that accepted the login: timestamp, OK, legacy byte, is-admin, permissions, random, firmware.
static size_t adminLoginResponse(const uint8_t secret[32], const AdminSetup &s, uint8_t *out, size_t cap, uint8_t isAdmin = 1,
                                 uint8_t permissions = 3, uint8_t code = 0)
{
    uint8_t extra[13] = {};
    extra[4] = code;
    extra[6] = isAdmin;
    extra[7] = permissions;
    return makePathResponse(secret, s.pubA[0], s.pubB[0], extra, sizeof(extra), out, cap);
}

// Decrypt an ANON_REQ the way MeshCore's onRecvPacket does: dest hash, sender pubkey, MAC, then AES blocks.
static bool openAnonLogin(const uint8_t *frame, size_t len, const uint8_t secret[32], uint8_t *plain, size_t *plainLen)
{
    MeshCoreRepeater::FrameInfo info;
    if (!MeshCoreRepeater::parse(frame, len, &info) || info.payload_type != 0x07 || info.payload_len < 1 + 32 + 2)
        return false;
    const uint8_t *payload = frame + info.header_len;
    const size_t cipherLen = info.payload_len - (1 + 32 + 2);
    if (cipherLen % 16 != 0 || cipherLen > MeshCoreCompanion::MAX_CIPHER_LEN)
        return false;

    uint8_t mac[2];
    SHA256 hmac;
    hmac.resetHMAC(secret, 32);
    hmac.update(&payload[35], cipherLen);
    hmac.finalizeHMAC(secret, 32, mac, sizeof(mac));
    if (memcmp(mac, &payload[33], 2) != 0)
        return false;

    *plainLen = aesDecrypt(secret, &payload[35], cipherLen, plain);
    return *plainLen != 0;
}

static void fillCredential(MeshCoreAdminFile::Credential &c, uint8_t first, uint8_t type, const char *name, const char *pass)
{
    memset(&c, 0, sizeof(c));
    c.pub[0] = first;
    c.pub[31] = (uint8_t)(first ^ 0xFF);
    c.type = type;
    snprintf(c.name, sizeof(c.name), "%s", name);
    c.passLen = strlen(pass);
    memcpy(c.pass, pass, c.passLen);
}

void setUp(void)
{
    initializeTestEnvironment();
    clearAdminState();
    setTestEpoch();
}

void tearDown(void)
{
    meshCoreAdmin.abort();
    Time::useRealClock();
    resetRTCStateForTests();
}

static void test_file_round_trip_keeps_key_name_type_and_password()
{
    MeshCoreAdminFile::Credential in[2];
    fillCredential(in[0], 0x34, MeshCoreNode::REPEATER, "RPT-1", "s3cret");
    fillCredential(in[1], 0x56, MeshCoreNode::ROOM, "ROOM-1", "guest");

    uint8_t image[MeshCoreAdminFile::IMAGE_MAX] = {};
    const size_t len = MeshCoreAdminFile::encode(in, 2, image, sizeof(image));
    TEST_ASSERT_EQUAL_UINT(5 + 2 * 82 + 4, len);

    MeshCoreAdminFile::Credential out[2];
    bool valid = false;
    TEST_ASSERT_EQUAL_UINT(2, MeshCoreAdminFile::decode(image, len, out, 2, &valid));
    TEST_ASSERT_TRUE(valid);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(in[0].pub, out[0].pub, 32);
    TEST_ASSERT_EQUAL_UINT8(MeshCoreNode::REPEATER, out[0].type);
    TEST_ASSERT_EQUAL_STRING("RPT-1", out[0].name);
    TEST_ASSERT_EQUAL_STRING("s3cret", out[0].pass);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(in[1].pub, out[1].pub, 32);
    TEST_ASSERT_EQUAL_UINT8(MeshCoreNode::ROOM, out[1].type);
    TEST_ASSERT_EQUAL_STRING("guest", out[1].pass);
}

static void test_empty_image_is_valid_and_clears_the_table()
{
    MeshCoreAdminFile::Credential one;
    fillCredential(one, 0x11, MeshCoreNode::REPEATER, "RPT", "pw");
    uint8_t image[MeshCoreAdminFile::IMAGE_MAX] = {};
    MeshCoreAdminFile::encode(&one, 1, image, sizeof(image));
    meshCoreAdmin.importFile(image, 5 + 82 + 4);
    TEST_ASSERT_EQUAL_UINT(1, meshCoreAdmin.credentialCount());

    uint8_t empty[MeshCoreAdminFile::IMAGE_MAX] = {};
    const size_t len = MeshCoreAdminFile::encode(nullptr, 0, empty, sizeof(empty));
    TEST_ASSERT_EQUAL_UINT(5 + 4, len);
    TEST_ASSERT_EQUAL_UINT(0, meshCoreAdmin.importFile(empty, len));
    TEST_ASSERT_EQUAL_UINT(0, meshCoreAdmin.credentialCount());

    bool valid = false;
    TEST_ASSERT_EQUAL_UINT(0, MeshCoreAdminFile::decode(empty, len, &one, 1, &valid));
    TEST_ASSERT_TRUE(valid);
}

static void test_corrupt_or_short_image_loads_nothing()
{
    MeshCoreAdminFile::Credential in;
    fillCredential(in, 0x22, MeshCoreNode::REPEATER, "RPT", "pw");
    uint8_t image[MeshCoreAdminFile::IMAGE_MAX] = {};
    const size_t len = MeshCoreAdminFile::encode(&in, 1, image, sizeof(image));

    uint8_t bad[MeshCoreAdminFile::IMAGE_MAX];
    memcpy(bad, image, len);
    bad[len - 1] ^= 0x01;

    MeshCoreAdminFile::Credential out;
    bool valid = true;
    TEST_ASSERT_EQUAL_UINT(0, MeshCoreAdminFile::decode(bad, len, &out, 1, &valid));
    TEST_ASSERT_FALSE(valid);

    valid = true;
    TEST_ASSERT_EQUAL_UINT(0, MeshCoreAdminFile::decode(image, len - 1, &out, 1, &valid));
    TEST_ASSERT_FALSE(valid);

    uint8_t wrongType[MeshCoreAdminFile::IMAGE_MAX];
    memcpy(wrongType, image, len);
    wrongType[5 + 32] = MeshCoreNode::CHAT;
    TEST_ASSERT_EQUAL_UINT(0, MeshCoreAdminFile::decode(wrongType, len, &out, 1, &valid));
    TEST_ASSERT_FALSE(valid);

    TEST_ASSERT_EQUAL_UINT(0, MeshCoreAdminFile::encode(&in, 1, image, MeshCoreAdminFile::IMAGE_MAX - 1));
}

static void test_password_set_by_name_prefix_and_verb_first()
{
    hear(0x34, MeshCoreNode::REPEATER, "RPT");

    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("RPT PASS s3cret"));
    TEST_ASSERT_EQUAL_UINT(1, meshCoreAdmin.credentialCount());
    TEST_ASSERT_NOT_NULL(strstr(gReply, "password set"));

    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("PASS 34fa other"));
    TEST_ASSERT_EQUAL_UINT(1, meshCoreAdmin.credentialCount());

    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("ffff PASS x"));
    TEST_ASSERT_EQUAL_UINT(1, meshCoreAdmin.credentialCount());
    TEST_ASSERT_NOT_NULL(strstr(gReply, "unknown"));
}

static void test_password_to_an_ambiguous_name_is_refused()
{
    hear(0x10, MeshCoreNode::REPEATER, "DUP");
    hear(0x20, MeshCoreNode::ROOM, "DUP");

    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("DUP PASS x"));
    TEST_ASSERT_EQUAL_UINT(0, meshCoreAdmin.credentialCount());
    TEST_ASSERT_NOT_NULL(strstr(gReply, "ambiguous"));
}

static void test_password_to_a_node_never_heard_points_at_admin_heard()
{
    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("Nobody PASS x"));
    TEST_ASSERT_EQUAL_UINT(0, meshCoreAdmin.credentialCount());
    TEST_ASSERT_NOT_NULL(strstr(gReply, "ADMIN HEARD"));
}

static void test_other_mesh_core_commands_are_left_to_the_caller()
{
    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::NOT_ADMIN, run("NODE 34fa"));
    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::NOT_ADMIN, run("INFO"));
    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::NOT_ADMIN, run(""));
}

static void test_the_same_password_again_asks_for_no_save()
{
    hear(0x34, MeshCoreNode::REPEATER, "RPT");
    TEST_ASSERT_FALSE(meshCoreAdmin.needsSave());

    run("RPT PASS s3cret");
    TEST_ASSERT_TRUE(meshCoreAdmin.needsSave());

    uint8_t image[MeshCoreAdminFile::IMAGE_MAX];
    uint32_t revision = 0;
    TEST_ASSERT_GREATER_THAN(0, meshCoreAdmin.exportFile(image, sizeof(image), &revision));
    meshCoreAdmin.markSaved(revision);
    TEST_ASSERT_FALSE(meshCoreAdmin.needsSave());

    run("RPT PASS s3cret");
    TEST_ASSERT_FALSE(meshCoreAdmin.needsSave());
    run("RPT PASS other");
    TEST_ASSERT_TRUE(meshCoreAdmin.needsSave());
}

static void test_a_change_made_while_saving_stays_pending()
{
    hear(0x34, MeshCoreNode::REPEATER, "RPT");
    run("RPT PASS one");

    uint8_t image[MeshCoreAdminFile::IMAGE_MAX];
    uint32_t revision = 0;
    meshCoreAdmin.exportFile(image, sizeof(image), &revision);
    run("RPT PASS two"); // lands after the export, before the write is done
    meshCoreAdmin.markSaved(revision);
    TEST_ASSERT_TRUE(meshCoreAdmin.needsSave());
}

static void test_admin_lists_saved_nodes_and_never_a_password()
{
    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("ADMIN"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "no passwords saved"));

    hear(0x11, MeshCoreNode::REPEATER, "RPT-Nord");
    hear(0x22, MeshCoreNode::ROOM, "Sala-BCN");
    hear(0x33, MeshCoreNode::REPEATER, "RPT-Sud");
    run("RPT-Nord PASS s3cret1");
    run("Sala-BCN PASS s3cret2");
    run("RPT-Sud PASS s3cret3");

    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("ADMIN"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "3/8"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "RPT-Nord rpt 11fa00"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "Sala-BCN room 22fa00"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "RPT-Sud rpt 33fa00"));
    TEST_ASSERT_NULL(strstr(gReply, "s3cret"));

    MeshCoreAdmin::Credential c;
    TEST_ASSERT_TRUE(meshCoreAdmin.credentialAt(0, &c));
    TEST_ASSERT_EQUAL_UINT8(0, c.passLen);
    TEST_ASSERT_FALSE(meshCoreAdmin.credentialAt(3, &c));
}

static void test_admin_del_frees_a_slot_and_keeps_the_order()
{
    hear(0x11, MeshCoreNode::REPEATER, "A");
    hear(0x22, MeshCoreNode::REPEATER, "B");
    hear(0x33, MeshCoreNode::REPEATER, "C");
    run("A PASS pa");
    run("B PASS pb");
    run("C PASS pc");

    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("ADMIN DEL B"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "removed"));
    TEST_ASSERT_EQUAL_UINT(2, meshCoreAdmin.credentialCount());
    MeshCoreAdmin::Credential c;
    TEST_ASSERT_TRUE(meshCoreAdmin.credentialAt(0, &c));
    TEST_ASSERT_EQUAL_STRING("A", c.name);
    TEST_ASSERT_TRUE(meshCoreAdmin.credentialAt(1, &c));
    TEST_ASSERT_EQUAL_STRING("C", c.name);

    run("ADMIN DEL B");
    TEST_ASSERT_NOT_NULL(strstr(gReply, "no password"));
    run("ADMIN DEL Nobody");
    TEST_ASSERT_NOT_NULL(strstr(gReply, "unknown"));
}

static void test_a_full_credential_table_refuses_a_ninth_node()
{
    for (uint8_t i = 0; i < MeshCoreAdmin::MAX_CREDENTIALS; i++) {
        char name[8];
        snprintf(name, sizeof(name), "N%u", (unsigned)i);
        hear(0x40 + i, MeshCoreNode::REPEATER, name);
        char command[24];
        snprintf(command, sizeof(command), "%s PASS pw", name);
        run(command);
    }
    TEST_ASSERT_EQUAL_UINT(MeshCoreAdmin::MAX_CREDENTIALS, meshCoreAdmin.credentialCount());

    hear(0x80, MeshCoreNode::REPEATER, "ONE-TOO-MANY");
    run("ONE-TOO-MANY PASS pw");
    TEST_ASSERT_NOT_NULL(strstr(gReply, "table full"));
    TEST_ASSERT_EQUAL_UINT(MeshCoreAdmin::MAX_CREDENTIALS, meshCoreAdmin.credentialCount());

    run("N3 PASS changed"); // a node that already has a slot is still updated
    TEST_ASSERT_NOT_NULL(strstr(gReply, "password set"));
}

static void test_admin_heard_lists_nodes_and_marks_those_with_a_password()
{
    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("ADMIN HEARD"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "none yet"));

    hear(0x11, MeshCoreNode::REPEATER, "RPT-Nord");
    hear(0x22, MeshCoreNode::ROOM, "Sala-BCN");
    run("Sala-BCN PASS pw");

    run("ADMIN HEARD");
    TEST_ASSERT_NOT_NULL(strstr(gReply, "HEARD 2"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "RPT-Nord rpt 11fa00"));
    TEST_ASSERT_NULL(strstr(gReply, "RPT-Nord rpt 11fa00 +"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "Sala-BCN room 22fa00 +"));
}

static void test_a_long_heard_list_says_how_many_it_left_out_and_keeps_the_newest()
{
    for (uint8_t i = 0; i < MeshCoreAdmin::MAX_HEARD; i++) {
        char name[16];
        snprintf(name, sizeof(name), "Rpt-%02u", (unsigned)i); // a listing keeps 10 characters of a name
        hear(0x70 + i, MeshCoreNode::REPEATER, name);
    }

    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("ADMIN HEARD"));
    TEST_ASSERT_LESS_THAN(meshtastic::NEXUS_MAX_REPLY, strlen(gReply));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "HEARD 12"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "Rpt-11 rpt")); // the newest comes first
    TEST_ASSERT_NULL(strstr(gReply, "Rpt-00 rpt"));     // the oldest is the one left out
    TEST_ASSERT_NOT_NULL(strstr(gReply, "more"));
}

static void test_the_heard_ring_gives_way_to_the_least_recent_advert()
{
    for (uint8_t i = 0; i < MeshCoreAdmin::MAX_HEARD; i++) {
        char name[8];
        snprintf(name, sizeof(name), "H%u", (unsigned)i);
        hear(0x50 + i, MeshCoreNode::REPEATER, name);
    }
    hear(0x50, MeshCoreNode::REPEATER, "H0"); // heard again: no longer the oldest
    hear(0xA0, MeshCoreNode::REPEATER, "NEWCOMER");

    run("H0 PASS pw");
    TEST_ASSERT_NOT_NULL(strstr(gReply, "password set"));
    run("NEWCOMER PASS pw");
    TEST_ASSERT_NOT_NULL(strstr(gReply, "password set"));
    run("H1 PASS pw"); // the least recent one was taken
    TEST_ASSERT_NOT_NULL(strstr(gReply, "unknown"));
}

static void test_a_saved_node_stays_usable_after_it_leaves_the_heard_ring()
{
    hear(0x11, MeshCoreNode::REPEATER, "KEEPER");
    run("KEEPER PASS pw");
    for (uint8_t i = 0; i < MeshCoreAdmin::MAX_HEARD; i++) {
        char name[8];
        snprintf(name, sizeof(name), "X%u", (unsigned)i);
        hear(0x60 + i, MeshCoreNode::REPEATER, name);
    }
    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("KEEPER PASS newer"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "password set"));
}

static void test_a_saved_name_follows_what_the_node_advertises()
{
    hear(0x11, MeshCoreNode::REPEATER, "OLD-NAME");
    run("OLD-NAME PASS pw");
    hear(0x11, MeshCoreNode::REPEATER, "NEW-NAME");

    MeshCoreAdmin::Credential c;
    TEST_ASSERT_TRUE(meshCoreAdmin.credentialAt(0, &c));
    TEST_ASSERT_EQUAL_STRING("NEW-NAME", c.name);
}

static void test_repeater_login_and_cli_round_trip()
{
    AdminSetup s(MeshCoreNode::REPEATER, "RPT-LOGIN");
    uint8_t secret[32];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedA, s.pubB, secret));

    run("RPT-LOGIN PASS s3cret");
    s.radio.frameLen = 0;
    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWER_LATER, run("RPT-LOGIN CMD tx 22"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "login sent"));
    TEST_ASSERT_EQUAL(MeshCoreAdmin::LOGIN_SENT, meshCoreAdmin.phase());
    TEST_ASSERT_GREATER_THAN(0, s.radio.frameLen);

    MeshCoreRepeater::FrameInfo loginInfo;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(s.radio.frame, s.radio.frameLen, &loginInfo));
    TEST_ASSERT_EQUAL_HEX8(MC_PAYLOAD_TYPE_ANON_REQ, loginInfo.payload_type);
    TEST_ASSERT_EQUAL_HEX8(MC_ROUTE_FLOOD, loginInfo.route_type);
    TEST_ASSERT_EQUAL_HEX8(s.pubB[0], s.radio.frame[loginInfo.header_len]);

    uint8_t plain[32] = {};
    size_t plainLen = 0;
    TEST_ASSERT_TRUE(openAnonLogin(s.radio.frame, s.radio.frameLen, secret, plain, &plainLen));
    TEST_ASSERT_TRUE(plainLen >= 4 + strlen("s3cret"));
    TEST_ASSERT_EQUAL_STRING("s3cret", (const char *)&plain[4]);
    const uint32_t loginTimestamp = readLe32(plain);

    uint8_t response[128];
    const size_t responseLen = adminLoginResponse(secret, s, response, sizeof(response));
    MeshCoreRepeater::FrameInfo responseInfo;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(response, responseLen, &responseInfo));
    TEST_ASSERT_TRUE(meshCoreAdmin.onPathResponse(response, responseLen, responseInfo));
    TEST_ASSERT_EQUAL(MeshCoreAdmin::COMMAND_SENT, meshCoreAdmin.phase());

    char text[MeshCoreCompanion::MAX_TEXT_LEN + 1];
    uint32_t timestamp = 0;
    uint8_t flags = 0;
    MeshCoreRepeater::FrameInfo cmdInfo;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(s.radio.frame, s.radio.frameLen, &cmdInfo));
    TEST_ASSERT_TRUE(MeshCoreCompanion::decodeDirectTextType(secret, 1, s.radio.frame, s.radio.frameLen, cmdInfo, text,
                                                             sizeof(text), &timestamp, &flags));
    TEST_ASSERT_EQUAL_STRING("tx 22", text);
    TEST_ASSERT_EQUAL_HEX8(MeshCoreCompanion::TXT_FLAGS_CLI, flags & 0xFC);
    TEST_ASSERT_GREATER_THAN_UINT32(loginTimestamp, timestamp); // a command older than the login would be a replay

    uint8_t cli[128];
    const size_t cliLen = MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], 99, MeshCoreCompanion::TXT_FLAGS_CLI,
                                                              "ok", cli, sizeof(cli));
    MeshCoreRepeater::FrameInfo cliInfo;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(cli, cliLen, &cliInfo));
    TEST_ASSERT_TRUE(meshCoreAdmin.onCliText(cli, cliLen, cliInfo));
    char event[MeshCoreAdmin::EVENT_MAX] = {};
    TEST_ASSERT_TRUE(meshCoreAdmin.pollEvent(event, sizeof(event)));
    TEST_ASSERT_EQUAL_STRING("RPT-LOGIN: ok", event);
    TEST_ASSERT_EQUAL(MeshCoreAdmin::IDLE, meshCoreAdmin.phase());
    TEST_ASSERT_FALSE(meshCoreAdmin.pollEvent(event, sizeof(event)));
}

static void test_a_live_session_sends_the_command_without_a_new_login()
{
    AdminSetup s(MeshCoreNode::REPEATER, "RPT-CACHED");
    uint8_t secret[32];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedA, s.pubB, secret));
    run("RPT-CACHED PASS pw");
    run("RPT-CACHED CMD one");

    uint8_t response[128];
    MeshCoreRepeater::FrameInfo info;
    size_t responseLen = adminLoginResponse(secret, s, response, sizeof(response));
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(response, responseLen, &info));
    TEST_ASSERT_TRUE(meshCoreAdmin.onPathResponse(response, responseLen, info));

    uint8_t cli[128];
    const size_t cliLen = MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], 99, MeshCoreCompanion::TXT_FLAGS_CLI,
                                                              "done", cli, sizeof(cli));
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(cli, cliLen, &info));
    TEST_ASSERT_TRUE(meshCoreAdmin.onCliText(cli, cliLen, info));
    char event[MeshCoreAdmin::EVENT_MAX] = {};
    TEST_ASSERT_TRUE(meshCoreAdmin.pollEvent(event, sizeof(event)));

    s.radio.frameLen = 0;
    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWER_LATER, run("RPT-CACHED CMD two"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "command sent"));
    TEST_ASSERT_EQUAL(MeshCoreAdmin::COMMAND_SENT, meshCoreAdmin.phase());
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(s.radio.frame, s.radio.frameLen, &info));
    TEST_ASSERT_EQUAL_HEX8(MC_PAYLOAD_TYPE_TXT_MSG, info.payload_type); // a command, not a login
}

static void test_a_session_lapses_after_its_time_to_live()
{
    AdminSetup s(MeshCoreNode::REPEATER, "RPT-LAPSE");
    uint8_t secret[32];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedA, s.pubB, secret));
    run("RPT-LAPSE PASS pw");
    run("RPT-LAPSE CMD one");

    uint8_t response[128];
    MeshCoreRepeater::FrameInfo info;
    const size_t responseLen = adminLoginResponse(secret, s, response, sizeof(response));
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(response, responseLen, &info));
    TEST_ASSERT_TRUE(meshCoreAdmin.onPathResponse(response, responseLen, info));
    uint8_t cli[128];
    const size_t cliLen = MeshCoreCompanion::encodeDirectText(secret, s.pubA[0], s.pubB[0], 99, MeshCoreCompanion::TXT_FLAGS_CLI,
                                                              "done", cli, sizeof(cli));
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(cli, cliLen, &info));
    TEST_ASSERT_TRUE(meshCoreAdmin.onCliText(cli, cliLen, info));
    char event[MeshCoreAdmin::EVENT_MAX] = {};
    TEST_ASSERT_TRUE(meshCoreAdmin.pollEvent(event, sizeof(event)));

    Time::advanceTestMillis(MeshCoreAdmin::SESSION_TTL_MS + 1);
    run("RPT-LAPSE CMD two");
    TEST_ASSERT_NOT_NULL(strstr(gReply, "login sent"));
}

static void test_room_login_carries_sync_since()
{
    AdminSetup s(MeshCoreNode::ROOM, "ROOM-LOGIN");
    run("ROOM-LOGIN PASS pw");
    run("ROOM-LOGIN CMD status");

    uint8_t secret[32], plain[32];
    size_t plainLen = 0;
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedA, s.pubB, secret));
    TEST_ASSERT_TRUE(openAnonLogin(s.radio.frame, s.radio.frameLen, secret, plain, &plainLen));
    TEST_ASSERT_TRUE(plainLen >= 8 + 2);
    for (size_t i = 4; i < 8; i++)
        TEST_ASSERT_EQUAL_HEX8(0xFF, plain[i]);
    TEST_ASSERT_EQUAL_STRING("pw", (const char *)&plain[8]);
}

static void test_non_admin_login_reports_and_sends_no_command()
{
    AdminSetup s(MeshCoreNode::REPEATER, "RPT-NOADMIN");
    uint8_t secret[32];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedA, s.pubB, secret));
    run("RPT-NOADMIN PASS pw");
    run("RPT-NOADMIN CMD info");
    const size_t loginFrameLen = s.radio.frameLen;

    uint8_t response[128];
    const size_t responseLen = adminLoginResponse(secret, s, response, sizeof(response), 0, 0);
    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(response, responseLen, &info));
    TEST_ASSERT_TRUE(meshCoreAdmin.onPathResponse(response, responseLen, info));
    TEST_ASSERT_EQUAL(MeshCoreAdmin::IDLE, meshCoreAdmin.phase());
    TEST_ASSERT_EQUAL(loginFrameLen, s.radio.frameLen);

    char event[MeshCoreAdmin::EVENT_MAX] = {};
    TEST_ASSERT_TRUE(meshCoreAdmin.pollEvent(event, sizeof(event)));
    TEST_ASSERT_NOT_NULL(strstr(event, "not admin"));

    run("RPT-NOADMIN CMD again"); // the lasting session says so without asking the repeater again
    TEST_ASSERT_NOT_NULL(strstr(gReply, "not admin"));
}

static void test_a_refused_login_reports_its_code()
{
    AdminSetup s(MeshCoreNode::REPEATER, "RPT-REFUSED");
    uint8_t secret[32];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedA, s.pubB, secret));
    run("RPT-REFUSED PASS pw");
    run("RPT-REFUSED CMD info");

    uint8_t response[128];
    const size_t responseLen = adminLoginResponse(secret, s, response, sizeof(response), 1, 3, 7);
    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(response, responseLen, &info));
    TEST_ASSERT_TRUE(meshCoreAdmin.onPathResponse(response, responseLen, info));

    char event[MeshCoreAdmin::EVENT_MAX] = {};
    TEST_ASSERT_TRUE(meshCoreAdmin.pollEvent(event, sizeof(event)));
    TEST_ASSERT_NOT_NULL(strstr(event, "refused (code 7)"));
}

static void test_oversized_login_response_is_rejected()
{
    AdminSetup s(MeshCoreNode::REPEATER, "RPT-BIGRESP");
    uint8_t secret[32];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedA, s.pubB, secret));
    run("RPT-BIGRESP PASS pw");
    run("RPT-BIGRESP CMD info");
    TEST_ASSERT_EQUAL(MeshCoreAdmin::LOGIN_SENT, meshCoreAdmin.phase());

    uint8_t extra[64] = {};
    extra[6] = 1;
    extra[7] = 3;
    uint8_t response[128];
    const size_t responseLen = makePathResponse(secret, s.pubA[0], s.pubB[0], extra, sizeof(extra), response, sizeof(response));
    MeshCoreRepeater::FrameInfo info;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(response, responseLen, &info));
    TEST_ASSERT_FALSE(meshCoreAdmin.onPathResponse(response, responseLen, info));
    TEST_ASSERT_EQUAL(MeshCoreAdmin::LOGIN_SENT, meshCoreAdmin.phase());

    char event[MeshCoreAdmin::EVENT_MAX] = {};
    TEST_ASSERT_FALSE(meshCoreAdmin.pollEvent(event, sizeof(event)));
}

static void test_login_timeout_reports_once()
{
    AdminSetup s(MeshCoreNode::REPEATER, "RPT-TIMEOUT");
    run("RPT-TIMEOUT PASS pw");
    run("RPT-TIMEOUT CMD info");

    Time::advanceTestMillis(MeshCoreAdmin::LOGIN_TIMEOUT_MS + 1);
    meshCoreAdmin.service();
    char event[MeshCoreAdmin::EVENT_MAX] = {};
    TEST_ASSERT_TRUE(meshCoreAdmin.pollEvent(event, sizeof(event)));
    TEST_ASSERT_NOT_NULL(strstr(event, "no login response"));
    TEST_ASSERT_EQUAL(MeshCoreAdmin::IDLE, meshCoreAdmin.phase());
    TEST_ASSERT_FALSE(meshCoreAdmin.pollEvent(event, sizeof(event)));
}

static void test_command_timeout_resends_once_with_the_same_timestamp_and_no_new_login()
{
    AdminSetup s(MeshCoreNode::REPEATER, "RPT-RETRY");
    uint8_t secret[32];
    TEST_ASSERT_TRUE(MeshCoreCompanion::sharedSecret(kSeedA, s.pubB, secret));
    run("RPT-RETRY PASS pw");
    run("RPT-RETRY CMD info");

    uint8_t response[128];
    MeshCoreRepeater::FrameInfo info;
    const size_t responseLen = adminLoginResponse(secret, s, response, sizeof(response));
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(response, responseLen, &info));
    TEST_ASSERT_TRUE(meshCoreAdmin.onPathResponse(response, responseLen, info));
    TEST_ASSERT_EQUAL(MeshCoreAdmin::COMMAND_SENT, meshCoreAdmin.phase());

    char text[MeshCoreCompanion::MAX_TEXT_LEN + 1];
    uint32_t firstTimestamp = 0, resentTimestamp = 0;
    uint8_t firstFlags = 0, resentFlags = 0;
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(s.radio.frame, s.radio.frameLen, &info));
    TEST_ASSERT_TRUE(MeshCoreCompanion::decodeDirectTextType(secret, 1, s.radio.frame, s.radio.frameLen, info, text, sizeof(text),
                                                             &firstTimestamp, &firstFlags));

    Time::advanceTestMillis(MeshCoreAdmin::COMMAND_TIMEOUT_MS + 1);
    meshCoreAdmin.service();
    TEST_ASSERT_EQUAL(MeshCoreAdmin::COMMAND_SENT, meshCoreAdmin.phase());
    TEST_ASSERT_TRUE(MeshCoreRepeater::parse(s.radio.frame, s.radio.frameLen, &info));
    TEST_ASSERT_EQUAL_HEX8(MC_PAYLOAD_TYPE_TXT_MSG, info.payload_type); // the command again, not a login
    TEST_ASSERT_TRUE(MeshCoreCompanion::decodeDirectTextType(secret, 1, s.radio.frame, s.radio.frameLen, info, text, sizeof(text),
                                                             &resentTimestamp, &resentFlags));
    TEST_ASSERT_EQUAL_UINT32(firstTimestamp, resentTimestamp); // so the repeater can tell it is the same command
    TEST_ASSERT_EQUAL_UINT8((firstFlags & 3) + 1, resentFlags & 3);
    TEST_ASSERT_EQUAL_STRING("info", text);

    Time::advanceTestMillis(MeshCoreAdmin::COMMAND_TIMEOUT_MS + 1);
    meshCoreAdmin.service();
    TEST_ASSERT_EQUAL(MeshCoreAdmin::IDLE, meshCoreAdmin.phase());
    char event[MeshCoreAdmin::EVENT_MAX] = {};
    TEST_ASSERT_TRUE(meshCoreAdmin.pollEvent(event, sizeof(event)));
    TEST_ASSERT_NOT_NULL(strstr(event, "no command reply"));
    TEST_ASSERT_NOT_NULL(strstr(event, "may have run"));

    // The repeater may have forgotten us: the next command logs in instead of trusting the old session.
    run("RPT-RETRY CMD info");
    TEST_ASSERT_NOT_NULL(strstr(gReply, "login sent"));
}

static void test_a_command_that_is_too_long_or_empty_is_refused()
{
    AdminSetup s(MeshCoreNode::REPEATER, "RPT-LONG");
    run("RPT-LONG PASS pw");

    char tooLong[MeshCoreAdmin::CMD_MAX + 32] = "RPT-LONG CMD ";
    memset(tooLong + strlen(tooLong), 'x', MeshCoreAdmin::CMD_MAX + 1);
    tooLong[strlen("RPT-LONG CMD ") + MeshCoreAdmin::CMD_MAX + 1] = '\0';
    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run(tooLong));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "too long"));

    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("RPT-LONG CMD"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "command required"));
    TEST_ASSERT_EQUAL(MeshCoreAdmin::IDLE, meshCoreAdmin.phase());
}

static void test_a_command_without_a_password_or_a_clock_is_refused()
{
    AdminSetup s(MeshCoreNode::REPEATER, "RPT-NOPW");
    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("RPT-NOPW CMD info"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "use PASS first"));

    run("RPT-NOPW PASS pw");
    resetRTCStateForTests();
    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("RPT-NOPW CMD info"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "no valid clock"));
}

static void test_a_second_command_waits_for_the_first()
{
    AdminSetup s(MeshCoreNode::REPEATER, "RPT-BUSY");
    run("RPT-BUSY PASS pw");
    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWER_LATER, run("RPT-BUSY CMD one"));
    TEST_ASSERT_EQUAL(MeshCoreAdmin::Outcome::ANSWERED, run("RPT-BUSY CMD two"));
    TEST_ASSERT_NOT_NULL(strstr(gReply, "in progress"));
    run("RPT-BUSY PASS other"); // changing a password mid-operation would split the exchange
    TEST_ASSERT_NOT_NULL(strstr(gReply, "in progress"));
}

static void test_changing_identity_drops_the_operation_but_keeps_the_passwords()
{
    AdminSetup s(MeshCoreNode::REPEATER, "RPT-ID");
    run("RPT-ID PASS pw");
    run("RPT-ID CMD info");
    TEST_ASSERT_EQUAL(MeshCoreAdmin::LOGIN_SENT, meshCoreAdmin.phase());

    uint8_t pub[32];
    Ed25519::derivePublicKey(pub, kSeedB);
    meshCoreCompanion.setIdentity(kSeedB, pub);
    TEST_ASSERT_EQUAL(MeshCoreAdmin::IDLE, meshCoreAdmin.phase());
    TEST_ASSERT_EQUAL_UINT(1, meshCoreAdmin.credentialCount());
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_file_round_trip_keeps_key_name_type_and_password);
    RUN_TEST(test_empty_image_is_valid_and_clears_the_table);
    RUN_TEST(test_corrupt_or_short_image_loads_nothing);
    RUN_TEST(test_password_set_by_name_prefix_and_verb_first);
    RUN_TEST(test_password_to_an_ambiguous_name_is_refused);
    RUN_TEST(test_password_to_a_node_never_heard_points_at_admin_heard);
    RUN_TEST(test_other_mesh_core_commands_are_left_to_the_caller);
    RUN_TEST(test_the_same_password_again_asks_for_no_save);
    RUN_TEST(test_a_change_made_while_saving_stays_pending);
    RUN_TEST(test_admin_lists_saved_nodes_and_never_a_password);
    RUN_TEST(test_admin_del_frees_a_slot_and_keeps_the_order);
    RUN_TEST(test_a_full_credential_table_refuses_a_ninth_node);
    RUN_TEST(test_admin_heard_lists_nodes_and_marks_those_with_a_password);
    RUN_TEST(test_a_long_heard_list_says_how_many_it_left_out_and_keeps_the_newest);
    RUN_TEST(test_the_heard_ring_gives_way_to_the_least_recent_advert);
    RUN_TEST(test_a_saved_node_stays_usable_after_it_leaves_the_heard_ring);
    RUN_TEST(test_a_saved_name_follows_what_the_node_advertises);
    RUN_TEST(test_repeater_login_and_cli_round_trip);
    RUN_TEST(test_a_live_session_sends_the_command_without_a_new_login);
    RUN_TEST(test_a_session_lapses_after_its_time_to_live);
    RUN_TEST(test_room_login_carries_sync_since);
    RUN_TEST(test_non_admin_login_reports_and_sends_no_command);
    RUN_TEST(test_a_refused_login_reports_its_code);
    RUN_TEST(test_oversized_login_response_is_rejected);
    RUN_TEST(test_login_timeout_reports_once);
    RUN_TEST(test_command_timeout_resends_once_with_the_same_timestamp_and_no_new_login);
    RUN_TEST(test_a_command_that_is_too_long_or_empty_is_refused);
    RUN_TEST(test_a_command_without_a_password_or_a_clock_is_refused);
    RUN_TEST(test_a_second_command_waits_for_the_first);
    RUN_TEST(test_changing_identity_drops_the_operation_but_keeps_the_passwords);
    exit(UNITY_END());
}

void loop() {}
