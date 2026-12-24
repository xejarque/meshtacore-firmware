// SPDX-License-Identifier: AGPL-3.0-only
// Route memory of the MeshCore companion (ZephCore 1.19.0 RouteHold and TextRepeats) and its direct-message retry policy.

#include "Arduino.h"
#include "TestUtil.h"
#include "mesh/MeshCoreDmRetry.h"
#include "mesh/MeshCoreRouteHold.h"
#include <unity.h>

static const uint8_t kBob[6] = {1, 2, 3, 4, 5, 6};
static const uint8_t kAlice[6] = {9, 9, 9, 9, 9, 9};

void setUp(void) {}
void tearDown(void) {}

// The fingerprint names the route: the same hops give the same value, another hop or another hash size another one.
void test_route_fingerprint_tells_routes_apart(void)
{
    const uint8_t a[] = {0x11, 0x22};
    const uint8_t b[] = {0x11, 0x23};
    TEST_ASSERT_EQUAL_HEX32(meshCoreRouteFingerprint(a, 2, 16), meshCoreRouteFingerprint(a, 2, 16));
    TEST_ASSERT_NOT_EQUAL(meshCoreRouteFingerprint(a, 2, 16), meshCoreRouteFingerprint(b, 2, 16));
    TEST_ASSERT_NOT_EQUAL(meshCoreRouteFingerprint(a, 2, 16), meshCoreRouteFingerprint(a, 0x41, 16));
}

// A delivered route is held for its contact only, and only while it is the same route.
void test_delivered_route_is_held(void)
{
    MeshCoreRouteHold hold;
    TEST_ASSERT_FALSE(hold.holds(kBob, 7));
    hold.delivered(kBob, 7, 1000);
    TEST_ASSERT_TRUE(hold.holds(kBob, 7));
    TEST_ASSERT_FALSE(hold.holds(kBob, 8));
    TEST_ASSERT_FALSE(hold.holds(kAlice, 7));
}

// Two direct texts in a row without an ACK let the route go; one does not.
void test_two_misses_release_the_route(void)
{
    MeshCoreRouteHold hold;
    hold.delivered(kBob, 7, 1000);
    hold.missed(kBob, 7);
    TEST_ASSERT_TRUE(hold.holds(kBob, 7));
    hold.missed(kBob, 7);
    TEST_ASSERT_FALSE(hold.holds(kBob, 7));
}

// A delivery between misses starts the count again.
void test_delivery_resets_the_miss_count(void)
{
    MeshCoreRouteHold hold;
    hold.delivered(kBob, 7, 1000);
    hold.missed(kBob, 7);
    hold.delivered(kBob, 7, 2000);
    hold.missed(kBob, 7);
    TEST_ASSERT_TRUE(hold.holds(kBob, 7));
}

// A miss over another route says nothing about the held one.
void test_miss_over_another_route_is_ignored(void)
{
    MeshCoreRouteHold hold;
    hold.delivered(kBob, 7, 1000);
    hold.missed(kBob, 8);
    hold.missed(kBob, 8);
    TEST_ASSERT_TRUE(hold.holds(kBob, 7));
}

void test_release_lets_the_route_go(void)
{
    MeshCoreRouteHold hold;
    hold.delivered(kBob, 7, 1000);
    hold.release(kBob);
    TEST_ASSERT_FALSE(hold.holds(kBob, 7));
}

// A full table gives up the route proven longest ago.
void test_full_hold_table_drops_the_least_recently_proven(void)
{
    MeshCoreRouteHold hold;
    uint8_t key[6] = {};
    for (int i = 0; i < MeshCoreRouteHold::SLOTS; i++) {
        key[0] = (uint8_t)i;
        hold.delivered(key, 100 + i, 1000 + i);
    }
    hold.delivered(kBob, 7, 5000);
    key[0] = 0;
    TEST_ASSERT_FALSE(hold.holds(key, 100));
    key[0] = 1;
    TEST_ASSERT_TRUE(hold.holds(key, 101));
    TEST_ASSERT_TRUE(hold.holds(kBob, 7));
}

