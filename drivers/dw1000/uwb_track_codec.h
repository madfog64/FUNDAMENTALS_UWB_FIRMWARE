/*! ----------------------------------------------------------------------------
 * @file    uwb_track_codec.h
 * @brief   Host-testable DS-TWR tracking frame codec (UWB-357).
 *
 * Pure byte manipulation over the pinned uwb_frames.h TRACK_POLL/RESPONSE/
 * FINAL structs (UWB_FRAME_TYPE_TRACK_POLL/RESPONSE/FINAL, 0x30-0x32,
 * contracts/uwb v0.7, ADR-048 SS2) -- no hardware, no deca_driver calls.
 * Mirrors uwb_twr_codec.h's build/parse split, giving a fast, deterministic
 * unit-test surface (tests/track_codec/) for the initiator state machine
 * implemented elsewhere (twr_initiator.c).
 *
 * Tag == DS-TWR tracking *initiator* (ADR-048 SS2), the opposite role from the
 * calibration exchange's twr_responder.c -- the initiator-side half of the
 * family:
 *   - uwb_build_track_poll()      Tag builds + broadcasts TRACK_POLL.
 *   - uwb_parse_track_response()  Tag parses each anchor's unicast
 *                                  TRACK_RESPONSE.
 *   - uwb_build_track_final()     Tag builds + broadcasts the variable-length
 *                                  TRACK_FINAL closing the round.
 *
 * The anchor (responder) side of the family -- building TRACK_RESPONSE and
 * parsing TRACK_POLL/TRACK_FINAL -- is implemented here too (UWB-369,
 * anchor_firmware's ds_twr_responder.c consumes these):
 *   - uwb_parse_track_poll()      Anchor parses the broadcast TRACK_POLL.
 *   - uwb_build_track_response()  Anchor builds its unicast TRACK_RESPONSE.
 *   - uwb_parse_track_final()     Anchor parses the broadcast TRACK_FINAL and
 *                                  locates its own (anchor_addr, T4) entry.
 *
 * All multi-byte fields are little-endian, per contracts/uwb/README.md
 * SS"Byte order and bit-numbering conventions". Nothing here touches the
 * radio, SPI, or timers. uwb_ts_read40()/uwb_ts_write40() (uwb_twr_codec.h)
 * are reused as-is -- the 40-bit DW1000 timestamp encoding is identical
 * across every frame family.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#ifndef UWB_TRACK_CODEC_H_
#define UWB_TRACK_CODEC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief One (anchor_addr, resp_rx_ts) entry of a TRACK_FINAL's
 *        variable-length response list.
 *
 * @c resp_rx_ts is T4 in DS-TWR terms: the tag's own DW1000 RX timestamp of
 * that anchor's TRACK_RESPONSE (see uwb_frames.h SS"DS-TWR tracking frames").
 */
typedef struct {
    uint16_t anchor_addr; /**< Responding anchor's 16-bit short address. */
    uint64_t resp_rx_ts;  /**< T4 -- 40-bit DW1000 timestamp. */
} uwb_track_final_entry_t;

/**
 * @brief Build a complete TRACK_POLL frame (UWB_FRAME_TYPE_TRACK_POLL).
 *
 * Broadcasts (dest_addr = UWB_ADDR_BROADCAST) to open a tracking round; every
 * anchor in range is a potential responder. Carries only @p round_seq -- T1
 * (this frame's scheduled TX timestamp) is NOT embedded here; it is computed
 * by the caller (dw1000_delayed_tx_time()) before transmission and embedded
 * later in TRACK_FINAL, exactly as the DS-TWR calibration POLL/FINAL split
 * works for T1 in uwb_twr_codec.c.
 *
 * @param buf         Destination buffer; must be at least
 *                      UWB_TRACK_POLL_FRAME_SIZE bytes.
 * @param tag_addr     This tag's 16-bit short address (frame src_addr).
 * @param seq          MAC sequence number to embed.
 * @param round_seq    Per-tag ranging-round counter, echoed by every
 *                      responding anchor's TRACK_RESPONSE.
 * @return  UWB_TRACK_POLL_FRAME_SIZE (12) on success; negative errno if
 *          @p buf is NULL.
 */
int uwb_build_track_poll(uint8_t *buf, uint16_t tag_addr, uint8_t seq,
                          uint16_t round_seq);

