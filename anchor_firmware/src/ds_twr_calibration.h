/*! ----------------------------------------------------------------------------
 * @file    ds_twr_calibration.h
 * @brief   Phase-1 anchor calibration ranging role -- anchor<->anchor DS-TWR
 *          (UWB-381, ADR-001 Phase-1, ADR-0042, contracts/anchor-link v0.3
 *          CONFIG.phase, UWB-379/380).
 *
 * ADR-049 moved the anchor radio onto the nRF, but the pivot decomposition
 * (UWB-368/369/370) scoped only Phase-2 *tracking* roles (DS-TWR responder,
 * coordinator). Phase-1 anchor calibration (anchor<->anchor DS-TWR, ADR-001)
 * -- the ranging the old Pi did over SPI (ADR-0042) -- had no nRF role until
 * this ticket.
 *
 * Selected via `CONFIG.phase == ANCHOR_LINK_PHASE_CALIBRATION`
 * (contracts/anchor-link v0.3). Unlike the tracking responder (UWB-369,
 * anchors only ever respond), this role makes the anchor:
 *
 *   1. INITIATE anchor<->anchor DS-TWR exchanges in its own scheduled slot
 *      (broadcast TRACK_POLL, collect peer TRACK_RESPONSEs, broadcast
 *      TRACK_FINAL) -- the genuinely NEW half of this ticket.
 *   2. RESPOND to peer-anchor and reference-tag TRACK_POLLs the rest of the
 *      time, computing a range for each completed exchange -- REUSED
 *      unchanged from ds_twr_responder.c (UWB-369).
 *
 * -----------------------------------------------------------------------
 * Reuse, not reimplementation
 * -----------------------------------------------------------------------
 * Per the ticket's explicit scope, the initiator half is NOT a new radio
 * state machine: twr_initiator_run_round() (drivers/dw1000/twr_initiator.c,
 * UWB-357) already implements exactly "broadcast TRACK_POLL, collect
 * TRACK_RESPONSEs within a bounded window, broadcast TRACK_FINAL" against a
 * caller-supplied `tag_addr` -- nothing about it is tag-specific (it takes a
 * generic short address and does not reference the tag join/track state
 * machine at all). This module reuses it verbatim for the anchor-as-
 * initiator half. The responder half (ds_twr_responder_run_once()) and the
 * range math (ds_twr_range_mm()) are reused verbatim too (UWB-369) -- this
 * file's only new code is:
 *
 *   - The round-robin "whose turn is it to initiate" decision
 *     (ds_twr_calibration_is_my_turn()).
 *   - The dispatcher that runs one or the other each call
 *     (ds_twr_calibration_run_round()).
 *   - The CONFIG.phase fail-safe gate (ds_twr_calibration_phase_is_active()).
 *
 * -----------------------------------------------------------------------
 * Round-robin sequencing: approximate, not a strict TDMA guarantee
 * -----------------------------------------------------------------------
 * Phase-1 calibration has no coordinator broadcasting a shared schedule
 * beacon the way Phase-2 ds_twr tracking does (ds_twr_coordinator.h) --
 * ADR-0042 keeps calibration ranging peer-to-peer. Every anchor therefore
 * decides its own turn LOCALLY from its own CONFIG-provisioned slot_idx /
 * slot_count (the SAME fields ds_twr tracking already uses for RESPONSE
 * sub-slot timing, contracts/anchor-link's CONFIG payload -- no new CONFIG
 * field was added for this) and its own local round counter:
 *
 *   is_my_turn = (round_counter % slot_count) == slot_idx
 *
 * Since round_counter advances independently on every anchor (no shared
 * clock reference for calibration ranging), this is a best-effort,
 * approximately-fair round-robin, NOT a collision-free TDMA guarantee the
 * way ds_twr tracking's coordinator-driven schedule is. Two anchors
 * occasionally believing it is simultaneously their turn just means that
 * round's exchange goes unanswered on one or both sides -- the next round
 * retries. Acceptable for calibration (ADR-0042: an offline, one-time-per-
 * installation exercise tolerant of a slower, jittery convergence), unlike
 * live tracking. A future ticket could derive a shared calibration round
 * cadence from a coordinator-broadcast beacon if empirical convergence time
 * turns out to matter -- explicitly out of scope here.
 *
 * -----------------------------------------------------------------------
 * Antenna delay: deliberately NOT applied to calibration ranges (ADR-0042 SS1)
 * -----------------------------------------------------------------------
 * This is the OPPOSITE of the tracking responder (ds_twr_responder.h's
 * "Antenna delay" section, UWB-369, which relies on the DW1000 hardware
 * TX_ANTD/LDE_RXANTD registers already being programmed with the CONFIG-
 * supplied antenna_delay_dtu). Per ADR-0042 SS1, the anchor uploads computed,
 * UNCORRECTED calibration ranges -- the cloud solver estimates each anchor's
 * antenna delay FROM those raw ranges, so baking any correction in here would
 * make that estimation circular.
 *
 * ds_twr_range_mm() itself never applies any antenna-delay correction (it is
 * pure T1..T6 arithmetic, no antenna-delay parameter exists on its
 * signature) -- the only place antenna delay enters the picture at all is the
 * DW1000 hardware TX_ANTD/LDE_RXANTD registers dw1000_set_antenna_delay()
 * programs, which transparently adjust every RX/TX timestamp
 * dw1000_rx()/dw1000_tx_at() subsequently reports. "Do not apply antenna
 * delay for calibration" therefore means: while this anchor is running
 * CONFIG.phase == CALIBRATION, those registers must be programmed with ZERO,
 * not the CONFIG-supplied antenna_delay_dtu. ds_twr_calibration_antenna_delay_dtu()
 * below is the single, host-testable place that decision is made;
 * anchor_firmware/src/main.c's apply_config() is the only caller (mirrors how
 * ds_twr_coordinator_config_t::is_coordinator is likewise resolved once in
 * apply_config() and threaded through, not re-derived per module).
 *
 * -----------------------------------------------------------------------
 * CONFIG.phase fail-safe (UWB-380 review; UWB-381 acceptance criteria)
 * -----------------------------------------------------------------------
 * anchor_link_codec_decode_config() decodes CONFIG.phase TOLERANTLY -- ANY
 * byte value on the wire passes through raw, unvalidated (see
 * anchor_link_codec.h's anchor_link_config_t::phase doc comment). An
 * unrecognized/future phase byte MUST be treated as
 * ANCHOR_LINK_PHASE_TRACKING (the safe default: responder/passive only,
 * antenna delay applied), NEVER as calibration.
 * ds_twr_calibration_phase_is_active() is the single place this equality
 * check is centralised: it tests `phase == ANCHOR_LINK_PHASE_CALIBRATION`
 * explicitly (never the inverted `phase != ANCHOR_LINK_PHASE_TRACKING`), so
 * every unrecognized value -- including ANCHOR_LINK_PHASE_TRACKING itself and
 * anything else -- resolves to "not calibration".
 *
 * -----------------------------------------------------------------------
 * REPORT_DS_TWR: unchanged, reused as-is (UWB-380's calibration-phase reuse)
 * -----------------------------------------------------------------------
 * A completed responder-side exchange (DS_TWR_CALIBRATION_RESPONDED_RANGE)
 * is emitted by anchor_firmware/src/main.c exactly like a tracking range --
 * same ANCHOR_LINK_MSG_REPORT_DS_TWR encoder, same 1-entry range_count=1
 * shape -- but with the field reinterpretation contracts/anchor-link/
 * README.md documents for calibration phase: `tag_addr` is the DS-TWR
 * INITIATOR's short address (a peer anchor or a reference tag, NOT
 * necessarily a tracked tag), `ranges[0].anchor_addr` is still this
 * anchor's own address. This module's ds_twr_calibration_round_t::
 * initiator_addr maps 1:1 onto that `tag_addr` field. An INITIATOR-turn
 * round (DS_TWR_CALIBRATION_INITIATED) never itself yields a range or a
 * report on this anchor's side -- exactly like twr_initiator_run_round()'s
 * tag-side design (ADR-027 "dumb tag / edge solve"): the completed exchange
 * is reported by whichever peer(s) responded, each independently, the next
 * time it is THEIR turn to be a responder.
 *
 * -----------------------------------------------------------------------
 * Out of scope (see UWB-381 ticket and sibling subissues)
 * -----------------------------------------------------------------------
 *   - The CONFIG.phase field itself (UWB-380, done).
 *   - Pi-side decode/republish / CalibrationMeasurementSet assembly
 *     (UWB-382, FUNDAMENTALS_ANCHOR repo).
 *   - The cloud calibration solve, incl. antenna-delay estimation
 *     (UWB-161/362, done).
 *   - Reference-tag *initiator* firmware (tag firmware side) -- this module
 *     only RESPONDS to a reference tag's POLL, exactly like any peer anchor's
 *     POLL; it never distinguishes the two (see contracts/anchor-link/
 *     README.md: the Pi tells them apart from the installation roster, not
 *     from anything on the wire).
 *   - The TDoA tracking path.
 *   - Deriving a shared/coordinator-driven calibration round cadence (see
 *     "Round-robin sequencing" above).
 *
 * -----------------------------------------------------------------------
 * On-hardware bring-up (manual -- not automated by the ztest suite)
 * -----------------------------------------------------------------------
 * The ztest suite (tests/ds_twr_calibration/) exercises this module entirely
 * against the mocked deca_driver (same approach as tests/ds_twr_responder/,
 * tests/twr_initiator/) on the 'unit_testing' platform; it cannot verify real
 * RF timing or a real multi-anchor round-robin convergence. Before relying on
 * this module on real hardware:
 *
 *   1. At least 3 DWM1001 boards, all PHY-configured via dw1000_configure(),
 *      all pushed a CONFIG with phase=ANCHOR_LINK_PHASE_CALIBRATION and
 *      distinct slot_idx values 0..slot_count-1 (same slot_count).
 *   2. Confirm every board's REPORT_DS_TWR frames up the anchor-link, over a
 *      few minutes, cover every OTHER board's short address at least once as
 *      tag_addr (i.e. the round-robin eventually visits every pair) --
 *      exact timing/fairness is NOT guaranteed (see "Round-robin sequencing"
 *      above), only eventual coverage.
 *   3. Confirm no board's antenna-delay Kconfig/CONFIG value visibly shifts
 *      the reported calibration ranges (spot-check against the tracking-mode
 *      responder's antenna-delay-corrected ranges for the same physical
 *      pair, if available) -- a regression here would mean antenna delay
 *      leaked into a calibration round.
 *
 *   Record board IDs, firmware git SHA, and pass/fail per step in the PR or a
 *   bring-up log -- this module's PR is build/ztest-verified only, not
 *   hardware-verified, until this checklist has been run.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#ifndef DS_TWR_CALIBRATION_H_
#define DS_TWR_CALIBRATION_H_

#include <stdbool.h>
#include <stdint.h>

#include "anchor_link.h" /* ANCHOR_LINK_PHASE_CALIBRATION */
#include "ds_twr_responder.h"
#include "twr_initiator.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Fail-safe CONFIG.phase gate (see this header's top-of-file
 *        "CONFIG.phase fail-safe" section).
 *
 * ONLY an explicit ANCHOR_LINK_PHASE_CALIBRATION match returns true. Every
 * other byte value -- including ANCHOR_LINK_PHASE_TRACKING and any
 * unrecognized/future value the tolerant CONFIG decoder let through raw --
 * returns false (the safe tracking/responder-only default).
 *
 * @param phase  Raw anchor_link_config_t::phase byte, as decoded by
 *               anchor_link_codec_decode_config().
 * @return  true iff @p phase == ANCHOR_LINK_PHASE_CALIBRATION.
 */
