// Unit tests for the MeshCore relay's channel access, ported from ZephCore 1.18.3 / 1.19.0:
//  - src/mesh/MeshCoreLbtBackoff.h: the slot and the slot window (ZephCore mesh/LbtBackoff.h, LLD 02 §18-§21),
//  - src/mesh/MeshCoreContentionTracker: copies heard per forward (ZephCore ContentionTracker, 74a7e87e decay fix),
//  - src/mesh/MeshCoreChannelAccess: the global hold, the re-dating from the end of a reception, cad.ceiling and the
//    listen-before-talk counters (ZephCore Dispatcher::checkSend / onLbtRefused).
// All three are plain logic with no radio, so every case drives them with explicit clock values.
#include "mesh/MeshCoreChannelAccess.h"
#include "mesh/MeshCoreContentionTracker.h"
#include "mesh/MeshCoreLbtBackoff.h"

#include "Arduino.h"
#include "TestUtil.h"
#include <string.h>
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

// --- the slot and its window ---

// One slot is a 4-symbol CAD plus 3 ms of turnaround: 12 ms at SF7 / 62.5 kHz, as ZephCore's notes give it.
void test_slot_is_a_cad_plus_the_turnaround()
{
    TEST_ASSERT_EQUAL_UINT32(12, MeshCoreLbtBackoff::slotMs(4, 7, 62500));
    // SF12 / 125 kHz: 4 x 32.768 ms + 3 ms = 134.072 ms, rounded up.
    TEST_ASSERT_EQUAL_UINT32(135, MeshCoreLbtBackoff::slotMs(4, 12, 125000));
}

void test_slot_is_unknown_for_an_impossible_modem()
{
    TEST_ASSERT_EQUAL_UINT32(0, MeshCoreLbtBackoff::slotMs(4, 7, 0));
    TEST_ASSERT_EQUAL_UINT32(0, MeshCoreLbtBackoff::slotMs(4, 4, 125000));
    TEST_ASSERT_EQUAL_UINT32(0, MeshCoreLbtBackoff::slotMs(4, 13, 125000));
}

// The window is 2 x est + 2 slots, never under 10 (also before the estimate is known) nor over 64.
void test_window_follows_the_contention_estimate_within_its_bounds()
{
    TEST_ASSERT_EQUAL_UINT32(10, MeshCoreLbtBackoff::windowSlots(-1.0f));
    TEST_ASSERT_EQUAL_UINT32(10, MeshCoreLbtBackoff::windowSlots(0.0f));
    TEST_ASSERT_EQUAL_UINT32(10, MeshCoreLbtBackoff::windowSlots(3.9f));
    TEST_ASSERT_EQUAL_UINT32(12, MeshCoreLbtBackoff::windowSlots(5.0f));
    TEST_ASSERT_EQUAL_UINT32(62, MeshCoreLbtBackoff::windowSlots(30.0f));
    TEST_ASSERT_EQUAL_UINT32(64, MeshCoreLbtBackoff::windowSlots(31.5f));
    TEST_ASSERT_EQUAL_UINT32(64, MeshCoreLbtBackoff::windowSlots(500.0f));
}

// A draw is a whole number of slots in [1, window]; rnd only picks which.
void test_draw_is_whole_slots_from_one_to_the_window()
{
    TEST_ASSERT_EQUAL_UINT32(12, MeshCoreLbtBackoff::delayMs(120, 12, 0));
    TEST_ASSERT_EQUAL_UINT32(120, MeshCoreLbtBackoff::delayMs(120, 12, 9));
    TEST_ASSERT_EQUAL_UINT32(12, MeshCoreLbtBackoff::delayMs(120, 12, 10));
    TEST_ASSERT_EQUAL_UINT32(20, MeshCoreLbtBackoff::delayMs(5, 10, 1));  // a window under 2 slots still offers 2
    TEST_ASSERT_EQUAL_UINT32(10, MeshCoreLbtBackoff::delayMs(100, 0, 0)); // no slot known: the 10 ms fallback
}

