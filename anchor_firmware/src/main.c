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
 * Scope (UWB-369, added on top): when CONFIG has been applied with
 * positioning_mode = ds_twr and an active session, each main-loop iteration
 * also runs one ds_twr_responder_run_once() attempt (drivers/dw1000/
 * ds_twr_responder.c) using this anchor's own_anchor_addr/slot_idx/
 * slot_count/slot_duration_us from the last-applied CONFIG. A completed round
 * with a range is encoded as an anchor-link REPORT_DS_TWR
 * (ANCHOR_LINK_MSG_REPORT_DS_TWR) and sent up to the Pi. This is a minimal
 * dispatch hook only -- round cadence / scheduling is the coordinator's job
 * (UWB-370, built in parallel in this same app).
 *
 * Explicitly NOT done here (later subissues, ADR-049):
 *   - DS-TWR coordinator/scheduler (UWB-370) -- no schedule beacon is sent or
 *     awaited; this anchor just listens for whatever TRACK_POLL arrives.
 *   - TDoA passive-RX timestamping path / REPORT_TDOA is never sent.
 *   - Range quality (fp_index_db/rx_power_db/nlos_suspect) -- REPORT_DS_TWR
 *     is always sent with quality_present = false (see
 *     ds_twr_responder.h's "Out of scope" section).
 *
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

static bool session_id_is_active(const uint8_t session_id[ANCHOR_LINK_SESSION_ID_SIZE])
{
    uint8_t zero[ANCHOR_LINK_SESSION_ID_SIZE] = {0};

    return memcmp(session_id, zero, ANCHOR_LINK_SESSION_ID_SIZE) != 0;
}

static void apply_config(const anchor_link_config_t *cfg)
{
    /* antenna_delay_dtu (ADR-049/contracts/anchor-link's CONFIG payload) is
     * a single per-anchor value applied to both TX and RX, mirroring how
     * calibration_anchor.antenna_delay (ADR-031) is a single stored value.
     * dw1000_set_antenna_delay() programs both DW1000 registers. */
    dw1000_set_antenna_delay(cfg->antenna_delay_dtu, cfg->antenna_delay_dtu);

    s_config = *cfg;
    s_config_applied = true;

    LOG_INF("CONFIG applied: mode=%u role=%u own_addr=0x%04X clock_master=%d "
            "slot=%u/%u antenna_delay_dtu=%u session_active=%d",
            cfg->positioning_mode, cfg->role, cfg->own_anchor_addr, cfg->clock_master,
            cfg->slot_idx, cfg->slot_count, cfg->antenna_delay_dtu,
            session_id_is_active(cfg->session_id));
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

/* True iff the last-applied CONFIG selects an active ds_twr session this
 * anchor should be responding in -- shared by current_health_flags()'s
 * POSITIONING_ACTIVE bit and the main loop's dispatch hook below. */
static bool ds_twr_session_active(void)
{
    return s_config_applied && session_id_is_active(s_config.session_id) &&
           s_config.positioning_mode == ANCHOR_LINK_POSITIONING_MODE_DS_TWR;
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
    if (s_dw1000_ok && ds_twr_session_active()) {
        /* TDoA passive-RX is still UWB-370 scope -- POSITIONING_ACTIVE only
         * reflects the ds_twr responder dispatch this ticket adds. */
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
 * UWB-369 dispatch hook: one ds_twr_responder_run_once() attempt per main
 * loop iteration, gated on an active ds_twr CONFIG session. On a completed
 * round, forwards the range as a REPORT_DS_TWR (ANCHOR_LINK_MSG_REPORT_DS_TWR)
 * up to the Pi -- range_count is always 1 (this anchor's own range only, per
 * contracts/anchor-link's REPORT_DS_TWR doc: "a single anchor's own DS-TWR
 * computation for one ranging round always yields exactly one AnchorRange").
 * quality_present is always false here -- fp_index_db/rx_power_db are not
 * computed by ds_twr_responder.c yet (see its header's "Out of scope"
 * section).
 */
static void run_ds_twr_round(void)
{
    ds_twr_responder_round_t round;
    ds_twr_responder_status_t status =
        ds_twr_responder_run_once(s_config.own_anchor_addr, s_config.slot_idx,
                                   s_config.slot_count, s_config.slot_duration_us, &round);

    if (status != DS_TWR_RESPONDER_ROUND_OK) {
        /* DS_TWR_RESPONDER_NO_POLL is the common idle case (no tag currently
         * ranging); every other non-OK status is already logged inside
         * ds_twr_responder.c. Nothing to report to the Pi this attempt. */
        return;
    }

    anchor_link_range_entry_val_t entry = {
        .anchor_addr = s_config.own_anchor_addr,
        .range_mm = round.range_mm,
        .quality_present = false,
        .nlos_present = false,
        .valid = round.range_valid,
    };
    uint8_t payload[ANCHOR_LINK_REPORT_DS_TWR_PAYLOAD_SIZE(1)];
    size_t payload_len;
    int ret = anchor_link_codec_encode_report_ds_twr(payload, sizeof(payload), round.tag_addr,
                                                       (uint8_t)(round.round_seq & 0xFFU), &entry,
                                                       1, &payload_len);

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

    while (1) {
        handle_incoming_frames();

        if (s_dw1000_ok && ds_twr_session_active()) {
            run_ds_twr_round();
        }

        int64_t now_ms = k_uptime_get();

        if (now_ms >= next_heartbeat_ms) {
            send_heartbeat();
            next_heartbeat_ms = now_ms + CONFIG_ANCHOR_LINK_HEARTBEAT_INTERVAL_MS;
        }

        k_sleep(K_MSEC(20));
    }

    return 0;
}
