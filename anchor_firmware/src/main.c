/*! ----------------------------------------------------------------------------
 * @file    main.c
 * @brief   Anchor application: role skeleton + Pi<->nRF anchor-link bring-up
 *          (UWB-368) + DS-TWR tracking responder dispatch (UWB-369, ADR-049).
 *
 * Scope (UWB-368):
 *   1. dw1000_port_init() + dw1000_configure() -- bring the DW1000 up, reusing
 *      the shared drivers/dw1000/ layer unchanged from the tag app.
 *   2. anchor_link_uart_init() -- open the anchor-link byte-stream transport
 *      (UART0, bridged to /dev/ttyACM* on the Pi by the onboard debug-probe
 *      VCOM -- see prj.conf's header comment; this SoC has no native USB).
 *   3. Main loop: decode any buffered CONFIG frame from the Pi and apply its
 *      antenna_delay_dtu to the DW1000 (dw1000_set_antenna_delay());
 *      periodically encode + send a STATUS/heartbeat frame.
 *
 * DS-TWR coordinator/responder consume the CONFIG schedule (UWB-386,
 * contracts/anchor-link v0.4/UWB-385, ADR-048 Sec2): apply_config() builds a
 * ds_twr_round_schedule_t from CONFIG's tag_slot_count/base_reply_delay_dtu/
 * poll_airtime_dtu/final_airtime_dtu plus slot_count/slot_duration_us/
 * guard_time_us (ds_twr_config_schedule_from_config(),
 * src/ds_twr_config_schedule.{h,c}) -- the SINGLE conversion point both the
 * coordinator's beacon cadence AND the responder's RESPONSE reply-delay
 * schedule read from below, so they can never disagree (the class of bug
 * UWB-384 fixed once already, for the responder's own formula, but which
 * remained possible between coordinator and responder until this ticket --
 * see ds_twr_config_schedule.h's top-of-file doc for the full rationale).
 * When the schedule cannot be built (a CONFIG whose schedule fields are
 * still all-zero -- a gateway not yet upgraded to populate them, UWB-387),
 * both fall back to the SAME pair of Kconfig values
 * (CONFIG_UWB_DS_TWR_COORDINATOR_BEACON_INTERVAL_MS /
 * CONFIG_UWB_DS_TWR_RESPONSE_BASE_REPLY_DELAY_DTU/
 * CONFIG_UWB_DS_TWR_RESPONSE_SUB_SLOT_DURATION_DTU) -- documented in
 * drivers/dw1000/Kconfig as a PRE-CONFIG-SCHEDULE BRING-UP DEFAULT ONLY, not
 * the production path.
 *
 * DS-TWR coordinator schedule beacon (UWB-370, ADR-048 Sec2/Sec7): when this
 * anchor's CONFIG selects positioning_mode=DS_TWR and role=COORDINATOR, the
 * main loop periodically calls ds_twr_coordinator_transmit()
 * (src/ds_twr_coordinator.{h,c}) to broadcast the schedule beacon, at the
 * cadence derived above (superframe_duration_dtu, converted to
 * milliseconds) rather than a flat Kconfig cadence.
 *
 * DS-TWR responder exchange (UWB-369, RESPONSE reply-delay schedule fixed by
 * UWB-384, single-sourced from CONFIG by UWB-386): when CONFIG has
 * positioning_mode=ds_twr with an active session, each main-loop iteration
 * also runs one ds_twr_responder_run_once() (drivers/dw1000/
 * ds_twr_responder.c) using this anchor's own_anchor_addr/slot_idx from the
 * last-applied CONFIG plus the schedule's response_slot_map (or the Kconfig
 * bring-up fallback above); a completed round with a range is encoded as an
 * anchor-link REPORT_DS_TWR and sent to the Pi (quality_present=false for
 * now).
 *
 * Phase-1 calibration ranging role (UWB-381, ADR-001 Phase-1, ADR-0042,
 * contracts/anchor-link v0.3 CONFIG.phase): when CONFIG.phase ==
 * ANCHOR_LINK_PHASE_CALIBRATION (checked via ds_twr_calibration.h's
 * ds_twr_calibration_phase_is_active() fail-safe gate -- ANY other/
 * unrecognized phase byte is treated as tracking), each main-loop iteration
 * instead runs one ds_twr_calibration_run_round() (src/ds_twr_calibration.c):
 * this anchor either initiates an anchor<->anchor DS-TWR exchange in its own
 * round-robin turn, or responds to a peer-anchor/reference-tag POLL exactly
 * like the tracking responder. A completed responder-side exchange is
 * reported the same way as tracking (REPORT_DS_TWR, quality_present=false),
 * with contracts/anchor-link's calibration-phase field reinterpretation
 * (tag_addr = the exchange's initiator, not necessarily a tracked tag).
 * Antenna delay is deliberately NOT applied while calibration is active
 * (ADR-0042 SS1, see apply_config() below and ds_twr_calibration.h's
 * "Antenna delay" section) -- mutually exclusive with the ds_twr tracking
 * dispatch above (a phase is either tracking or calibration, never both).
 *
 * Explicitly NOT done here (later subissues, ADR-049):
 *   - TDoA passive-RX timestamping path / REPORT_TDOA is never sent.
 *   - Hub range-multilateration + tdoa/ds_twr mode switch (UWB-373, on the Pi).
 *   - Range quality fields (fp_index_db/rx_power_db/nlos_suspect). *
 * Build:   west build -b nrf52dk_nrf52832 anchor_firmware
 * Flash:   west flash
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <string.h>

#include <app_version.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "anchor_link.h"
#include "anchor_link_codec.h"
#include "anchor_link_uart.h"
#include "deca_port.h"
#include "ds_twr_config_schedule.h"
#include "ds_twr_calibration.h"
#include "ds_twr_coordinator.h"
#include "ds_twr_responder.h"
#include "dw1000_config.h"

LOG_MODULE_REGISTER(anchor_main, LOG_LEVEL_INF);

/* Same board wiring the tag app documents: uart0 is bridged to /dev/ttyACM*
 * on the host by the nrf52dk_nrf52832/DWM1001-DEV onboard SEGGER
 * debug-probe VCOM -- see prj.conf's header comment. */
