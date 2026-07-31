/*! ----------------------------------------------------------------------------
 * @file    ds_twr_responder.h
 * @brief   DS-TWR tracking responder state machine, anchor side (UWB-369,
 *          ADR-048 SS3, contracts/uwb v0.7).
 *
 * Port of FUNDAMENTALS_ANCHOR's UWB-358 (`ds_twr_range.hpp` / `.cpp`) range
 * formula, adapted to this firmware's DW1000 driver + hardware RX-timestamp
 * path instead of deca_driver-over-SPI, PLUS the anchor-side (responder)
 * half of the TRACK_POLL/RESPONSE/FINAL exchange (contracts/uwb's
 * uwb_frames.h SS"DS-TWR tracking frames").
 *
 * A DS-TWR *tracking* round is tag-initiated, one-to-many (uwb_frames.h):
 *
 *   Tag (initiator)                        This anchor (responder, scheduled)
 *   ───────────────                        ────────────────────────────────
 *   TX POLL (broadcast) ── T1 ───────────► RX POLL → T2 = local RX timestamp
 *                                           TX RESPONSE (unicast, in this
 *                                           anchor's provisioned response
 *                                           sub-slot) ── T3
 *   RX RESPONSE ── T4 ◄────────────────────
 *   TX FINAL (broadcast) ── T5 ──────────► RX FINAL → T6 = local RX timestamp
 *   [FINAL carries T1, T5, and the list of                (local)
 *    (anchor_addr, T4) pairs the tag heard
 *    responses from]
 *
 * ds_twr_responder_run_once() composes:
 *   - dw1000_ranging.c's dw1000_rx() / dw1000_tx_at() / dw1000_delayed_tx_time()
 *     (UWB-231, reused unchanged from the tag's calibration responder).
 *   - ds_twr_response_slot_map.h's ds_twr_response_reply_delay_dtu()
 *     (UWB-370's shared coordinator/responder seam) to schedule T3 in this
 *     anchor's response sub-slot:
 *     T3 = T2 + base_reply_delay_dtu + resp_slot_idx * sub_slot_duration_dtu.
 *     UWB-384 fixed this formula's shape (a nonzero base delay, the right
 *     ~200 us anchor sub-slot spacing rather than the unrelated ~500 us TDMA
 *     tag-slot stride uwb_slot_timing.c's uwb_slot_tx_time() previously
 *     supplied); UWB-386 finished the job by sourcing base_reply_delay_dtu/
 *     sub_slot_duration_dtu from the CALLER-supplied slot_map_config
 *     parameter (anchor_firmware/src/ds_twr_config_schedule.c, built from
 *     anchor-link CONFIG v0.4's schedule fields, UWB-385) instead of this
 *     module's own Kconfig knobs -- see this function's doc comment on
 *     @p slot_map_config for why: reading two independently-configured
 *     Kconfig values here (as this module did through UWB-384/UWB-385) is
 *     exactly the class of bug UWB-384 fixed once and could silently
 *     reintroduce if the coordinator's notion of the schedule ever drifted
 *     from this module's.
 *   - uwb_track_codec.c's anchor-side functions (UWB-369):
 *     uwb_parse_track_poll() / uwb_build_track_response() /
 *     uwb_parse_track_final().
 *   - ds_twr_range_mm() below (this ticket's port of UWB-358) to turn the six
 *     captured timestamps into a millimetre range.
 *
 * Every RX wait is bounded by a Kconfig timeout, so this function always
 * returns rather than blocking forever -- callers loop by calling it again
 * (see anchor_firmware/src/main.c's dispatch hook).
 *
 * -----------------------------------------------------------------------
 * Antenna delay (acceptance criteria: "with the anchor's antenna delay
 * applied, delay delivered via the anchor-link config")
 * -----------------------------------------------------------------------
 * No separate antenna-delay correction step is needed in this module's range
 * math: the DW1000 hardware TX_ANTD/LDE_RXANTD registers, once programmed by
 * dw1000_set_antenna_delay() (already wired to the anchor-link CONFIG
 * message's antenna_delay_dtu field in anchor_firmware/src/main.c, UWB-368),
 * automatically bake the anchor's own antenna delay into every RX/TX
 * timestamp dw1000_rx()/dw1000_tx_at() reports -- see dw1000_ranging.h's
 * dw1000_read_rx_timestamp()/dw1000_read_tx_timestamp() doc comments ("already
 * antenna-delay corrected"). This affects this anchor's own T2/T3/T6; the
 * tag's T1/T4/T5 (echoed in FINAL) are corrected by the TAG's own antenna
 * delay, which is out of this anchor's control. Callers MUST ensure CONFIG
 * has been applied (dw1000_set_antenna_delay() called) before running a
 * round -- the state machine itself does not check this.
 *
 * -----------------------------------------------------------------------
 * Out of scope (see UWB-369 ticket and sibling subissues)
 * -----------------------------------------------------------------------
 *   - Coordinator/scheduler (round cadence, schedule beacon) -- UWB-370,
 *     built in parallel in the same anchor_firmware app.
 *   - Hub aggregation, twr_solve(), mode switch -- UWB-373 (Pi side).
 *   - Pi-side anchor-link reader -- UWB-371.
 *   - Range quality (fp_index_db / rx_power_db / nlos_suspect) -- not
 *     computed here; ds_twr_responder_round_t has no quality fields, and
 *     anchor_firmware's REPORT_DS_TWR dispatch hook sends quality_present =
 *     false. Left for a future ticket that reads the DW1000 diagnostic
 *     registers.
 *   - TDoA passive-RX timestamping path.
 *
 * -----------------------------------------------------------------------
 * On-hardware bring-up (manual -- not automated by the ztest suite)
 * -----------------------------------------------------------------------
 * The ztest suite (tests/ds_twr_responder/) exercises this module entirely
 * against the mocked deca_driver (same mock approach as
 * tests/twr_responder/) on the 'unit_testing' platform; it cannot verify
 * real RF timing or a real DS-TWR exchange against another board. Before
 * relying on this module on a DWM1001 anchor:
 *
 *   1. Two DWM1001 boards, both PHY-configured via dw1000_configure(), with
 *      antenna delay applied via dw1000_set_antenna_delay() (or an
 *      anchor-link CONFIG frame carrying a known antenna_delay_dtu).
 *   2. Board A ("anchor"): run ds_twr_responder_run_once() in a loop with a
 *      known self_addr / resp_slot_idx / anchor_count.
 *   3. Board B ("tag" / DS-TWR initiator): run twr_initiator_run_round()
 *      (drivers/dw1000/twr_initiator.c, UWB-357) addressed so Board A is one
 *      of its expected responders.
 *   4. Confirm Board A reports DS_TWR_RESPONDER_ROUND_OK with
 *      out->range_valid = true and a plausible range_mm for the known
 *      physical separation between the two boards.
 *   5. Move Board A out of range (or power it off) and confirm Board B's
 *      round reports a shrunk response_count rather than hanging, and Board
 *      A's own run returns DS_TWR_RESPONDER_NO_POLL rather than hanging.
 *
 *   Record board IDs, firmware git SHA, and pass/fail per step in the PR or a
 *   bring-up log -- this module's PR is build/ztest-verified only, not
 *   hardware-verified, until this checklist has been run.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#ifndef DS_TWR_RESPONDER_H_
#define DS_TWR_RESPONDER_H_

#include <stdbool.h>
#include <stdint.h>

#include "ds_twr_response_slot_map.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Outcome of one ds_twr_responder_run_once() attempt.
 *
 * Every non-OK value means "no range produced this attempt; the caller's
 * next call re-arms from scratch" -- none of them represent a fatal/
 * permanent error. Distinguishing them is useful for logging/diagnostics
 * only.
 */
