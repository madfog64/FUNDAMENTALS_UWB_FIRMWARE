/*! ----------------------------------------------------------------------------
 * @file    anchor_link_codec.h
 * @brief   Host-testable Pi<->nRF anchor-link frame codec (UWB-368, ADR-049).
 *
 * Pure byte manipulation over the pinned anchor_link.h wire structs -- no
 * hardware, no Zephyr UART/USB calls.  Same "codec is pure, transport is
 * separate" split this repo already uses for the UWB radio frames
 * (drivers/dw1000/uwb_twr_codec.c) and the tag join/track frames
 * (uwb_join_codec.c / uwb_track_codec.c): this module only turns
 * anchor_link_*_payload_t byte layouts into/from ergonomic C values, giving a
 * fast, deterministic unit-test surface (tests/anchor_link_codec/) decoupled
 * from the real CDC-ACM/UART transport (anchor_link_uart.c).
 *
 * Directions on this anchor (per contracts/anchor-link/README.md):
 *   - CONFIG        Pi -> nRF   decode only
 *   - STATUS        nRF -> Pi   encode only (this is the "heartbeat", ADR-049 Sec2)
 *   - REPORT_DS_TWR nRF -> Pi   encode only (stub -- no ranging yet, UWB-369)
 *   - REPORT_TDOA   nRF -> Pi   encode only (stub -- no ranging yet, UWB-370)
 *
 * All multi-byte integer fields are little-endian; float fields are
 * IEEE-754 binary32 little-endian -- both encode/decode here assume a
 * little-endian host (true for both build targets this repo compiles for:
 * the nRF52832 Cortex-M4F and the native `unit_testing` host), matching
 * contracts/anchor-link/validate.py's struct.pack/unpack("<...") convention.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#ifndef ANCHOR_LINK_CODEC_H_
#define ANCHOR_LINK_CODEC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "anchor_link.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Result of a successful anchor_link_codec_decode_frame() call.
 *
 * @p payload points into the caller-supplied @p buf passed to
 * anchor_link_codec_decode_frame() -- it is a view, not a copy, and is only
 * valid as long as @p buf is.
 */
typedef struct {
    uint8_t msg_type;      /* anchor_link_msg_type_t */
    uint8_t version_major; /* frame's ANCHOR_LINK_PROTOCOL_VERSION_MAJOR at TX time */
    uint8_t version_minor; /* frame's ANCHOR_LINK_PROTOCOL_VERSION_MINOR at TX time */
    const uint8_t *payload;
    uint16_t payload_len;
} anchor_link_decoded_frame_t;

/**
 * @brief Encode a complete anchor-link frame (envelope + payload + CRC16).
 *
 * Wraps an already-encoded message payload (e.g. from
 * anchor_link_codec_encode_status()) in the frame envelope: magic, the
 * pinned ANCHOR_LINK_PROTOCOL_VERSION_{MAJOR,MINOR}, @p msg_type, a zero
 * reserved byte, the LE payload length, the payload itself, and a trailing
 * CRC16/CCITT computed via anchor_link_crc16_ccitt() (anchor_link.h).
 *
 * @param out           Destination buffer.
 * @param out_cap       Capacity of @p out in bytes.
 * @param msg_type      anchor_link_msg_type_t value.
 * @param payload       Payload bytes (may be NULL iff @p payload_len == 0).
 * @param payload_len   Payload length; must be <= ANCHOR_LINK_MAX_PAYLOAD_SIZE.
 * @param[out] out_len  Set to the total frame length on success. May be NULL.
 * @return  0 on success.
 * @return  -EINVAL   @p out is NULL, or @p payload is NULL with nonzero @p payload_len.
 * @return  -EMSGSIZE @p payload_len exceeds ANCHOR_LINK_MAX_PAYLOAD_SIZE.
 * @return  -ENOSPC   @p out_cap is too small for the resulting frame.
 */
int anchor_link_codec_encode_frame(uint8_t *out, size_t out_cap,
                                    uint8_t msg_type,
                                    const uint8_t *payload, uint16_t payload_len,
                                    size_t *out_len);