// --- the contention estimate ---

static void forwardWithCopies(MeshCoreContentionTracker &t, uint32_t hash, uint8_t copies, uint32_t &now)
{
    t.trackRetransmit(hash, now);
    for (uint8_t i = 0; i < copies; i++)
        TEST_ASSERT_TRUE(t.recordDupeIfTracked(hash, now + 100));
    now += MeshCoreContentionTracker::WINDOW_MS + 1;
    t.tick(now);
}

void test_estimate_warms_up_after_four_forwards()
{
    MeshCoreContentionTracker t;
    uint32_t now = 1000;
    for (uint32_t n = 0; n < 3; n++)
        forwardWithCopies(t, 0x100 + n, 2, now);
    TEST_ASSERT_FALSE(t.isWarmedUp());
    forwardWithCopies(t, 0x200, 2, now);
    TEST_ASSERT_TRUE(t.isWarmedUp());
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 2.0f, t.getContentionEstimate());
}

// A copy heard after the 10 s window closes is not counted, and finalises the forward instead.
void test_copy_after_the_window_is_not_counted()
{
    MeshCoreContentionTracker t;
    t.trackRetransmit(0xAB, 1000);
    TEST_ASSERT_FALSE(t.recordDupeIfTracked(0xAB, 1000 + MeshCoreContentionTracker::WINDOW_MS + 1));
    TEST_ASSERT_FALSE(t.recordDupeIfTracked(0xCD, 1500)); // never tracked
}

// 74a7e87e: the decay step is at least 1, so a small estimate reaches 0 instead of sticking below 8 (x256) for ever and
// keeping an idle node awake.
void test_quiet_mesh_decays_the_estimate_to_zero()
{
    MeshCoreContentionTracker t;
    uint32_t now = 1000;
    for (uint32_t n = 0; n < 4; n++)
        forwardWithCopies(t, 0x300 + n, 1, now);
    TEST_ASSERT_TRUE(t.getContentionEstimate() > 0.0f);

    now += MeshCoreContentionTracker::STALE_MS + 1;
    for (int step = 0; step < 400; step++) {
        now += MeshCoreContentionTracker::DECAY_PERIOD_MS;
        t.tick(now);
    }
    TEST_ASSERT_EQUAL_FLOAT(0.0f, t.getContentionEstimate());
}

// A tick long after the last one applies at most 8 decay steps, not the whole backlog at once.
void test_late_tick_applies_a_bounded_number_of_decay_steps()
{
    MeshCoreContentionTracker t;
    uint32_t now = 1000;
    for (uint32_t n = 0; n < 4; n++)
        forwardWithCopies(t, 0x400 + n, 200, now);
    const float before = t.getContentionEstimate();
    now += MeshCoreContentionTracker::STALE_MS + 1000 * MeshCoreContentionTracker::DECAY_PERIOD_MS;
    t.tick(now);
    const float after = t.getContentionEstimate();
    TEST_ASSERT_TRUE(after > 0.0f);
    TEST_ASSERT_TRUE(after >= before * 0.3f); // 8 steps of 1/8 leave about 34 %
}

// --- the global hold ---

// A hold is a start and a length: it ends when reached, also with the clock past 2^31 ms and across the wrap.
void test_hold_ends_when_reached_across_the_clock_wrap()
{
    MeshCoreChannelAccess a;
    const uint32_t start = 0xFFFFFFF0u;
    a.holdTxUntil(start, 40);
    TEST_ASSERT_TRUE(a.txHeld(start + 39));
    TEST_ASSERT_EQUAL_UINT32(1, a.holdRemainingMs(start + 39));
    TEST_ASSERT_FALSE(a.txHeld(start + 40)); // reached exactly: may send
    TEST_ASSERT_EQUAL_UINT32(0, a.holdRemainingMs(start + 40));
}

