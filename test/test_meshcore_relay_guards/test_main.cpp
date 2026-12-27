// Unit tests for the guards ported from ZephCore 1.18.3 / 1.19.0 that sit in front of the MeshCore relay and companion:
//  - src/mesh/MeshCoreTwinGuard: a damaged copy ("twin") of a flood already forwarded is not flooded again (5c4c2203),
//  - src/mesh/MeshCoreMacFailThrottle.h: a budget of failed datagrams per one-byte source hash (ad0c9abd),
//  - src/mesh/MeshCoreSmallOrder.h: small-order Ed25519 keys are refused (6a5470ab, 42aeae4c).
#include "mesh/MeshCoreMacFailThrottle.h"
#include "mesh/MeshCoreProtocol.h"
#include "mesh/MeshCoreSmallOrder.h"
#include "mesh/MeshCoreTwinGuard.h"

#include "Arduino.h"
#include "Ed25519.h"
#include "TestUtil.h"
#include <string.h>
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

static void fillPayload(uint8_t *p, size_t len, uint8_t seed)
{
    for (size_t i = 0; i < len; i++)
        p[i] = (uint8_t)(seed + i * 7);
}

// --- twin guard ---

// Only floods of the encrypted payload types: an ADVERT or an ACK is never judged, nor anything routed.
void test_twin_guard_covers_encrypted_flood_types_only()
{
    TEST_ASSERT_TRUE(MeshCoreTwinGuard::appliesTo(true, MC_PAYLOAD_TYPE_TXT_MSG, 40));
    TEST_ASSERT_TRUE(MeshCoreTwinGuard::appliesTo(true, MC_PAYLOAD_TYPE_GRP_TXT, 40));
    TEST_ASSERT_TRUE(MeshCoreTwinGuard::appliesTo(true, MC_PAYLOAD_TYPE_PATH, 40));
    TEST_ASSERT_FALSE(MeshCoreTwinGuard::appliesTo(true, MC_PAYLOAD_TYPE_ADVERT, 40));
    TEST_ASSERT_FALSE(MeshCoreTwinGuard::appliesTo(true, MC_PAYLOAD_TYPE_ACK, 4));
    TEST_ASSERT_FALSE(MeshCoreTwinGuard::appliesTo(false, MC_PAYLOAD_TYPE_TXT_MSG, 40));
    TEST_ASSERT_FALSE(MeshCoreTwinGuard::appliesTo(true, MC_PAYLOAD_TYPE_TXT_MSG, 0));
    TEST_ASSERT_FALSE(MeshCoreTwinGuard::appliesTo(true, MC_PAYLOAD_TYPE_TXT_MSG, MeshCoreTwinGuard::MAX_PAYLOAD + 1));
}

// A copy a few bits off a forwarded payload that was heard twice is a twin; one bit more than MAX_BITS is a new packet.
void test_damaged_copy_of_a_supported_forward_is_a_twin()
{
    MeshCoreTwinGuard g;
    uint8_t fwd[48];
    fillPayload(fwd, sizeof(fwd), 0x11);
    g.noteForward(MC_PAYLOAD_TYPE_GRP_TXT, fwd, sizeof(fwd), false, 1000); // support 1
    uint8_t twin[48];
    memcpy(twin, fwd, sizeof(twin));
    twin[47] ^= 0x03; // two bits off, in the last byte as LoRa lets through
    TEST_ASSERT_EQUAL_INT(0, g.twinBits(MC_PAYLOAD_TYPE_GRP_TXT, twin, sizeof(twin), 1100)); // heard only once so far

    g.noteReception(MC_PAYLOAD_TYPE_GRP_TXT, fwd, sizeof(fwd), false, 1200); // support 2
    TEST_ASSERT_EQUAL_INT(2, g.twinBits(MC_PAYLOAD_TYPE_GRP_TXT, twin, sizeof(twin), 1300));

    uint8_t far[48];
    memcpy(far, fwd, sizeof(far));
    far[0] ^= 0xFF;
    far[1] ^= 0xFF;
    far[2] ^= 0xFF;
    far[3] ^= 0x01; // 25 bits off
    TEST_ASSERT_EQUAL_INT(0, g.twinBits(MC_PAYLOAD_TYPE_GRP_TXT, far, sizeof(far), 1300));
    // An exact copy is a duplicate, for the dedup table, not a twin.
    TEST_ASSERT_EQUAL_INT(0, g.twinBits(MC_PAYLOAD_TYPE_GRP_TXT, fwd, sizeof(fwd), 1300));
}