#define ANCHOR_LINK_UART_NODE DT_NODELABEL(uart0)

static bool s_dw1000_ok;
static bool s_config_applied;
static anchor_link_config_t s_config;

/* DS-TWR coordinator state (UWB-370) -- static storage duration zero-inits
 * s_ds_twr_coordinator.config.is_coordinator to false, so
 * ds_twr_coordinator_transmit() is a safe no-op before the first CONFIG
 * arrives (same "nothing runs until CONFIG_applied" convention as the rest
 * of this file). apply_config() below (re-)initialises it on every CONFIG. */
static ds_twr_coordinator_t s_ds_twr_coordinator;
static bool s_ds_twr_coordinator_active;

/* DS-TWR round schedule, single-sourced from CONFIG (UWB-386) -- see this
 * file's top-of-file doc comment and ds_twr_config_schedule.h. Populated by
 * apply_config() on every CONFIG; s_ds_twr_round_schedule_valid is false
 * until a CONFIG with usable ds_twr schedule fields has been applied (e.g.
 * before the first CONFIG, in tdoa mode, or against a pre-UWB-387 gateway
 * that still sends all-zero schedule fields) -- both the coordinator cadence
 * and the responder dispatch below fall back to the documented Kconfig
 * bring-up defaults in that case. */
static ds_twr_round_schedule_t s_ds_twr_round_schedule;
static bool s_ds_twr_round_schedule_valid;

