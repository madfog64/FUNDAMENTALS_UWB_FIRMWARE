/*! ----------------------------------------------------------------------------
 * @file    ds_twr_coordinator.h
 * @brief   DS-TWR mode coordinator: schedule-beacon TX (UWB-370, ADR-048
 *          §2/§7 "Coordinator, not clock master").
 *
 * This anchor, when configured as the DS-TWR coordinator
 * (ANCHOR_LINK_ROLE_COORDINATOR + ANCHOR_LINK_POSITIONING_MODE_DS_TWR in the
 * Pi<->nRF CONFIG message, contracts/anchor-link), broadcasts a plain
 * cycle-start/schedule beacon at the superframe cadence, carrying the
 * round/cycle counter every subsequent TRACK_POLL/RESPONSE/FINAL exchange
 * this cycle correlates against (ADR-048 §7's coordinator/scheduler role).
 *
 * -----------------------------------------------------------------------
 * Port vs. rewrite (UWB-370 scope)
 * -----------------------------------------------------------------------
 * The schedule/slot MATH is ported intact from FUNDAMENTALS_ANCHOR
 * (ds_twr_response_slot_map.h / ds_twr_round_schedule.h, both in
 * drivers/dw1000/, UWB-359). This module -- the beacon TX PATH itself -- is
 * REWRITTEN against this firmware's own DW1000 driver
 * (dw1000_ranging.h's dw1000_delayed_tx_time()/dw1000_tx_at(), UWB-231)
 * instead of the Pi's sync_transmitter.cpp/SPI, per UWB-370's explicit
 * scope. The wire content and semantics are unchanged from the ported
 * design:
 *
 *   - This reuses the EXACT SAME UWB_FRAME_TYPE_SYNC frame
 *     (drivers/dw1000/uwb_frames.h, contracts/uwb v0.7) that dw1000_sync.c
 *     already parses on the tag side in TDoA mode -- NO new frame type, no
 *     UWB_PROTOCOL_VERSION bump. This is semantic reuse of an existing wire
 *     frame in ds_twr mode, not a new one.
 *
 *   - The two payload fields keep their wire names but change meaning in
 *     ds_twr mode:
 *
 *       cycle_seq (uwb_sync_payload_t.cycle_seq) -- STILL MEANINGFUL: the
 *         tracking round/cycle counter tags and anchors use to identify
 *         which superframe cycle a subsequent TRACK_POLL/RESPONSE/FINAL
 *         exchange belongs to (ADR-048 §7). ds_twr_coordinator_cycle_seq()
 *         exposes it.
 *
 *       master_tx_ts (uwb_sync_payload_t.master_tx_ts) -- UNUSED: per
 *         ADR-048 §2, "no ADR-003 offset/drift discipline or master->slave
 *         propagation delay is needed for this frame family" in ds_twr
 *         mode. The field is still populated (this module does not fork
 *         the frame-build logic) so the wire frame stays byte-identical to
 *         tdoa mode's SYNC, but no ds_twr-mode receiver may read it for
 *         clock correction -- it is inert on the wire in this mode, kept
 *         only because defining a second frame type would be a protocol-
 *         version bump for zero benefit.
 *
 * -----------------------------------------------------------------------
 * Injected seam: now_get (why: deterministic host-testability)
 * -----------------------------------------------------------------------
 * The schedule beacon is the FIRST frame of a superframe cycle -- there is
 * no preceding RX event to schedule its delayed TX off, exactly the same
 * problem twr_initiator.c's TRACK_POLL and uwb_join.c's JOIN_REQUEST solve
 * (see twr_initiator.h's "Injected seam" section). dw1000_tx_at() (UWB-231)
 * only supports a DELAYED TX, so the beacon's scheduled TX time is
 * dw1000_delayed_tx_time(cfg->now_get(), cfg->period_dtu). See
 * ds_twr_coordinator.c's real_now_get()-equivalent wiring in
 * anchor_firmware/src/main.c (dwt_readsystimestamphi32() << 8, the same
 * pattern samples/tag_join_track/src/main.c already uses).
 *
 * -----------------------------------------------------------------------
 * period_dtu is a look-ahead margin, NOT the beacon cadence
 * -----------------------------------------------------------------------
 * cfg->period_dtu is how far ahead of "now" the delayed TX is scheduled on
 * each ds_twr_coordinator_transmit() call -- it must be large enough for
 * this firmware to compute + hand off the delayed TX before the scheduled
 * instant arrives (same role CONFIG_UWB_TWR_RESP_REPLY_DELAY_DTU plays for
 * the Phase-1 calibration responder), not the full superframe duration. It
 * stays a flat Kconfig constant (CONFIG_UWB_DS_TWR_COORDINATOR_PERIOD_DTU)
 * regardless of how the CADENCE (how often main.c calls this function) is
 * derived -- see next paragraph.
 *
 * How often main.c actually calls ds_twr_coordinator_transmit() (the beacon
 * cadence) is a SEPARATE concern this module does not own: as of UWB-386,
 * main.c derives that cadence from ds_twr_round_schedule.h's
 * ds_twr_round_schedule_superframe_duration_dtu() -- built from CONFIG's
 * tag_slot_count/base_reply_delay_dtu/poll_airtime_dtu/final_airtime_dtu
 * (anchor-link v0.4, UWB-385) via anchor_firmware/src/
 * ds_twr_config_schedule.c, the SAME schedule the DS-TWR responder's
 * RESPONSE reply-delay reads (single-source requirement, see that header's
 * doc comment) -- falling back to the documented pre-CONFIG-schedule Kconfig
 * bring-up default (CONFIG_UWB_DS_TWR_COORDINATOR_BEACON_INTERVAL_MS,
 * drivers/dw1000/Kconfig) only before any usable CONFIG has been applied.
 * This module itself is agnostic to which cadence source is driving its
 * caller -- it just transmits once per call, mirroring how
 * twr_initiator_config_t's poll_tx_margin_dtu is a margin, not a cadence.
 *
 * -----------------------------------------------------------------------
 * Antenna delay
 * -----------------------------------------------------------------------
 * Unlike the ported C++ SyncTransmitter (which programs TX_ANTD itself in
 * its constructor when acting as clock-master), this port does NOT touch
 * DW1000 antenna-delay registers -- anchor_firmware/src/main.c's
 * apply_config() already calls dw1000_set_antenna_delay() for every anchor
 * role uniformly (UWB-368), so duplicating that write here would just be a
 * second, redundant program of the same registers. cfg->tx_antenna_delay_dtu
 * is used ONLY to compute the embedded master_tx_ts value (see
 * dw1000_ranging.h's dw1000_tx_at() doc comment: "the physical antenna
 * departure time is the programmed (truncated) time PLUS the TX antenna
 * delay") -- it must be kept in sync with whatever main.c last programmed
 * (main.c passes the same CONFIG-supplied antenna_delay_dtu to both).
 *
 * -----------------------------------------------------------------------
 * Out of scope (see UWB-370 ticket and sibling subissues)
 * -----------------------------------------------------------------------
 *   - The DS-TWR responder exchange itself (UWB-369, parallel).
 *   - Hub solve + mode switch (UWB-373).
 *   - TDoA clock-master discipline -- not run in ds_twr mode (ADR-048 §2).
 *   - Deriving the main-loop beacon cadence from
 *     ds_twr_round_schedule.h's real superframe duration is done in
 *     anchor_firmware/src/main.c (UWB-386), not in this module -- see
 *     "period_dtu is a look-ahead margin, NOT the beacon cadence" above.
 *   - Any contracts/uwb wire change (e.g. a positioning_mode field so a TAG
 *     can discover ds_twr mode over the air) -- explicitly out of scope per
 *     UWB-370; this coordinator only broadcasts against the EXISTING v0.7
 *     SYNC frame.
 *
 * -----------------------------------------------------------------------
 * On-hardware bring-up (manual -- not automated by the ztest suite)
 * -----------------------------------------------------------------------
 * The ztest suite (tests/ds_twr_coordinator/) exercises this module
 * entirely against a mocked deca_driver + an injected now_get stub on the
 * 'unit_testing' platform; it cannot verify real RF timing. Before relying
 * on this module on a DWM1001 anchor:
 *
 *   1. One DWM1001 configured as ds_twr coordinator (CONFIG:
 *      positioning_mode=DS_TWR, role=COORDINATOR), PHY-configured via
 *      dw1000_configure().
 *   2. A second DWM1001 (or a logic analyser / spectrum capture) listening
 *      for UWB_FRAME_TYPE_SYNC broadcasts; confirm one arrives roughly every
 *      CONFIG's derived superframe cadence (or
 *      CONFIG_UWB_DS_TWR_COORDINATOR_BEACON_INTERVAL_MS if bring-up against
 *      this anchor has not yet applied a CONFIG with usable v0.4 schedule
 *      fields -- see anchor_firmware/src/main.c's apply_config(), UWB-386).
 *   3. Confirm cycle_seq increments by 1 across consecutive beacons
 *      (accounting for the expected 16-bit wrap) -- e.g. via
 *      dw1000_sync_rx()/uwb_sync_parse() on the listening board, which
 *      already decodes this field unchanged.
 *   4. Confirm master_tx_ts is a plausible, changing 40-bit value -- no
 *      ds_twr-mode consumer may use it for anything (see "wire fields"
 *      note above), so this step is a frame-integrity sanity check only,
 *      not a clock-correction validation.
 *
 *   Record board IDs, firmware git SHA, and pass/fail per step in the PR or
 *   a bring-up log -- this module's PR is build-verified only, not
 *   hardware-verified, until this checklist has been run.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#ifndef DS_TWR_COORDINATOR_H_
#define DS_TWR_COORDINATOR_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Injected "now": return the current 40-bit DW1000 system time
 *        (ticks), used as the reference timestamp for scheduling the
 *        schedule beacon's delayed TX (see this header's top-of-file
 *        "Injected seam" section).
 *
 * Mirrors twr_initiator_now_get_fn / uwb_join_now_get_fn exactly (same
 * seam, same rationale).
 */