// Copies that came back through us do not count as support, nor does a forward that already carried our hash.
void test_copies_through_us_give_no_support()
{
    MeshCoreTwinGuard g;
    uint8_t fwd[32];
    fillPayload(fwd, sizeof(fwd), 0x22);
    g.noteForward(MC_PAYLOAD_TYPE_TXT_MSG, fwd, sizeof(fwd), true, 1000); // support 0
    g.noteReception(MC_PAYLOAD_TYPE_TXT_MSG, fwd, sizeof(fwd), true, 1100);
    g.noteReception(MC_PAYLOAD_TYPE_TXT_MSG, fwd, sizeof(fwd), false, 1200); // support 1
    uint8_t twin[32];
    memcpy(twin, fwd, sizeof(twin));
    twin[31] ^= 0x01;
    TEST_ASSERT_EQUAL_INT(0, g.twinBits(MC_PAYLOAD_TYPE_TXT_MSG, twin, sizeof(twin), 1300));
    g.noteReception(MC_PAYLOAD_TYPE_TXT_MSG, fwd, sizeof(fwd), false, 1400); // support 2
    TEST_ASSERT_EQUAL_INT(1, g.twinBits(MC_PAYLOAD_TYPE_TXT_MSG, twin, sizeof(twin), 1500));
}

// A forward is remembered for 60 s, and only against payloads of its own type and length.
void test_twin_needs_same_type_length_and_a_live_slot()
{
    MeshCoreTwinGuard g;
    uint8_t fwd[32];
    fillPayload(fwd, sizeof(fwd), 0x33);
    g.noteForward(MC_PAYLOAD_TYPE_REQ, fwd, sizeof(fwd), false, 1000);
    g.noteReception(MC_PAYLOAD_TYPE_REQ, fwd, sizeof(fwd), false, 1001);
    uint8_t twin[32];
    memcpy(twin, fwd, sizeof(twin));
    twin[5] ^= 0x10;
    TEST_ASSERT_EQUAL_INT(1, g.twinBits(MC_PAYLOAD_TYPE_REQ, twin, sizeof(twin), 1000 + MeshCoreTwinGuard::WINDOW_MS - 1));
    TEST_ASSERT_EQUAL_INT(0, g.twinBits(MC_PAYLOAD_TYPE_REQ, twin, sizeof(twin), 1000 + MeshCoreTwinGuard::WINDOW_MS));
    TEST_ASSERT_EQUAL_INT(0, g.twinBits(MC_PAYLOAD_TYPE_RESPONSE, twin, sizeof(twin), 1500));
    TEST_ASSERT_EQUAL_INT(0, g.twinBits(MC_PAYLOAD_TYPE_REQ, twin, sizeof(twin) - 1, 1500));
}

// The memory is a ring: the seventeenth forward takes the oldest slot.
void test_twin_memory_is_a_ring_of_sixteen()
{
    MeshCoreTwinGuard g;
    uint8_t first[32];
    fillPayload(first, sizeof(first), 0x40);
    g.noteForward(MC_PAYLOAD_TYPE_GRP_TXT, first, sizeof(first), false, 1000);
    g.noteReception(MC_PAYLOAD_TYPE_GRP_TXT, first, sizeof(first), false, 1000);
    for (int n = 1; n <= MeshCoreTwinGuard::SLOTS; n++) {
        uint8_t other[32];
        fillPayload(other, sizeof(other), (uint8_t)(0x80 + n * 3));
        g.noteForward(MC_PAYLOAD_TYPE_TXT_MSG, other, sizeof(other), false, 1000);
    }
    uint8_t twin[32];
    memcpy(twin, first, sizeof(twin));
    twin[0] ^= 0x01;
    TEST_ASSERT_EQUAL_INT(0, g.twinBits(MC_PAYLOAD_TYPE_GRP_TXT, twin, sizeof(twin), 1100));
}

// --- failed datagrams per source hash ---