static inline bool ds_twr_calibration_phase_is_active(uint8_t phase)
{
    return phase == (uint8_t)ANCHOR_LINK_PHASE_CALIBRATION;
}

/**
 * @brief The DW1000 TX/RX antenna delay (device time units) this anchor must
 *        program for the given CONFIG.phase (see this header's top-of-file
 *        "Antenna delay" section).
 *
 * Calibration phase: always 0, REGARDLESS of @p configured_antenna_delay_dtu
 * -- ADR-0042 SS1 requires uncorrected calibration ranges.
 * Any other phase (including an unrecognized value): @p
 * configured_antenna_delay_dtu unchanged -- the safe tracking-phase default.
 *
 * @param phase                        Raw anchor_link_config_t::phase byte.
 * @param configured_antenna_delay_dtu  The CONFIG-supplied
 *                                     antenna_delay_dtu (tracking-phase
 *                                     value).
 * @return  0 if calibration phase is active, else @p
 *          configured_antenna_delay_dtu unchanged.
 */
static inline uint16_t ds_twr_calibration_antenna_delay_dtu(uint8_t phase,
                                                              uint16_t configured_antenna_delay_dtu)
{
    return ds_twr_calibration_phase_is_active(phase) ? 0U : configured_antenna_delay_dtu;
}

