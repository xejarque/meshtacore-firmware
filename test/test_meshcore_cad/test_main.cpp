// Unit tests for the MeshCore adaptive CAD, ported from ZephCore 1.19.0:
//  - src/mesh/MeshCoreNoiseFloorEstimator.h: the idle-channel floor the probes are gated on (ZephCore NoiseFloorEstimator),
//  - src/mesh/MeshCoreCadController: the detPeak offset learnt from probe verdicts (ZephCore CadController),
//  - src/mesh/MeshCoreCadPeak.h: the per-family base detPeak it learns an offset from (ZephCore's driver tables),
//  - src/mesh/MeshCoreAdaptiveCad: the sampler and probe schedule around them (ZephCore LoRaRadio::cadMaintenance).
// Both are plain arithmetic; the controller drives a fake radio that only records the offset it was given.
#include "mesh/MeshCoreAdaptiveCad.h"
#include "mesh/MeshCoreCadController.h"
#include "mesh/MeshCoreCadPeak.h"
#include "mesh/MeshCoreNoiseFloorEstimator.h"

#include "Arduino.h"
#include "TestUtil.h"
#include <string.h>
#include <unity.h>

using namespace MeshCoreCadTuning;

namespace
{

struct FakeCadHw : MeshCoreCadHw {
    uint8_t base = 20;
    uint8_t peakMin = 12;
    uint8_t peakMax = 48;
    int8_t programmed = 0;
    int writes = 0;

    uint8_t cadBasePeak() override { return base; }
    uint8_t cadPeakMin() override { return peakMin; }
    uint8_t cadPeakMax() override { return peakMax; }
    void setCadPeakOffset(int8_t offset) override
    {
        programmed = offset;
        writes++;
    }
};

// Feed `count` probes at `level`, `busy` of them busy, the busy ones resolved as `outcome`.
void feed(MeshCoreCadController &cad, int8_t level, int count, int busy, MeshCoreCadController::ProbeOutcome outcome)
{
    for (int i = 0; i < count; i++) {
        const bool isBusy = i < busy;
        cad.recordProbe(level, isBusy);
        if (isBusy) {
            cad.setPending(level, 0);
            cad.resolvePending(outcome);
        }
    }
}

// A radio whose channel reads `rssi` and whose CAD answers `probeResult`.
struct FakeCadRadio : MeshCoreCadRadio {
    uint8_t base = 20;
    bool idle = true;
    int16_t rssi = -110;
    ProbeResult probeResult = PROBE_CLEAR;
    int probes = 0;
    uint8_t lastPeak = 0;
    int pauses = 0;
    uint32_t clock = 0; // the time a probe starts at
    uint32_t cadMs = 0; // how long its CAD takes

    uint8_t cadBasePeak() override { return base; }
    uint8_t cadPeakMin() override { return MeshCoreCadPeak::SX126X_MIN; }
    uint8_t cadPeakMax() override { return MeshCoreCadPeak::SX126X_MAX; }
    bool idleForNoiseSample() override { return idle; }
    int readRssiBurst(int16_t *out, int n) override
    {
        for (int i = 0; i < n; i++)
            out[i] = rssi;
        return n;
    }
    int noiseFloorMinDbm() override { return -126; }
    ProbeResult cadProbe(uint8_t peak) override
    {
        probes++;
        clock += cadMs;
        lastPeak = peak;
        return probeResult;
    }
    uint32_t cadProbeRxMs() override { return 400; }
    uint32_t clockMs() override { return clock; }
    void pauseMs(uint32_t) override { pauses++; }
};

} // namespace

void setUp() {}
void tearDown() {}

// ---------------------------------------------------------------------------------------------------------------------
// Noise floor
// ---------------------------------------------------------------------------------------------------------------------

void test_median_of_an_even_burst_is_the_mean_of_the_middle_pair()
{
    int16_t s[8] = {-100, -90, -120, -110, -105, -95, -115, -101};
    TEST_ASSERT_EQUAL_INT16(-103, meshCoreSortAndMedian(s, 8)); // (-105 + -101) / 2
    TEST_ASSERT_EQUAL_INT16(-120, s[0]);
    TEST_ASSERT_EQUAL_INT16(-90, s[7]);
}