/* 1 DTU = 1 / (128 x 499.2 MHz) s, so 1 ms = 128 x 499.2 x 1000 =
 * 63,897,600 DTU exactly (an integer ratio, unlike the us conversion --
 * matches drivers/dw1000/Kconfig's and ds_twr_config_schedule.c's own
 * "63,897,600 DTU per millisecond" documentation). */
#define DS_TWR_DTU_PER_MS 63897600ULL

/* Convert a schedule duration (DW1000 time units) into whole milliseconds,
 * rounded to nearest, for driving k_uptime_get()-based main-loop cadence --
 * clamped to a minimum of 1 ms so a (pathologically small, e.g. test-only)
 * schedule can never collapse the main loop into a busy-spin. */
static uint32_t ds_twr_dtu_to_ms_round(uint32_t dtu)
{
    uint64_t ms = ((uint64_t)dtu + (DS_TWR_DTU_PER_MS / 2ULL)) / DS_TWR_DTU_PER_MS;

    if (ms == 0ULL) {
        ms = 1ULL;
    }
    return (uint32_t)ms;
}

/* Phase-1 calibration ranging role state (UWB-381) -- static storage
 * duration zero-inits s_ds_twr_calibration_active to false, so the
 * calibration dispatch is a safe no-op before the first CONFIG arrives (same
 * convention as s_ds_twr_coordinator_active above). apply_config() below
 * (re-)initialises it on every CONFIG. */
static ds_twr_calibration_t s_ds_twr_calibration;
static bool s_ds_twr_calibration_active;

/* Real "now" wiring for {ds_twr_coordinator,twr_initiator}_config_t::now_get
 * -- same pattern samples/tag_join_track/src/main.c's real_now_get() already
 * uses (see dw1000_ranging.h's bring-up note: dwt_readsystimestamphi32() << 8
 * is the documented way to obtain a 40-bit-range "now" reference for
 * dw1000_delayed_tx_time() outside of an RX event). Shared by the DS-TWR
 * coordinator schedule beacon (UWB-370) and the calibration role's initiator
 * half (UWB-381) -- both need the identical DW1000 system-time read. */
static uint64_t anchor_dw1000_now_get(void)
{
    return (uint64_t)dwt_readsystimestamphi32() << 8;
}

static bool session_id_is_active(const uint8_t session_id[ANCHOR_LINK_SESSION_ID_SIZE])
{
    uint8_t zero[ANCHOR_LINK_SESSION_ID_SIZE] = {0};

    return memcmp(session_id, zero, ANCHOR_LINK_SESSION_ID_SIZE) != 0;
}

/* This CONFIG's DS-TWR response sub-slot layout -- the schedule's
 * response_slot_map when s_ds_twr_round_schedule_valid, else the documented
 * pre-CONFIG-schedule Kconfig bring-up default (drivers/dw1000/Kconfig).
 * Shared by the responder dispatch (run_ds_twr_round()) -- the coordinator
 * cadence below reads the same s_ds_twr_round_schedule directly, so both
 * always agree (UWB-386's single-source requirement). */
static ds_twr_response_slot_map_config_t current_ds_twr_slot_map_config(void)
{
    if (s_ds_twr_round_schedule_valid) {
        return s_ds_twr_round_schedule.config.response_slot_map;
    }

    const ds_twr_response_slot_map_config_t fallback = {
        .anchor_count = s_config.slot_count,
        .base_reply_delay_dtu = CONFIG_UWB_DS_TWR_RESPONSE_BASE_REPLY_DELAY_DTU,
        .sub_slot_duration_dtu = CONFIG_UWB_DS_TWR_RESPONSE_SUB_SLOT_DURATION_DTU,
    };
    return fallback;
}

