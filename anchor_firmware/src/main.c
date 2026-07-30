/*! ----------------------------------------------------------------------------
 * @file    main.c
 * @brief   Anchor application: role skeleton + Pi<->nRF anchor-link bring-up
 *          (UWB-368, ADR-049).
 *
 * Scope (UWB-368 only -- see docs/anchor_bringup.md and the repo README for
 * the full picture):
 *   1. dw1000_port_init() + dw1000_configure() -- bring the DW1000 up, reusing
 *      the shared drivers/dw1000/ layer unchanged from the tag app.
 *   2. anchor_link_uart_init() -- open the anchor-link byte-stream transport
 *      (UART0, bridged to /dev/ttyACM* on the Pi by the onboard debug-probe
 *      VCOM -- see prj.conf's header comment; this SoC has no native USB).
 *   3. Main loop: decode any buffered CONFIG frame from the Pi and apply its
 *      antenna_delay_dtu to the DW1000 (dw1000_set_antenna_delay());
 *      periodically encode + send a STATUS/heartbeat frame.
 *
 * Explicitly NOT done here (later subissues, ADR-049):
 *   - DS-TWR responder exchange (UWB-369) -- twr_responder.c is not even
 *     compiled into this target yet (see CMakeLists.txt's header comment).
 *   - DS-TWR coordinator/scheduler (UWB-370).
 *   - TDoA passive-RX timestamping path.
 *   - Any REPORT_DS_TWR/REPORT_TDOA frame is ever actually transmitted --
 *     anchor_link_codec_encode_report_ds_twr()/_tdoa() exist and are
 *     byte-exact tested (tests/anchor_link_codec/) but are not called from
 *     this loop; wiring them to a real ranging result is UWB-369/370.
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
    /* POSITIONING_ACTIVE stays clear -- no ranging exchange runs yet
     * (UWB-369/370), regardless of CONFIG state. */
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

        int64_t now_ms = k_uptime_get();

        if (now_ms >= next_heartbeat_ms) {
            send_heartbeat();
            next_heartbeat_ms = now_ms + CONFIG_ANCHOR_LINK_HEARTBEAT_INTERVAL_MS;
        }

        k_sleep(K_MSEC(20));
    }

    return 0;
}