void test_floor_seeds_from_the_first_sample_and_rejects_readings_below_thermal_noise()
{
    MeshCoreNoiseFloorEstimator nf;
    TEST_ASSERT_FALSE(nf.seeded());
    TEST_ASSERT_TRUE(nf.isQuiet(-40)); // unseeded, everything is quiet
    TEST_ASSERT_TRUE(nf.wantsConfirm(-110));

    TEST_ASSERT_EQUAL(MeshCoreNoiseFloorEstimator::REJECTED, nf.update(-130, -125));
    TEST_ASSERT_FALSE(nf.seeded());
    TEST_ASSERT_EQUAL(MeshCoreNoiseFloorEstimator::SEEDED, nf.update(-110, -125));
    TEST_ASSERT_EQUAL_INT(-110, nf.floor());
}

void test_floor_warms_up_as_a_running_mean()
{
    MeshCoreNoiseFloorEstimator nf;
    nf.update(-100, -125);
    nf.update(-110, -125); // div 2: -100 + round(-10 / 2) = -105
    TEST_ASSERT_EQUAL_INT(-105, nf.floor());
    nf.update(-111, -125); // div 3: -105 + round(-6 / 3) = -107
    TEST_ASSERT_EQUAL_INT(-107, nf.floor());
}

void test_after_warm_up_interference_is_rejected_except_on_the_periodic_tick()
{
    MeshCoreNoiseFloorEstimator nf;
    nf.update(-110, -125);
    for (int i = 0; i < (1 << NOISE_FLOOR_EMA_SHIFT); i++)
        nf.update(-110, -125);
    TEST_ASSERT_EQUAL_INT(-110, nf.floor());

    // Tick 8 is past the warm-up and not a multiple of 16: a reading 14 dB up is interference.
    TEST_ASSERT_EQUAL(MeshCoreNoiseFloorEstimator::REJECTED, nf.update(-96, -125));
    // Up to tick 16, the next periodic one, which takes it in at 1/8.
    for (int i = 0; i < 7; i++)
        nf.update(-110, -125);
    TEST_ASSERT_EQUAL_UINT8(16, nf.tick());
    TEST_ASSERT_EQUAL(MeshCoreNoiseFloorEstimator::UPDATED, nf.update(-62, -125));
    TEST_ASSERT_EQUAL_INT(-104, nf.floor()); // -110 + round(48 / 8)
}

void test_floor_is_clamped_to_the_ceiling()
{
    MeshCoreNoiseFloorEstimator nf;
    nf.update(-20, -125);
    TEST_ASSERT_EQUAL_INT(NOISE_FLOOR_CEILING_DBM, nf.floor());
}

void test_quiet_and_confirm_are_judged_against_the_floor()
{
    MeshCoreNoiseFloorEstimator nf;
    nf.update(-110, -125);
    TEST_ASSERT_TRUE(nf.isQuiet(-103));  // floor + 7
    TEST_ASSERT_FALSE(nf.isQuiet(-102)); // visibly busy
    TEST_ASSERT_TRUE(nf.wantsConfirm(-116));
    TEST_ASSERT_FALSE(nf.wantsConfirm(-115));
}

// ---------------------------------------------------------------------------------------------------------------------
// CAD controller
// ---------------------------------------------------------------------------------------------------------------------

void test_configure_programs_the_offset_and_clamps_it_to_the_window()
{
    FakeCadHw hw;
    MeshCoreCadController cad(hw);
    cad.configure(true, 30, 15, 0);
    TEST_ASSERT_EQUAL_INT8(CAD_LEVEL_MAX, cad.offset());
    TEST_ASSERT_EQUAL_INT8(CAD_LEVEL_MAX, hw.programmed);
    cad.configure(true, -3, 15, 0);
    TEST_ASSERT_EQUAL_INT8(-3, hw.programmed);
}

