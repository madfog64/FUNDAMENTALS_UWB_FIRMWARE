/*! ----------------------------------------------------------------------------
 * @file    test_ds_twr_round_schedule.c
 * @brief   ztest suite: DS-TWR coordinator-side tag-round / superframe
 *          layout (UWB-370).
 *
 * Ported from FUNDAMENTALS_ANCHOR's tests/test_ds_twr_round_schedule.cpp
 * (UWB-359) -- same test names/intent, translated from gtest/C++ to
 * ztest/C. Pure math tests for ds_twr_round_schedule_create() and its
 * accessors (ADR-048 Sec2/Sec7, ADR-001 "superframe") -- no SPI/DW1000/
 * threads involved.
 *
 * Acceptance criterion under test (UWB-370): "the scheduler produces a
 * collision-free tag-round / anchor-sub-slot layout for a configured
 * (n_tags, n_anchors, guard)" -- see
 * test_produces_a_collision_free_layout_for_configured_n_tags_n_anchors_guard
 * below.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/ztest.h>

#include "ds_twr_response_slot_map.h"
#include "ds_twr_round_schedule.h"

ZTEST_SUITE(ds_twr_round_schedule, NULL, NULL, NULL, NULL, NULL);

static ds_twr_round_schedule_config_t make_config(uint8_t tag_slot_count,
                                                    uint8_t anchor_count,
                                                    uint32_t guard_dtu)
{
    ds_twr_round_schedule_config_t config = {
        .tag_slot_count = tag_slot_count,
        .response_slot_map =
            {
                .anchor_count = anchor_count,
                .base_reply_delay_dtu = 2000000u,
                .sub_slot_duration_dtu = 12800000u, /* ~200 us, ADR-048. */
            },
        .guard_dtu = guard_dtu,
        .poll_airtime_dtu = 6700000u,   /* ~100 us. */
        .final_airtime_dtu = 13400000u, /* ~200 us, upper bound (variable-length frame). */
    };

    return config;
}

/* =============================================================================
 * Rejection cases
 * ========================================================================= */
ZTEST(ds_twr_round_schedule, test_rejects_zero_tag_slot_count)
{
    ds_twr_round_schedule_config_t config = make_config(0, 6, 1000000u);
    ds_twr_round_schedule_t out;

    zassert_equal(ds_twr_round_schedule_create(&config, &out), -EINVAL,
        "tag_slot_count == 0 must be rejected");
}

ZTEST(ds_twr_round_schedule, test_rejects_zero_anchor_count)
{
    ds_twr_round_schedule_config_t config = make_config(24, 0, 1000000u);
    ds_twr_round_schedule_t out;

    zassert_equal(ds_twr_round_schedule_create(&config, &out), -EINVAL,
        "anchor_count == 0 must be rejected");
}

ZTEST(ds_twr_round_schedule, test_rejects_zero_sub_slot_duration)
{
    ds_twr_round_schedule_config_t config = make_config(24, 6, 1000000u);

    config.response_slot_map.sub_slot_duration_dtu = 0;

    ds_twr_round_schedule_t out;

    zassert_equal(ds_twr_round_schedule_create(&config, &out), -EINVAL,
        "sub_slot_duration_dtu == 0 must be rejected");
}

ZTEST(ds_twr_round_schedule, test_rejects_overflowing_round_duration)
{
    ds_twr_round_schedule_config_t config = make_config(24, 6, 1000000u);

    config.response_slot_map.sub_slot_duration_dtu = 0xFFFFFFFFu;

    ds_twr_round_schedule_t out;

    zassert_equal(ds_twr_round_schedule_create(&config, &out), -EINVAL,
        "6 anchors * 0xFFFFFFFF must overflow uint32_t and be rejected, not silently wrap");
}

/* =============================================================================
 * round_duration_dtu matches the documented formula
 * ========================================================================= */
ZTEST(ds_twr_round_schedule, test_round_duration_matches_formula)
{
    ds_twr_round_schedule_config_t config = make_config(
        /*tag_slot_count=*/24, /*anchor_count=*/6, /*guard_dtu=*/1000000u);
    ds_twr_round_schedule_t schedule;
    uint32_t expected;

    zassert_equal(ds_twr_round_schedule_create(&config, &schedule), 0,
        "expected a valid schedule");

    expected = config.poll_airtime_dtu + config.response_slot_map.base_reply_delay_dtu +
               (uint32_t)config.response_slot_map.anchor_count *
                   config.response_slot_map.sub_slot_duration_dtu +
               config.guard_dtu + config.final_airtime_dtu + config.guard_dtu;

    zassert_equal(ds_twr_round_schedule_round_duration_dtu(&schedule), expected,
        "round_duration_dtu must equal poll + base_reply + N*sub_slot + 2*guard + final");
}

/* =============================================================================
 * superframe_duration_dtu = tag_slot_count * round_duration_dtu
 * ========================================================================= */