/**
 * @brief Parse and validate a TRACK_RESPONSE frame
 *        (UWB_FRAME_TYPE_TRACK_RESPONSE).
 *
 * Validates the Frame Control word, PAN ID, frame_type, and buffer length
 * before extracting fields; rejects malformed frames with a negative errno
 * rather than reading out of bounds. Does NOT check dest_addr against any
 * expected tag address -- callers needing that (e.g. twr_initiator.c) read
 * it directly from the raw buffer at UWB_OFF_DEST_ADDR, mirroring
 * twr_responder.c's uwb_parse_twr_poll() convention.
 *
 * @param buf                Received frame buffer.
 * @param len                Number of valid bytes in @p buf.
 * @param[out] anchor_addr    Set to the frame's src_addr (the responding
 *                            anchor). May be NULL.
 * @param[out] round_seq      Set to the payload's round_seq (echoed from the
 *                            TRACK_POLL that opened this round). May be NULL.
 * @param[out] poll_rx_ts     Set to T2 (the anchor's own POLL RX timestamp).
 *                            May be NULL.
 * @param[out] resp_tx_ts     Set to T3 (the anchor's own scheduled RESPONSE
 *                            TX timestamp). May be NULL.
 * @param[out] resp_slot_idx  Set to the anchor's response sub-slot index.
 *                            May be NULL.
 * @return  0 on success.
 * @return  -EINVAL    @p buf is NULL.
 * @return  -EMSGSIZE  @p len != UWB_TRACK_RESPONSE_FRAME_SIZE.
 * @return  -EPROTO    Frame Control or PAN ID mismatch, or frame_type is not
 *                      UWB_FRAME_TYPE_TRACK_RESPONSE.
 */
int uwb_parse_track_response(const uint8_t *buf, size_t len,
                              uint16_t *anchor_addr, uint16_t *round_seq,
                              uint64_t *poll_rx_ts, uint64_t *resp_tx_ts,
                              uint8_t *resp_slot_idx);

/**
 * @brief Build a TRACK_FINAL frame (UWB_FRAME_TYPE_TRACK_FINAL),
 *        UWB_TRACK_FINAL_FRAME_SIZE(@p response_count) bytes.
 *
 * Broadcasts (dest_addr = UWB_ADDR_BROADCAST) to close a tracking round.
 * Embeds T1 (this round's POLL TX timestamp) and T5 (this frame's own
 * scheduled TX timestamp, written into the payload before transmission --
 * see uwb_frames.h SS"DS-TWR tracking frames"), plus the list of
 * (anchor_addr, resp_rx_ts=T4) pairs for every TRACK_RESPONSE this tag
 * actually heard this round.
 *
 * Per the wire encoding convention (uwb_frames.h), the ACTUAL bytes written
 * to @p buf are only UWB_TRACK_FINAL_FRAME_SIZE(@p response_count) -- the
 * caller's buffer only needs to be that large, not the full
 * UWB_TRACK_FINAL_MAX_FRAME_SIZE staging-buffer size.
 *
 * @param buf              Destination buffer; must be at least
 *                          UWB_TRACK_FINAL_FRAME_SIZE(@p response_count)
 *                          bytes.
 * @param tag_addr          This tag's 16-bit short address (frame src_addr).
 * @param seq                MAC sequence number to embed.
 * @param round_seq          This round's counter (matches the TRACK_POLL that
 *                          opened it).
 * @param poll_tx_ts         T1 -- this tag's scheduled TRACK_POLL TX
 *                          timestamp.
 * @param final_tx_ts        T5 -- this frame's own scheduled TX timestamp.
 * @param responses          Array of @p response_count (anchor_addr,
 *                          resp_rx_ts) entries. May be NULL iff
 *                          @p response_count is 0.
 * @param response_count     Number of valid entries in @p responses;
 *                          0 <= @p response_count <= UWB_TRACK_FINAL_MAX_RESPONSES.
 * @return  UWB_TRACK_FINAL_FRAME_SIZE(@p response_count) on success; negative
 *          errno on failure.
 * @return  -EINVAL    @p buf is NULL, or @p responses is NULL while
 *                      @p response_count > 0.
 * @return  -EMSGSIZE  @p response_count > UWB_TRACK_FINAL_MAX_RESPONSES.
 */
int uwb_build_track_final(uint8_t *buf, uint16_t tag_addr, uint8_t seq,
                           uint16_t round_seq, uint64_t poll_tx_ts,
                           uint64_t final_tx_ts,
                           const uwb_track_final_entry_t *responses,
                           uint8_t response_count);

/* ---------------------------------------------------------------------------
 * Anchor (responder) side -- UWB-369, ADR-048 SS3
 * --------------------------------------------------------------------------- */

/**
 * @brief Parse and validate a TRACK_POLL frame (UWB_FRAME_TYPE_TRACK_POLL).
 *
 * Anchor-side counterpart to uwb_build_track_poll(): a responding anchor
 * calls this right after dw1000_rx() hears a POLL, to recover the polling
 * tag's short address (the frame's src_addr) and this round's round_seq.
 * TRACK_POLL is broadcast (dest_addr = UWB_ADDR_BROADCAST) -- there is no
 * per-anchor destination to validate, unlike the calibration exchange's
 * unicast POLL (uwb_parse_twr_poll()).
 *
 * @param buf              Received frame buffer.
 * @param len              Number of valid bytes in @p buf.
 * @param[out] tag_addr     Set to the frame's src_addr (the polling tag).
 *                          May be NULL.
 * @param[out] round_seq    Set to the payload's round_seq. May be NULL.
 * @return  0 on success.
 * @return  -EINVAL    @p buf is NULL.
 * @return  -EMSGSIZE  @p len != UWB_TRACK_POLL_FRAME_SIZE.
 * @return  -EPROTO    Frame Control or PAN ID mismatch, or frame_type is not
 *                      UWB_FRAME_TYPE_TRACK_POLL.
 */