// The window narrows where base + level would cross the driver's own clamp: two levels on one peak are no curve.
void test_level_window_narrows_to_the_driver_clamp()
{
    FakeCadHw hw;
    hw.base = 18;
    hw.peakMax = 25;
    MeshCoreCadController cad(hw);
    TEST_ASSERT_EQUAL_INT8(-6, cad.levelMinEff()); // 12 - 18
    TEST_ASSERT_EQUAL_INT8(7, cad.levelMaxEff());  // 25 - 18
    cad.configure(true, -8, 15, 0);
    TEST_ASSERT_EQUAL_INT8(-6, cad.offset());
}

// A new base table keeps the learnt peak, not the learnt offset.
void test_a_new_base_keeps_the_peak()
{
    FakeCadHw hw;
    hw.base = 22;
    MeshCoreCadController cad(hw);
    cad.configure(true, -1, 15, 20); // learnt peak 19 on base 20
    TEST_ASSERT_EQUAL_INT8(-3, cad.offset());
}

void test_auto_probes_the_operating_level_and_both_neighbours()
{
    FakeCadHw hw;
    MeshCoreCadController cad(hw);
    cad.configure(true, 2, 15, 0);
    const int8_t want[] = {1, 2, 3, 2, 1, 2, 3, 2};
    for (int8_t w : want)
        TEST_ASSERT_EQUAL_INT8(w, cad.pickProbeLevel());
}

void test_without_auto_the_probes_sweep_the_dry_run_window()
{
    FakeCadHw hw;
    MeshCoreCadController cad(hw);
    cad.configure(false, 0, 15, 0);
    for (int i = 0; i < 18; i++) {
        const int8_t level = cad.pickProbeLevel();
        TEST_ASSERT_TRUE(level >= CAD_SWEEP_MIN && level <= CAD_SWEEP_MAX);
    }
    cad.configure(false, 8, 15, 0); // parked outside the sweep: probed where it is
    TEST_ASSERT_EQUAL_INT8(8, cad.pickProbeLevel());
}

void test_outcomes_are_booked_and_an_unresolved_one_withdraws_the_sample()
{
    FakeCadHw hw;
    MeshCoreCadController cad(hw);
    cad.recordProbe(0, true);
    cad.setPending(0, 1234);
    TEST_ASSERT_TRUE(cad.hasPending());
    TEST_ASSERT_EQUAL_UINT32(1234, cad.pendingDeadline());
    cad.resolvePending(MeshCoreCadController::PACKET);
    TEST_ASSERT_FALSE(cad.hasPending());
    cad.recordProbe(0, true);
    cad.setPending(0, 0);
    cad.resolvePending(MeshCoreCadController::PREAMBLE_ONLY);
    cad.recordProbe(0, true);
    cad.setPending(0, 0);
    cad.resolvePending(MeshCoreCadController::UNRESOLVED);

    const auto &s = cad.stats(0);
    TEST_ASSERT_EQUAL_UINT16(2, s.probes);
    TEST_ASSERT_EQUAL_UINT16(2, s.busy);
    TEST_ASSERT_EQUAL_UINT16(1, s.tp);
    TEST_ASSERT_EQUAL_UINT16(1, s.pre);
    TEST_ASSERT_EQUAL_UINT16(0, s.fp);
}

// A detector that trips on nearly every quiet-moment probe cannot clear a transmit either: up after 20 probes, auto or not.
void test_safety_steps_up_a_pathological_level_even_without_auto()
{
    FakeCadHw hw;
    MeshCoreCadController cad(hw);
    cad.configure(false, 0, 0, 0);
    feed(cad, 0, 19, 19, MeshCoreCadController::NOTHING);
    TEST_ASSERT_FALSE(cad.safetyStep());
    feed(cad, 0, 1, 1, MeshCoreCadController::NOTHING);
    cad.adapt();
    TEST_ASSERT_EQUAL_INT8(1, cad.offset());
    TEST_ASSERT_EQUAL_INT8(1, hw.programmed);
}

