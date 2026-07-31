/*! ----------------------------------------------------------------------------
 * @file    ds_twr_responder.c
 * @brief   DS-TWR tracking responder state machine, anchor side (UWB-369).
 *
 * See ds_twr_responder.h for the full API doc. Implementation notes:
 *
 *   ds_twr_responder_run_once()  Composes dw1000_ranging.c's dw1000_rx() /
 *                                  dw1000_tx_at() / dw1000_delayed_tx_time()
 *                                  (UWB-231) and
 *                                  ds_twr_response_slot_map.h's
 *                                  ds_twr_response_reply_delay_dtu()
 *                                  (UWB-370's shared coordinator/responder
 *                                  seam, consumed here since UWB-384) with
 *                                  uwb_track_codec.c's uwb_parse_track_poll()
 *                                  / uwb_build_track_response() /
 *                                  uwb_parse_track_final() (UWB-369).
 *
 *   ds_twr_range_mm()             Pure DS-TWR range formula (no hardware
 *                                  dependency), ported from
 *                                  FUNDAMENTALS_ANCHOR's UWB-358
 *                                  `ds_twr_range.cpp`.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/logging/log.h>

#include "ds_twr_response_slot_map.h"
#include "ds_twr_responder.h"
#include "dw1000_ranging.h"
#include "uwb_frames.h"
#include "uwb_track_codec.h"

LOG_MODULE_REGISTER(ds_twr_responder, LOG_LEVEL_DBG);

/*
 * RX scratch buffer: large enough for the biggest DS-TWR tracking frame this
 * module receives (TRACK_FINAL at UWB_TRACK_FINAL_MAX_RESPONSES, 121 bytes)
 * with headroom, same sizing rationale as twr_responder.c's
 * TWR_RESPONDER_RX_BUF_SIZE.
 */
#define DS_TWR_RESPONDER_RX_BUF_SIZE  160u

/*
 * dw1000_tx_at()'s 'len' parameter follows deca_driver convention: the TOTAL
 * frame length INCLUDING the 2-byte CRC the DW1000 hardware appends
 * automatically on TX (the buffer itself must NOT contain the CRC bytes) --
 * see dw1000_ranging.h's dw1000_tx_at() doc comment.
 */
#define DS_TWR_RESPONDER_CRC_LEN  2u

/*
 * Neither TRACK_POLL nor TRACK_FINAL is a direct reply to this anchor's own
 * TX -- the matching TRACK_FINAL is a tag broadcast that arrives after every
 * anchor's response sub-slot, not immediately after this anchor's RESPONSE.
 * This module arms its own listen for it separately (dw1000_rx() below),
 * same rationale as twr_initiator.c's TWR_INITIATOR_TX_EXPECT_RESPONSE.
 */
#define DS_TWR_RESPONDER_TX_EXPECT_RESPONSE  false

/* ---------------------------------------------------------------------------
 * ds_twr_range_mm -- pure math, ported from FUNDAMENTALS_ANCHOR's UWB-358
 * ds_twr_range.cpp (anchor::twr::dsTwrRangeMm()). See ds_twr_responder.h for
 * the full formula/rounding doc comment.
 * --------------------------------------------------------------------------- */

/* DW1000 system time counter is 40 bits wide (matches dw1000_ranging.c /
 * twr_responder.c). */
#define DS_TWR_RESPONDER_TS_MASK_40BIT  ((uint64_t)0xFFFFFFFFFFULL)

/* 1 DW1000 tick ~= 4.691763 mm one-way path (uwb_frames.h SS"DS-TWR range
 * formula": distance[m] = ToF x 0.004691763 m/tick). */
#define DS_TWR_RESPONDER_MM_PER_TICK  4.691763

/*
 * Forward-time-only 40-bit modular difference (newer - older), always in
 * [0, 2^40) -- mirrors FUNDAMENTALS_ANCHOR ds_twr_range.cpp's forwardDiff40():
 * a DS-TWR interval (round-trip or reply delay within one exchange) is
 * always a small forward-elapsed duration by construction, so plain modular
 * subtraction transparently handles a timestamp pair straddling a 40-bit
 * counter wrap.
 */
static uint64_t forward_diff40(uint64_t newer, uint64_t older)
{
    return (newer - older) & DS_TWR_RESPONDER_TS_MASK_40BIT;
}