void test_source_hash_is_blocked_after_four_failures()
{
    MeshCoreMacFailThrottle t;
    const uint32_t start = 1000;
    for (int i = 0; i < 3; i++)
        t.fail(0x5A, start + i);
    TEST_ASSERT_FALSE(t.blocked(0x5A, start + 10));
    t.fail(0x5A, start + 20);
    TEST_ASSERT_TRUE(t.blocked(0x5A, start + 30));
    TEST_ASSERT_FALSE(t.blocked(0x5B, start + 30)); // other hashes keep their budget
    TEST_ASSERT_FALSE(t.blocked(0x5A, start + MeshCoreMacFailThrottle::WINDOW_MS));
}

// A spent budget lets one datagram through now and then. Regression guard: four forged frames silenced every contact with
// that source hash for the rest of the window.
void test_a_blocked_source_hash_is_tried_again_after_a_while()
{
    MeshCoreMacFailThrottle t;
    for (int i = 0; i < MeshCoreMacFailThrottle::BUDGET; i++)
        t.fail(0x5A, 1000);
    TEST_ASSERT_TRUE(t.blocked(0x5A, 1000 + MeshCoreMacFailThrottle::RETRY_MS - 1));
    TEST_ASSERT_FALSE(t.blocked(0x5A, 13000));
    t.fail(0x5A, 13000);
    TEST_ASSERT_TRUE(t.blocked(0x5A, 13001));
}

// Someone searching the 16-bit MAC gets the budget and one try per RETRY_MS, whatever the rate of the attempts.
void test_a_mac_search_gets_few_tries_per_window()
{
    MeshCoreMacFailThrottle t;
    uint32_t tries = 0;
    for (uint32_t now = 0; now < MeshCoreMacFailThrottle::WINDOW_MS; now += 100) {
        if (t.blocked(0x5A, now))
            continue;
        tries++;
        t.fail(0x5A, now);
    }
    TEST_ASSERT_GREATER_THAN_UINT32(MeshCoreMacFailThrottle::BUDGET, tries);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(
        MeshCoreMacFailThrottle::BUDGET + MeshCoreMacFailThrottle::WINDOW_MS / MeshCoreMacFailThrottle::RETRY_MS, tries);
}

// --- small-order keys ---

void test_small_order_keys_are_recognised_with_either_sign_bit()
{
    uint8_t key[32] = {};
    TEST_ASSERT_TRUE(meshCoreIsSmallOrderKey(key)); // 0
    key[0] = 1;
    TEST_ASSERT_TRUE(meshCoreIsSmallOrderKey(key)); // the identity
    key[31] = 0x80;
    TEST_ASSERT_TRUE(meshCoreIsSmallOrderKey(key)); // the same point, sign bit set
    static const uint8_t order8[32] = {0x26, 0xe8, 0x95, 0x8f, 0xc2, 0xb2, 0x27, 0xb0, 0x45, 0xc3, 0xf4,
                                       0x89, 0xf2, 0xef, 0x98, 0xf0, 0xd5, 0xdf, 0xac, 0x05, 0xd3, 0xc6,
                                       0x33, 0x39, 0xb1, 0x38, 0x02, 0x88, 0x6d, 0x53, 0xfc, 0x85};
    TEST_ASSERT_TRUE(meshCoreIsSmallOrderKey(order8));
}

// A key MeshCore really generates is never refused.
void test_genuine_keys_are_not_small_order()
{
    for (uint8_t n = 0; n < 8; n++) {
        uint8_t seed[32];
        for (size_t i = 0; i < sizeof(seed); i++)
            seed[i] = (uint8_t)(n * 31 + i);
        uint8_t pub[32];
        Ed25519::derivePublicKey(pub, seed);
        TEST_ASSERT_FALSE(meshCoreIsSmallOrderKey(pub));
    }
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_twin_guard_covers_encrypted_flood_types_only);
    RUN_TEST(test_damaged_copy_of_a_supported_forward_is_a_twin);
    RUN_TEST(test_copies_through_us_give_no_support);
    RUN_TEST(test_twin_needs_same_type_length_and_a_live_slot);
    RUN_TEST(test_twin_memory_is_a_ring_of_sixteen);
    RUN_TEST(test_source_hash_is_blocked_after_four_failures);
    RUN_TEST(test_a_blocked_source_hash_is_tried_again_after_a_while);
    RUN_TEST(test_a_mac_search_gets_few_tries_per_window);
    RUN_TEST(test_small_order_keys_are_recognised_with_either_sign_bit);
    RUN_TEST(test_genuine_keys_are_not_small_order);
    exit(UNITY_END());
}

void loop() {}
