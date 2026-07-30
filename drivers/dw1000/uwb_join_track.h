/*! ----------------------------------------------------------------------------
 * @file    uwb_join_track.h
 * @brief   Orchestration seam: join (UWB-261) -> Phase-2 tracking mode
 *          dispatch (TDoA blinker, UWB-252, or DS-TWR initiator, UWB-357) --
 *          UWB-263 / UWB-363.
 *
 * ADR-0039 "Adopt" step + ADR-001 Sec Phase 2 + ADR-048 SS1/SS7: a tag with no
 * runtime assignment yet runs the Aloha join state machine (uwb_join.h,
 * UWB-261) until it reaches JOINED, then reads the adopted uwb_join_result_t
 * (short_addr / slot_idx / slot_count / slot_duration_us / positioning_mode)
 * and dispatches to exactly ONE Phase-2 tracking role, selected by
 * @c positioning_mode -- never both, never a flashed/compile-time choice
 * (ADR-011, ADR-048 SS1):
 *
 *   - UWB_POSITIONING_MODE_TDOA:    converts the result into the TDoA
 *     blinker's uwb_tracking_config_t (uwb_tracking.h, UWB-252) and runs
 *     uwb_tracking_run_cycle() every cycle thereafter. UNCHANGED from
 *     UWB-263's original join -> track behaviour -- see "No behavioural
 *     change" below.
 *   - UWB_POSITIONING_MODE_DS_TWR:  runs twr_initiator_run_round()
 *     (twr_initiator.h, UWB-357) every cycle thereafter, using @c cfg->twr
 *     (an injected twr_initiator_config_t, mirroring how @c cfg->join is
 *     injected) plus the adopted short_addr and a per-tag round_seq counter
 *     this seam owns.
 *   - Any other value (a corrupt/not-yet-understood wire value, see
 *     uwb_positioning_mode_is_valid()): the assignment is NOT adopted -- see
 *     "Unknown mode fallback" below.
 *
 * This module is the seam that closes the injected-config loop carried by
 * UWB-9/250/251/252 and UWB-357 -- it does not reimplement any of the three
 * state machines it composes (join, blinker, DS-TWR initiator), only
 * sequences and dispatches them.
 *
 * uwb_join_track_step() is a STEPPED function, exactly like uwb_join_step(),
 * uwb_tracking_run_cycle(), and twr_initiator_run_round(): one call performs
 * exactly one superframe cycle's (or one DS-TWR round's) worth of work and
 * always returns. Callers (e.g. samples/tag_join_track) drive the "run
 * forever" behaviour with their own `while (1)` loop.
 *
 * -----------------------------------------------------------------------
 * No behavioural change to the TDoA path
 * -----------------------------------------------------------------------
 * contracts/uwb v0.7's SLOT_ASSIGNMENT does not (yet) carry a wire
 * positioning-mode field (see uwb_join_codec.h's uwb_positioning_mode_t doc),
 * so uwb_parse_slot_assignment() -- and therefore every adopted
 * uwb_join_result_t today -- always reports UWB_POSITIONING_MODE_TDOA. The
 * TDoA branch below is therefore taken on every real join today, with
 * IDENTICAL behaviour (same fields read, same tracking_cfg populated, same
 * uwb_tracking_state_init() call, same UWB_JOIN_TRACK_PHASE_TRACK phase
 * value) to UWB-263's original implementation -- this ticket (UWB-363) only
 * ADDS the DS-TWR branch and the mode-read/dispatch around it.
 *
 * -----------------------------------------------------------------------
 * Phase transition (join -> track) and why it is one-way
 * -----------------------------------------------------------------------
 * uwb_join_track_state_t starts in UWB_JOIN_TRACK_PHASE_JOIN. Every step()
 * call drives uwb_join_step() until it returns UWB_JOIN_STEP_JOINED, at
 * which point this module:
 *
 *   1. Reads the adopted uwb_join_result_t (uwb_join_get_result()).
 *   2. Dispatches on @c result.positioning_mode (see the three bullets
 *      above): populates @c state->tracking_cfg + initialises a fresh
 *      uwb_tracking_state_t for TDOA, or caches @c result.short_addr +
 *      resets @c state->twr_round_seq for DS_TWR -- see uwb_join_track.c's
 *      adopt_and_enter_track_phase().
 *   3. Switches @c state->phase to UWB_JOIN_TRACK_PHASE_TRACK (TDOA) or
 *      UWB_JOIN_TRACK_PHASE_TRACK_DS_TWR (DS_TWR).
 *
 * and returns UWB_JOIN_TRACK_JOINED for that call -- no blink/round is
 * attempted the same cycle the assignment is adopted.
 *
 * Once in either TRACK phase, every subsequent step() call drives the
 * dispatched role's per-cycle function and this module NEVER falls back to
 * the JOIN phase on its own -- not even after many consecutive
 * UWB_TRACKING_NO_VALID_REF cycles (TDOA, transient SYNC loss) or repeated
 * TWR_INITIATOR_POLL_TX_ERROR/FINAL_TX_ERROR rounds (DS_TWR, a missed
 * schedule slot). Per ADR-0039 ("Adopt" step): "A tag keeps its assignment
 * across transient SYNC loss -- the cycle-reference gate (UWB-243) already
 * suppresses blinks while SYNC is absent; the tag re-joins only from a cold
 * start / mode (re)entry." The mandatory collision-avoidance gate inside
 * uwb_tracking_run_cycle() itself (see uwb_tracking.h) is what keeps a
 * sync-lost tag silent in TDOA mode, NOT a return to the join phase; DS_TWR
 * mode has no analogous cycle-reference gate (it needs no inter-anchor clock
 * sync at all, ADR-048 SS2) -- a round simply retries every cycle. The only
 * way back to UWB_JOIN_TRACK_PHASE_JOIN is a fresh
 * uwb_join_track_state_init() call (a cold start / explicit mode re-entry --
 * out of scope here, see "Out of scope" below), OR this seam's own "unknown
 * mode" fallback (see below).
 *
 * A tag that never receives a matching SLOT_ASSIGNMENT never leaves
 * UWB_JOIN_TRACK_PHASE_JOIN (uwb_join_step()'s own give-up-and-restart /
 * backoff handles the "extended failure to join" case entirely -- this
 * module adds no additional retry/timeout logic of its own), and therefore
 * neither uwb_tracking_run_cycle() nor twr_initiator_run_round() -- and hence
 * no blink/POLL/FINAL dw1000_tx_at() call -- is ever reached. This IS the
 * ticket's "default/fallback when mode is unknown (e.g. before first
 * successful join): safe idle, re-listen" behaviour -- the tag keeps cycling
 * the join state machine (gate/request/await/backoff), which is inherently
 * radio-silent between its own bounded listens/attempts, never blind-runs
 * either tracking role.
 *
 * -----------------------------------------------------------------------
 * Unknown mode fallback (defensive; not reachable via the real codec today)
 * -----------------------------------------------------------------------
 * If @c result.positioning_mode is neither UWB_POSITIONING_MODE_TDOA nor
 * UWB_POSITIONING_MODE_DS_TWR (uwb_positioning_mode_is_valid() fails -- a
 * corrupt/future wire value once UWB-359 lands the real field), this seam
 * does NOT adopt the assignment or transition phase: it logs an error and
 * re-initialises the join state machine (uwb_join_state_init()) so the tag
 * resumes searching from a cold GATE/REQUEST rather than either blinking or
 * ranging on an unrecognised role, or getting stuck re-reporting
 * UWB_JOIN_STEP_ALREADY_JOINED forever. uwb_join_track_step() reports
 * UWB_JOIN_TRACK_MODE_UNKNOWN for that one call. Because
 * uwb_parse_slot_assignment() always reports UWB_POSITIONING_MODE_TDOA today
 * (see "No behavioural change" above), this branch is unreachable through a
 * live join in this repo's current state -- it exists for forward
 * compatibility and is unit-tested at the uwb_positioning_mode_is_valid()
 * level (tests/join_codec/), not via an end-to-end join scenario.
 *
 * -----------------------------------------------------------------------
 * Out of scope (see UWB-263/UWB-357/UWB-363 tickets and sibling subissues)
 * -----------------------------------------------------------------------
 *   - The join state machine itself (UWB-261) and the master-side registrar
 *     (anchor repo, UWB-260/262) -- consumed here, not reimplemented.
 *   - The TDoA blinker (UWB-252) and DS-TWR initiator (UWB-357) state
 *     machines themselves -- consumed here, not reimplemented.
 *   - The over-the-air encoding of positioning_mode in the SLOT_ASSIGNMENT /
 *     coordinator beacon, and the anchor-side coordinator/mode config --
 *     coordinated with UWB-359 + a contracts/uwb version bump (see
 *     uwb_join_codec.h's uwb_positioning_mode_t doc); NOT this ticket's job.
 *   - The two-mode calibration <-> tracking orchestration (a different mode
 *     switch than join -> track; separate follow-up).
 *   - Publishing the EUI-64 <-> short_addr binding to the cloud.
 *   - Any contracts/uwb wire-format change (v0.7 stays pinned).
 *   - Re-entering the join phase after a cold reset / explicit mode restart
 *     -- callers achieve that today simply by calling
 *     uwb_join_track_state_init() again (e.g. on their own reset path); no
 *     dedicated API is added here because nothing in this ticket's scope
 *     drives that trigger yet.
 *
 * -----------------------------------------------------------------------
 * On-hardware bring-up (manual -- not automated by the ztest suite)
 * -----------------------------------------------------------------------
 * See samples/tag_join_track/README.md for the full two-board bring-up
 * checklist (one anchor registrar-master + SYNC, one tag running this
 * seam via the sample) -- this header only notes the seam-specific pass
 * criteria: the tag transmits NO frame at all until it has TXed a
 * JOIN_REQUEST (join phase), and TXes ONLY in its adopted slot/role once
 * tracking (never off a hard-coded/injected slot config, and never both
 * roles at once). Because the real wire mode field does not exist yet (see
 * "Unknown mode fallback" above), on-hardware bring-up today can only
 * exercise the TDoA branch -- the DS_TWR branch is build/ztest-verified only
 * until UWB-359 exists to actually assign ds_twr mode over the air.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#ifndef UWB_JOIN_TRACK_H_
#define UWB_JOIN_TRACK_H_

#include <stdbool.h>
#include <stdint.h>

#include "twr_initiator.h"
#include "uwb_join.h"
#include "uwb_tracking.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Caller-injected configuration for the join -> track seam.
 */