/**
 * @brief Pure round-robin "is it this anchor's turn to initiate this round"
 *        decision (see this header's top-of-file "Round-robin sequencing"
 *        section).
 *
 * A zero @p slot_count (unprovisioned / invalid CONFIG) never claims a turn
 * -- mirrors ds_twr_responder_run_once()'s resp_slot_idx/slot_count
 * provisioning-error handling (a caller/provisioning bug, not something this
 * pure function should divide-by-zero on).
 *
 * @param round_counter  This anchor's own local round counter (advances by 1
 *                        every ds_twr_calibration_run_round() call,
 *                        regardless of which half ran).
 * @param slot_idx        This anchor's provisioned slot index (CONFIG.slot_idx).
 * @param slot_count      Constellation size (CONFIG.slot_count).
 * @return  true iff (round_counter % slot_count) == slot_idx.
 */
static inline bool ds_twr_calibration_is_my_turn(uint16_t round_counter, uint8_t slot_idx,
                                                   uint8_t slot_count)
{
    if (slot_count == 0U) {
        return false;
    }
    return (uint8_t)(round_counter % slot_count) == slot_idx;
}

/**
 * @brief Caller-supplied DS-TWR calibration round configuration.
 */
typedef struct {
    /** This anchor's own 16-bit short address (CONFIG.own_anchor_addr).
     *  Used both as the initiator's MAC src_addr (when it is this anchor's
     *  turn) and as ranges[].anchor_addr on a completed responder-side
     *  exchange. */
    uint16_t self_addr;

    /** This anchor's provisioned slot index (CONFIG.slot_idx) -- doubles as
     *  the round-robin initiator turn AND the responder sub-slot index
     *  ds_twr_responder_run_once() schedules its RESPONSE in, exactly as it
     *  already does for tracking (no new CONFIG field). */
    uint8_t slot_idx;

    /** Constellation size (CONFIG.slot_count) -- the round-robin modulus AND
     *  the responder sub-slot count (ds_twr_responder_run_once()'s
     *  anchor_count parameter -- since UWB-384, the RESPONSE reply delay
     *  itself is derived internally from
     *  CONFIG_UWB_DS_TWR_RESPONSE_BASE_REPLY_DELAY_DTU/
     *  CONFIG_UWB_DS_TWR_RESPONSE_SUB_SLOT_DURATION_DTU via
     *  ds_twr_response_slot_map.h, not from CONFIG.slot_duration_us -- see
     *  ds_twr_responder.h). */
    uint8_t slot_count;

    /** Response sub-slot map config passed as ds_twr_responder_run_once()'s
     *  slot_map_config parameter (UWB-386): main.c populates it from the same
     *  current_ds_twr_slot_map_config() the tracking responder uses, so the
     *  calibration responder half schedules its RESPONSE T3 identically. */
    ds_twr_response_slot_map_config_t slot_map_config;

    /** Forwarded to twr_initiator_run_round() verbatim on an initiator-turn
     *  round (now_get / poll_tx_margin_dtu / final_delay_dtu /
     *  response_timeout_us / expected_anchor_count). See twr_initiator.h. */
    twr_initiator_config_t initiator;
} ds_twr_calibration_config_t;