static void apply_config(const anchor_link_config_t *cfg)
{
    /* Phase-1 calibration ranging (UWB-381, ADR-0042 SS1): calibration ranges
     * must be reported UNCORRECTED, so antenna delay is suppressed (both
     * registers programmed with 0) while CONFIG.phase == CALIBRATION,
     * instead of the CONFIG-supplied antenna_delay_dtu tracking phase
     * applies. ds_twr_calibration_antenna_delay_dtu() is the single,
     * host-tested place this decision is made -- see ds_twr_calibration.h's
     * "Antenna delay" section. Tracking phase (and any unrecognized phase
     * byte, per the fail-safe) is unaffected: antenna_delay_dtu (ADR-049/
     * contracts/anchor-link's CONFIG payload) is a single per-anchor value
     * applied to both TX and RX, mirroring how calibration_anchor.antenna_delay
     * (ADR-031) is a single stored value. dw1000_set_antenna_delay() programs
     * both DW1000 registers. */
    const uint16_t effective_antenna_delay_dtu =
        ds_twr_calibration_antenna_delay_dtu(cfg->phase, cfg->antenna_delay_dtu);

    dw1000_set_antenna_delay(effective_antenna_delay_dtu, effective_antenna_delay_dtu);

    s_config = *cfg;
    s_config_applied = true;

    /* DS-TWR round schedule (UWB-386) -- the single conversion point both
     * the coordinator cadence and the responder dispatch below read from.
     * ds_twr_config_schedule_from_config() itself rejects non-ds_twr CONFIGs
     * and an all-zero (pre-UWB-387 gateway) schedule -- both cases leave
     * s_ds_twr_round_schedule_valid false, and every consumer below falls
     * back to the documented Kconfig bring-up default (see this file's
     * top-of-file doc comment). */
    int schedule_ret = ds_twr_config_schedule_from_config(cfg, &s_ds_twr_round_schedule);

    s_ds_twr_round_schedule_valid = (schedule_ret == 0);
    if (!s_ds_twr_round_schedule_valid &&
        cfg->positioning_mode == ANCHOR_LINK_POSITIONING_MODE_DS_TWR) {
        LOG_WRN("CONFIG ds_twr schedule fields unusable (ret=%d, "
                "tag_slot_count=%u) -- falling back to pre-CONFIG-schedule "
                "Kconfig bring-up defaults",
                schedule_ret, cfg->tag_slot_count);
    }

    /* DS-TWR coordinator (UWB-370): this anchor drives the schedule beacon
     * iff CONFIG selects both ds_twr mode AND the coordinator role -- see
     * anchor_link.h's anchor_link_role_t doc comment ("Main anchor: ...
     * DS-TWR coordinator/scheduler + hub (ds_twr mode)"). Re-initialising
     * on every CONFIG keeps this anchor's coordinator state consistent with
     * whatever the Pi most recently pushed (e.g. a session
     * start/reconfiguration, or a role/mode change). period_dtu remains the
     * Kconfig-provisioned delayed-TX scheduling look-ahead margin (NOT the
     * beacon cadence -- see ds_twr_coordinator.h's "period_dtu is a
     * look-ahead margin" section); only the main loop's beacon CADENCE
     * (next_ds_twr_beacon_ms) is derived from the schedule below. */
    s_ds_twr_coordinator_active =
        (cfg->positioning_mode == ANCHOR_LINK_POSITIONING_MODE_DS_TWR) &&
        (cfg->role == ANCHOR_LINK_ROLE_COORDINATOR);

    const ds_twr_coordinator_config_t ds_twr_cfg = {
        .is_coordinator = s_ds_twr_coordinator_active,
        .src_addr = cfg->own_anchor_addr,
        .period_dtu = CONFIG_UWB_DS_TWR_COORDINATOR_PERIOD_DTU,
        .tx_antenna_delay_dtu = effective_antenna_delay_dtu,
        .now_get = anchor_dw1000_now_get,
    };
    ds_twr_coordinator_init(&s_ds_twr_coordinator, &ds_twr_cfg);

    /* Phase-1 calibration ranging role (UWB-381): active iff CONFIG.phase ==
     * ANCHOR_LINK_PHASE_CALIBRATION, via the fail-safe gate
     * ds_twr_calibration_phase_is_active() (any unrecognized/other phase
     * byte -> false, tracking behaviour). Composes orthogonally with
     * positioning_mode/role -- see anchor_link.h's anchor_link_calibration_phase_t
     * doc: a calibration-phase anchor initiates against peers regardless of
     * its role. Re-initialised on every CONFIG, same rationale as the
     * coordinator above. */
    s_ds_twr_calibration_active = ds_twr_calibration_phase_is_active(cfg->phase);

    const ds_twr_calibration_config_t ds_twr_cal_cfg = {
        .self_addr = cfg->own_anchor_addr,
        .slot_idx = cfg->slot_idx,
        .slot_count = cfg->slot_count,
        .slot_map_config = current_ds_twr_slot_map_config(),
        .initiator =
            {
                .now_get = anchor_dw1000_now_get,
                .poll_tx_margin_dtu = CONFIG_UWB_DS_TWR_CALIBRATION_POLL_TX_MARGIN_DTU,
                .final_delay_dtu = CONFIG_UWB_DS_TWR_CALIBRATION_FINAL_DELAY_DTU,
                .response_timeout_us = CONFIG_UWB_DS_TWR_CALIBRATION_RESPONSE_TIMEOUT_US,
                .expected_anchor_count = CONFIG_UWB_DS_TWR_CALIBRATION_EXPECTED_ANCHOR_COUNT,
            },
    };
    ds_twr_calibration_init(&s_ds_twr_calibration, &ds_twr_cal_cfg);

    LOG_INF("CONFIG applied: mode=%u role=%u own_addr=0x%04X clock_master=%d "
            "slot=%u/%u antenna_delay_dtu=%u (effective=%u) phase=%u "
            "session_active=%d ds_twr_coordinator=%d ds_twr_calibration=%d",
            cfg->positioning_mode, cfg->role, cfg->own_anchor_addr, cfg->clock_master,
            cfg->slot_idx, cfg->slot_count, cfg->antenna_delay_dtu,
            effective_antenna_delay_dtu, cfg->phase, session_id_is_active(cfg->session_id),
            s_ds_twr_coordinator_active, s_ds_twr_calibration_active);
}