typedef enum {
    /** A TRACK_FINAL matching the POLL/RESPONSE this anchor sent was
     *  received, and this anchor's own (anchor_addr, T4) entry was found in
     *  it. @p out (if non-NULL) is populated -- check out->range_valid for
     *  whether the DS-TWR formula itself produced a usable (non-degenerate,
     *  non-negative) range. */
    DS_TWR_RESPONDER_ROUND_OK = 0,

    /** @p resp_slot_idx >= @p anchor_count -- a provisioning error (bad
     *  anchor-link CONFIG), checked up front before any RX/TX is attempted. */
    DS_TWR_RESPONDER_INVALID_ARGS,

    /** No TRACK_POLL was heard before the RX timeout
     *  (CONFIG_UWB_DS_TWR_RESPONDER_POLL_TIMEOUT_US) expired, or an RX error
     *  was latched while waiting. Idle; re-armed on the next call. */
    DS_TWR_RESPONDER_NO_POLL,

    /** A frame was heard while waiting for a POLL, but it is not a valid
     *  TRACK_POLL (wrong frame type / PAN ID / malformed). Ignored; re-armed
     *  on the next call. */
    DS_TWR_RESPONDER_FOREIGN_FRAME,

    /** A valid POLL was received, but sending the RESPONSE failed --
     *  dw1000_tx_at() missed the scheduled slot (HPDWARN). Exchange aborted;
     *  re-armed on the next call. */
    DS_TWR_RESPONDER_TX_ERROR,

    /** The RESPONSE was sent but no valid TRACK_FINAL was heard before the
     *  RX timeout (CONFIG_UWB_DS_TWR_RESPONDER_FINAL_TIMEOUT_US) expired, an
     *  RX error was latched, or the frame heard was not a well-formed
     *  TRACK_FINAL. Exchange aborted; re-armed on the next call. */
    DS_TWR_RESPONDER_NO_FINAL,

    /** A well-formed TRACK_FINAL was heard, but its tag_addr or round_seq
     *  does not match the POLL this anchor is currently completing (e.g. a
     *  stale/foreign FINAL from a different tag's overlapping round).
     *  Ignored; exchange aborted; re-armed on the next call. */
    DS_TWR_RESPONDER_FINAL_ROUND_MISMATCH,

    /** A well-formed, correctly-matched TRACK_FINAL was heard, but it does
     *  not contain an entry for this anchor's own short address -- the tag
     *  did not hear this anchor's RESPONSE this round. Not an error; no
     *  range can be computed this round. */
    DS_TWR_RESPONDER_NOT_HEARD,
} ds_twr_responder_status_t;