/**
 * @brief Calibration role instance state.
 *
 * Not thread-safe by construction, same "single main-loop caller" contract
 * as ds_twr_coordinator_t / ds_twr_responder_run_once().
 */
typedef struct {
    ds_twr_calibration_config_t config;
    uint16_t round_counter; /**< Local round counter -- see
                                  ds_twr_calibration_is_my_turn(). Also used
                                  as this anchor's own round_seq when it is
                                  the initiator. Advances by 1 every
                                  ds_twr_calibration_run_round() call. */
} ds_twr_calibration_t;

/**
 * @brief Initialise a calibration instance from @p config.
 *
 * Copies @p config into @p cal and zeroes round_counter. Does not touch the
 * radio or DW1000 antenna-delay registers (see this header's "Antenna
 * delay" section -- that is anchor_firmware/src/main.c's apply_config()'s
 * job, via ds_twr_calibration_antenna_delay_dtu()).
 *
 * @param cal     Instance to initialise. Must not be NULL.
 * @param config  Configuration to copy in. Must not be NULL.
 */
void ds_twr_calibration_init(ds_twr_calibration_t *cal, const ds_twr_calibration_config_t *config);

/**
 * @brief Outcome of one ds_twr_calibration_run_round() call.
 */
typedef enum {
    /** This round ran as INITIATOR (ds_twr_calibration_is_my_turn() was
     *  true). @p out->initiator_status reports twr_initiator_run_round()'s
     *  outcome. No range is computed or reported on this anchor's side this
     *  round -- see this header's "REPORT_DS_TWR" section. */
    DS_TWR_CALIBRATION_INITIATED = 0,

    /** This round ran as RESPONDER and completed a DS-TWR exchange with a
     *  usable range. @p out->initiator_addr / range_mm / range_valid /
     *  round_seq are populated -- ready to encode as a REPORT_DS_TWR. */
    DS_TWR_CALIBRATION_RESPONDED_RANGE,

    /** This round ran as RESPONDER but did not complete an exchange this
     *  attempt (idle/timeout/foreign frame/etc; see @p
     *  out->responder_status) -- nothing to report. Not an error; the next
     *  call re-arms. */
    DS_TWR_CALIBRATION_RESPONDED_NO_RANGE,

    /** NULL @p cal, or @p cal->config.slot_count == 0. No radio access was
     *  attempted. */
    DS_TWR_CALIBRATION_INVALID_ARGS,
} ds_twr_calibration_outcome_t;