// ZephCore's "silent after 25 days": a stale stamp must never read as a hold in force. Here no hold is ever armed and the
// clock is far past 2^31 ms.
void test_no_hold_after_25_days_without_a_refusal()
{
    MeshCoreChannelAccess a;
    TEST_ASSERT_FALSE(a.txHeld(0x90000000u));
    a.holdTxUntil(1000, 50);
    TEST_ASSERT_FALSE(a.txHeld(1000 + 50));
    TEST_ASSERT_FALSE(a.txHeld(1000 + 50 + 0x80000000u)); // once ended it stays ended, however long ago
}

// A deferral waits for the reception it deferred to, once; a reception before the deferral does not count.
void test_deferral_takes_the_reception_end_once()
{
    MeshCoreChannelAccess a;
    a.noteRxEnd(500);
    a.waitForRxEnd(600);
    TEST_ASSERT_TRUE(a.waitingForRxEnd());
    TEST_ASSERT_FALSE(a.takeRxEnd());
    a.noteRxEnd(900);
    TEST_ASSERT_TRUE(a.takeRxEnd());
    TEST_ASSERT_FALSE(a.takeRxEnd());
    TEST_ASSERT_FALSE(a.waitingForRxEnd());
}

// The readout task stamps a frame when it ends but delivers it later. One that ended before the refusal is not the
// reception being waited for: taking it would date the retry from before the busy verdict and retry too early.
void test_a_reception_delivered_late_does_not_end_the_wait()
{
    MeshCoreChannelAccess a;
    a.onRefused(1000, 500);
    a.waitForRxEnd(1000);
    a.noteRxEnd(990);
    TEST_ASSERT_FALSE(a.takeRxEnd());
    TEST_ASSERT_TRUE(a.waitingForRxEnd());
    a.noteRxEnd(1200);
    TEST_ASSERT_TRUE(a.takeRxEnd());

    char status[160];
    a.formatStatus(status, sizeof(status), 2000, 36, 4);
    TEST_ASSERT_NOT_NULL(strstr(status, "rx:1 ")); // the late one did not use up the busy window
}

// The time since the last reception ended dates a retry; none at all, or one older than 2 s, counts as now.
void test_time_since_the_reception_end_ignores_stale_stamps()
{
    MeshCoreChannelAccess a;
    TEST_ASSERT_EQUAL_UINT32(0, a.msSinceRxEnd(5000));
    a.noteRxEnd(5000);
    TEST_ASSERT_EQUAL_UINT32(30, a.msSinceRxEnd(5030));
    TEST_ASSERT_EQUAL_UINT32(2000, a.msSinceRxEnd(7000));
    TEST_ASSERT_EQUAL_UINT32(0, a.msSinceRxEnd(7001));
}

// A frame sent clear ends the deferral: a later reception does not re-date anything.
void test_a_clear_send_ends_the_wait_for_a_reception()
{
    MeshCoreChannelAccess a;
    a.waitForRxEnd(50);
    a.onSent(100, false);
    a.noteRxEnd(200);
    TEST_ASSERT_FALSE(a.takeRxEnd());
}

// --- cad.ceiling ---

void test_ceiling_counts_from_the_first_refusal()
{
    MeshCoreChannelAccess a;
    TEST_ASSERT_EQUAL_UINT8(15, a.getCeilingSecs());
    TEST_ASSERT_FALSE(a.ceilingReached(100000, 0)); // never refused: never forced
    TEST_ASSERT_FALSE(a.ceilingReached(1000 + 14999, 1000));
    TEST_ASSERT_TRUE(a.ceilingReached(1000 + 15000, 1000));
    a.setCeilingSecs(0); // off
    TEST_ASSERT_FALSE(a.ceilingReached(1000 + 60000, 1000));
}