// Only the first repeat of a text counts: the ACK it triggers floods once per message.
void test_text_repeat_counts_once(void)
{
    MeshCoreTextRepeats repeats;
    using Copy = MeshCoreTextRepeats::Copy;
    TEST_ASSERT_TRUE(repeats.note(kBob, 100, "hi") == Copy::New);
    TEST_ASSERT_TRUE(repeats.note(kBob, 100, "hi") == Copy::FirstRepeat);
    TEST_ASSERT_TRUE(repeats.note(kBob, 100, "hi") == Copy::LaterRepeat);
    TEST_ASSERT_TRUE(repeats.note(kBob, 101, "hi") == Copy::New);
    TEST_ASSERT_TRUE(repeats.note(kAlice, 100, "hi") == Copy::New);
}

// Timestamps are whole seconds: two messages typed within one second are two messages, not a repeat.
void test_another_text_in_the_same_second_is_new(void)
{
    MeshCoreTextRepeats repeats;
    using Copy = MeshCoreTextRepeats::Copy;
    TEST_ASSERT_TRUE(repeats.note(kBob, 100, "yes") == Copy::New);
    TEST_ASSERT_TRUE(repeats.note(kBob, 100, "no") == Copy::New);
    TEST_ASSERT_TRUE(repeats.note(kBob, 100, "yes") == Copy::FirstRepeat);
}

// A text that could not be handed to the client is forgotten, so the sender's next attempt is delivered instead of being
// acknowledged as a repeat.
void test_an_undelivered_text_is_new_again(void)
{
    MeshCoreTextRepeats repeats;
    using Copy = MeshCoreTextRepeats::Copy;
    TEST_ASSERT_TRUE(repeats.note(kAlice, 100, "hi") == Copy::New);
    TEST_ASSERT_TRUE(repeats.note(kBob, 100, "yes") == Copy::New);
    repeats.forgetLast();
    TEST_ASSERT_TRUE(repeats.note(kBob, 100, "yes") == Copy::New);
    TEST_ASSERT_TRUE(repeats.note(kAlice, 100, "hi") == Copy::FirstRepeat);
}

// Every attempt but the last goes over a known route; with none, all flood.
void test_last_attempt_floods(void)
{
    TEST_ASSERT_TRUE(MeshCoreDmRetry::goesDirect(0, true));
    TEST_ASSERT_TRUE(MeshCoreDmRetry::goesDirect(1, true));
    TEST_ASSERT_FALSE(MeshCoreDmRetry::goesDirect(2, true));
    TEST_ASSERT_FALSE(MeshCoreDmRetry::goesDirect(0, false));
}

// ZephCore's waits: a flood 500 + 24 airtimes; a route 500 + (6 airtimes + 250) per hop and back, the hop count masked
// from the path_len byte.
void test_answer_waits_follow_zephcore(void)
{
    TEST_ASSERT_EQUAL_UINT32(500 + 24 * 300, MeshCoreDmRetry::floodTimeoutMs(300));
    TEST_ASSERT_EQUAL_UINT32(500 + (6 * 300 + 250) * 3, MeshCoreDmRetry::directTimeoutMs(300, 2));
    TEST_ASSERT_EQUAL_UINT32(500 + (6 * 300 + 250) * 3, MeshCoreDmRetry::directTimeoutMs(300, 0x42));
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_route_fingerprint_tells_routes_apart);
    RUN_TEST(test_delivered_route_is_held);
    RUN_TEST(test_two_misses_release_the_route);
    RUN_TEST(test_delivery_resets_the_miss_count);
    RUN_TEST(test_miss_over_another_route_is_ignored);
    RUN_TEST(test_release_lets_the_route_go);
    RUN_TEST(test_full_hold_table_drops_the_least_recently_proven);
    RUN_TEST(test_text_repeat_counts_once);
    RUN_TEST(test_another_text_in_the_same_second_is_new);
    RUN_TEST(test_an_undelivered_text_is_new_again);
    RUN_TEST(test_last_attempt_floods);
    RUN_TEST(test_answer_waits_follow_zephcore);
    exit(UNITY_END());
}

void loop() {}