typedef struct {
    uwb_join_config_t join;  /**< Forwarded verbatim to uwb_join_step() while
                                   in the join phase -- see uwb_join.h. */

    uint32_t tracking_sync_timeout_us;  /**< RX timeout forwarded to
                                              uwb_tracking_run_cycle() once
                                              the TDOA track phase is entered
                                              -- see uwb_tracking.h. May differ
                                              from join.sync_timeout_us /
                                              join.assignment_timeout_us
                                              (different phases, potentially
                                              different superframe listen
                                              windows). Unused while in
                                              UWB_JOIN_TRACK_PHASE_TRACK_DS_TWR. */

    twr_initiator_config_t twr;  /**< Forwarded verbatim to
                                       twr_initiator_run_round() once the
                                       DS_TWR track phase is entered -- see
                                       twr_initiator.h. Unused while in
                                       UWB_JOIN_TRACK_PHASE_TRACK (TDOA). */
} uwb_join_track_config_t;

/**
 * @brief Which state machine is currently driving uwb_join_track_step().
 */
typedef enum {
    UWB_JOIN_TRACK_PHASE_JOIN = 0,  /**< Driving uwb_join_step(); no runtime
                                          assignment adopted yet. */
    UWB_JOIN_TRACK_PHASE_TRACK,      /**< Driving uwb_tracking_run_cycle()
                                          (TDoA blinker) with the adopted
                                          config -- selected when the adopted
                                          @c positioning_mode ==
                                          UWB_POSITIONING_MODE_TDOA. Terminal
                                          from this module's point of view --
                                          see this header's top-of-file
                                          "Phase transition" section. */
    UWB_JOIN_TRACK_PHASE_TRACK_DS_TWR, /**< Driving
                                             twr_initiator_run_round() (DS-TWR
                                             tracking initiator) with the
                                             adopted short_addr -- selected
                                             when the adopted
                                             @c positioning_mode ==
                                             UWB_POSITIONING_MODE_DS_TWR.
                                             Terminal, same rationale as
                                             UWB_JOIN_TRACK_PHASE_TRACK. */
} uwb_join_track_phase_t;