typedef uint64_t (*ds_twr_coordinator_now_get_fn)(void);

/**
 * @brief Caller-supplied DS-TWR coordinator configuration.
 *
 * Mirrors FUNDAMENTALS_ANCHOR's DsTwrCoordinatorConfig field-for-field
 * (is_coordinator/src_addr/period_dtu/tx_antenna_delay_dtu), plus the
 * now_get seam this port needs that the C++ original obtained by directly
 * calling the SPI-backed system-time register (out of place here -- see
 * "Injected seam" above).
 */
typedef struct {
    /** ADR-011-style static designation (this anchor's own CONFIG.role ==
     *  ANCHOR_LINK_ROLE_COORDINATOR under ANCHOR_LINK_POSITIONING_MODE_DS_TWR,
     *  main.c's concern to derive): false means ds_twr_coordinator_transmit()
     *  is a no-op that touches the radio not at all. */
    bool is_coordinator;

    /** This anchor's own 16-bit short address (MAC src_addr). Only
     *  meaningful when is_coordinator is true. */
    uint16_t src_addr;

    /** Scheduling look-ahead margin (DW1000 device time units) -- see this
     *  header's top-of-file "period_dtu is a look-ahead margin" section.
     *  NOT (yet) the full superframe duration. */
    uint32_t period_dtu;

    /** Configured DW1000 TX antenna delay (device time units) -- used only
     *  to compute the embedded master_tx_ts wire value (see "Antenna
     *  delay" section above); this module does not itself program DW1000
     *  antenna-delay registers. */
    uint16_t tx_antenna_delay_dtu;

    /** Required (when is_coordinator is true). NULL rejected by
     *  ds_twr_coordinator_transmit(). See "Injected seam" above. */
    ds_twr_coordinator_now_get_fn now_get;
} ds_twr_coordinator_config_t;

