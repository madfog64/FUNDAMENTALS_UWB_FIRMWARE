/*! ----------------------------------------------------------------------------
 * @file    uwb_track_codec.c
 * @brief   Host-testable DS-TWR tracking frame codec (UWB-357).
 *
 * Implements the tag (initiator) side of the TRACK_POLL/RESPONSE/FINAL frame
 * family (contracts/uwb v0.7, ADR-048 SS2): build TRACK_POLL, parse
 * TRACK_RESPONSE, build the variable-length TRACK_FINAL. Pure byte
 * manipulation -- no SPI, no deca_driver, no radio access -- so this module
 * builds and runs on the unit_testing platform (tests/track_codec/).
 *
 * All field offsets come from the UWB_OFF_TRACK_* constants and uwb_frames.h
 * struct layouts; no magic numbers are used here. uwb_ts_read40()/
 * uwb_ts_write40() (uwb_twr_codec.h) are reused as-is for the 40-bit
 * timestamp encoding.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <errno.h>
#include <string.h>

#include "uwb_frames.h"
#include "uwb_track_codec.h"
#include "uwb_twr_codec.h"

/* ---------------------------------------------------------------------------
 * Internal helpers -- little-endian uint16 read/write, MAC header fill
 * --------------------------------------------------------------------------- */