/**
 * @brief Persistent join+track state, carried across uwb_join_track_step()
 *        calls.
 *
 * Must be initialised via uwb_join_track_state_init() before the first
 * uwb_join_track_step() call.
 */
typedef struct {
    uwb_join_track_phase_t phase;
    uwb_join_state_t       join_state;      /**< Driven while phase ==
                                                  UWB_JOIN_TRACK_PHASE_JOIN. */
    uwb_tracking_config_t  tracking_cfg;     /**< Populated from the adopted
                                                  uwb_join_result_t on a TDOA
                                                  join -> track transition;
                                                  meaningless before that /
                                                  in the DS_TWR phase. */
    uwb_tracking_state_t   tracking_state;   /**< Driven while phase ==
                                                  UWB_JOIN_TRACK_PHASE_TRACK. */

    uint16_t self_addr;       /**< This tag's adopted short_addr -- populated
                                    on ANY successful adopt (both modes);
                                    tracking_cfg.self_addr duplicates this for
                                    the TDOA phase (uwb_tracking_config_t's own
                                    field), while the DS_TWR phase reads this
                                    field directly (twr_initiator_run_round()
                                    takes tag_addr as a plain argument, not
                                    via a config struct field). */
    uint16_t twr_round_seq;   /**< Per-tag DS-TWR round counter, owned by this
                                    seam (twr_initiator_run_round() is
                                    stateless across calls -- see
                                    twr_initiator.h). Incremented once per
                                    UWB_JOIN_TRACK_PHASE_TRACK_DS_TWR step()
                                    call, mirroring uwb_tracking_state_t's
                                    blink_count. Wraps 0x0000-0xFFFF. Meaningless
                                    outside the DS_TWR phase. */
} uwb_join_track_state_t;