/**
 * @brief Coordinator instance state.
 *
 * Not thread-safe by construction: ds_twr_coordinator_transmit() is meant
 * to be called by a single (main-loop) thread, one call per superframe
 * cycle -- mirrors twr_initiator_run_round()/twr_responder_run_once()'s
 * "stateless-across-calls except for the counters below" design.
 */
typedef struct {
    ds_twr_coordinator_config_t config;
    uint16_t cycle_seq;     /**< Per-superframe counter (wire field, see
                                  top-of-file doc). 0 until the first
                                  successful transmit. */
    uint8_t mac_seq_num;    /**< Per-device MAC sequence number, wraps
                                  0x00->0xFF. */
    uint64_t transmit_count; /**< Diagnostic counter: total beacons actually
                                   sent (0 return from
                                   ds_twr_coordinator_transmit()). Never
                                   incremented for a non-coordinator
                                   instance or a failed TX. */
} ds_twr_coordinator_t;

/**
 * @brief Initialise a coordinator instance from @p config.
 *
 * Copies @p config into @p coord and zeroes cycle_seq / mac_seq_num /
 * transmit_count. Does not touch the radio (see "Antenna delay" section
 * above -- that is main.c's apply_config()'s job, already done uniformly
 * for every anchor role).
 *
 * @param coord   Instance to initialise. Must not be NULL.
 * @param config  Configuration to copy in. Must not be NULL.
 */