void test_safety_steps_up_past_the_busy_cap()
{
    FakeCadHw hw;
    MeshCoreCadController cad(hw);
    cad.configure(false, 0, 15, 0);
    feed(cad, 0, CAD_STEP_MIN_PROBES, 20, MeshCoreCadController::PACKET); // 16.7 % busy, cap 15 %
    TEST_ASSERT_TRUE(cad.safetyStep());
    TEST_ASSERT_EQUAL_INT8(1, cad.offset());
}

// Below the knee: the level above has markedly fewer false positives.
void test_staircase_steps_up_towards_a_cleaner_level()
{
    FakeCadHw hw;
    MeshCoreCadController cad(hw);
    cad.configure(true, 0, 0, 0);
    feed(cad, 0, CAD_STEP_MIN_PROBES, 12, MeshCoreCadController::NOTHING); // fp 100 permille
    feed(cad, 1, CAD_STEP_MIN_PROBES, 2, MeshCoreCadController::NOTHING);  // fp 16
    cad.adapt();
    TEST_ASSERT_EQUAL_INT8(1, cad.offset());
}

// A flat, clean plateau: one step more sensitive costs nothing, so take it.
void test_staircase_steps_down_on_a_clean_plateau()
{
    FakeCadHw hw;
    MeshCoreCadController cad(hw);
    cad.configure(true, 0, 15, 0);
    feed(cad, 0, CAD_STEP_MIN_PROBES, 1, MeshCoreCadController::NOTHING);
    feed(cad, -1, CAD_STEP_MIN_PROBES, 2, MeshCoreCadController::NOTHING);
    cad.adapt();
    TEST_ASSERT_EQUAL_INT8(-1, cad.offset());
}

void test_staircase_holds_until_the_operating_level_is_warm()
{
    FakeCadHw hw;
    MeshCoreCadController cad(hw);
    cad.configure(true, 0, 0, 0);
    feed(cad, 0, CAD_STEP_MIN_PROBES - 1, 12, MeshCoreCadController::NOTHING);
    feed(cad, 1, CAD_STEP_MIN_PROBES, 0, MeshCoreCadController::NOTHING);
    cad.staircaseStep();
    TEST_ASSERT_EQUAL_INT8(0, cad.offset());
}

void test_starvation_relaxes_one_step_up_to_the_window_edge()
{
    FakeCadHw hw;
    hw.peakMax = 22; // base 20: level max 2
    MeshCoreCadController cad(hw);
    cad.configure(true, 1, 15, 0);
    TEST_ASSERT_TRUE(cad.relaxOnTxStarvation());
    TEST_ASSERT_EQUAL_INT8(2, hw.programmed);
    TEST_ASSERT_FALSE(cad.relaxOnTxStarvation());
    TEST_ASSERT_EQUAL_INT8(2, cad.offset());
}

void test_reset_drops_the_stats_and_the_pending_probe()
{
    FakeCadHw hw;
    MeshCoreCadController cad(hw);
    feed(cad, 0, 10, 0, MeshCoreCadController::NOTHING);
    cad.setPending(0, 99);
    cad.resetStats();
    TEST_ASSERT_FALSE(cad.hasPending());
    TEST_ASSERT_EQUAL_UINT16(0, cad.stats(0).probes);
}

void test_decay_halves_every_counter()
{
    FakeCadHw hw;
    MeshCoreCadController cad(hw);
    feed(cad, 0, 10, 4, MeshCoreCadController::NOTHING);
    cad.decayStats();
    TEST_ASSERT_EQUAL_UINT16(5, cad.stats(0).probes);
    TEST_ASSERT_EQUAL_UINT16(2, cad.stats(0).busy);
    TEST_ASSERT_EQUAL_UINT16(2, cad.stats(0).fp);
}

// ---------------------------------------------------------------------------------------------------------------------
// Base detPeak
// ---------------------------------------------------------------------------------------------------------------------