// A forced send is not a clear channel: the streak, and the starvation count it feeds, go on.
void test_forced_send_keeps_the_streak()
{
    MeshCoreChannelAccess a;
    a.onRefused(1000, 500);
    a.onSent(16000, true);
    TEST_ASSERT_FALSE(a.takeStarvation(30000));
    TEST_ASSERT_TRUE(a.takeStarvation(1000 + MeshCoreChannelAccess::TX_STARVATION_MS + 1));
    // It restarts the count when it says so.
    TEST_ASSERT_FALSE(a.takeStarvation(1000 + MeshCoreChannelAccess::TX_STARVATION_MS + 2));
}

void test_clear_send_and_empty_queue_end_the_streak()
{
    MeshCoreChannelAccess a;
    a.onRefused(1000, 500);
    a.onSent(2000, false);
    TEST_ASSERT_FALSE(a.takeStarvation(1000 + 2 * MeshCoreChannelAccess::TX_STARVATION_MS));
    a.onRefused(3000, 500);
    a.onQueueEmpty();
    TEST_ASSERT_FALSE(a.takeStarvation(3000 + 2 * MeshCoreChannelAccess::TX_STARVATION_MS));
}

// --- counters ---

// A reception that ends within the busy window after a refusal counts as the packet the scan saw (rx:).
void test_status_counts_refusals_receptions_and_clear_sends()
{
    MeshCoreChannelAccess a;
    a.onRefused(1000, 500);
    a.noteRxEnd(1200); // inside the window: the busy verdict was this packet
    a.onRefused(2000, 500);
    a.noteRxEnd(2600); // too late
    a.onGateHeld();
    a.onSent(3000, false);
    char buf[200];
    const size_t n = a.formatStatus(buf, sizeof(buf), 3000, 12, 4);
    TEST_ASSERT_EQUAL_size_t(strlen(buf), n);
    TEST_ASSERT_NOT_NULL(strstr(buf, "clr:1 busy:2(67%) rx:1 err:0 gate:1 slot:12ms cad:4s"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "streak:0ms max:2000ms ref:0 ceil:0"));

    a.resetStats();
    a.formatStatus(buf, sizeof(buf), 3000, 12, 4);
    TEST_ASSERT_NOT_NULL(strstr(buf, "max:0ms"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "clr:0 busy:0(0%)"));
}

void test_status_fits_a_short_buffer()
{
    MeshCoreChannelAccess a;
    char buf[16];
    const size_t n = a.formatStatus(buf, sizeof(buf), 0, 12, 4);
    TEST_ASSERT_EQUAL_size_t(15, n);
    TEST_ASSERT_EQUAL_size_t(15, strlen(buf));
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_slot_is_a_cad_plus_the_turnaround);
    RUN_TEST(test_slot_is_unknown_for_an_impossible_modem);
    RUN_TEST(test_window_follows_the_contention_estimate_within_its_bounds);
    RUN_TEST(test_draw_is_whole_slots_from_one_to_the_window);
    RUN_TEST(test_estimate_warms_up_after_four_forwards);
    RUN_TEST(test_copy_after_the_window_is_not_counted);
    RUN_TEST(test_quiet_mesh_decays_the_estimate_to_zero);
    RUN_TEST(test_late_tick_applies_a_bounded_number_of_decay_steps);
    RUN_TEST(test_hold_ends_when_reached_across_the_clock_wrap);
    RUN_TEST(test_no_hold_after_25_days_without_a_refusal);
    RUN_TEST(test_deferral_takes_the_reception_end_once);
    RUN_TEST(test_a_reception_delivered_late_does_not_end_the_wait);
    RUN_TEST(test_time_since_the_reception_end_ignores_stale_stamps);
    RUN_TEST(test_a_clear_send_ends_the_wait_for_a_reception);
    RUN_TEST(test_ceiling_counts_from_the_first_refusal);
    RUN_TEST(test_forced_send_keeps_the_streak);
    RUN_TEST(test_clear_send_and_empty_queue_end_the_streak);
    RUN_TEST(test_status_counts_refusals_receptions_and_clear_sends);
    RUN_TEST(test_status_fits_a_short_buffer);
    exit(UNITY_END());
}

void loop() {}