static void handle_incoming_frames(void)
{
    uint8_t payload_buf[ANCHOR_LINK_MAX_PAYLOAD_SIZE];
    anchor_link_decoded_frame_t frame;

    /* Drain every buffered frame, not just one, so a burst arriving between
     * loop iterations doesn't build an ever-growing backlog. */
    while (anchor_link_uart_recv_frame(payload_buf, sizeof(payload_buf), &frame) == 1) {
        if (frame.msg_type != ANCHOR_LINK_MSG_CONFIG) {
            LOG_WRN("anchor-link: ignoring unexpected msg_type 0x%02X from Pi",
                    frame.msg_type);
            continue;
        }

        anchor_link_config_t cfg;
        int ret = anchor_link_codec_decode_config(frame.payload, frame.payload_len, &cfg);

        if (ret != 0) {
            LOG_WRN("anchor-link: malformed CONFIG payload (ret=%d)", ret);
            continue;
        }

        apply_config(&cfg);
    }
}

/* True iff the last-applied CONFIG selects an active ds_twr TRACKING session
 * this anchor should be responding in -- shared by current_health_flags()'s
 * POSITIONING_ACTIVE bit and the main loop's dispatch hook below.
 *
 * Explicitly excludes an active calibration phase (UWB-381) so the two
 * dispatch hooks stay mutually exclusive -- a phase is either tracking or
 * calibration, never both in the same main-loop iteration. Any unrecognized
 * phase byte leaves s_ds_twr_calibration_active false (the fail-safe gate,
 * ds_twr_calibration_phase_is_active()), so this function's behaviour is
 * unchanged from before UWB-381 for every CONFIG that predates the phase
 * field. */
