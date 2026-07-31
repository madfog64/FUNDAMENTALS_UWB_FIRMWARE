/*! ----------------------------------------------------------------------------
 * @file    test_ds_twr_config_schedule.c
 * @brief   ztest suite: ds_twr_config_schedule_from_config() -- the
 *          coordinator/responder single-source CONFIG -> schedule seam
 *          (UWB-386).
 *
 * Platform: unit_testing (native-hosted, no Zephyr kernel, no real SPI/UART).
 * Compiles the real ds_twr_config_schedule.c against the real
 * ds_twr_round_schedule.c (UWB-370) -- no mocks, this is pure arithmetic over
 * an already-decoded anchor_link_config_t.
 *
 * Covers:
 *   - A non-trivial (tag_slot_count, slot_count/anchor_count, resp_slot_idx)
 *     case: the built schedule's round/superframe duration and the
 *     responder's per-slot reply delay match a hand-derived expectation --
 *     mirrors UWB-384's shared-formula assertion style, but for the
 *     CONFIG -> schedule conversion this ticket adds.
 *   - A second, distinct (tag_slot_count, slot_count, resp_slot_idx) case,
 *     confirming the derivation is not accidentally hardcoded to the first
 *     fixture's numbers.
 *   - THE DIVERGENCE GUARD (the UWB-384 review's core requirement): building
 *     a schedule from the SAME anchor_link_config_t twice yields bit-identical
 *     response_slot_map fields both a coordinator's beacon-cadence path and a
 *     responder's reply-delay path would read -- i.e. there is no hidden
 *     nondeterminism or second, independently-tunable input this function
 *     could silently drift against itself. Combined with main.c calling this
 *     function exactly once per CONFIG and handing the SAME resulting
 *     ds_twr_round_schedule_t to both consumers (see main.c's apply_config()
 *     doc comment), this closes the class of bug UWB-384 fixed once already
 *     for the responder's internal formula alone.
 *   - positioning_mode != ds_twr -> -EINVAL (schedule fields are meaningless
 *     in tdoa mode).
 *   - All-zero v0.4 schedule fields (a pre-UWB-387 gateway's CONFIG) ->
 *     -EINVAL (ds_twr_round_schedule_create() rejects tag_slot_count == 0),
 *     the case main.c's apply_config() must fall back to the Kconfig
 *     bring-up default for.
 *   - NULL cfg / NULL out -> -EINVAL.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/ztest.h>

#include "anchor_link.h"
#include "anchor_link_codec.h"
#include "ds_twr_config_schedule.h"
#include "ds_twr_round_schedule.h"

ZTEST_SUITE(ds_twr_config_schedule, NULL, NULL, NULL, NULL, NULL);

/* ---------------------------------------------------------------------------
 * Test helpers
 * --------------------------------------------------------------------------- */

/* A well-formed ds_twr-mode CONFIG with the given schedule-relevant fields;
 * everything else is an arbitrary-but-fixed value not exercised by this
 * suite (addressing/session id/antenna delay are ds_twr_config_schedule.c's
 * concern not to touch, and other suites already cover them). */
static anchor_link_config_t make_ds_twr_config(uint8_t tag_slot_count,
                                                uint8_t anchor_count,
                                                uint16_t slot_duration_us,
                                                uint16_t guard_time_us,
                                                uint32_t base_reply_delay_dtu,
                                                uint32_t poll_airtime_dtu,
                                                uint32_t final_airtime_dtu)
{
    anchor_link_config_t cfg = {0};

    cfg.positioning_mode = ANCHOR_LINK_POSITIONING_MODE_DS_TWR;
    cfg.role = ANCHOR_LINK_ROLE_COORDINATOR;
    cfg.own_anchor_addr = 100;
    cfg.clock_master = true;
    cfg.slot_idx = 0;
    cfg.slot_count = anchor_count;
    cfg.slot_duration_us = slot_duration_us;
    cfg.guard_time_us = guard_time_us;
    cfg.antenna_delay_dtu = 16450;
    cfg.phase = ANCHOR_LINK_PHASE_TRACKING;
    cfg.tag_slot_count = tag_slot_count;
    cfg.base_reply_delay_dtu = base_reply_delay_dtu;
    cfg.poll_airtime_dtu = poll_airtime_dtu;
    cfg.final_airtime_dtu = final_airtime_dtu;

    return cfg;
}

/* Same 1 us = 63897.6 DTU conversion ds_twr_config_schedule.c's us_to_dtu()
 * applies -- duplicated here (as ds_twr_config_schedule.c's own header
 * comment explains its duplication of uwb_join_track.c's helper) so this
 * suite's expectations are computed independently of the code under test. */
static uint32_t expected_us_to_dtu(uint16_t us)
{
    return (uint32_t)(((uint64_t)us * 638976ULL) / 10ULL);
}