/**
 * @brief Result of one ds_twr_calibration_run_round() call.
 */
typedef struct {
    bool initiator_turn; /**< True iff this call ran the initiator half. */

    /** Meaningful iff initiator_turn. */
    twr_initiator_status_t initiator_status;

    /** Meaningful iff !initiator_turn. */
    ds_twr_responder_status_t responder_status;

    /** The round_seq used (initiator turn) or observed (responder turn,
     *  echoed from the peer's TRACK_POLL/TRACK_FINAL) this call. */
    uint16_t round_seq;

    /** Meaningful iff the outcome is DS_TWR_CALIBRATION_RESPONDED_RANGE:
     *  the DS-TWR initiator's own short address this range was computed
     *  against -- a peer anchor or a reference tag (contracts/anchor-link's
     *  REPORT_DS_TWR.tag_addr calibration-phase reinterpretation). */
    uint16_t initiator_addr;
    uint32_t range_mm;
    bool range_valid;
} ds_twr_calibration_round_t;

/**
 * @brief Run one DS-TWR calibration round: decide this call's role
 *        (ds_twr_calibration_is_my_turn()), then dispatch to
 *        twr_initiator_run_round() (initiator turn) or
 *        ds_twr_responder_run_once() (every other turn) -- see this header's
 *        top-of-file doc for the full rationale.
 *
 * Always advances @p cal->round_counter by 1, regardless of outcome (mirrors
 * ds_twr_coordinator_t::cycle_seq's unconditional pre/post-increment
 * convention -- a missed/failed round must not stall the round-robin).
 *
 * Never blocks indefinitely -- both twr_initiator_run_round() and
 * ds_twr_responder_run_once() bound every RX wait, so this function always
 * returns.
 *
 * @param cal      Instance to drive. Must not be NULL.
 * @param[out] out  Populated on every non-INVALID_ARGS outcome (zeroed
 *                  first). May be NULL if the caller only cares about the
 *                  outcome code.
 * @return  See ds_twr_calibration_outcome_t.
 */
ds_twr_calibration_outcome_t ds_twr_calibration_run_round(ds_twr_calibration_t *cal,
                                                            ds_twr_calibration_round_t *out);

#ifdef __cplusplus
}
#endif

#endif /* DS_TWR_CALIBRATION_H_ */
