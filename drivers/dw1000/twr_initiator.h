/*! ----------------------------------------------------------------------------
 * @file    twr_initiator.h
 * @brief   DS-TWR tracking initiator (tag) state machine (UWB-357).
 *
 * During Phase-2 DS-TWR tracking (ADR-048 SS2, an alternative to the TDoA
 * superframe for installations where inter-anchor clock sync is impractical)
 * a tag acts as the DS-TWR *initiator* -- the opposite role from Phase-1
 * calibration's twr_responder.c. In its assigned slot the tag broadcasts a
 * TRACK_POLL, collects each anchor's scheduled TRACK_RESPONSE, then
 * broadcasts a TRACK_FINAL carrying its own two timestamps plus the list of
 * per-anchor RESPONSE-RX timestamps it heard. See drivers/dw1000/uwb_frames.h
 * SS"DS-TWR tracking frames" and ADR-048 SS2/SS7 for the full exchange flow.
 *
 * This module wires together:
 *   - uwb_track_codec.c (UWB-357) -- frame build/parse (pure byte manipulation)
 *   - dw1000_ranging.c  (UWB-231) -- dw1000_rx() / dw1000_tx_at() /
 *                                    dw1000_delayed_tx_time() radio primitives
 *
 * twr_initiator_run_round() performs exactly one tracking round: TX POLL,
 * listen for up to @c cfg->expected_anchor_count RESPONSEs within the round
 * window, then TX FINAL. It always returns (every RX/TX step is bounded)
 * rather than blocking indefinitely, so callers drive the "one round per
 * assigned slot, every cycle" behaviour with their own loop -- exactly like
 * UWB-232's twr_responder_run_once() / UWB-252's uwb_tracking_run_cycle()
 * pattern already established for the other radio-loop modules in this
 * driver.
 *
 * -----------------------------------------------------------------------
 * Injected seam: now_get (why: deterministic host-testability)
 * -----------------------------------------------------------------------
 * Unlike twr_responder.c's RESPONSE (scheduled relative to the just-received
 * POLL's RX timestamp, T2), the TRACK_POLL is the FIRST frame of a round --
 * there is no preceding RX event to schedule its delayed TX off. This module
 * therefore needs a "now" reference, exactly the same problem uwb_join.c's
 * JOIN_REQUEST solves (see uwb_join.h SS"Injected seams"): dw1000_tx_at()
 * (UWB-231) only supports a DELAYED TX, so POLL's scheduled TX time (T1) is
 * dw1000_delayed_tx_time(cfg->now_get(), cfg->poll_tx_margin_dtu). T5 (the
 * FINAL's own scheduled TX time), by contrast, IS scheduled relative to a
 * value already known at build time -- T1 itself -- via
 * dw1000_delayed_tx_time(t1, cfg->final_delay_dtu), so no second now_get()
 * call is needed for it.
 *
 * -----------------------------------------------------------------------
 * Antenna delay
 * -----------------------------------------------------------------------
 * Every timestamp this module handles (T1/T5's scheduled TX times, T4's RX
 * timestamps) comes from dw1000_ranging.c's dw1000_tx_at() /
 * dw1000_delayed_tx_time() / dw1000_rx(), which are already antenna-delay
 * corrected in hardware (TX_ANTD / LDE_RXANTD, programmed once by
 * dw1000_configure() -- see dw1000_ranging.h's top-of-file note). This module
 * does not (and must not) apply any further correction itself -- exactly the
 * same division of responsibility as twr_responder.c.
 *
 * Out of scope (see UWB-357 ticket and sibling subissues):
 *   - Runtime mode selection (blinker <-> DS-TWR initiator) and wiring this
 *     module's now_get callback to the real DW1000 system-time register --
 *     UWB-363.
 *   - Slot/join assignment (ADR-039 machinery) -- @c expected_anchor_count is
 *     opaque injected configuration here, not derived from a live
 *     registration flow.
 *   - Reporting ranges anywhere -- the tag never computes or hears its own
 *     position (ADR-027 "dumb tag / edge solve"); this module captures T1,
 *     T4 (per anchor), T5 locally and embeds them in TRACK_FINAL only. Range
 *     computation from these plus each anchor's own T2/T3/T6 happens
 *     independently on every anchor (out of scope here, anchor repo).
 *   - Interrupt-driven RX (dw1000_rx() is polled, per UWB-231).
 *
 * -----------------------------------------------------------------------
 * On-hardware bring-up (manual -- not automated by the ztest suite)
 * -----------------------------------------------------------------------
 * The ztest suite (tests/twr_initiator/) exercises this module entirely
 * against the mocked deca_driver (same mock style as tests/twr_responder/) on
 * the 'unit_testing' platform; it cannot verify real RF timing or a real
 * DS-TWR exchange against real anchors. Before relying on this module on a
 * DWM1001 tag:
 *
 *   1. One DWM1001 tag running this module (wired via UWB-363) plus at least
 *      one real anchor (or a throwaway DWM1001 running a DS-TWR tracking
 *      responder sketch built on the same dw1000_ranging.c primitives),
 *      PHY-configured via dw1000_configure().
 *   2. Confirm the tag transmits TRACK_POLL once per assigned slot/cycle
 *      (logic analyser / spectrum capture), and that a responding anchor's
 *      TRACK_RESPONSE is captured in the tag's TRACK_FINAL response list
 *      (out.responses[]).
 *   3. With every anchor out of range/off, confirm
 *      twr_initiator_run_round() still returns TWR_INITIATOR_ROUND_OK with
 *      out.response_count == 0 (TRACK_FINAL is still broadcast, just with an
 *      empty list) rather than hanging or erroring.
 *   4. With multiple anchors in range, confirm every anchor's short address
 *      appears at most once in out.responses[] and that resp_rx_ts values
 *      are monotonically increasing across sub-slots (sanity check on
 *      scheduling, not a strict protocol requirement).
 *   5. Deliberately schedule a POLL tx_time_dtu that has already passed
 *      (e.g. an already-stale now_get() stub) and confirm
 *      TWR_INITIATOR_POLL_TX_ERROR is returned rather than a hang.
 *
 *   Record board IDs, firmware git SHA, and pass/fail per step in the PR or a
 *   bring-up log -- this module's PR is build-verified only, not
 *   hardware-verified, until this checklist has been run.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#ifndef TWR_INITIATOR_H_
#define TWR_INITIATOR_H_

#include <stdint.h>

#include "uwb_frames.h"
#include "uwb_track_codec.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Injected "now": return the current 40-bit DW1000 system time
 *        (ticks), used as the reference timestamp for scheduling the
 *        TRACK_POLL's delayed TX (see this header's top-of-file "Injected
 *        seam" section for why a reference is needed at all).
 *
 * Mirrors uwb_join.h's uwb_join_now_get_fn exactly (same seam, same
 * rationale).
 */