int uwb_parse_track_poll(const uint8_t *buf, size_t len,
                          uint16_t *tag_addr, uint16_t *round_seq);

/**
 * @brief Build a TRACK_RESPONSE frame (UWB_FRAME_TYPE_TRACK_RESPONSE).
 *
 * Anchor-side counterpart to uwb_parse_track_response(): unicasts this
 * anchor's response back to the polling tag, scheduled in this anchor's
 * provisioned response sub-slot within the round (contracts/anchor-link
 * CONFIG's slot_idx/slot_count/slot_duration_us, ADR-049).
 *
 * @param buf              Destination buffer; must be at least
 *                          UWB_TRACK_RESPONSE_FRAME_SIZE bytes.
 * @param tag_addr          Destination -- the polling tag's short address
 *                          (frame dest_addr).
 * @param anchor_addr        This anchor's own short address (frame src_addr).
 * @param seq                MAC sequence number to embed.
 * @param round_seq          Copied from the TRACK_POLL that opened this round.
 * @param poll_rx_ts         T2 -- this anchor's own DW1000 RX timestamp of
 *                          the POLL.
 * @param resp_tx_ts         T3 -- this anchor's own scheduled DW1000 TX
 *                          timestamp of this RESPONSE.
 * @param resp_slot_idx      This anchor's response sub-slot index within the
 *                          round, 0-based.
 * @return  UWB_TRACK_RESPONSE_FRAME_SIZE (23) on success; negative errno if
 *          @p buf is NULL.
 */
int uwb_build_track_response(uint8_t *buf, uint16_t tag_addr, uint16_t anchor_addr,
                              uint8_t seq, uint16_t round_seq,
                              uint64_t poll_rx_ts, uint64_t resp_tx_ts,
                              uint8_t resp_slot_idx);

/**
 * @brief Parse a TRACK_FINAL frame and locate this anchor's own T4 entry.
 *
 * Anchor-side counterpart to uwb_build_track_final(): validates the frame's
 * fixed portion and its variable-length response list against the
 * response_count byte (uwb_frames.h SS"DS-TWR tracking frames" "anchor /
 * receiver side" usage note), then scans responses[] for the entry whose
 * anchor_addr matches @p self_addr.
 *
 * @param buf                Received frame buffer.
 * @param len                Number of valid bytes in @p buf.
 * @param self_addr           This anchor's own short address to search for
 *                            in the response list.
 * @param[out] tag_addr        Set to the frame's src_addr (the tag that closed
 *                            this round). May be NULL.
 * @param[out] round_seq       Set to the payload's round_seq. May be NULL.
 * @param[out] poll_tx_ts      Set to T1 (poll_tx_ts). May be NULL.
 * @param[out] final_tx_ts     Set to T5 (final_tx_ts). May be NULL.
 * @param[out] resp_rx_ts      Set to this anchor's T4 (resp_rx_ts) iff a
 *                            matching entry was found; left untouched
 *                            otherwise -- always check @p *self_found before
 *                            relying on this value. May be NULL.
 * @param[out] self_found      Set to true iff an entry matching @p self_addr
 *                            was found in the response list (i.e. this
 *                            anchor's RESPONSE reached the tag and it can
 *                            range this round); false otherwise (the frame is
 *                            still well-formed -- this is not an error).
 *                            Must NOT be NULL.
 * @return  0 on success (frame well-formed; check @p *self_found separately).
 * @return  -EINVAL    @p buf or @p self_found is NULL.
 * @return  -EMSGSIZE  @p len is shorter than UWB_TRACK_FINAL_FIXED_SIZE, the
 *                      declared response_count exceeds
 *                      UWB_TRACK_FINAL_MAX_RESPONSES, or @p len does not
 *                      equal UWB_TRACK_FINAL_FRAME_SIZE(response_count).
 * @return  -EPROTO    Frame Control or PAN ID mismatch, or frame_type is not
 *                      UWB_FRAME_TYPE_TRACK_FINAL.
 */
int uwb_parse_track_final(const uint8_t *buf, size_t len, uint16_t self_addr,
                           uint16_t *tag_addr, uint16_t *round_seq,
                           uint64_t *poll_tx_ts, uint64_t *final_tx_ts,
                           uint64_t *resp_rx_ts, bool *self_found);

#ifdef __cplusplus
}
#endif

#endif /* UWB_TRACK_CODEC_H_ */