void ds_twr_coordinator_init(ds_twr_coordinator_t *coord,
                              const ds_twr_coordinator_config_t *config);

/**
 * @brief Broadcast the ds_twr-mode schedule beacon, once.
 *
 * No-op (touches nothing on the radio, returns 0) unless
 * coord->config.is_coordinator -- otherwise: calls coord->config.now_get(),
 * schedules a delayed TX coord->config.period_dtu ahead of it via
 * dw1000_delayed_tx_time(), increments cycle_seq (wraps 0x0000->0xFFFF),
 * builds the UWB_FRAME_TYPE_SYNC frame with the incremented cycle_seq and
 * the computed master_tx_ts, and fires it via dw1000_tx_at()
 * (expect_response = false -- ds_twr mode has no reply to this frame).
 *
 * @param coord  Instance to drive. Must not be NULL.
 * @return  0        Success -- either a real transmit (transmit_count
 *                    incremented) or the non-coordinator no-op.
 * @return  -EINVAL  NULL coord, or coord->config.is_coordinator is true but
 *                    coord->config.now_get is NULL. No radio access was
 *                    attempted.
 * @return  -EIO     dw1000_tx_at() failed to schedule/send the beacon (a
 *                    missed slot / HPDWARN). cycle_seq and mac_seq_num have
 *                    already been advanced (matches the ported C++
 *                    original's unconditional pre-increment); transmit_count
 *                    is NOT incremented.
 */
int ds_twr_coordinator_transmit(ds_twr_coordinator_t *coord);

/**
 * @brief Whether this instance is configured as the DS-TWR coordinator.
 */
static inline bool ds_twr_coordinator_is_coordinator(const ds_twr_coordinator_t *coord)
{
    return coord->config.is_coordinator;
}

/**
 * @brief The tracking round/cycle counter this beacon carries (see
 *        top-of-file doc comment). 0 until the first successful transmit.
 */
static inline uint16_t ds_twr_coordinator_cycle_seq(const ds_twr_coordinator_t *coord)
{
    return coord->cycle_seq;
}

/**
 * @brief Diagnostic counter: total beacons actually sent.
 */
static inline uint64_t ds_twr_coordinator_transmit_count(const ds_twr_coordinator_t *coord)
{
    return coord->transmit_count;
}

#ifdef __cplusplus
}
#endif

#endif /* DS_TWR_COORDINATOR_H_ */
