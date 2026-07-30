/*! ----------------------------------------------------------------------------
 * @file    ds_twr_round_schedule.h
 * @brief   DS-TWR tracking: coordinator-side tag-round / superframe layout
 *          (ADR-048 §2/§7, ADR-001 §superframe, UWB-370 -- ported from
 *          FUNDAMENTALS_ANCHOR's src/twr/ds_twr_round_schedule.hpp, UWB-359).
 *
 * Pure, host-testable coordinator-side layout of one DS-TWR tracking
 * superframe cycle: how long each tag's ranging round takes, where each
 * tag's round starts relative to the coordinator's schedule beacon, and how
 * long the full cycle is. No DW1000/radio I/O -- reuses
 * ds_twr_response_slot_map.h's sub-slot map verbatim, so a responder
 * anchor's (future, UWB-369) answer to a given TRACK_POLL and this
 * schedule's notion of that tag's round always agree.
 *
 * This module does not itself trigger anything on the radio --
 * ds_twr_coordinator.h (anchor_firmware/src/) is the (future) driver that
 * would call ds_twr_round_schedule_tag_round_start_dtu()/
 * ds_twr_round_schedule_superframe_duration_dtu() from a periodic cycle
 * loop, once CONFIG carries enough of this schedule's inputs
 * (tag_slot_count, poll/final airtime, guard) to construct it -- today,
 * like the ported C++ original, this module is exercised directly by unit
 * tests pending that wiring (see ds_twr_coordinator.h's own doc comment for
 * what IS wired today: the beacon's cadence is a separate, empirical
 * Kconfig knob, not yet derived from this schedule).
 *
 * Port notes (C++ -> C):
 *   - `anchor::twr::DsTwrRoundScheduleConfig` -> ds_twr_round_schedule_config_t.
 *   - `anchor::twr::DsTwrRoundSchedule` (a class wrapping config + two
 *     derived fields, with a `static create()` factory returning
 *     `std::optional`) -> ds_twr_round_schedule_t (a plain struct) plus
 *     ds_twr_round_schedule_create(), which returns an int status (0 /
 *     -EINVAL) and fills an out-parameter -- this repo's usual C idiom for
 *     "may fail to construct" (see e.g. anchor_link_codec_decode_config()).
 *   - Accessor methods (roundDurationDtu() etc.) -> ds_twr_round_schedule_*()
 *     `static inline` free functions taking `const ds_twr_round_schedule_t *`.
 *   The overflow-safe uint64_t accumulation and the "reject rather than
 *   silently wrap" validation are unchanged from the C++ original.
 *
 * -----------------------------------------------------------------------
 * On-hardware bring-up
 * -----------------------------------------------------------------------
 * None needed -- this module is pure arithmetic with no radio access of its
 * own. It is exercised entirely by tests/ds_twr_round_schedule/ on the
 * 'unit_testing' platform.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#ifndef DS_TWR_ROUND_SCHEDULE_H_
#define DS_TWR_ROUND_SCHEDULE_H_

#include <stdint.h>

#include "ds_twr_response_slot_map.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Provisioned layout parameters for one DS-TWR tracking superframe
 *        cycle.
 *
 * Same "plain struct, provisioning-time constant" pattern as
 * ds_twr_response_slot_map_config_t -- the loader that would produce this
 * from real installation config is a separate, not-yet-built concern.
 */
typedef struct {
    /** Tag TDMA slot capacity for this superframe (ADR-001 §superframe,
     *  mirrors uwb_slot_timing.h's slot_count) -- one DS-TWR ranging round
     *  per registered tag slot, per cycle. */
    uint8_t tag_slot_count;

    /** The response sub-slot layout every tag's round embeds
     *  (ds_twr_response_slot_map.h) -- shared verbatim with whatever
     *  anchor responder module (UWB-369) computes its own reply delay
     *  from, so this schedule's notion of "how long the response sub-slots
     *  take" and a responder's actual scheduled replies can never disagree. */
    ds_twr_response_slot_map_config_t response_slot_map;

    /** Guard interval (DW1000 device time units) reserved twice per round:
     *  once between the last response sub-slot and the tag's FINAL, and
     *  once after FINAL before the next tag's round begins. Empirical
     *  bring-up parameter, the same role dw1000_ranging's antenna delay and
     *  the TWR responder's reply delay play. */
    uint32_t guard_dtu;

    /** Conservative upper-bound on-air duration (DW1000 device time units)
     *  of one TRACK_POLL broadcast, used only to size the round -- NOT
     *  applied to any individual TX schedule (the tag's own initiator role,
     *  twr_initiator.c, owns actually timing its POLL transmission). */
    uint32_t poll_airtime_dtu;

    /** Conservative upper-bound on-air duration (DW1000 device time units)
     *  of one TRACK_FINAL broadcast. contracts/uwb's TRACK_FINAL is the
     *  system's first variable-length frame (its response[] list grows
     *  with the number of anchors the tag heard), so this must cover the
     *  worst-case (UWB_TRACK_FINAL_MAX_RESPONSES-sized) frame, not just the
     *  fixed portion. */
    uint32_t final_airtime_dtu;
} ds_twr_round_schedule_config_t;