// The default MeshCore preset (SF7, 62.5 kHz) on the 4-symbol CAD: the bases ZephCore's field units converged around.
void test_base_peak_at_the_default_preset_per_family()
{
    TEST_ASSERT_EQUAL_UINT8(20, MeshCoreCadPeak::sx126x(7, 62500, 4));
    TEST_ASSERT_EQUAL_UINT8(44, MeshCoreCadPeak::lr11x0(7, 62500, 4));
    TEST_ASSERT_EQUAL_UINT8(51, MeshCoreCadPeak::lr20x0(7, 4));
}

void test_base_peak_follows_bandwidth_and_symbols()
{
    TEST_ASSERT_EQUAL_UINT8(34, MeshCoreCadPeak::sx126x(12, 500000, 4)); // 35 - 1
    TEST_ASSERT_EQUAL_UINT8(23, MeshCoreCadPeak::sx126x(8, 250000, 4));  // 250 kHz shares the 125 kHz row
    TEST_ASSERT_EQUAL_UINT8(25, MeshCoreCadPeak::sx126x(7, 500000, 2));  // no correction under 4 symbols
    TEST_ASSERT_EQUAL_UINT8(62, MeshCoreCadPeak::lr11x0(7, 250000, 8));  // 64 - 2
    TEST_ASSERT_EQUAL_UINT8(60, MeshCoreCadPeak::lr20x0(7, 1));
    TEST_ASSERT_EQUAL_UINT8(51, MeshCoreCadPeak::lr20x0(7, 8)); // past 4 symbols: the 4-symbol row
}

void test_offset_peak_stays_inside_the_driver_range()
{
    TEST_ASSERT_EQUAL_UINT8(17, MeshCoreCadPeak::withOffset(20, -3, MeshCoreCadPeak::SX126X_MIN, MeshCoreCadPeak::SX126X_MAX));
    TEST_ASSERT_EQUAL_UINT8(12, MeshCoreCadPeak::withOffset(18, -8, MeshCoreCadPeak::SX126X_MIN, MeshCoreCadPeak::SX126X_MAX));
    TEST_ASSERT_EQUAL_UINT8(90, MeshCoreCadPeak::withOffset(85, 12, MeshCoreCadPeak::LR20X0_MIN, MeshCoreCadPeak::LR20X0_MAX));
}

// ---------------------------------------------------------------------------------------------------------------------
// Sampler and probe schedule
// ---------------------------------------------------------------------------------------------------------------------

void test_lbt_peak_is_the_base_plus_the_offset()
{
    FakeCadRadio radio;
    MeshCoreAdaptiveCad cad(radio);
    cad.configure(true, -2, 15, 15, 0);
    TEST_ASSERT_EQUAL_UINT8(18, cad.lbtPeak());
    radio.base = 0; // no adaptive CAD on this radio: the driver keeps its own
    TEST_ASSERT_EQUAL_UINT8(0, cad.lbtPeak());
}

void test_probing_off_touches_nothing()
{
    FakeCadRadio radio;
    MeshCoreAdaptiveCad cad(radio);
    cad.configure(true, 0, 0, 15, 0);
    cad.tick(1000);
    TEST_ASSERT_EQUAL_INT(0, radio.probes);
    TEST_ASSERT_FALSE(cad.stats().stats(0).probes);
}

// The seed is read twice (the RSSI dip after an RX entry), then one probe rides on it; the next waits a full interval.
void test_a_quiet_sample_carries_one_probe_per_interval()
{
    FakeCadRadio radio;
    MeshCoreAdaptiveCad cad(radio);
    cad.configure(true, 0, 15, 15, 0);
    TEST_ASSERT_EQUAL_UINT32(15000, cad.tick(1000));
    TEST_ASSERT_EQUAL_INT(1, radio.pauses);
    TEST_ASSERT_EQUAL_INT(-110, cad.noiseFloor());
    TEST_ASSERT_EQUAL_INT(1, radio.probes);
    TEST_ASSERT_EQUAL_UINT8(19, radio.lastPeak); // auto probes the level below first
    cad.tick(2000);
    TEST_ASSERT_EQUAL_INT(1, radio.probes);
    cad.tick(16000);
    TEST_ASSERT_EQUAL_INT(2, radio.probes);
}