/* ---------------------------------------------------------------------------
 * Test 1 -- non-trivial case #1: built schedule matches a hand-derived
 * round/superframe duration and per-slot reply delay.
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_config_schedule, test_builds_schedule_matching_hand_derived_case_1)
{
    /* tag_slot_count=12, anchor_count=8, slot_duration_us=200,
     * guard_time_us=50, base_reply_delay_dtu=25000, poll_airtime_dtu=1100,
     * final_airtime_dtu=1300 -- same fixture as the anchor_link_codec
     * suite's FIXTURE_CONFIG_DS_TWR_SCHEDULE golden byte fixture, so a
     * decode-then-build round trip (tested in that suite) and this suite's
     * hand-derived expectation are cross-checked against the same numbers. */
    const anchor_link_config_t cfg = make_ds_twr_config(12, 8, 200, 50, 25000, 1100, 1300);
    ds_twr_round_schedule_t schedule;

    int ret = ds_twr_config_schedule_from_config(&cfg, &schedule);

    zassert_equal(ret, 0, "ds_twr_config_schedule_from_config failed: %d", ret);

    const uint32_t sub_slot_dtu = expected_us_to_dtu(200);
    const uint32_t guard_dtu = expected_us_to_dtu(50);
    const uint32_t expected_round =
        1100u + 25000u + (8u * sub_slot_dtu) + guard_dtu + 1300u + guard_dtu;
    const uint32_t expected_superframe = 12u * expected_round;

    zassert_equal(schedule.round_duration_dtu, expected_round,
        "round_duration_dtu: expected %u, got %u", expected_round,
        schedule.round_duration_dtu);
    zassert_equal(schedule.superframe_duration_dtu, expected_superframe,
        "superframe_duration_dtu: expected %u, got %u", expected_superframe,
        schedule.superframe_duration_dtu);

    zassert_equal(schedule.config.response_slot_map.anchor_count, 8, "anchor_count");
    zassert_equal(schedule.config.response_slot_map.base_reply_delay_dtu, 25000,
        "base_reply_delay_dtu");
    zassert_equal(schedule.config.response_slot_map.sub_slot_duration_dtu, sub_slot_dtu,
        "sub_slot_duration_dtu");

    /* resp_slot_idx=3's reply delay, via the schedule's forwarding accessor
     * (ds_twr_round_schedule_response_reply_delay_dtu()) -- the exact call
     * both a responder (ds_twr_responder_run_once()) and this suite's
     * divergence-guard test below make. */
    const uint32_t expected_reply_delay_slot3 = 25000u + (3u * sub_slot_dtu);

    zassert_equal(ds_twr_round_schedule_response_reply_delay_dtu(&schedule, 3),
        expected_reply_delay_slot3, "resp_slot_idx=3 reply delay");
}

