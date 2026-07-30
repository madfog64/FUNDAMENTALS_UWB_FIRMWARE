/*! ----------------------------------------------------------------------------
 * @file    twr_initiator.c
 * @brief   DS-TWR tracking initiator (tag) state machine (UWB-357).
 *
 * See twr_initiator.h for the full API doc. Implementation notes:
 *
 *   twr_initiator_run_round()  Composes dw1000_ranging.c's dw1000_rx() /
 *                               dw1000_tx_at() / dw1000_delayed_tx_time()
 *                               (UWB-231) with uwb_track_codec.c's
 *                               uwb_build_track_poll() / uwb_parse_track_response()
 *                               / uwb_build_track_final() (UWB-357). Every RX
 *                               wait is bounded by cfg->response_timeout_us
 *                               and the response-collection loop is bounded
 *                               by cfg->expected_anchor_count, so this
 *                               function always returns rather than blocking
 *                               forever -- callers loop by calling it again
 *                               once per assigned slot/cycle.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/logging/log.h>

#include "dw1000_ranging.h"
#include "twr_initiator.h"
#include "uwb_frames.h"
#include "uwb_track_codec.h"

LOG_MODULE_REGISTER(twr_initiator, LOG_LEVEL_DBG);

/*
 * RX scratch buffer: large enough for the biggest DS-TWR tracking frame this
 * module receives (TRACK_RESPONSE, UWB_TRACK_RESPONSE_FRAME_SIZE = 23 bytes)
 * with headroom, same sizing rationale as twr_responder.c's
 * TWR_RESPONDER_RX_BUF_SIZE.
 */
#define TWR_INITIATOR_RX_BUF_SIZE  64u

/*
 * dw1000_tx_at()'s 'len' parameter follows deca_driver convention: the TOTAL
 * frame length INCLUDING the 2-byte CRC the DW1000 hardware appends
 * automatically on TX (the buffer itself must NOT contain the CRC bytes) --
 * see dw1000_ranging.h's dw1000_tx_at() doc comment.
 */
#define TWR_INITIATOR_CRC_LEN  2u

/*
 * Neither TRACK_POLL nor TRACK_FINAL expects an automatic post-TX RX arm --
 * this module arms its own listen for each response sub-slot separately
 * (dw1000_rx() below), exactly the same rationale as uwb_join.c's
 * JOIN_REQUEST (see uwb_join.c's UWB_JOIN_TX_EXPECT_RESPONSE comment).
 */
#define TWR_INITIATOR_TX_EXPECT_RESPONSE  false

/* ---------------------------------------------------------------------------
 * Internal helpers
 * --------------------------------------------------------------------------- */

/** Per-device MAC sequence number for TRACK_POLL/TRACK_FINAL frames this
 *  initiator sends. Shared counter across both frame types, matching
 *  twr_responder.c's next_seq() convention (a plain per-device MAC framing
 *  detail, not a per-frame-type counter). */
static uint8_t next_seq(void)
{
    static uint8_t seq;

    return seq++;
}

static uint16_t decode_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/* ---------------------------------------------------------------------------
 * twr_initiator_run_round
 * --------------------------------------------------------------------------- */