void test_a_busy_channel_sample_is_not_probed()
{
    FakeCadRadio radio;
    MeshCoreAdaptiveCad cad(radio);
    cad.configure(true, 0, 15, 15, 0);
    cad.tick(0);
    radio.rssi = -100; // floor -110 + 7 < -100: visibly busy
    cad.tick(15000);
    TEST_ASSERT_EQUAL_INT(1, radio.probes);
}

void test_a_busy_radio_is_retried_twice_then_left_to_the_next_interval()
{
    FakeCadRadio radio;
    radio.idle = false;
    MeshCoreAdaptiveCad cad(radio);
    cad.configure(true, 0, 15, 15, 0);
    TEST_ASSERT_EQUAL_UINT32(5000, cad.tick(0));
    TEST_ASSERT_EQUAL_UINT32(5000, cad.tick(5000));
    TEST_ASSERT_EQUAL_UINT32(15000, cad.tick(10000));
    TEST_ASSERT_EQUAL_INT(0, radio.probes);
}

void test_a_reading_below_thermal_noise_is_dropped()
{
    FakeCadRadio radio;
    radio.rssi = -140;
    MeshCoreAdaptiveCad cad(radio);
    cad.configure(true, 0, 15, 15, 0);
    cad.tick(0);
    TEST_ASSERT_EQUAL_INT(0, cad.noiseFloor());
    TEST_ASSERT_EQUAL_INT(0, radio.probes);
}

// A busy probe waits for the RX it handed over to: a packet there is a true positive, booked at the deadline.
void test_a_busy_probe_is_booked_by_what_its_reception_heard()
{
    FakeCadRadio radio;
    radio.probeResult = MeshCoreCadRadio::PROBE_BUSY;
    MeshCoreAdaptiveCad cad(radio);
    cad.configure(true, 0, 15, 15, 0);
    TEST_ASSERT_EQUAL_UINT32(500, cad.tick(0)); // 400 ms RX + 100 ms slack
    TEST_ASSERT_TRUE(cad.awaitingProbeOutcome());
    cad.noteProbeOutcome(MeshCoreCadController::PACKET);
    TEST_ASSERT_FALSE(cad.awaitingProbeOutcome());
    cad.noteProbeOutcome(MeshCoreCadController::NOTHING); // only the first outcome counts
    cad.tick(500);
    const auto &s = cad.stats().stats(-1);
    TEST_ASSERT_EQUAL_UINT16(1, s.busy);
    TEST_ASSERT_EQUAL_UINT16(1, s.tp);
    TEST_ASSERT_EQUAL_UINT16(0, s.fp);
}

void test_a_busy_probe_with_no_outcome_is_withdrawn()
{
    FakeCadRadio radio;
    radio.probeResult = MeshCoreCadRadio::PROBE_BUSY;
    MeshCoreAdaptiveCad cad(radio);
    cad.configure(true, 0, 15, 15, 0);
    cad.tick(0);
    cad.tick(500);
    TEST_ASSERT_EQUAL_UINT16(0, cad.stats().stats(-1).probes);
}

// The RX a busy probe hands over to starts when the CAD ends, and its timeout is what reports a false positive. A deadline
// counted from before the CAD withdraws every one of them on a slow preset (an SF12 CAD is longer than the slack), which
// reads as "no false positives" and walks the staircase to the sensitive rail.
void test_a_probe_deadline_counts_from_the_end_of_its_cad()
{
    FakeCadRadio radio;
    radio.probeResult = MeshCoreCadRadio::PROBE_BUSY;
    radio.cadMs = 131;
    MeshCoreAdaptiveCad cad(radio);
    cad.configure(true, 0, 15, 15, 0);
    cad.tick(0);
    cad.tick(630); // 131 ms CAD + 400 ms RX + 100 ms slack is not up yet
    TEST_ASSERT_TRUE(cad.awaitingProbeOutcome());
    cad.noteProbeOutcome(MeshCoreCadController::NOTHING);
    cad.tick(631);
    TEST_ASSERT_EQUAL_UINT16(1, cad.stats().stats(-1).fp);
}

