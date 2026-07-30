/*! ----------------------------------------------------------------------------
 * @file    ds_twr_response_slot_map.h
 * @brief   DS-TWR tracking: anchor response sub-slot map (ADR-048 §2/§7,
 *          UWB-370 -- ported intact from FUNDAMENTALS_ANCHOR's
 *          src/twr/ds_twr_response_slot_map.hpp, UWB-359).
 *
 * The timing contract between the coordinator/scheduler
 * (ds_twr_coordinator.h, anchor_firmware/src/) and each anchor's (future,
 * UWB-369) DS-TWR tracking responder: given this installation's
 * anchor_count and the provisioned sub_slot_duration_dtu/base_reply_delay_dtu,
 * this header computes the DW1000 delayed-TX reply delay (device time
 * units, relative to this anchor's own POLL RX timestamp T2) that anchor
 * index @c resp_slot_idx (contracts/uwb v0.7's uwb_track_resp_payload_t
 * .resp_slot_idx, DS-TWR tracking frame family) must use.
 *
 * ADR-048 §2/§7: a DS-TWR tracking round is tag-initiated, one-to-many --
 * every provisioned anchor answers the same broadcast TRACK_POLL, each in
 * its own scheduled response sub-slot, so the N unicast RESPONSE frames
 * never collide on air. This is the pure, radio-free description of that
 * sub-slot layout.
 *
 * Deliberately header-only and dependency-free (no deca_driver/radio/
 * uwb_frames.h includes, no .c file) -- same design as the ported C++
 * original -- so a future responder module (UWB-369) can #include just this
 * file without pulling in the coordinator's TX machinery. The functions
 * below are trivial arithmetic; `static inline` avoids a translation-unit
 * for what amounts to two one-line expressions, matching this repo's
 * C-idiomatic equivalent of the original's `constexpr` free functions (a C
 * header cannot have ODR issues the way a C++ header importing the same
 * inline function into multiple TUs could -- each TU simply gets its own
 * copy, which the compiler is free to fold/inline away).
 *
 * Port notes (C++ -> C):
 *   - `anchor::twr::DsTwrResponseSlotMapConfig` -> ds_twr_response_slot_map_config_t.
 *   - `dsTwrResponseReplyDelayDtu()` -> ds_twr_response_reply_delay_dtu().
 *   - `dsTwrResponseSlotsCollide()`  -> ds_twr_response_slots_collide().
 *   - Default member initialisers (`= 0`) become a zero-initialised struct
 *     (C aggregate `= {0}` / static storage), the usual C equivalent.
 *   Behaviour and the formulas themselves are unchanged.
 *
 * -----------------------------------------------------------------------
 * On-hardware bring-up
 * -----------------------------------------------------------------------
 * None needed -- this header is pure arithmetic with no radio access of its
 * own. It is exercised entirely by tests/ds_twr_response_slot_map/ on the
 * 'unit_testing' platform.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#ifndef DS_TWR_RESPONSE_SLOT_MAP_H_
#define DS_TWR_RESPONSE_SLOT_MAP_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Provisioned response sub-slot layout for one DS-TWR tracking round
 *        (ADR-048 §2/§7).
 *
 * Same "plain struct, provisioning-time constant" pattern as this repo's
 * other radio-timing config structs (e.g. twr_initiator_config_t) -- the
 * loader that would populate this from a real installation/CONFIG message
 * is a separate, not-yet-built concern (see ds_twr_coordinator.h).
 */