static bool ds_twr_session_active(void)
{
    return s_config_applied && session_id_is_active(s_config.session_id) &&
           s_config.positioning_mode == ANCHOR_LINK_POSITIONING_MODE_DS_TWR &&
           !s_ds_twr_calibration_active;
}

static uint8_t current_health_flags(void)
{
    uint8_t flags = 0;

    if (s_dw1000_ok) {
        flags |= ANCHOR_LINK_HEALTH_FLAG_DW1000_OK;
    }
    if (s_config_applied && session_id_is_active(s_config.session_id)) {
        flags |= ANCHOR_LINK_HEALTH_FLAG_SESSION_ACTIVE;
    }
    if (s_config_applied) {
        flags |= ANCHOR_LINK_HEALTH_FLAG_ANTENNA_DELAY_SET;
    }
    /* POSITIONING_ACTIVE: this anchor is actively doing DS-TWR -- either its
     * coordinator has broadcast >=1 schedule beacon (UWB-370), its responder
     * dispatch is running for an active ds_twr tracking session (UWB-369), or
     * its Phase-1 calibration ranging role is active (UWB-381). TDoA
     * passive-RX does not run yet. */
    if ((s_ds_twr_coordinator_active &&
         ds_twr_coordinator_transmit_count(&s_ds_twr_coordinator) > 0) ||
        (s_dw1000_ok && ds_twr_session_active()) ||
        (s_dw1000_ok && s_ds_twr_calibration_active)) {
        flags |= ANCHOR_LINK_HEALTH_FLAG_POSITIONING_ACTIVE;
    }
    return flags;
}

static void send_heartbeat(void)
{
    anchor_link_status_t status = {
        .fw_version_major = APP_VERSION_MAJOR,
        .fw_version_minor = APP_VERSION_MINOR,
        .fw_version_patch = APP_PATCHLEVEL,
        .health_flags = current_health_flags(),
        .uptime_s = (uint32_t)(k_uptime_get() / 1000),
    };
    uint8_t payload[ANCHOR_LINK_STATUS_PAYLOAD_SIZE];
    size_t payload_len;
    int ret = anchor_link_codec_encode_status(payload, sizeof(payload), &status, &payload_len);

    if (ret != 0) {
        LOG_ERR("encode_status failed: %d", ret);
        return;
    }

    uint8_t frame[ANCHOR_LINK_HDR_SIZE + ANCHOR_LINK_STATUS_PAYLOAD_SIZE + ANCHOR_LINK_CRC_SIZE];
    size_t frame_len;

    ret = anchor_link_codec_encode_frame(frame, sizeof(frame), ANCHOR_LINK_MSG_STATUS, payload,
                                          (uint16_t)payload_len, &frame_len);
    if (ret != 0) {
        LOG_ERR("encode_frame(STATUS) failed: %d", ret);
        return;
    }

    ret = anchor_link_uart_send_frame(frame, frame_len);
    if (ret != 0) {
        LOG_ERR("anchor_link_uart_send_frame failed: %d", ret);
    }
}

/*
 * Shared REPORT_DS_TWR sender -- range_count is always 1 (this anchor's own
 * range only, per contracts/anchor-link's REPORT_DS_TWR doc: "a single
 * anchor's own DS-TWR computation for one ranging round always yields
 * exactly one AnchorRange"), quality_present is always false (fp_index_db/
 * rx_power_db are not computed anywhere in this firmware yet). Used by both
 * the ds_twr TRACKING dispatch (UWB-369, run_ds_twr_round() below --
 * tag_addr = the tracked tag) and the Phase-1 CALIBRATION dispatch (UWB-381,
 * run_ds_twr_calibration_round() below -- tag_addr = the exchange's
 * initiator, a peer anchor or reference tag, per contracts/anchor-link's
 * calibration-phase field reinterpretation). The wire message is byte-
 * identical either way -- only the caller-supplied tag_addr's real-world
 * meaning differs.
 */