/**
 * @brief A successfully constructed DS-TWR round schedule -- the config
 *        plus its two derived, overflow-checked durations.
 *
 * Populate via ds_twr_round_schedule_create(); do not fill this struct's
 * derived fields directly.
 */
typedef struct {
    ds_twr_round_schedule_config_t config;
    uint32_t round_duration_dtu;
    uint32_t superframe_duration_dtu;
} ds_twr_round_schedule_t;

/**
 * @brief Validate @p config and compute the derived round/superframe
 *        durations.
 *
 * Rejects (returns -EINVAL, leaves *out untouched) rather than constructing
 * a schedule that would silently produce a zero-length or nonsensical
 * round, for any of:
 *   - config.tag_slot_count == 0
 *   - config.response_slot_map.anchor_count == 0
 *   - config.response_slot_map.sub_slot_duration_dtu == 0
 *   - the round duration (poll_airtime_dtu + base_reply_delay_dtu +
 *     anchor_count*sub_slot_duration_dtu + guard_dtu + final_airtime_dtu +
 *     guard_dtu) overflowing uint32_t
 *   - the superframe duration (tag_slot_count * round_duration_dtu)
 *     overflowing uint32_t
 *
 * All accumulation happens in uint64_t internally so an overflow is
 * detected and rejected rather than silently wrapping into a colliding
 * layout downstream.
 *
 * @param config   Layout parameters (copied into *out on success).
 * @param[out] out  Populated on success. Must not be NULL. Left untouched
 *                   on failure.
 * @return  0        Success; *out is valid.
 * @return  -EINVAL  NULL out, or config is invalid/would overflow as above.
 */
int ds_twr_round_schedule_create(const ds_twr_round_schedule_config_t *config,
                                  ds_twr_round_schedule_t *out);

/**
 * @brief One tag's full ranging round, in device time units: POLL airtime +
 *        the response sub-slot map's base reply delay + N response
 *        sub-slots (anchor_count * sub_slot_duration_dtu) + a guard + FINAL
 *        airtime + a second guard before the next tag's round. Every tag's
 *        round is the same fixed duration -- provisioned, not negotiated
 *        per round.
 */
static inline uint32_t ds_twr_round_schedule_round_duration_dtu(
    const ds_twr_round_schedule_t *schedule)
{
    return schedule->round_duration_dtu;
}

/**
 * @brief Offset (device time units) from the coordinator's schedule beacon
 *        (cycle start) to the start of @p tag_slot_idx's ranging round --
 *        tag_slot_idx * round_duration_dtu. 0-based. @p tag_slot_idx must
 *        be < schedule->config.tag_slot_count (out-of-range indices are a
 *        caller bug, not a runtime condition this pure function detects --
 *        same convention as ds_twr_response_reply_delay_dtu()'s
 *        resp_slot_idx).
 */
static inline uint32_t ds_twr_round_schedule_tag_round_start_dtu(
    const ds_twr_round_schedule_t *schedule, uint8_t tag_slot_idx)
{
    return (uint32_t)tag_slot_idx * schedule->round_duration_dtu;
}

/**
 * @brief Total superframe cycle duration (device time units):
 *        tag_slot_count * round_duration_dtu. The natural value for a
 *        (future) periodic cycle driver to feed into
 *        ds_twr_coordinator_config_t::period_dtu once CONFIG carries this
 *        schedule's inputs (see this header's top-of-file "not yet wired"
 *        note).
 */
static inline uint32_t ds_twr_round_schedule_superframe_duration_dtu(
    const ds_twr_round_schedule_t *schedule)
{
    return schedule->superframe_duration_dtu;
}

/**
 * @brief The response sub-slot map embedded in this schedule -- forwards to
 *        ds_twr_response_reply_delay_dtu() (ds_twr_response_slot_map.h) so
 *        callers holding a ds_twr_round_schedule_t don't need a second copy
 *        of the config to compute a responder's reply delay.
 */
static inline uint32_t ds_twr_round_schedule_response_reply_delay_dtu(
    const ds_twr_round_schedule_t *schedule, uint8_t resp_slot_idx)
{
    return ds_twr_response_reply_delay_dtu(&schedule->config.response_slot_map,
                                            resp_slot_idx);
}

#ifdef __cplusplus
}
#endif

#endif /* DS_TWR_ROUND_SCHEDULE_H_ */