twr_initiator_status_t twr_initiator_run_round(uint16_t tag_addr,
                                                uint16_t round_seq,
                                                const twr_initiator_config_t *cfg,
                                                twr_initiator_round_t *out)
{
    uint8_t poll_buf[UWB_TRACK_POLL_FRAME_SIZE];
    int poll_len;
    uint64_t t1;
    int ret;

    uwb_track_final_entry_t responses[UWB_TRACK_FINAL_MAX_RESPONSES];
    uint8_t response_count;
    uint8_t attempts;

    uint64_t t5;
    uint8_t final_buf[UWB_TRACK_FINAL_MAX_FRAME_SIZE];
    int final_len;

    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }

    if (cfg == NULL || cfg->now_get == NULL) {
        LOG_ERR("twr_initiator_run_round(): NULL cfg or missing cfg->now_get");
        return TWR_INITIATOR_INVALID_ARGS;
    }

    /* ---- 1. Build + schedule TRACK_POLL --------------------------------- */
    t1 = dw1000_delayed_tx_time(cfg->now_get(), cfg->poll_tx_margin_dtu);

    poll_len = uwb_build_track_poll(poll_buf, tag_addr, next_seq(), round_seq);
    if (poll_len < 0) {
        LOG_ERR("uwb_build_track_poll() failed (%d)", poll_len);
        return TWR_INITIATOR_POLL_TX_ERROR;
    }

    ret = dw1000_tx_at(poll_buf, (uint16_t)(poll_len + TWR_INITIATOR_CRC_LEN), t1,
                        TWR_INITIATOR_TX_EXPECT_RESPONSE);
    if (ret != 0) {
        LOG_ERR("TRACK_POLL tx failed for round 0x%04X (%d)", round_seq, ret);
        return TWR_INITIATOR_POLL_TX_ERROR;
    }

    /* ---- 2. Collect TRACK_RESPONSEs within the round window --------------
     *
     * One dw1000_rx() attempt per provisioned anchor response sub-slot
     * (cfg->expected_anchor_count, capped at UWB_TRACK_FINAL_MAX_RESPONSES).
     * A timed-out / errored / foreign / mismatched sub-slot is SKIPPED, not
     * fatal -- each anchor's sub-slot is independent, so a miss in one does
     * not mean the rest are also misses (see twr_initiator.h's doc comment).
     * --------------------------------------------------------------------- */
    response_count = 0;
    attempts = cfg->expected_anchor_count;
    if (attempts > (uint8_t)UWB_TRACK_FINAL_MAX_RESPONSES) {
        attempts = (uint8_t)UWB_TRACK_FINAL_MAX_RESPONSES;
    }

    for (uint8_t i = 0; i < attempts && response_count < (uint8_t)UWB_TRACK_FINAL_MAX_RESPONSES; i++) {
        uint8_t rx_buf[TWR_INITIATOR_RX_BUF_SIZE];
        uint16_t len = sizeof(rx_buf);
        uint64_t rx_ts;
        uint16_t anchor_addr;
        uint16_t resp_round_seq;
        int parse_ret;
        bool duplicate;

        ret = dw1000_rx(rx_buf, &len, &rx_ts, cfg->response_timeout_us);
        if (ret != 0) {
            /* -ETIMEDOUT (nothing heard) or -EIO (RX/FCS error): no response
             * in this sub-slot -- keep trying the remaining sub-slots. */
            continue;
        }

        parse_ret = uwb_parse_track_response(rx_buf, len, &anchor_addr,
                                              &resp_round_seq, NULL, NULL, NULL);
        if (parse_ret != 0) {
            LOG_DBG("Heard a non-RESPONSE frame while collecting responses (%d)",
                    parse_ret);
            continue;
        }

        if (resp_round_seq != round_seq) {
            LOG_DBG("RESPONSE round_seq mismatch: expected 0x%04X, got 0x%04X -- "
                    "ignoring", round_seq, resp_round_seq);
            continue;
        }

        if (decode_le16(&rx_buf[UWB_OFF_DEST_ADDR]) != tag_addr) {
            LOG_DBG("RESPONSE addressed to 0x%04X, not us (0x%04X) -- ignoring",
                    (unsigned)decode_le16(&rx_buf[UWB_OFF_DEST_ADDR]), (unsigned)tag_addr);
            continue;
        }

        duplicate = false;
        for (uint8_t j = 0; j < response_count; j++) {
            if (responses[j].anchor_addr == anchor_addr) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            LOG_DBG("Duplicate RESPONSE from anchor 0x%04X this round -- ignoring",
                    anchor_addr);
            continue;
        }

        responses[response_count].anchor_addr = anchor_addr;
        responses[response_count].resp_rx_ts = rx_ts;
        response_count++;
    }

    /* ---- 3. Build + schedule TRACK_FINAL ---------------------------------- */
    t5 = dw1000_delayed_tx_time(t1, cfg->final_delay_dtu);

    final_len = uwb_build_track_final(final_buf, tag_addr, next_seq(), round_seq,
                                       t1, t5, responses, response_count);

    if (out != NULL) {
        out->round_seq = round_seq;
        out->poll_tx_ts = t1;
        out->final_tx_ts = t5;
        out->response_count = response_count;
        memcpy(out->responses, responses,
               (size_t)response_count * sizeof(responses[0]));
    }

    if (final_len < 0) {
        LOG_ERR("uwb_build_track_final() failed (%d)", final_len);
        return TWR_INITIATOR_FINAL_TX_ERROR;
    }

    ret = dw1000_tx_at(final_buf, (uint16_t)(final_len + TWR_INITIATOR_CRC_LEN), t5,
                        TWR_INITIATOR_TX_EXPECT_RESPONSE);
    if (ret != 0) {
        LOG_ERR("TRACK_FINAL tx failed for round 0x%04X (%d)", round_seq, ret);
        return TWR_INITIATOR_FINAL_TX_ERROR;
    }

    LOG_INF("DS-TWR tracking round 0x%04X: %u/%u anchors heard",
            round_seq, (unsigned)response_count, (unsigned)attempts);

    return TWR_INITIATOR_ROUND_OK;
}