ZTEST(ds_twr_round_schedule, test_superframe_duration_is_tag_slot_count_times_round_duration)
{
    ds_twr_round_schedule_config_t config = make_config(
        /*tag_slot_count=*/24, /*anchor_count=*/6, /*guard_dtu=*/1000000u);
    ds_twr_round_schedule_t schedule;

    zassert_equal(ds_twr_round_schedule_create(&config, &schedule), 0,
        "expected a valid schedule");

    zassert_equal(ds_twr_round_schedule_superframe_duration_dtu(&schedule),
        (uint32_t)config.tag_slot_count * ds_twr_round_schedule_round_duration_dtu(&schedule),
        "superframe_duration_dtu must equal tag_slot_count * round_duration_dtu");
}

/* =============================================================================
 * response_reply_delay_dtu() forwards to the embedded slot map
 * ========================================================================= */
ZTEST(ds_twr_round_schedule, test_response_reply_delay_forwards_to_the_slot_map)
{
    ds_twr_round_schedule_config_t config = make_config(
        /*tag_slot_count=*/24, /*anchor_count=*/6, /*guard_dtu=*/1000000u);
    ds_twr_round_schedule_t schedule;

    zassert_equal(ds_twr_round_schedule_create(&config, &schedule), 0,
        "expected a valid schedule");

    for (uint8_t i = 0; i < config.response_slot_map.anchor_count; i++) {
        zassert_equal(ds_twr_round_schedule_response_reply_delay_dtu(&schedule, i),
            ds_twr_response_reply_delay_dtu(&config.response_slot_map, i),
            "resp_slot_idx=%u: schedule accessor must forward to the raw slot-map function",
            (unsigned)i);
    }
}

/* =============================================================================
 * Acceptance criterion: a collision-free tag-round / anchor-sub-slot layout
 * for a configured (n_tags, n_anchors, guard). Verifies both levels at once:
 * (1) every tag's round occupies a disjoint [start, start+duration) window
 * of the superframe, and (2) within one round, every anchor's response
 * reply-delay offset is strictly increasing and stays inside the round's
 * response-sub-slot region (i.e. never spills into the guard/FINAL tail
 * reserved after it).
 * ========================================================================= */
ZTEST(ds_twr_round_schedule, test_produces_a_collision_free_layout_for_configured_n_tags_n_anchors_guard)
{
    const uint8_t tag_slot_count = 24;
    const uint8_t anchor_count = 9; /* ADR-048 "Consequences" worked example. */
    const uint32_t guard_dtu = 1000000u;

    ds_twr_round_schedule_config_t config = make_config(tag_slot_count, anchor_count, guard_dtu);
    ds_twr_round_schedule_t schedule;
    uint32_t previous_end;
    uint32_t response_region_end;
    uint32_t previous_delay;

    zassert_equal(ds_twr_round_schedule_create(&config, &schedule), 0,
        "expected a valid schedule");

    /* (1) Tag rounds never overlap. */
    previous_end = 0;
    for (uint8_t tag = 0; tag < tag_slot_count; tag++) {
        uint32_t start = ds_twr_round_schedule_tag_round_start_dtu(&schedule, tag);

        if (tag > 0) {
            zassert_true(start >= previous_end, "tag_slot_idx=%u", (unsigned)tag);
        }
        previous_end = start + ds_twr_round_schedule_round_duration_dtu(&schedule);
    }
    zassert_equal(previous_end, ds_twr_round_schedule_superframe_duration_dtu(&schedule),
        "the last tag round must end exactly at the superframe boundary");

    /* (2) Within a round, every anchor's response reply-delay is strictly
     * increasing (no two anchors share a reply delay) and every one of them
     * fits before the guard/FINAL tail that follows the response sub-slot
     * block (base_reply_delay + anchor_count*sub_slot_duration). */
    response_region_end = config.response_slot_map.base_reply_delay_dtu +
                           (uint32_t)anchor_count * config.response_slot_map.sub_slot_duration_dtu;
    previous_delay = 0;
    for (uint8_t anchor = 0; anchor < anchor_count; anchor++) {
        uint32_t delay = ds_twr_round_schedule_response_reply_delay_dtu(&schedule, anchor);

        if (anchor > 0) {
            zassert_true(delay > previous_delay, "resp_slot_idx=%u", (unsigned)anchor);
        }
        zassert_true(delay < response_region_end, "resp_slot_idx=%u", (unsigned)anchor);
        previous_delay = delay;
    }
}

/* =============================================================================
 * The stored config accessor returns exactly what was passed in
 * ========================================================================= */
ZTEST(ds_twr_round_schedule, test_config_accessor_returns_what_was_passed_in)
{
    ds_twr_round_schedule_config_t config = make_config(24, 6, 1000000u);
    ds_twr_round_schedule_t schedule;

    zassert_equal(ds_twr_round_schedule_create(&config, &schedule), 0,
        "expected a valid schedule");

    zassert_equal(schedule.config.tag_slot_count, config.tag_slot_count,
        "tag_slot_count must round-trip unchanged");
    zassert_equal(schedule.config.response_slot_map.anchor_count,
        config.response_slot_map.anchor_count, "anchor_count must round-trip unchanged");
    zassert_equal(schedule.config.guard_dtu, config.guard_dtu,
        "guard_dtu must round-trip unchanged");
}