static void send_report_ds_twr(uint16_t tag_addr, uint8_t exchange_seq, uint32_t range_mm,
                                bool range_valid)
{
    anchor_link_range_entry_val_t entry = {
        .anchor_addr = s_config.own_anchor_addr,
        .range_mm = range_mm,
        .quality_present = false,
        .nlos_present = false,
        .valid = range_valid,
    };
    uint8_t payload[ANCHOR_LINK_REPORT_DS_TWR_PAYLOAD_SIZE(1)];
    size_t payload_len;
    int ret = anchor_link_codec_encode_report_ds_twr(payload, sizeof(payload), tag_addr,
                                                       exchange_seq, &entry, 1, &payload_len);

    if (ret != 0) {
        LOG_ERR("encode_report_ds_twr failed: %d", ret);
        return;
    }

    uint8_t frame[ANCHOR_LINK_HDR_SIZE + ANCHOR_LINK_REPORT_DS_TWR_PAYLOAD_SIZE(1) +
                  ANCHOR_LINK_CRC_SIZE];
    size_t frame_len;

    ret = anchor_link_codec_encode_frame(frame, sizeof(frame), ANCHOR_LINK_MSG_REPORT_DS_TWR,
                                          payload, (uint16_t)payload_len, &frame_len);
    if (ret != 0) {
        LOG_ERR("encode_frame(REPORT_DS_TWR) failed: %d", ret);
        return;
    }

    ret = anchor_link_uart_send_frame(frame, frame_len);
    if (ret != 0) {
        LOG_ERR("anchor_link_uart_send_frame(REPORT_DS_TWR) failed: %d", ret);
    }
}

/*
 * UWB-369 dispatch hook: one ds_twr_responder_run_once() attempt per main
 * loop iteration, gated on an active ds_twr tracking CONFIG session. On a
 * completed round, forwards the range via send_report_ds_twr() above.
 */
static void run_ds_twr_round(void)
{
    const ds_twr_response_slot_map_config_t slot_map_config = current_ds_twr_slot_map_config();
    ds_twr_responder_round_t round;
    ds_twr_responder_status_t status = ds_twr_responder_run_once(
        s_config.own_anchor_addr, s_config.slot_idx, &slot_map_config, &round);

    if (status != DS_TWR_RESPONDER_ROUND_OK) {
        /* DS_TWR_RESPONDER_NO_POLL is the common idle case (no tag currently
         * ranging); every other non-OK status is already logged inside
         * ds_twr_responder.c. Nothing to report to the Pi this attempt. */
        return;
    }

    send_report_ds_twr(round.tag_addr, (uint8_t)(round.round_seq & 0xFFU), round.range_mm,
                        round.range_valid);
}

/*
 * UWB-381 dispatch hook: one ds_twr_calibration_run_round() attempt per main
 * loop iteration, gated on CONFIG.phase == ANCHOR_LINK_PHASE_CALIBRATION
 * (s_ds_twr_calibration_active, set by apply_config() via the fail-safe gate
 * ds_twr_calibration_phase_is_active()). Each call either initiates an
 * anchor<->anchor exchange in this anchor's round-robin turn (no report --
 * see ds_twr_calibration.h's "REPORT_DS_TWR" section) or responds to a
 * peer-anchor/reference-tag POLL; a completed responder-side exchange is
 * forwarded via send_report_ds_twr() above with initiator_addr as tag_addr
 * (contracts/anchor-link's calibration-phase field reinterpretation).
 */
