/*! ----------------------------------------------------------------------------
 * @file    ds_twr_round_schedule.c
 * @brief   DS-TWR tracking: coordinator-side tag-round / superframe layout
 *          (UWB-370). See ds_twr_round_schedule.h for the full API doc and
 *          port notes.
 *
 * Pure arithmetic -- no deca_driver calls, no radio, no timers. Ported from
 * FUNDAMENTALS_ANCHOR's src/twr/ds_twr_round_schedule.cpp (UWB-359);
 * behaviour is unchanged, only the std::optional-returning static factory
 * became an int-returning function with an out-parameter (this repo's usual
 * C idiom).
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include "ds_twr_round_schedule.h"

/* Largest value a uint32_t can hold -- used as the overflow ceiling for both
 * the round-duration and superframe-duration accumulations below. */
#define DS_TWR_ROUND_SCHEDULE_UINT32_MAX ((uint64_t)0xFFFFFFFFULL)

int ds_twr_round_schedule_create(const ds_twr_round_schedule_config_t *config,
                                  ds_twr_round_schedule_t *out)
{
    uint64_t round_duration_u64;
    uint64_t superframe_duration_u64;

    if (config == NULL || out == NULL) {
        return -EINVAL;
    }

    if (config->tag_slot_count == 0u || config->response_slot_map.anchor_count == 0u ||
        config->response_slot_map.sub_slot_duration_dtu == 0u) {
        return -EINVAL;
    }

    /* Accumulate in uint64_t so a pathological (but not obviously-invalid)
     * config that would overflow the uint32_t DW1000 device-time-unit
     * domain is rejected here, rather than silently wrapping into a
     * colliding layout downstream. */
    round_duration_u64 =
        (uint64_t)config->poll_airtime_dtu +
        (uint64_t)config->response_slot_map.base_reply_delay_dtu +
        (uint64_t)config->response_slot_map.anchor_count *
            (uint64_t)config->response_slot_map.sub_slot_duration_dtu +
        (uint64_t)config->guard_dtu + (uint64_t)config->final_airtime_dtu +
        (uint64_t)config->guard_dtu;

    if (round_duration_u64 == 0u || round_duration_u64 > DS_TWR_ROUND_SCHEDULE_UINT32_MAX) {
        return -EINVAL;
    }

    superframe_duration_u64 = (uint64_t)config->tag_slot_count * round_duration_u64;
    if (superframe_duration_u64 > DS_TWR_ROUND_SCHEDULE_UINT32_MAX) {
        return -EINVAL;
    }

    out->config = *config;
    out->round_duration_dtu = (uint32_t)round_duration_u64;
    out->superframe_duration_dtu = (uint32_t)superframe_duration_u64;

    return 0;
}