/**
 * @brief Outcome of one uwb_join_track_step() call.
 *
 * The JOIN_* values mirror uwb_join_step_outcome_t (minus
 * UWB_JOIN_STEP_ALREADY_JOINED, which cannot occur here -- this module
 * transitions phase away from JOIN the same call it observes
 * UWB_JOIN_STEP_JOINED) and are only returned while
 * @c state->phase == UWB_JOIN_TRACK_PHASE_JOIN. The TDOA-mirroring values are
 * only returned once @c state->phase == UWB_JOIN_TRACK_PHASE_TRACK; the
 * TWR_*-mirroring values only once
 * @c state->phase == UWB_JOIN_TRACK_PHASE_TRACK_DS_TWR.
 */
typedef enum {
    /* ---- Join phase (mirrors uwb_join_step_outcome_t) ---- */
    UWB_JOIN_TRACK_JOIN_GATE_LISTENING,
    UWB_JOIN_TRACK_JOIN_GATE_SYNC_HEARD,
    UWB_JOIN_TRACK_JOIN_REQUEST_SENT,
    UWB_JOIN_TRACK_JOIN_REQUEST_TX_ERROR,
    UWB_JOIN_TRACK_JOIN_AWAIT_TIMEOUT,
    UWB_JOIN_TRACK_JOIN_AWAIT_FOREIGN,
    UWB_JOIN_TRACK_JOIN_BACKOFF_WAITING,

    /** Adopted a matching SLOT_ASSIGNMENT THIS call and transitioned to
     *  whichever track phase @c positioning_mode selected (see this header's
     *  top-of-file "Phase transition" section). No blink/round is attempted
     *  the same call -- the next uwb_join_track_step() call runs the first
     *  tracking cycle / DS-TWR round. */
    UWB_JOIN_TRACK_JOINED,

    /** A matching SLOT_ASSIGNMENT was heard, but its @c positioning_mode is
     *  neither UWB_POSITIONING_MODE_TDOA nor UWB_POSITIONING_MODE_DS_TWR
     *  (uwb_positioning_mode_is_valid() fails) -- see this header's
     *  top-of-file "Unknown mode fallback" section. NOT adopted; the join
     *  state machine is reset to search again. @c state->phase remains
     *  UWB_JOIN_TRACK_PHASE_JOIN. */
    UWB_JOIN_TRACK_MODE_UNKNOWN,

    /* ---- TDOA track phase (mirrors uwb_tracking_outcome_t) ---- */
    UWB_JOIN_TRACK_BLINKED,
    UWB_JOIN_TRACK_NO_VALID_REF,
    UWB_JOIN_TRACK_MISSED_WINDOW,
    UWB_JOIN_TRACK_BUILD_ERROR,

    /* ---- DS_TWR track phase (mirrors twr_initiator_status_t) ---- */
    UWB_JOIN_TRACK_TWR_ROUND_OK,          /**< See TWR_INITIATOR_ROUND_OK. */
    UWB_JOIN_TRACK_TWR_POLL_TX_ERROR,      /**< See TWR_INITIATOR_POLL_TX_ERROR. */
    UWB_JOIN_TRACK_TWR_FINAL_TX_ERROR,     /**< See TWR_INITIATOR_FINAL_TX_ERROR. */

    /** NULL cfg/state, or a required injected join callback is NULL (see
     *  uwb_join_step_outcome_t's UWB_JOIN_STEP_INVALID_ARGS) -- no radio
     *  touched. Can occur regardless of @c state->phase. */
    UWB_JOIN_TRACK_INVALID_ARGS,
} uwb_join_track_outcome_t;