static void run_ds_twr_calibration_round(void)
{
    ds_twr_calibration_round_t round;
    ds_twr_calibration_outcome_t outcome = ds_twr_calibration_run_round(&s_ds_twr_calibration,
                                                                         &round);

    if (outcome != DS_TWR_CALIBRATION_RESPONDED_RANGE) {
        /* DS_TWR_CALIBRATION_INITIATED: this round ran as initiator -- no
         * range on this side, see ds_twr_calibration.h. Every other outcome
         * (idle/timeout/foreign frame/invalid args) is already logged inside
         * ds_twr_calibration.c's callees. Nothing to report this attempt. */
        return;
    }

    send_report_ds_twr(round.initiator_addr, (uint8_t)(round.round_seq & 0xFFU), round.range_mm,
                        round.range_valid);
}

int main(void)
{
    LOG_INF("UWB Anchor Firmware starting -- board: %s, version: %s, built: %s %s",
            CONFIG_BOARD, APP_VERSION_STRING, __DATE__, __TIME__);

    int ret = dw1000_port_init();

    if (ret != 0) {
        LOG_ERR("dw1000_port_init failed: %d -- DW1000 unavailable", ret);
    } else {
        ret = dw1000_configure();
        if (ret != 0) {
            LOG_ERR("dw1000_configure failed: %d -- DW1000 unavailable", ret);
        } else {
            s_dw1000_ok = true;
            LOG_INF("DW1000 configured OK");
        }
    }

    const struct device *uart_dev = DEVICE_DT_GET(ANCHOR_LINK_UART_NODE);

    ret = anchor_link_uart_init(uart_dev);
    if (ret != 0) {
        LOG_ERR("anchor_link_uart_init failed: %d -- Pi link unavailable", ret);
    }

    int64_t next_heartbeat_ms = k_uptime_get();
    int64_t next_ds_twr_beacon_ms = k_uptime_get();

    while (1) {
        handle_incoming_frames();

        /* Tracking (UWB-369) and Phase-1 calibration (UWB-381) dispatch are
         * mutually exclusive -- ds_twr_session_active() explicitly excludes
         * an active calibration phase, so at most one of these runs per
         * loop iteration (see ds_twr_session_active()'s doc comment). */
        if (s_dw1000_ok && ds_twr_session_active()) {
            run_ds_twr_round();
        } else if (s_dw1000_ok && s_ds_twr_calibration_active) {
            run_ds_twr_calibration_round();
        }

        int64_t now_ms = k_uptime_get();

        if (now_ms >= next_heartbeat_ms) {
            send_heartbeat();
            next_heartbeat_ms = now_ms + CONFIG_ANCHOR_LINK_HEARTBEAT_INTERVAL_MS;
        }

        /* DS-TWR coordinator schedule beacon (UWB-370) -- no-op when this
         * anchor is not configured as ds_twr coordinator (see
         * apply_config()/ds_twr_coordinator_transmit()'s own no-op path).
         * Cadence (UWB-386): the CONFIG-derived superframe duration when a
         * schedule was successfully built from the last-applied CONFIG,
         * else the documented pre-CONFIG-schedule Kconfig bring-up default
         * -- NEVER CONFIG_UWB_DS_TWR_COORDINATOR_BEACON_INTERVAL_MS on the
         * active (session-configured) path. */
        if (now_ms >= next_ds_twr_beacon_ms) {
            if (s_ds_twr_coordinator_active) {
                int beacon_ret = ds_twr_coordinator_transmit(&s_ds_twr_coordinator);

                if (beacon_ret != 0) {
                    LOG_WRN("ds_twr_coordinator_transmit failed: %d", beacon_ret);
                }
            }

            uint32_t beacon_interval_ms = s_ds_twr_round_schedule_valid
                ? ds_twr_dtu_to_ms_round(ds_twr_round_schedule_superframe_duration_dtu(
                      &s_ds_twr_round_schedule))
                : (uint32_t)CONFIG_UWB_DS_TWR_COORDINATOR_BEACON_INTERVAL_MS;

            next_ds_twr_beacon_ms = now_ms + (int64_t)beacon_interval_ms;
        }

        k_sleep(K_MSEC(20));
    }

    return 0;
}