// A relax on starvation is saved by the next tick; a settings change in between must not lose it. A change that sets
// another offset replaces it instead.
void test_an_unsaved_move_survives_a_settings_change()
{
    FakeCadRadio radio;
    MeshCoreAdaptiveCad cad(radio);
    cad.configure(true, 0, 15, 15, 0);
    cad.onTxStarved();
    cad.configure(true, cad.offset(), 30, 15, 0);
    TEST_ASSERT_TRUE(cad.takeOffsetChanged());

    cad.onTxStarved();
    cad.configure(true, 5, 30, 15, 0);
    TEST_ASSERT_FALSE(cad.takeOffsetChanged());
}

// What is learnt belongs to one SF and bandwidth. Two settings can share a base detPeak (SF8 and SF9 at 125 kHz), so the
// base alone does not tell them apart.
void test_a_new_spreading_factor_is_a_change_even_at_the_same_base()
{
    MeshCoreCadModemWatch watch;
    TEST_ASSERT_EQUAL_INT(MeshCoreCadModemWatch::SAME, watch.note(8, 125.0f, 0));
    TEST_ASSERT_EQUAL_INT(MeshCoreCadModemWatch::FIRST_SEEN, watch.note(8, 125.0f, 23));
    TEST_ASSERT_EQUAL_INT(MeshCoreCadModemWatch::SAME, watch.note(8, 125.0f, 23));
    TEST_ASSERT_EQUAL_INT(MeshCoreCadModemWatch::CHANGED, watch.note(9, 125.0f, 23));
    TEST_ASSERT_EQUAL_INT(MeshCoreCadModemWatch::SAME, watch.note(9, 125.0f, 0));
    TEST_ASSERT_EQUAL_INT(MeshCoreCadModemWatch::CHANGED, watch.note(9, 250.0f, 23));
}

// The safety rung moves the offset: the caller is told once, to persist it.
void test_a_moved_offset_is_reported_once()
{
    FakeCadRadio radio;
    radio.probeResult = MeshCoreCadRadio::PROBE_BUSY;
    MeshCoreAdaptiveCad cad(radio);
    cad.configure(false, 8, 15, 0, 0); // parked outside the sweep: every probe at +8
    TEST_ASSERT_FALSE(cad.takeOffsetChanged());
    uint32_t now = 0;
    for (int i = 0; i < CAD_SAFETY_MIN_PROBES; i++) {
        radio.clock = now;
        cad.tick(now);
        cad.noteProbeOutcome(MeshCoreCadController::NOTHING);
        now += 15000;
    }
    cad.tick(now);
    TEST_ASSERT_EQUAL_INT8(9, cad.offset());
    TEST_ASSERT_EQUAL_UINT8(29, cad.lbtPeak());
    TEST_ASSERT_TRUE(cad.takeOffsetChanged());
    TEST_ASSERT_FALSE(cad.takeOffsetChanged());
}

// A new base table re-anchors the stored offset, and the re-anchored one must be saved.
void test_a_re_anchored_offset_is_reported_for_saving()
{
    FakeCadRadio radio;
    radio.base = 22;
    MeshCoreAdaptiveCad cad(radio);
    cad.configure(true, -1, 15, 15, 20);
    TEST_ASSERT_EQUAL_INT8(-3, cad.offset());
    TEST_ASSERT_TRUE(cad.takeOffsetChanged());
}

// Before the modem is set the radio has no base: the stored offset is kept as it is and nothing is saved, or the next save
// would pair it with whatever base comes next. Regression guard: a spurious save at boot that lost the base it was learnt on.
void test_an_unknown_base_leaves_the_stored_offset_alone()
{
    FakeCadRadio radio;
    radio.base = 0;
    MeshCoreAdaptiveCad cad(radio);
    cad.configure(true, -1, 15, 15, 20);
    TEST_ASSERT_EQUAL_INT8(-1, cad.offset());
    TEST_ASSERT_FALSE(cad.takeOffsetChanged());
}