/**
 * @brief Decode and validate one anchor-link frame from a byte buffer.
 *
 * Validates, in order: buffer long enough for the header, magic, the
 * declared payload_len against ANCHOR_LINK_MAX_PAYLOAD_SIZE (checked BEFORE
 * any "is the buffer long enough for this payload_len" check -- see
 * anchor_link.h's "Maximum frame / payload size bound" section and
 * contracts/anchor-link/validate.py's decode_frame() for why this ordering
 * is a MUST for every decoder), the major protocol version, buffer length
 * against the declared total frame size, and finally the CRC16.
 *
 * @param buf           Received bytes (a single frame, or a stream prefix
 *                       that starts with a frame -- trailing bytes beyond
 *                       the decoded frame are ignored).
 * @param buf_len        Number of valid bytes in @p buf.
 * @param[out] out        Filled in on success; @p out->payload points into @p buf.
 * @return  0 on success.
 * @return  -EINVAL    @p buf or @p out is NULL.
 * @return  -EMSGSIZE  @p buf_len is shorter than the header, or shorter than
 *                     the declared total frame size (header + payload_len + CRC).
 * @return  -EPROTO    Bad magic, unsupported major version, or CRC mismatch.
 * @return  -EMSGSIZE  (also) declared payload_len exceeds ANCHOR_LINK_MAX_PAYLOAD_SIZE.
 */
int anchor_link_codec_decode_frame(const uint8_t *buf, size_t buf_len,
                                    anchor_link_decoded_frame_t *out);

/**
 * @brief Ergonomic (non-wire-byte-order) view of a decoded CONFIG payload.
 */
typedef struct {
    uint8_t positioning_mode;                        /* anchor_link_positioning_mode_t */
    uint8_t role;                                     /* anchor_link_role_t */
    uint16_t own_anchor_addr;
    bool clock_master;
    uint8_t session_id[ANCHOR_LINK_SESSION_ID_SIZE];  /* all-zero = no active session */
    uint8_t slot_idx;
    uint8_t slot_count;
    uint16_t slot_duration_us;
    uint16_t guard_time_us;
    uint16_t antenna_delay_dtu;
    uint8_t phase;                 /* anchor_link_calibration_phase_t -- appended v0.3 (UWB-379/380) */
    /* DS-TWR superframe schedule fields -- appended v0.4 (UWB-385/UWB-386).
     * Only meaningful when positioning_mode == ANCHOR_LINK_POSITIONING_MODE_DS_TWR
     * -- see anchor_link.h's CONFIG payload doc block / README.md's
     * "ds_twr-mode timing-field semantics" section for how these combine
     * with slot_count/slot_duration_us to derive a round/superframe
     * schedule. All-zero on a CONFIG from a gateway that has not yet been
     * upgraded to populate them (UWB-387) -- callers MUST treat that as "no
     * schedule available", not a valid zero-length schedule
     * (ds_twr_round_schedule_create(), anchor_firmware/src/
     * ds_twr_config_schedule.c, already rejects tag_slot_count == 0 for this
     * reason). */
    uint8_t tag_slot_count;
    uint32_t base_reply_delay_dtu;
    uint32_t poll_airtime_dtu;
    uint32_t final_airtime_dtu;
} anchor_link_config_t;

/**
 * @brief Decode an ANCHOR_LINK_MSG_CONFIG (0x10) payload, Pi -> nRF.
 *
 * @param payload        Payload bytes (as returned by
 *                        anchor_link_codec_decode_frame()'s ->payload).
 * @param payload_len     Payload length.
 * @param[out] out         Filled in on success.
 * @return  0 on success.
 * @return  -EINVAL     @p payload or @p out is NULL (unless @p payload_len == 0,
 *                      which is always rejected below anyway -- CONFIG is fixed-size).
 * @return  -EMSGSIZE   @p payload_len != ANCHOR_LINK_CONFIG_PAYLOAD_SIZE (43).
 */
int anchor_link_codec_decode_config(const uint8_t *payload, uint16_t payload_len,
                                     anchor_link_config_t *out);

/**
 * @brief Ergonomic view used to build an ANCHOR_LINK_MSG_STATUS (0x20) payload.
 */
typedef struct {
    uint8_t fw_version_major;
    uint8_t fw_version_minor;
    uint8_t fw_version_patch;
    uint8_t health_flags; /* ANCHOR_LINK_HEALTH_FLAG_* bitfield */
    uint32_t uptime_s;
} anchor_link_status_t;

/**
 * @brief Encode an ANCHOR_LINK_MSG_STATUS (0x20) payload, nRF -> Pi.
 *
 * This is the periodic heartbeat message (ADR-049 Sec2 "status/heartbeat").
 *
 * @param out           Destination buffer.
 * @param out_cap       Capacity of @p out; must be >= ANCHOR_LINK_STATUS_PAYLOAD_SIZE.
 * @param status         Fields to encode.
 * @param[out] out_len    Set to ANCHOR_LINK_STATUS_PAYLOAD_SIZE on success. May be NULL.
 * @return  0 on success.
 * @return  -EINVAL     @p out or @p status is NULL.
 * @return  -ENOSPC     @p out_cap is too small.
 */
