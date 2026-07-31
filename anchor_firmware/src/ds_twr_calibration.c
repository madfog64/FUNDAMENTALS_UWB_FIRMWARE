/*! ----------------------------------------------------------------------------
 * @file    ds_twr_calibration.c
 * @brief   Phase-1 anchor calibration ranging role -- anchor<->anchor DS-TWR
 *          (UWB-381). See ds_twr_calibration.h for the full design doc.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include "ds_twr_calibration.h"

#include <errno.h>
#include <string.h>

void ds_twr_calibration_init(ds_twr_calibration_t *cal, const ds_twr_calibration_config_t *config)
{
    if (cal == NULL || config == NULL) {
        return;
    }

    cal->config = *config;
    cal->round_counter = 0;
}

ds_twr_calibration_outcome_t ds_twr_calibration_run_round(ds_twr_calibration_t *cal,
                                                            ds_twr_calibration_round_t *out)
{
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }

    if (cal == NULL || cal->config.slot_count == 0U) {
        return DS_TWR_CALIBRATION_INVALID_ARGS;
    }

    const uint16_t round_seq = cal->round_counter;
    const bool my_turn = ds_twr_calibration_is_my_turn(round_seq, cal->config.slot_idx,
                                                         cal->config.slot_count);

    /* Unconditional advance -- see ds_twr_calibration_run_round()'s doc
     * comment: a missed/failed round must not stall the round-robin. */
    cal->round_counter++;

    if (my_turn) {
        twr_initiator_round_t initiator_out;
        twr_initiator_status_t status = twr_initiator_run_round(
            cal->config.self_addr, round_seq, &cal->config.initiator, &initiator_out);

        if (out != NULL) {
            out->initiator_turn = true;
            out->initiator_status = status;
            out->round_seq = round_seq;
        }
        return DS_TWR_CALIBRATION_INITIATED;
    }

    ds_twr_responder_round_t responder_out;
    ds_twr_responder_status_t status = ds_twr_responder_run_once(
        cal->config.self_addr, cal->config.slot_idx, &cal->config.slot_map_config, &responder_out);

    if (out != NULL) {
        out->initiator_turn = false;
        out->responder_status = status;
        out->round_seq = round_seq;
    }

    if (status != DS_TWR_RESPONDER_ROUND_OK || !responder_out.range_valid) {
        return DS_TWR_CALIBRATION_RESPONDED_NO_RANGE;
    }

    if (out != NULL) {
        /* Overwrite round_seq with the PEER's actual round_seq (echoed on
         * the wire exchange) rather than this anchor's own local dispatch
         * counter -- matches anchor_firmware/src/main.c's tracking
         * REPORT_DS_TWR dispatch, which uses ds_twr_responder_round_t's own
         * round_seq for exchange_seq. */
        out->round_seq = responder_out.round_seq;
        out->initiator_addr = responder_out.tag_addr;
        out->range_mm = responder_out.range_mm;
        out->range_valid = responder_out.range_valid;
    }

    return DS_TWR_CALIBRATION_RESPONDED_RANGE;
}