typedef uint64_t (*twr_initiator_now_get_fn)(void);

/**
 * @brief Caller-injected DS-TWR tracking round configuration.
 *
 * Every timing/count knob here is opaque configuration -- this module does
 * not derive or validate any of it against a live slot-assignment /
 * installation config (ADR-039 machinery, out of scope, see UWB-363).
 */
typedef struct {
    twr_initiator_now_get_fn now_get; /**< Required. NULL rejected by
                                            twr_initiator_run_round(). */

    uint32_t poll_tx_margin_dtu;  /**< Margin (DW1000 time units) added to
                                        cfg->now_get()'s result when
                                        scheduling TRACK_POLL's delayed TX
                                        (T1 = dw1000_delayed_tx_time(
                                        now_get(), poll_tx_margin_dtu)). */

    uint32_t final_delay_dtu;      /**< Delay (DW1000 time units) added to T1
                                        when scheduling TRACK_FINAL's delayed
                                        TX (T5 = dw1000_delayed_tx_time(T1,
                                        final_delay_dtu)). Must be long enough
                                        to cover every provisioned anchor's
                                        response sub-slot plus guard time
                                        (ADR-048 SS2/SS7) -- a per-installation
                                        empirical constant, not derived here. */

    uint32_t response_timeout_us;  /**< Hardware RX timeout (forwarded to
                                        dw1000_rx()) for EACH response
                                        sub-slot attempt while collecting
                                        TRACK_RESPONSEs. */

    uint8_t  expected_anchor_count; /**< Number of dw1000_rx() attempts made
                                        while collecting TRACK_RESPONSEs this
                                        round -- one per provisioned anchor
                                        response sub-slot (ADR-048 SS2), NOT a
                                        hard minimum: a sub-slot that times out
                                        is simply skipped, and the round still
                                        completes (see twr_initiator_status_t).
                                        Internally capped at
                                        UWB_TRACK_FINAL_MAX_RESPONSES. */
} twr_initiator_config_t;

/**
 * @brief Outcome of one twr_initiator_run_round() call.
 */
typedef enum {
    /** TRACK_POLL and TRACK_FINAL were both built and transmitted
     *  successfully. @p out is fully populated -- out.response_count may be
     *  anywhere from 0 (no anchor heard this round) to
     *  min(cfg->expected_anchor_count, UWB_TRACK_FINAL_MAX_RESPONSES); a low
     *  count is not itself an error at this layer. */
    TWR_INITIATOR_ROUND_OK = 0,

    /** dw1000_tx_at() failed to schedule/send the TRACK_POLL (e.g. a missed
     *  slot / HPDWARN). The round is aborted before any RX is attempted --
     *  @p out is left zeroed. */
    TWR_INITIATOR_POLL_TX_ERROR,

    /** TRACK_POLL was sent (and zero or more TRACK_RESPONSEs were collected),
     *  but dw1000_tx_at() failed to schedule/send the TRACK_FINAL. @p out
     *  still reports round_seq / poll_tx_ts / the responses collected so
     *  far, but final_tx_ts reflects the scheduled (never-transmitted)
     *  time -- callers must not treat this round as reported to any anchor. */
    TWR_INITIATOR_FINAL_TX_ERROR,

    /** NULL @p cfg / @p out, or a required injected callback (now_get) is
     *  NULL. No radio access was attempted. */
    TWR_INITIATOR_INVALID_ARGS,
} twr_initiator_status_t;

