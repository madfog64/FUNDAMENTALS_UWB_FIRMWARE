/*! ----------------------------------------------------------------------------
 * @file    ds_twr_config_schedule.h
 * @brief   Single-source seam: anchor-link CONFIG -> ds_twr_round_schedule_t
 *          (UWB-386, ADR-048 SS2, contracts/anchor-link v0.4/UWB-385).
 *
 * -----------------------------------------------------------------------
 * Why this file exists (the UWB-384 review's single-source requirement)
 * -----------------------------------------------------------------------
 * Before this ticket, ds_twr_coordinator.h's beacon cadence and
 * ds_twr_responder.c's RESPONSE reply delay each derived their own
 * base_reply_delay_dtu / sub_slot_duration_dtu from TWO INDEPENDENT sources
 * (the coordinator side had no schedule at all -- src/main.c drove the
 * beacon off a flat Kconfig cadence -- while the responder read its own pair
 * of Kconfig knobs, CONFIG_UWB_DS_TWR_RESPONSE_BASE_REPLY_DELAY_DTU /
 * CONFIG_UWB_DS_TWR_RESPONSE_SUB_SLOT_DURATION_DTU). Feeding those two knobs
 * a different value than whatever the coordinator/scheduler assumed was
 * exactly UWB-384's bug (RESPONSEs landing outside the coordinator's
 * reserved sub-slot) -- fixed for the responder's *internal* T3 formula in
 * UWB-384, but the coordinator and responder still had no shared runtime
 * source of truth for base/sub-slot until this ticket.
 *
 * This header is that shared source of truth: ONE pure function,
 * ds_twr_config_schedule_from_config(), that both the coordinator cadence
 * logic and the DS-TWR responder dispatch (both in anchor_firmware/src/
 * main.c) call to build the identical ds_twr_round_schedule_t (drivers/
 * dw1000/ds_twr_round_schedule.h, UWB-370) from the SAME anchor-link CONFIG
 * fields (contracts/anchor-link v0.4, UWB-385) -- tag_slot_count,
 * base_reply_delay_dtu, poll_airtime_dtu, final_airtime_dtu, plus the
 * already-present slot_count/slot_duration_us/guard_time_us (which carry
 * ds_twr-mode-specific meanings -- see anchor_link.h's CONFIG payload doc
 * block / contracts/anchor-link/README.md's "ds_twr-mode timing-field
 * semantics" section). Since main.c calls this function exactly once per
 * applied CONFIG and hands the SAME resulting ds_twr_round_schedule_t to
 * both consumers, coordinator/responder divergence is structurally
 * impossible -- there is only one place this conversion happens.
 *
 * -----------------------------------------------------------------------
 * us -> dtu conversion
 * -----------------------------------------------------------------------
 * slot_duration_us (the ds_twr-mode "one anchor RESPONSE sub-slot"
 * duration) and guard_time_us are carried on the wire in microseconds;
 * ds_twr_round_schedule_config_t needs both in DW1000 time units (DTU).
 * us_to_dtu() below uses the same 1 us = 63897.6 DTU ratio (computed as
 * (us * 638976) / 10 to stay in exact 64-bit integer arithmetic) that
 * uwb_join_track.c's us_to_slot_duration_dtu() already uses for the TDoA
 * TDMA slot -- same conversion, same rounding rationale (guard-band slack
 * absorbs the sub-DTU remainder this drops), duplicated here rather than
 * shared because uwb_join_track.c's helper is file-static and this is a
 * different wire field (CONFIG's ds_twr-mode slot_duration_us/
 * guard_time_us, not the join-adopted SLOT_ASSIGNMENT's TDMA
 * slot_duration_us).
 *
 * -----------------------------------------------------------------------
 * Pre-CONFIG-schedule bring-up fallback (NOT this header's concern)
 * -----------------------------------------------------------------------
 * ds_twr_config_schedule_from_config() returns -EINVAL (via
 * ds_twr_round_schedule_create()) for a CONFIG whose schedule fields are
 * still all-zero -- e.g. a gateway that has not yet been upgraded to
 * populate them (UWB-387). main.c is responsible for falling back to the
 * Kconfig bring-up defaults (CONFIG_UWB_DS_TWR_COORDINATOR_BEACON_INTERVAL_MS
 * / CONFIG_UWB_DS_TWR_RESPONSE_BASE_REPLY_DELAY_DTU /
 * CONFIG_UWB_DS_TWR_RESPONSE_SUB_SLOT_DURATION_DTU -- see drivers/dw1000/
 * Kconfig's updated doc comments) in that case; this header only builds the
 * schedule when the CONFIG fields are actually usable.
 *
 * Deliberately header-only-adjacent but WITH a .c file (unlike
 * ds_twr_response_slot_map.h): the us_to_dtu conversion + validation
 * ordering is more than a one-line expression and this repo's convention
 * (see ds_twr_round_schedule.h) is a .c file once that's true.
 *
 * -----------------------------------------------------------------------
 * On-hardware bring-up
 * -----------------------------------------------------------------------
 * None needed -- pure arithmetic over an anchor_link_config_t already
 * decoded elsewhere (anchor_link_codec.c), no radio access of its own.
 * Exercised entirely by tests/ds_twr_config_schedule/ on the 'unit_testing'
 * platform.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#ifndef DS_TWR_CONFIG_SCHEDULE_H_
#define DS_TWR_CONFIG_SCHEDULE_H_

#include <stdint.h>

#include "anchor_link_codec.h"
#include "ds_twr_round_schedule.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Build a ds_twr_round_schedule_t from a decoded anchor-link CONFIG
 *        payload (contracts/anchor-link v0.4, UWB-385) -- the single
 *        conversion point both the DS-TWR coordinator (beacon cadence) and
 *        every DS-TWR responder (RESPONSE reply-delay schedule) must call,
 *        so they can never disagree (see this header's top-of-file doc).
 *
 * @p cfg->slot_count becomes the schedule's response_slot_map.anchor_count,
 * @p cfg->slot_duration_us (converted to DTU) becomes
 * response_slot_map.sub_slot_duration_dtu, and @p cfg->base_reply_delay_dtu
 * is passed through unchanged -- exactly the fields
 * ds_twr_response_reply_delay_dtu() (ds_twr_response_slot_map.h) consumes,
 * so a caller holding the resulting schedule can pass
 * &out->config.response_slot_map straight to ds_twr_responder_run_once().
 *
 * @param cfg     Decoded CONFIG payload. Must not be NULL. Only meaningful
 *                when cfg->positioning_mode == ANCHOR_LINK_POSITIONING_MODE_DS_TWR
 *                -- rejected (-EINVAL) otherwise, since slot_count/
 *                slot_duration_us/guard_time_us carry unrelated tdoa-mode
 *                TDMA meanings in that case (see anchor_link.h's CONFIG doc
 *                block).
 * @param[out] out  Populated on success. Must not be NULL. Left untouched on
 *                  failure.
 * @return  0        Success; *out is a valid schedule.
 * @return  -EINVAL  NULL cfg/out, cfg->positioning_mode is not ds_twr, or the
 *                    CONFIG's schedule fields don't describe a valid
 *                    schedule (see ds_twr_round_schedule_create(), e.g.
 *                    tag_slot_count == 0 -- the all-zero case a CONFIG from
 *                    a pre-UWB-387 gateway produces). Callers must fall back
 *                    to a documented pre-CONFIG-schedule bring-up default in
 *                    this case (main.c's apply_config()), not treat this as
 *                    a fatal error.
 */
int ds_twr_config_schedule_from_config(const anchor_link_config_t *cfg,
                                        ds_twr_round_schedule_t *out);

#ifdef __cplusplus
}
#endif

#endif /* DS_TWR_CONFIG_SCHEDULE_H_ */