/**
 * @brief Result of a completed DS-TWR tracking round
 *        (DS_TWR_RESPONDER_ROUND_OK).
 */
typedef struct {
    uint16_t tag_addr;    /**< The polling tag's short address. */
    uint16_t round_seq;   /**< This round's correlator (from TRACK_POLL). */

    /** Range estimate in millimetres, from ds_twr_range_mm(). Only
     *  meaningful when @c range_valid is true. */
    uint32_t range_mm;

    /** True iff ds_twr_range_mm() produced a usable (non-degenerate,
     *  non-negative) range from this round's six timestamps. False for a
     *  degenerate exchange (see ds_twr_range_mm()'s doc comment) -- the
     *  round still completed (FINAL matched, this anchor's RESPONSE was
     *  heard), it just yielded no usable range. */
    bool range_valid;
} ds_twr_responder_round_t;

/**
 * @brief Run one DS-TWR tracking responder attempt.
 *
 * Sequence:
 *   1. Validate @p resp_slot_idx < @p slot_map_config->anchor_count up front
 *      (DS_TWR_RESPONDER_INVALID_ARGS if not).
 *   2. dw1000_rx() for a TRACK_POLL
 *      (CONFIG_UWB_DS_TWR_RESPONDER_POLL_TIMEOUT_US). Parses it with
 *      uwb_parse_track_poll() to recover the tag's address and round_seq.
 *      TRACK_POLL is broadcast -- no destination-address check is needed
 *      (unlike the calibration exchange's unicast POLL).
 *   3. T2 = the POLL's RX timestamp; T3 = dw1000_delayed_tx_time(T2,
 *      ds_twr_response_reply_delay_dtu(@p slot_map_config, @p resp_slot_idx))
 *      (ds_twr_response_slot_map.h) -- this anchor's provisioned response
 *      sub-slot offset from the POLL, built ENTIRELY from the
 *      caller-supplied @p slot_map_config (UWB-386: this is the shared
 *      coordinator/responder single-source seam,
 *      anchor_firmware/src/ds_twr_config_schedule.c -- this function no
 *      longer reads CONFIG_UWB_DS_TWR_RESPONSE_BASE_REPLY_DELAY_DTU /
 *      CONFIG_UWB_DS_TWR_RESPONSE_SUB_SLOT_DURATION_DTU itself; those
 *      Kconfig values are now only the caller's pre-CONFIG-schedule bring-up
 *      fallback -- see drivers/dw1000/Kconfig's updated doc comments)
 *      (ADR-048 SS"Exchange flow").
 *   4. Builds a RESPONSE (uwb_build_track_response(), echoing round_seq and
 *      embedding T2/T3/@p resp_slot_idx) and schedules it with
 *      dw1000_tx_at() (expect_response = false -- the matching FINAL is a
 *      broadcast that arrives asynchronously after every anchor's response
 *      sub-slot, not a direct reply to this anchor's own TX, same rationale
 *      as twr_initiator.c's TWR_INITIATOR_TX_EXPECT_RESPONSE).
 *   5. dw1000_rx() for a TRACK_FINAL
 *      (CONFIG_UWB_DS_TWR_RESPONDER_FINAL_TIMEOUT_US). Parses it with
 *      uwb_parse_track_final(self_addr, ...) to extract T1/T5 and locate this
 *      anchor's own T4 entry; checks the FINAL's tag_addr/round_seq match
 *      step 2's POLL.
 *   6. On success, captures T6 (this frame's RX timestamp) and computes
 *      ds_twr_range_mm(T1..T6).
 *
 * Never blocks indefinitely -- every RX wait is bounded by the corresponding
 * Kconfig timeout, so this function always returns.
 *
 * @param self_addr           This anchor's own 16-bit short address (from
 *                            anchor-link CONFIG's own_anchor_addr).
 * @param resp_slot_idx        This anchor's response sub-slot index within
 *                            the round, 0-based (from CONFIG's slot_idx).
 * @param slot_map_config       This installation's DS-TWR response sub-slot
 *                            layout (ds_twr_response_slot_map.h) -- UWB-386:
 *                            the caller MUST pass the identical struct the
 *                            DS-TWR coordinator's ds_twr_round_schedule_t
 *                            embeds for this same CONFIG
 *                            (schedule.config.response_slot_map,
 *                            anchor_firmware/src/ds_twr_config_schedule.h),
 *                            so this anchor's own responder and whatever
 *                            coordinator scheduled the round can never
 *                            disagree (the UWB-384 bug class). Must not be
 *                            NULL (DS_TWR_RESPONDER_INVALID_ARGS if it is).
 *                            anchor_count bounds @p resp_slot_idx.
 * @param[out] out             Populated on DS_TWR_RESPONDER_ROUND_OK (and,
 *                            with tag_addr/round_seq only, on
 *                            DS_TWR_RESPONDER_NOT_HEARD). May be NULL if the
 *                            caller only cares about the status code. Left
 *                            zeroed on any other return.
 *
 * @return  See ds_twr_responder_status_t.
 */