static void write_le16(uint8_t out[2], uint16_t v)
{
    out[0] = (uint8_t)(v & 0xFFU);
    out[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static uint16_t read_le16(const uint8_t in[2])
{
    return (uint16_t)((uint16_t)in[0] | ((uint16_t)in[1] << 8));
}

static void fill_mac_hdr(uwb_mac_hdr_t *mac, uint16_t dest_addr,
                          uint16_t src_addr, uint8_t seq)
{
    mac->frame_ctrl[0] = UWB_FRAME_CTRL_LOW;
    mac->frame_ctrl[1] = UWB_FRAME_CTRL_HIGH;
    mac->seq_num = seq;
    write_le16(mac->pan_id, UWB_PAN_ID);
    write_le16(mac->dest_addr, dest_addr);
    write_le16(mac->src_addr, src_addr);
}

/**
 * @brief Validate the common MAC header + frame_type of a received TRACK
 *        frame.
 *
 * @return  0 on success; -EPROTO if Frame Control, PAN ID, or frame_type do
 *          not match expectations.
 */
static int validate_track_hdr(const uwb_app_hdr_t *hdr, uint8_t expected_frame_type)
{
    if (hdr->mac.frame_ctrl[0] != UWB_FRAME_CTRL_LOW ||
        hdr->mac.frame_ctrl[1] != UWB_FRAME_CTRL_HIGH) {
        return -EPROTO;
    }

    if (read_le16(hdr->mac.pan_id) != UWB_PAN_ID) {
        return -EPROTO;
    }

    if (hdr->frame_type != expected_frame_type) {
        return -EPROTO;
    }

    return 0;
}

/* ---------------------------------------------------------------------------
 * Build
 * --------------------------------------------------------------------------- */

int uwb_build_track_poll(uint8_t *buf, uint16_t tag_addr, uint8_t seq,
                          uint16_t round_seq)
{
    if (buf == NULL) {
        return -EINVAL;
    }

    uwb_track_poll_frame_t *frame = (uwb_track_poll_frame_t *)buf;

    fill_mac_hdr(&frame->hdr.mac, UWB_ADDR_BROADCAST, tag_addr, seq);
    frame->hdr.frame_type = (uint8_t)UWB_FRAME_TYPE_TRACK_POLL;

    write_le16(frame->payload.round_seq, round_seq);

    return (int)UWB_TRACK_POLL_FRAME_SIZE;
}

int uwb_build_track_final(uint8_t *buf, uint16_t tag_addr, uint8_t seq,
                           uint16_t round_seq, uint64_t poll_tx_ts,
                           uint64_t final_tx_ts,
                           const uwb_track_final_entry_t *responses,
                           uint8_t response_count)
{
    if (buf == NULL) {
        return -EINVAL;
    }

    if (responses == NULL && response_count > 0u) {
        return -EINVAL;
    }

    if (response_count > (uint8_t)UWB_TRACK_FINAL_MAX_RESPONSES) {
        return -EMSGSIZE;
    }

    uwb_track_final_frame_t *frame = (uwb_track_final_frame_t *)buf;

    fill_mac_hdr(&frame->hdr.mac, UWB_ADDR_BROADCAST, tag_addr, seq);
    frame->hdr.frame_type = (uint8_t)UWB_FRAME_TYPE_TRACK_FINAL;

    write_le16(frame->payload.round_seq, round_seq);
    uwb_ts_write40(frame->payload.poll_tx_ts, poll_tx_ts);
    uwb_ts_write40(frame->payload.final_tx_ts, final_tx_ts);
    frame->payload.response_count = response_count;

    for (uint8_t i = 0; i < response_count; i++) {
        write_le16(frame->payload.responses[i].anchor_addr, responses[i].anchor_addr);
        uwb_ts_write40(frame->payload.responses[i].resp_rx_ts, responses[i].resp_rx_ts);
    }

    return (int)UWB_TRACK_FINAL_FRAME_SIZE(response_count);
}

/* ---------------------------------------------------------------------------
 * Parse
 * --------------------------------------------------------------------------- */

int uwb_parse_track_response(const uint8_t *buf, size_t len,
                              uint16_t *anchor_addr, uint16_t *round_seq,
                              uint64_t *poll_rx_ts, uint64_t *resp_tx_ts,
                              uint8_t *resp_slot_idx)
{
    if (buf == NULL) {
        return -EINVAL;
    }

    if (len != UWB_TRACK_RESPONSE_FRAME_SIZE) {
        return -EMSGSIZE;
    }

    const uwb_track_resp_frame_t *frame = (const uwb_track_resp_frame_t *)buf;

    int ret = validate_track_hdr(&frame->hdr, (uint8_t)UWB_FRAME_TYPE_TRACK_RESPONSE);
    if (ret != 0) {
        return ret;
    }

    if (anchor_addr != NULL) {
        *anchor_addr = read_le16(frame->hdr.mac.src_addr);
    }

    if (round_seq != NULL) {
        *round_seq = read_le16(frame->payload.round_seq);
    }

    if (poll_rx_ts != NULL) {
        *poll_rx_ts = uwb_ts_read40(frame->payload.poll_rx_ts);
    }

    if (resp_tx_ts != NULL) {
        *resp_tx_ts = uwb_ts_read40(frame->payload.resp_tx_ts);
    }

    if (resp_slot_idx != NULL) {
        *resp_slot_idx = frame->payload.resp_slot_idx;
    }

    return 0;
}

/* ---------------------------------------------------------------------------
 * Anchor (responder) side -- UWB-369, ADR-048 SS3
 * --------------------------------------------------------------------------- */

int uwb_parse_track_poll(const uint8_t *buf, size_t len,
                          uint16_t *tag_addr, uint16_t *round_seq)
{
    if (buf == NULL) {
        return -EINVAL;
    }

    if (len != UWB_TRACK_POLL_FRAME_SIZE) {
        return -EMSGSIZE;
    }

    const uwb_track_poll_frame_t *frame = (const uwb_track_poll_frame_t *)buf;

    int ret = validate_track_hdr(&frame->hdr, (uint8_t)UWB_FRAME_TYPE_TRACK_POLL);
    if (ret != 0) {
        return ret;
    }

    if (tag_addr != NULL) {
        *tag_addr = read_le16(frame->hdr.mac.src_addr);
    }

    if (round_seq != NULL) {
        *round_seq = read_le16(frame->payload.round_seq);
    }

    return 0;
}

int uwb_build_track_response(uint8_t *buf, uint16_t tag_addr, uint16_t anchor_addr,
                              uint8_t seq, uint16_t round_seq,
                              uint64_t poll_rx_ts, uint64_t resp_tx_ts,
                              uint8_t resp_slot_idx)
{
    if (buf == NULL) {
        return -EINVAL;
    }

    uwb_track_resp_frame_t *frame = (uwb_track_resp_frame_t *)buf;

    fill_mac_hdr(&frame->hdr.mac, tag_addr, anchor_addr, seq);
    frame->hdr.frame_type = (uint8_t)UWB_FRAME_TYPE_TRACK_RESPONSE;

    write_le16(frame->payload.round_seq, round_seq);
    uwb_ts_write40(frame->payload.poll_rx_ts, poll_rx_ts);
    uwb_ts_write40(frame->payload.resp_tx_ts, resp_tx_ts);
    frame->payload.resp_slot_idx = resp_slot_idx;

    return (int)UWB_TRACK_RESPONSE_FRAME_SIZE;
}

int uwb_parse_track_final(const uint8_t *buf, size_t len, uint16_t self_addr,
                           uint16_t *tag_addr, uint16_t *round_seq,
                           uint64_t *poll_tx_ts, uint64_t *final_tx_ts,
                           uint64_t *resp_rx_ts, bool *self_found)
{
    if (buf == NULL || self_found == NULL) {
        return -EINVAL;
    }

    *self_found = false;

    if (len < UWB_TRACK_FINAL_FIXED_SIZE) {
        return -EMSGSIZE;
    }

    const uwb_track_final_frame_t *frame = (const uwb_track_final_frame_t *)buf;

    int ret = validate_track_hdr(&frame->hdr, (uint8_t)UWB_FRAME_TYPE_TRACK_FINAL);
    if (ret != 0) {
        return ret;
    }

    uint8_t response_count = frame->payload.response_count;

    if (response_count > (uint8_t)UWB_TRACK_FINAL_MAX_RESPONSES) {
        return -EMSGSIZE;
    }

    if (len != UWB_TRACK_FINAL_FRAME_SIZE(response_count)) {
        return -EMSGSIZE;
    }

    if (tag_addr != NULL) {
        *tag_addr = read_le16(frame->hdr.mac.src_addr);
    }

    if (round_seq != NULL) {
        *round_seq = read_le16(frame->payload.round_seq);
    }

    if (poll_tx_ts != NULL) {
        *poll_tx_ts = uwb_ts_read40(frame->payload.poll_tx_ts);
    }

    if (final_tx_ts != NULL) {
        *final_tx_ts = uwb_ts_read40(frame->payload.final_tx_ts);
    }

    /* Scan the received response[] entries for the one matching this
     * anchor's own short address (uwb_frames.h SS"DS-TWR tracking frames"
     * "anchor / receiver side" usage note, step 5) -- absence is not an
     * error, it means the tag did not hear this anchor's RESPONSE this
     * round. */
    for (uint8_t i = 0; i < response_count; i++) {
        uint16_t entry_addr = read_le16(frame->payload.responses[i].anchor_addr);

        if (entry_addr == self_addr) {
            *self_found = true;
            if (resp_rx_ts != NULL) {
                *resp_rx_ts = uwb_ts_read40(frame->payload.responses[i].resp_rx_ts);
            }
            break;
        }
    }

    return 0;
}