bool ds_twr_range_mm(uint64_t t1, uint64_t t2, uint64_t t3, uint64_t t4,
                      uint64_t t5, uint64_t t6, uint32_t *range_mm_out)
{
    uint64_t m1 = t1 & DS_TWR_RESPONDER_TS_MASK_40BIT;
    uint64_t m2 = t2 & DS_TWR_RESPONDER_TS_MASK_40BIT;
    uint64_t m3 = t3 & DS_TWR_RESPONDER_TS_MASK_40BIT;
    uint64_t m4 = t4 & DS_TWR_RESPONDER_TS_MASK_40BIT;
    uint64_t m5 = t5 & DS_TWR_RESPONDER_TS_MASK_40BIT;
    uint64_t m6 = t6 & DS_TWR_RESPONDER_TS_MASK_40BIT;

    double t_round1 = (double)forward_diff40(m4, m1);
    double t_reply1 = (double)forward_diff40(m3, m2);
    double t_round2 = (double)forward_diff40(m6, m3);
    double t_reply2 = (double)forward_diff40(m5, m4);

    double denominator = t_round1 + t_round2 + t_reply1 + t_reply2;

    if (denominator == 0.0) {
        /* Every interval above is a non-negative mod-2^40 quantity, so this
         * is only reachable when all four (equivalently, all six input
         * timestamps) are identical -- a degenerate exchange, not a real
         * one. */
        return false;
    }

    double tof_ticks = ((t_round1 * t_round2) - (t_reply1 * t_reply2)) / denominator;
    double distance_mm = tof_ticks * DS_TWR_RESPONDER_MM_PER_TICK;

    if (distance_mm < 0.0) {
        /* Physically meaningless for a real exchange (reply delays exceeding
         * round trips) -- surfaced as "no range" rather than an
         * unrepresentable negative distance. */
        return false;
    }

    if (range_mm_out != NULL) {
        *range_mm_out = (uint32_t)(distance_mm + 0.5);
    }

    return true;
}

/* ---------------------------------------------------------------------------
 * Internal helpers
 * --------------------------------------------------------------------------- */

/** Per-device MAC sequence number for RESPONSE frames this responder sends. */
static uint8_t next_seq(void)
{
    static uint8_t seq;

    return seq++;
}

/* ---------------------------------------------------------------------------
 * ds_twr_responder_run_once
 * --------------------------------------------------------------------------- */