int anchor_link_codec_encode_status(uint8_t *out, size_t out_cap,
                                     const anchor_link_status_t *status,
                                     size_t *out_len);

/**
 * @brief One AnchorRange entry, ergonomic view (mirrors anchor_link_range_entry_t).
 *
 * quality_present gates whether fp_index_db/rx_power_db are meaningful
 * (QUALITY_FLAG_PRESENT); nlos_present independently gates whether
 * nlos_suspect is meaningful (QUALITY_FLAG_NLOS_PRESENT) -- see
 * anchor_link.h's REPORT_DS_TWR payload documentation.
 */
typedef struct {
    uint16_t anchor_addr;
    uint32_t range_mm;
    bool quality_present;
    float fp_index_db;
    float rx_power_db;
    bool nlos_present;
    bool nlos_suspect;
    bool valid;
} anchor_link_range_entry_val_t;

/**
 * @brief Encode an ANCHOR_LINK_MSG_REPORT_DS_TWR (0x01) payload, nRF -> Pi.
 *
 * Stub-report encoder (UWB-368 scope: no DS-TWR ranging exchange yet --
 * UWB-369).  Not called from the main loop in this ticket; exercised only by
 * tests/anchor_link_codec/ so the wire encoder is proven byte-exact ahead of
 * UWB-369 wiring it to a real ranging result.  @p range_count == 0 is valid
 * (an anchor with nothing to report yet).
 *
 * @param out            Destination buffer.
 * @param out_cap        Capacity of @p out.
 * @param tag_addr        RangeRecord.tag_addr.
 * @param exchange_seq     RangeRecord.exchange_seq (mod 256).
 * @param ranges          Array of @p range_count entries (may be NULL iff
 *                        @p range_count == 0).
 * @param range_count      0 <= range_count <= ANCHOR_LINK_DS_TWR_MAX_RANGES (4).
 * @param[out] out_len     Set to the encoded payload length on success. May be NULL.
 * @return  0 on success.
 * @return  -EINVAL     @p out is NULL, or @p ranges is NULL with nonzero @p range_count.
 * @return  -EMSGSIZE   @p range_count exceeds ANCHOR_LINK_DS_TWR_MAX_RANGES.
 * @return  -ENOSPC     @p out_cap is too small for the resulting payload.
 */
int anchor_link_codec_encode_report_ds_twr(uint8_t *out, size_t out_cap,
                                            uint16_t tag_addr, uint8_t exchange_seq,
                                            const anchor_link_range_entry_val_t *ranges,
                                            uint8_t range_count,
                                            size_t *out_len);

/**
 * @brief Encode an ANCHOR_LINK_MSG_REPORT_TDOA (0x02) payload, nRF -> Pi.
 *
 * Stub-report encoder (UWB-368 scope: no TDoA passive-RX path yet --
 * UWB-370).  See anchor_link_codec_encode_report_ds_twr()'s doc comment for
 * why this exists ahead of the real ranging wiring.
 *
 * @param out             Destination buffer.
 * @param out_cap         Capacity of @p out.
 * @param tag_addr         Tag's assigned short address.
 * @param blink_count       Matches uwb_tag_blink_payload_t.blink_count.
 * @param rx_ts             This anchor's DW1000 RX timestamp of the blink;
 *                         only the low 40 bits are encoded (uwb_ts_write40()
 *                         semantics, drivers/dw1000/uwb_twr_codec.h).
 * @param quality_present    Whether to append the 8-byte quality block.
 * @param fp_index_db        Meaningful only if @p quality_present.
 * @param rx_power_db         Meaningful only if @p quality_present.
 * @param nlos_present        Whether nlos_suspect is meaningful (independent
 *                          of @p quality_present).
 * @param nlos_suspect        Meaningful only if @p nlos_present.
 * @param[out] out_len        Set to the encoded payload length (10 or 18) on
 *                          success. May be NULL.
 * @return  0 on success.
 * @return  -EINVAL      @p out is NULL.
 * @return  -ENOSPC      @p out_cap is too small for the resulting payload.
 */
int anchor_link_codec_encode_report_tdoa(uint8_t *out, size_t out_cap,
                                          uint16_t tag_addr, uint16_t blink_count,
                                          uint64_t rx_ts,
                                          bool quality_present,
                                          float fp_index_db, float rx_power_db,
                                          bool nlos_present, bool nlos_suspect,
                                          size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* ANCHOR_LINK_CODEC_H_ */
