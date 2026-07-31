/*! ----------------------------------------------------------------------------
 * @file    ds_twr_config_schedule.c
 * @brief   Single-source seam: anchor-link CONFIG -> ds_twr_round_schedule_t
 *          (UWB-386). See ds_twr_config_schedule.h for the full API doc and
 *          the single-source rationale.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include "ds_twr_config_schedule.h"

#include <errno.h>
#include <stdint.h>

/*
 * Convert a wire-carried microsecond duration (CONFIG's ds_twr-mode
 * slot_duration_us / guard_time_us) into DW1000 time units (DTU).
 *
 * 1 DTU = 1 / (128 x 499.2 MHz) s (deca_device_api.h's DWT_TIME_UNITS), so
 * 1 us = 128 x 499.2 = 63897.6 DTU -- a non-integer ratio. Computed as
 * (us * 638976) / 10 to stay in exact 64-bit integer arithmetic (matches the
 * ratio to one decimal place), same conversion uwb_join_track.c's
 * us_to_slot_duration_dtu() already applies to the (unrelated) TDoA TDMA
 * slot -- see this file's header comment for why that helper isn't reused
 * directly.
 */
static uint32_t us_to_dtu(uint16_t us)
{
    uint64_t dtu = ((uint64_t)us * 638976ULL) / 10ULL;

    /* Defensive clamp: us is 16-bit (max 65535), so dtu is already just
     * under UINT32_MAX (~4.19e9 vs ~4.29e9) and cannot realistically
     * overflow -- clamp rather than silently truncate on a 32-bit
     * assignment if that ever changes (mirrors
     * uwb_join_track.c's us_to_slot_duration_dtu()). */
    if (dtu > (uint64_t)UINT32_MAX) {
        dtu = (uint64_t)UINT32_MAX;
    }

    return (uint32_t)dtu;
}

int ds_twr_config_schedule_from_config(const anchor_link_config_t *cfg,
                                        ds_twr_round_schedule_t *out)
{
    ds_twr_round_schedule_config_t schedule_config;

    if (cfg == NULL || out == NULL) {
        return -EINVAL;
    }

    if (cfg->positioning_mode != ANCHOR_LINK_POSITIONING_MODE_DS_TWR) {
        /* slot_count/slot_duration_us/guard_time_us carry the unrelated
         * tdoa-mode TDMA tag-blink meaning in this case -- building a
         * ds_twr schedule from them would be meaningless (see anchor_link.h
         * CONFIG doc block / README.md's "ds_twr-mode timing-field
         * semantics"). */
        return -EINVAL;
    }

    schedule_config.tag_slot_count = cfg->tag_slot_count;
    schedule_config.response_slot_map.anchor_count = cfg->slot_count;
    schedule_config.response_slot_map.base_reply_delay_dtu = cfg->base_reply_delay_dtu;
    schedule_config.response_slot_map.sub_slot_duration_dtu =
        us_to_dtu(cfg->slot_duration_us);
    schedule_config.guard_dtu = us_to_dtu(cfg->guard_time_us);
    schedule_config.poll_airtime_dtu = cfg->poll_airtime_dtu;
    schedule_config.final_airtime_dtu = cfg->final_airtime_dtu;

    return ds_twr_round_schedule_create(&schedule_config, out);
}
