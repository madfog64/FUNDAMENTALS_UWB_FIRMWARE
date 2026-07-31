/*! ----------------------------------------------------------------------------
 * @file    test_ds_twr_response_slot_map.c
 * @brief   ztest suite: DS-TWR response sub-slot map (UWB-370).
 *
 * Ported from FUNDAMENTALS_ANCHOR's
 * tests/test_ds_twr_response_slot_map.cpp (UWB-359) -- same test names/
 * intent, translated from gtest/C++ to ztest/C. Pure math tests for
 * ds_twr_response_reply_delay_dtu() / ds_twr_response_slots_collide()
 * (ADR-048 Sec2/Sec7) -- no SPI/DW1000/threads involved. This is the
 * interface a future DS-TWR tracking responder (UWB-369) is expected to
 * consume for its scheduled RESPONSE reply delay; these tests pin down its
 * exact behaviour so the two line up at integration.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <stdint.h>

#include <zephyr/ztest.h>

#include "ds_twr_response_slot_map.h"

ZTEST_SUITE(ds_twr_response_slot_map, NULL, NULL, NULL, NULL, NULL);

/* =============================================================================
 * Reply delay = base + resp_slot_idx * spacing
 * ========================================================================= */
ZTEST(ds_twr_response_slot_map, test_reply_delay_is_base_plus_index_times_spacing)
{
    ds_twr_response_slot_map_config_t config = {
        .anchor_count = 6,
        .base_reply_delay_dtu = 1000000u,
        .sub_slot_duration_dtu = 50000u,
    };

    zassert_equal(ds_twr_response_reply_delay_dtu(&config, 0), 1000000u,
        "resp_slot_idx=0 must equal base_reply_delay_dtu");
    zassert_equal(ds_twr_response_reply_delay_dtu(&config, 1), 1050000u,
        "resp_slot_idx=1 must equal base + 1*spacing");
    zassert_equal(ds_twr_response_reply_delay_dtu(&config, 5), 1250000u,
        "resp_slot_idx=5 must equal base + 5*spacing");
}

/* =============================================================================
 * Every anchor gets a distinct, monotonically increasing reply delay
 * ========================================================================= */
ZTEST(ds_twr_response_slot_map, test_every_anchor_gets_a_distinct_monotonic_reply_delay)
{
    ds_twr_response_slot_map_config_t config = {
        .anchor_count = 9, /* ADR-048 "Consequences" worked example. */
        .base_reply_delay_dtu = 2000000u,
        .sub_slot_duration_dtu = 12800000u, /* ~200 us/sub-slot, per ADR-048. */
    };
    uint32_t previous = 0;

    for (uint8_t i = 0; i < config.anchor_count; i++) {
        uint32_t delay = ds_twr_response_reply_delay_dtu(&config, i);

        if (i > 0) {
            zassert_true(delay > previous,
                "resp_slot_idx=%u: expected a strictly greater reply delay than the previous slot",
                (unsigned)i);
        }
        previous = delay;
    }
}

/* =============================================================================
 * Collision detection: sub-slot narrower than the required span
 * ========================================================================= */
ZTEST(ds_twr_response_slot_map, test_collide_detects_sub_slot_narrower_than_required_span)
{
    ds_twr_response_slot_map_config_t config = {
        .anchor_count = 4,
        .base_reply_delay_dtu = 1000000u,
        .sub_slot_duration_dtu = 10000u,
    };

    zassert_true(ds_twr_response_slots_collide(&config, /*min_slot_span_dtu=*/10001u),
        "sub_slot_duration_dtu one tick narrower than min_slot_span_dtu must collide");
    zassert_false(ds_twr_response_slots_collide(&config, /*min_slot_span_dtu=*/10000u),
        "sub_slot_duration_dtu exactly equal to min_slot_span_dtu must not collide");
    zassert_false(ds_twr_response_slots_collide(&config, /*min_slot_span_dtu=*/9999u),
        "sub_slot_duration_dtu wider than min_slot_span_dtu must not collide");
}

/* =============================================================================
 * A single- or zero-anchor map never collides
 * ========================================================================= */
ZTEST(ds_twr_response_slot_map, test_single_or_zero_anchor_never_collides)
{
    ds_twr_response_slot_map_config_t single = {
        .anchor_count = 1,
        .base_reply_delay_dtu = 0,
        .sub_slot_duration_dtu = 1u, /* pathologically narrow -- still fine. */
    };

    zassert_false(ds_twr_response_slots_collide(&single, /*min_slot_span_dtu=*/1000000u),
        "a single-anchor map has nothing to collide with, regardless of sub_slot_duration_dtu");

    ds_twr_response_slot_map_config_t none = {
        .anchor_count = 0,
        .base_reply_delay_dtu = 0,
        .sub_slot_duration_dtu = 0,
    };

    zassert_false(ds_twr_response_slots_collide(&none, /*min_slot_span_dtu=*/1000000u),
        "a zero-anchor map has nothing to collide with");
}