/**
 * @brief Result of one DS-TWR tracking round (any twr_initiator_status_t).
 *
 * Timestamp naming follows the T1/T4/T5 convention in uwb_frames.h
 * SS"DS-TWR tracking frames": T1/T5 are this tag's own (scheduled) TX
 * timestamps, and each responses[] entry's resp_rx_ts is this tag's own RX
 * timestamp (T4) of that anchor's TRACK_RESPONSE. T2/T3/T6 are never seen by
 * the tag -- they are anchor-local (ADR-027 "dumb tag / edge solve").
 */
typedef struct {
    uint16_t round_seq;   /**< This round's counter (echoed in every frame). */
    uint64_t poll_tx_ts;  /**< T1 -- this tag's scheduled TRACK_POLL TX
                                timestamp. */
    uint64_t final_tx_ts; /**< T5 -- this tag's scheduled TRACK_FINAL TX
                                timestamp. */

    uint8_t  response_count; /**< Number of valid entries in @c responses[]
                                   (0..UWB_TRACK_FINAL_MAX_RESPONSES). */
    uwb_track_final_entry_t responses[UWB_TRACK_FINAL_MAX_RESPONSES];
                              /**< Per-anchor (anchor_addr, resp_rx_ts=T4)
                                   entries actually heard this round -- the
                                   exact list embedded in the transmitted
                                   TRACK_FINAL. */
} twr_initiator_round_t;

/**
 * @brief Run one complete DS-TWR tracking round as the initiator.
 *
 * Sequence:
 *   1. T1 = dw1000_delayed_tx_time(cfg->now_get(), cfg->poll_tx_margin_dtu).
 *      Builds a TRACK_POLL (uwb_build_track_poll(), embedding @p round_seq)
 *      and schedules it with dw1000_tx_at() (expect_response = false -- this
 *      module arms its own listen for each response sub-slot below, exactly
 *      as uwb_join.c's JOIN_REQUEST does for the same reason).
 *   2. For up to cfg->expected_anchor_count (capped at
 *      UWB_TRACK_FINAL_MAX_RESPONSES) response sub-slots: dw1000_rx() bounded
 *      by cfg->response_timeout_us. A timeout/RX-error/foreign frame/
 *      round_seq-mismatch/wrong-dest_addr/duplicate-anchor_addr response is
 *      SKIPPED (not fatal -- the loop keeps trying the remaining sub-slots,
 *      since each anchor's sub-slot is independent); a valid, matching
 *      TRACK_RESPONSE appends (anchor_addr, T4=this frame's RX timestamp) to
 *      the round's response list. The loop also stops early once the list
 *      reaches UWB_TRACK_FINAL_MAX_RESPONSES.
 *   3. T5 = dw1000_delayed_tx_time(T1, cfg->final_delay_dtu). Builds a
 *      TRACK_FINAL (uwb_build_track_final(), embedding T1, T5, and the
 *      response list collected in step 2) and schedules it with
 *      dw1000_tx_at() (expect_response = false).
 *
 * Never blocks indefinitely -- every RX wait is bounded by
 * cfg->response_timeout_us and the loop count is bounded by
 * cfg->expected_anchor_count, so this function always returns.
 *
 * @param tag_addr    This tag's 16-bit short address (embedded as every
 *                     frame's MAC src_addr; TRACK_RESPONSE dest_addr is
 *                     checked against this value).
 * @param round_seq   This round's counter, chosen by the caller (e.g. a
 *                     per-tag counter incremented once per round -- this
 *                     module is stateless across calls, mirroring
 *                     twr_responder_run_once()'s design).
 * @param cfg         Round configuration (see twr_initiator_config_t). Must
 *                     not be NULL; cfg->now_get must not be NULL.
 * @param[out] out    Populated on TWR_INITIATOR_ROUND_OK or
 *                     TWR_INITIATOR_FINAL_TX_ERROR (see the status enum doc
 *                     for exactly what is guaranteed in the latter case).
 *                     Left zeroed on TWR_INITIATOR_POLL_TX_ERROR /
 *                     TWR_INITIATOR_INVALID_ARGS. May be NULL if the caller
 *                     only cares about the status code.
 *
 * @return  See twr_initiator_status_t.
 */
twr_initiator_status_t twr_initiator_run_round(uint16_t tag_addr,
                                                uint16_t round_seq,
                                                const twr_initiator_config_t *cfg,
                                                twr_initiator_round_t *out);

#ifdef __cplusplus
}
#endif

#endif /* TWR_INITIATOR_H_ */