/**
 * @brief Initialise a join+track state machine, starting in the join phase.
 *
 * @param state  State to initialise. No-op if NULL.
 * @param cfg    Configuration to read @c cfg->join from (forwarded to
 *                 uwb_join_state_init()). May be NULL -- see
 *                 uwb_join_state_init()'s own NULL handling; callers MUST
 *                 then call uwb_join_track_step() and check for
 *                 UWB_JOIN_TRACK_INVALID_ARGS rather than relying on
 *                 @p state's contents.
 */
void uwb_join_track_state_init(uwb_join_track_state_t *state,
                                const uwb_join_track_config_t *cfg);

/**
 * @brief Advance the join+track seam by exactly one superframe cycle (or one
 *        DS-TWR round, while dispatched to that phase).
 *
 * While @c state->phase == UWB_JOIN_TRACK_PHASE_JOIN, forwards to
 * uwb_join_step(&cfg->join, &state->join_state). On UWB_JOIN_STEP_JOINED,
 * dispatches on the adopted result's @c positioning_mode (see this header's
 * top-of-file "Phase transition" section): performs the join -> TDOA-track
 * transition and returns UWB_JOIN_TRACK_JOINED, performs the join ->
 * DS_TWR-track transition and returns UWB_JOIN_TRACK_JOINED, or -- for an
 * unrecognised mode -- resets the join state machine and returns
 * UWB_JOIN_TRACK_MODE_UNKNOWN (see "Unknown mode fallback").
 *
 * While @c state->phase == UWB_JOIN_TRACK_PHASE_TRACK, forwards to
 * uwb_tracking_run_cycle(&state->tracking_cfg, &state->tracking_state,
 * cfg->tracking_sync_timeout_us) and maps its outcome 1:1.
 *
 * While @c state->phase == UWB_JOIN_TRACK_PHASE_TRACK_DS_TWR, forwards to
 * twr_initiator_run_round(state->self_addr, state->twr_round_seq, &cfg->twr,
 * &out), increments @c state->twr_round_seq, and maps its outcome 1:1.
 *
 * Never blocks beyond the bounded RX timeouts the underlying state machine
 * uses for the current phase -- always returns, so callers drive the
 * "join-then-track forever" loop with their own `while (1)` calling this
 * once per cycle (see samples/tag_join_track/src/main.c).
 *
 * @param cfg    Configuration. Must not be NULL; cfg->join's required
 *                 injected callbacks (eui64_get / rng / now_get) must not be
 *                 NULL while in the join phase (uwb_join_step() itself
 *                 validates this); cfg->twr.now_get must not be NULL if/when
 *                 a DS_TWR mode assignment is ever adopted
 *                 (twr_initiator_run_round() itself validates this).
 * @param state  Persistent state, previously initialised by
 *                 uwb_join_track_state_init(). Must not be NULL.
 * @return  See uwb_join_track_outcome_t. UWB_JOIN_TRACK_INVALID_ARGS on NULL
 *          @p cfg / @p state without touching the radio.
 */
uwb_join_track_outcome_t uwb_join_track_step(const uwb_join_track_config_t *cfg,
                                              uwb_join_track_state_t *state);

/**
 * @brief Convenience predicate: has the seam adopted an assignment and
 *        entered EITHER track phase (TDOA or DS_TWR)?
 *
 * @param state  State to read. NULL is treated as "not tracking".
 * @return  true iff @c state->phase == UWB_JOIN_TRACK_PHASE_TRACK or
 *          UWB_JOIN_TRACK_PHASE_TRACK_DS_TWR.
 */
bool uwb_join_track_is_tracking(const uwb_join_track_state_t *state);

#ifdef __cplusplus
}
#endif

#endif /* UWB_JOIN_TRACK_H_ */