/* ---------------------------------------------------------------------------
 * Test 2 -- non-trivial case #2: different (tag_slot_count, anchor_count,
 * resp_slot_idx) -- confirms the derivation is not hardcoded to case #1's
 * numbers.
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_config_schedule, test_builds_schedule_matching_hand_derived_case_2)
{
    const anchor_link_config_t cfg = make_ds_twr_config(24, 4, 500, 100, 30000, 900, 1600);
    ds_twr_round_schedule_t schedule;

    int ret = ds_twr_config_schedule_from_config(&cfg, &schedule);

    zassert_equal(ret, 0, "ds_twr_config_schedule_from_config failed: %d", ret);

    const uint32_t sub_slot_dtu = expected_us_to_dtu(500);
    const uint32_t guard_dtu = expected_us_to_dtu(100);
    const uint32_t expected_round =
        900u + 30000u + (4u * sub_slot_dtu) + guard_dtu + 1600u + guard_dtu;
    const uint32_t expected_superframe = 24u * expected_round;

    zassert_equal(schedule.round_duration_dtu, expected_round,
        "round_duration_dtu: expected %u, got %u", expected_round,
        schedule.round_duration_dtu);
    zassert_equal(schedule.superframe_duration_dtu, expected_superframe,
        "superframe_duration_dtu: expected %u, got %u", expected_superframe,
        schedule.superframe_duration_dtu);

    const uint32_t expected_reply_delay_slot2 = 30000u + (2u * sub_slot_dtu);

    zassert_equal(ds_twr_round_schedule_response_reply_delay_dtu(&schedule, 2),
        expected_reply_delay_slot2, "resp_slot_idx=2 reply delay");
}

/* ---------------------------------------------------------------------------
 * Test 3 -- THE DIVERGENCE GUARD (UWB-384 review's core requirement):
 * building a schedule from the SAME CONFIG via TWO INDEPENDENT calls (as a
 * coordinator's cadence derivation and a responder's dispatch each would, if
 * this function were ever called twice instead of once and shared -- see
 * main.c's apply_config() doc comment for why it is in fact called exactly
 * once) must yield bit-identical response_slot_map fields and round/
 * superframe durations. If this ever failed, it would mean
 * ds_twr_config_schedule_from_config() depends on something beyond its pure
 * anchor_link_config_t input (e.g. hidden static state), which is exactly
 * the class of bug this ticket's single-source design is meant to make
 * structurally impossible.
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_config_schedule, test_two_independent_builds_from_same_config_cannot_diverge)
{
    const anchor_link_config_t cfg = make_ds_twr_config(12, 8, 200, 50, 25000, 1100, 1300);

    ds_twr_round_schedule_t coordinator_view;
    ds_twr_round_schedule_t responder_view;

    int ret_coordinator = ds_twr_config_schedule_from_config(&cfg, &coordinator_view);
    int ret_responder = ds_twr_config_schedule_from_config(&cfg, &responder_view);

    zassert_equal(ret_coordinator, 0, "coordinator-side build failed: %d", ret_coordinator);
    zassert_equal(ret_responder, 0, "responder-side build failed: %d", ret_responder);

    zassert_equal(coordinator_view.round_duration_dtu, responder_view.round_duration_dtu,
        "coordinator/responder round_duration_dtu diverged: %u vs %u",
        coordinator_view.round_duration_dtu, responder_view.round_duration_dtu);
    zassert_equal(coordinator_view.superframe_duration_dtu,
        responder_view.superframe_duration_dtu,
        "coordinator/responder superframe_duration_dtu diverged: %u vs %u",
        coordinator_view.superframe_duration_dtu, responder_view.superframe_duration_dtu);

    zassert_equal(coordinator_view.config.response_slot_map.anchor_count,
        responder_view.config.response_slot_map.anchor_count,
        "coordinator/responder anchor_count diverged");
    zassert_equal(coordinator_view.config.response_slot_map.base_reply_delay_dtu,
        responder_view.config.response_slot_map.base_reply_delay_dtu,
        "coordinator/responder base_reply_delay_dtu diverged");
    zassert_equal(coordinator_view.config.response_slot_map.sub_slot_duration_dtu,
        responder_view.config.response_slot_map.sub_slot_duration_dtu,
        "coordinator/responder sub_slot_duration_dtu diverged");

    /* And therefore every resp_slot_idx's reply delay agrees too -- the
     * exact quantity UWB-384's bug was about. */
    for (uint8_t resp_slot_idx = 0; resp_slot_idx < 8; resp_slot_idx++) {
        zassert_equal(
            ds_twr_round_schedule_response_reply_delay_dtu(&coordinator_view, resp_slot_idx),
            ds_twr_round_schedule_response_reply_delay_dtu(&responder_view, resp_slot_idx),
            "coordinator/responder reply delay diverged at resp_slot_idx=%u",
            (unsigned)resp_slot_idx);
    }
}

/* ---------------------------------------------------------------------------
 * Test 4 -- positioning_mode != ds_twr: rejected (schedule fields are
 * meaningless in tdoa mode -- see anchor_link.h's CONFIG payload doc block).
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_config_schedule, test_tdoa_mode_rejected)
{
    anchor_link_config_t cfg = make_ds_twr_config(12, 8, 200, 50, 25000, 1100, 1300);
    ds_twr_round_schedule_t schedule;

    cfg.positioning_mode = ANCHOR_LINK_POSITIONING_MODE_TDOA;

    int ret = ds_twr_config_schedule_from_config(&cfg, &schedule);

    zassert_equal(ret, -EINVAL, "expected -EINVAL for tdoa mode, got %d", ret);
}

/* ---------------------------------------------------------------------------
 * Test 5 -- all-zero v0.4 schedule fields (a pre-UWB-387 gateway's CONFIG):
 * rejected, not treated as a valid zero-length schedule.
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_config_schedule, test_all_zero_schedule_fields_rejected)
{
    anchor_link_config_t cfg = {0};
    ds_twr_round_schedule_t schedule;

    cfg.positioning_mode = ANCHOR_LINK_POSITIONING_MODE_DS_TWR;
    cfg.role = ANCHOR_LINK_ROLE_COORDINATOR;
    cfg.slot_count = 8;
    cfg.slot_duration_us = 200;
    /* tag_slot_count/base_reply_delay_dtu/poll_airtime_dtu/final_airtime_dtu
     * all left at their zero-initialised default -- exactly what a CONFIG
     * from a gateway not yet upgraded to populate them (UWB-387) sends. */

    int ret = ds_twr_config_schedule_from_config(&cfg, &schedule);

    zassert_equal(ret, -EINVAL,
        "expected -EINVAL for all-zero v0.4 schedule fields, got %d", ret);
}

/* ---------------------------------------------------------------------------
 * Test 6 -- NULL cfg / NULL out
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_config_schedule, test_null_args_rejected)
{
    const anchor_link_config_t cfg = make_ds_twr_config(12, 8, 200, 50, 25000, 1100, 1300);
    ds_twr_round_schedule_t schedule;

    zassert_equal(ds_twr_config_schedule_from_config(NULL, &schedule), -EINVAL,
        "expected -EINVAL for NULL cfg");
    zassert_equal(ds_twr_config_schedule_from_config(&cfg, NULL), -EINVAL,
        "expected -EINVAL for NULL out");
}