ds_twr_responder_status_t ds_twr_responder_run_once(
    uint16_t self_addr, uint8_t resp_slot_idx,
    const ds_twr_response_slot_map_config_t *slot_map_config,
    ds_twr_responder_round_t *out)
{
    uint8_t rx_buf[DS_TWR_RESPONDER_RX_BUF_SIZE];
    uint16_t len;
    uint64_t rx_ts;
    int ret;

    uint16_t tag_addr;
    uint16_t round_seq;
    uint64_t t2;
    uint64_t t3;

    uint8_t resp_buf[UWB_TRACK_RESPONSE_FRAME_SIZE];
    int resp_len;

    uint16_t final_tag_addr;
    uint16_t final_round_seq;
    uint64_t t1;
    uint64_t t4;
    uint64_t t5;
    uint64_t t6;
    bool self_found;

    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }

    if (slot_map_config == NULL) {
        LOG_ERR("ds_twr_responder_run_once(): slot_map_config is NULL");
        return DS_TWR_RESPONDER_INVALID_ARGS;
    }

    if (resp_slot_idx >= slot_map_config->anchor_count) {
        LOG_ERR("ds_twr_responder_run_once(): resp_slot_idx %u >= anchor_count %u",
                (unsigned)resp_slot_idx, (unsigned)slot_map_config->anchor_count);
        return DS_TWR_RESPONDER_INVALID_ARGS;
    }

    /* ---- 1. Wait for a TRACK_POLL (broadcast) ------------------------- */
    len = sizeof(rx_buf);
    ret = dw1000_rx(rx_buf, &len, &rx_ts, CONFIG_UWB_DS_TWR_RESPONDER_POLL_TIMEOUT_US);
    if (ret != 0) {
        /* -ETIMEDOUT (nothing heard) or -EIO (RX/FCS error): no POLL this
         * attempt. Not an error condition -- the caller re-arms by calling
         * again. */
        return DS_TWR_RESPONDER_NO_POLL;
    }

    ret = uwb_parse_track_poll(rx_buf, len, &tag_addr, &round_seq);
    if (ret != 0) {
        LOG_DBG("Heard a non-POLL frame while waiting for TRACK_POLL (%d)", ret);
        return DS_TWR_RESPONDER_FOREIGN_FRAME;
    }

    t2 = rx_ts;

    /* ---- 2. Schedule + send TRACK_RESPONSE in this anchor's sub-slot --
     * T3 = T2 + ds_twr_response_reply_delay_dtu(slot_map_config,
     * resp_slot_idx) (ds_twr_response_slot_map.h, UWB-370's shared
     * coordinator/responder seam) -- exactly the "T3 = T2 + reply_delay_dtu"
     * rule uwb_frames.h documents. base_reply_delay_dtu/sub_slot_duration_dtu
     * come ENTIRELY from the caller-supplied @p slot_map_config (UWB-386) --
     * this anchor's provisioned response sub-slot offset within it -- rather
     * than this module's own Kconfig knobs (as it did through UWB-384): the
     * caller (anchor_firmware/src/main.c) is responsible for handing this
     * function the SAME ds_twr_response_slot_map_config_t the DS-TWR
     * coordinator's round schedule embeds for this installation
     * (anchor_firmware/src/ds_twr_config_schedule.h), so multiple anchors
     * can never collide in the same round by disagreeing about the schedule.
     * resp_slot_idx=0 must not schedule a TX at (or before) "now" -- this
     * relies on the caller's slot_map_config having a nonzero
     * base_reply_delay_dtu, same requirement UWB-384 established. Using
     * uwb_slot_timing.h's TDMA tag-blink stride here (as this module used to,
     * pre-UWB-384) was the original bug: it has no base delay at all, and its
     * stride is the unrelated ~500 us tag-slot cadence, not this
     * installation's ~200 us anchor response sub-slot spacing. */
    t3 = dw1000_delayed_tx_time(t2, ds_twr_response_reply_delay_dtu(slot_map_config,
                                                                     resp_slot_idx));

    resp_len = uwb_build_track_response(resp_buf, tag_addr, self_addr, next_seq(),
                                         round_seq, t2, t3, resp_slot_idx);
    if (resp_len < 0) {
        LOG_ERR("uwb_build_track_response() failed (%d)", resp_len);
        return DS_TWR_RESPONDER_TX_ERROR;
    }

    ret = dw1000_tx_at(resp_buf, (uint16_t)(resp_len + DS_TWR_RESPONDER_CRC_LEN), t3,
                        DS_TWR_RESPONDER_TX_EXPECT_RESPONSE);
    if (ret != 0) {
        LOG_ERR("RESPONSE tx failed for round 0x%04X with tag 0x%04X (%d)",
                round_seq, tag_addr, ret);
        return DS_TWR_RESPONDER_TX_ERROR;
    }

    /* ---- 3. Wait for the matching TRACK_FINAL (broadcast) -------------- */
    len = sizeof(rx_buf);
    ret = dw1000_rx(rx_buf, &len, &rx_ts, CONFIG_UWB_DS_TWR_RESPONDER_FINAL_TIMEOUT_US);
    if (ret != 0) {
        LOG_WRN("No FINAL for round 0x%04X with tag 0x%04X (%d)",
                round_seq, tag_addr, ret);
        return DS_TWR_RESPONDER_NO_FINAL;
    }

    ret = uwb_parse_track_final(rx_buf, len, self_addr, &final_tag_addr, &final_round_seq,
                                 &t1, &t5, &t4, &self_found);
    if (ret != 0) {
        LOG_WRN("Frame heard while awaiting FINAL for round 0x%04X is not a "
                "valid TRACK_FINAL (%d)", round_seq, ret);
        return DS_TWR_RESPONDER_NO_FINAL;
    }

    if (final_tag_addr != tag_addr || final_round_seq != round_seq) {
        LOG_WRN("FINAL tag/round mismatch: expected tag 0x%04X round 0x%04X, "
                "got tag 0x%04X round 0x%04X -- ignoring",
                tag_addr, round_seq, final_tag_addr, final_round_seq);
        return DS_TWR_RESPONDER_FINAL_ROUND_MISMATCH;
    }

    t6 = rx_ts;

    if (!self_found) {
        LOG_DBG("TRACK_FINAL for round 0x%04X did not include this anchor's "
                "RESPONSE (0x%04X) -- no range this round", round_seq, self_addr);
        if (out != NULL) {
            out->tag_addr = tag_addr;
            out->round_seq = round_seq;
        }
        return DS_TWR_RESPONDER_NOT_HEARD;
    }

    uint32_t range_mm = 0;
    bool range_ok = ds_twr_range_mm(t1, t2, t3, t4, t5, t6, &range_mm);

    if (out != NULL) {
        out->tag_addr = tag_addr;
        out->round_seq = round_seq;
        out->range_mm = range_ok ? range_mm : 0;
        out->range_valid = range_ok;
    }

    LOG_INF("DS-TWR tracking round 0x%04X with tag 0x%04X: range = %u mm (valid=%d)",
            round_seq, tag_addr, (unsigned)range_mm, (int)range_ok);

    return DS_TWR_RESPONDER_ROUND_OK;
}