ds_twr_responder_status_t ds_twr_responder_run_once(
    uint16_t self_addr, uint8_t resp_slot_idx,
    const ds_twr_response_slot_map_config_t *slot_map_config,
    ds_twr_responder_round_t *out);

/**
 * @brief Pure DS-TWR range computation from the six exchange timestamps.
 *
 * Port of FUNDAMENTALS_ANCHOR's UWB-358 `anchor::twr::dsTwrRangeMm()`
 * (`src/twr/ds_twr_range.cpp`) -- same formula, same modulo-2^40 forward-only
 * interval handling (a real exchange completes in microseconds, so every
 * interval below is a small, non-negative, forward-elapsed duration
 * regardless of which side of a 40-bit counter wrap any individual
 * timestamp falls on), same round-to-nearest-millimetre output, same
 * degenerate/negative rejection. Implements the formula documented in
 * uwb_frames.h SS"DS-TWR tracking frames" / contracts/uwb/README.md SS"DS-TWR
 * range formula":
 *
 *   T_round1 = T4 - T1,  T_reply1 = T3 - T2
 *   T_round2 = T6 - T3,  T_reply2 = T5 - T4
 *   ToF      = (T_round1*T_round2 - T_reply1*T_reply2)
 *              / (T_round1 + T_round2 + T_reply1 + T_reply2)
 *   distance [mm] = round(ToF * 4.691763)   (1 DW1000 tick ~= 4.691763 mm)
 *
 * Rounding is done as `(uint32_t)(distance_mm + 0.5)` rather than via
 * <math.h>'s llround() -- distance_mm is already known non-negative at that
 * point (see the negative-rejection note below), so this is equivalent to
 * round-half-up for every value this function can reach, and avoids pulling
 * in libm purely for a rounding call (same rationale dw1000_ranging.c's
 * top-of-file comment gives for its own integer-only RX-timeout conversion).
 *
 * This is a pure function -- no deca_driver / hardware dependency -- so it
 * is directly unit-testable against UWB-358's golden vectors
 * (tests/ds_twr_responder/).
 *
 * @param t1              T1 -- tag's TX timestamp of the POLL.
 * @param t2               T2 -- this anchor's own RX timestamp of the POLL.
 * @param t3               T3 -- this anchor's own scheduled TX timestamp of
 *                          the RESPONSE.
 * @param t4               T4 -- tag's RX timestamp of the RESPONSE.
 * @param t5               T5 -- tag's scheduled TX timestamp of the FINAL.
 * @param t6               T6 -- this anchor's own RX timestamp of the FINAL.
 * @param[out] range_mm_out  Set to the rounded range in millimetres on
 *                          success. Untouched on failure. May be NULL if the
 *                          caller only cares about the bool result.
 *
 * @return  true   A usable range was computed; @p *range_mm_out is valid.
 * @return  false  Degenerate exchange (the four intervals above sum to zero
 *                  -- only reachable when all six timestamps coincide) or a
 *                  physically-implausible negative ToF (reply delays exceed
 *                  round trips) -- surfaced as "no range" rather than a
 *                  divide-by-zero or an unrepresentable negative distance.
 */
bool ds_twr_range_mm(uint64_t t1, uint64_t t2, uint64_t t3, uint64_t t4,
                      uint64_t t5, uint64_t t6, uint32_t *range_mm_out);

#ifdef __cplusplus
}
#endif

#endif /* DS_TWR_RESPONDER_H_ */