typedef struct {
    /** N: number of provisioned anchor responders in this installation.
     *  contracts/uwb's UWB_TRACK_FINAL_MAX_RESPONSES (14) upper-bounds this
     *  (the tag's TRACK_FINAL response[] list can carry at most that many
     *  entries); ADR-048 "Consequences" worked example is 6-9 anchors.
     *  Every valid resp_slot_idx satisfies 0 <= resp_slot_idx < anchor_count. */
    uint8_t anchor_count;

    /** Reply delay (DW1000 device time units, ~15.65 ps/tick) from this
     *  anchor's own POLL RX timestamp (T2) to sub-slot 0's scheduled
     *  RESPONSE TX (T3) -- the same role
     *  CONFIG_UWB_TWR_RESP_REPLY_DELAY_DTU plays for the Phase-1
     *  calibration responder, but here it is the START of a sequence of N
     *  sub-slots rather than a single fixed delay. Must leave enough
     *  headroom after T2 for RX-to-TX turnaround + POLL frame processing
     *  (contracts/uwb: "typical: 1-3 ms"). */
    uint32_t base_reply_delay_dtu;

    /** Spacing (DW1000 device time units) between consecutive anchors'
     *  scheduled RESPONSE TX instants. Must be >= one RESPONSE frame's
     *  on-air time plus a guard interval for the layout to actually be
     *  collision-free on air -- ds_twr_response_slots_collide() below
     *  checks that invariant against a caller-supplied minimum span (the
     *  exact on-air time is a PHY/bitrate empirical bring-up detail,
     *  deliberately kept out of this header). ADR-048 "Consequences" rough
     *  airtime budget is "~200 us per framed sub-slot incl. guard". */
    uint32_t sub_slot_duration_dtu;
} ds_twr_response_slot_map_config_t;

/**
 * @brief The DW1000 delayed-TX reply delay (device time units) anchor
 *        @p resp_slot_idx (0-based, contracts/uwb uwb_track_resp_payload_t's
 *        resp_slot_idx field) must add to its own locally-measured POLL RX
 *        timestamp (T2) via dw1000_delayed_tx_time() when replying to a
 *        TRACK_POLL -- i.e. this anchor's RESPONSE is scheduled at
 *        T3 = dw1000_delayed_tx_time(T2, ds_twr_response_reply_delay_dtu(
 *        config, resp_slot_idx)). Every anchor computes its own T3
 *        independently from its own locally-measured T2; no anchor-to-anchor
 *        coordination happens at runtime -- collision-freedom is a static
 *        property of this formula (see ds_twr_response_slots_collide()
 *        below), not something negotiated per round.
 *
 * @p resp_slot_idx must be < config->anchor_count -- out-of-range indices
 * are a caller/provisioning bug, not a runtime condition this pure function
 * detects (mirrors this repo's other slot-index modules, e.g.
 * uwb_slot_timing.h's slot_idx / slot_count convention).
 *
 * @param config          Provisioned sub-slot layout. Must not be NULL.
 * @param resp_slot_idx   This anchor's 0-based response sub-slot index.
 * @return  base_reply_delay_dtu + resp_slot_idx * sub_slot_duration_dtu.
 */
static inline uint32_t ds_twr_response_reply_delay_dtu(
    const ds_twr_response_slot_map_config_t *config, uint8_t resp_slot_idx)
{
    return config->base_reply_delay_dtu +
           (uint32_t)resp_slot_idx * config->sub_slot_duration_dtu;
}

/**
 * @brief True iff @p config's sub_slot_duration_dtu is too small to fit one
 *        RESPONSE frame's on-air time (@p min_slot_span_dtu, caller-computed
 *        from the actual RESPONSE frame size + a chosen guard interval --
 *        this header stays radio/PHY-timing-constant-free per its own doc
 *        comment above) without two consecutive anchors' RESPONSE windows
 *        overlapping on air.
 *
 * A zero- or single-anchor map trivially never collides.
 *
 * @param config             Provisioned sub-slot layout. Must not be NULL.
 * @param min_slot_span_dtu  Minimum collision-free spacing, in DW1000 time
 *                            units (caller-computed; see doc comment above).
 * @return  true if config->anchor_count > 1 and
 *          config->sub_slot_duration_dtu < min_slot_span_dtu.
 */
static inline bool ds_twr_response_slots_collide(
    const ds_twr_response_slot_map_config_t *config, uint32_t min_slot_span_dtu)
{
    return config->anchor_count > 1u && config->sub_slot_duration_dtu < min_slot_span_dtu;
}

#ifdef __cplusplus
}
#endif

#endif /* DS_TWR_RESPONSE_SLOT_MAP_H_ */