void test_status_shows_the_offset_base_and_probed_levels()
{
    FakeCadRadio radio;
    MeshCoreAdaptiveCad cad(radio);
    cad.configure(true, 0, 15, 15, 0);
    cad.tick(0);
    char buf[160];
    cad.formatStatus(buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("o:0 b:20 peak:20 a:1 p:15s cap:15% nf:-110 -1:1/0/0/0/0", buf);
    char small[8];
    TEST_ASSERT_EQUAL_size_t(7, cad.formatStatus(small, sizeof(small)));
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_median_of_an_even_burst_is_the_mean_of_the_middle_pair);
    RUN_TEST(test_floor_seeds_from_the_first_sample_and_rejects_readings_below_thermal_noise);
    RUN_TEST(test_floor_warms_up_as_a_running_mean);
    RUN_TEST(test_after_warm_up_interference_is_rejected_except_on_the_periodic_tick);
    RUN_TEST(test_floor_is_clamped_to_the_ceiling);
    RUN_TEST(test_quiet_and_confirm_are_judged_against_the_floor);
    RUN_TEST(test_configure_programs_the_offset_and_clamps_it_to_the_window);
    RUN_TEST(test_level_window_narrows_to_the_driver_clamp);
    RUN_TEST(test_a_new_base_keeps_the_peak);
    RUN_TEST(test_auto_probes_the_operating_level_and_both_neighbours);
    RUN_TEST(test_without_auto_the_probes_sweep_the_dry_run_window);
    RUN_TEST(test_outcomes_are_booked_and_an_unresolved_one_withdraws_the_sample);
    RUN_TEST(test_safety_steps_up_a_pathological_level_even_without_auto);
    RUN_TEST(test_safety_steps_up_past_the_busy_cap);
    RUN_TEST(test_staircase_steps_up_towards_a_cleaner_level);
    RUN_TEST(test_staircase_steps_down_on_a_clean_plateau);
    RUN_TEST(test_staircase_holds_until_the_operating_level_is_warm);
    RUN_TEST(test_starvation_relaxes_one_step_up_to_the_window_edge);
    RUN_TEST(test_reset_drops_the_stats_and_the_pending_probe);
    RUN_TEST(test_decay_halves_every_counter);
    RUN_TEST(test_base_peak_at_the_default_preset_per_family);
    RUN_TEST(test_base_peak_follows_bandwidth_and_symbols);
    RUN_TEST(test_offset_peak_stays_inside_the_driver_range);
    RUN_TEST(test_lbt_peak_is_the_base_plus_the_offset);
    RUN_TEST(test_probing_off_touches_nothing);
    RUN_TEST(test_a_quiet_sample_carries_one_probe_per_interval);
    RUN_TEST(test_a_busy_channel_sample_is_not_probed);
    RUN_TEST(test_a_busy_radio_is_retried_twice_then_left_to_the_next_interval);
    RUN_TEST(test_a_reading_below_thermal_noise_is_dropped);
    RUN_TEST(test_a_busy_probe_is_booked_by_what_its_reception_heard);
    RUN_TEST(test_a_busy_probe_with_no_outcome_is_withdrawn);
    RUN_TEST(test_a_moved_offset_is_reported_once);
    RUN_TEST(test_a_probe_deadline_counts_from_the_end_of_its_cad);
    RUN_TEST(test_an_unsaved_move_survives_a_settings_change);
    RUN_TEST(test_a_new_spreading_factor_is_a_change_even_at_the_same_base);
    RUN_TEST(test_a_re_anchored_offset_is_reported_for_saving);
    RUN_TEST(test_an_unknown_base_leaves_the_stored_offset_alone);
    RUN_TEST(test_status_shows_the_offset_base_and_probed_levels);
    exit(UNITY_END());
}

void loop() {}
