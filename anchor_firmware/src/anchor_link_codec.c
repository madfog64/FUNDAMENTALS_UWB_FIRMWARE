/*! ----------------------------------------------------------------------------
 * @file    anchor_link_codec.c
 * @brief   Host-testable Pi<->nRF anchor-link frame codec (UWB-368, ADR-049).
 *
 * See anchor_link_codec.h for the API contract. This file has no Zephyr
 * includes and touches no hardware -- it is pure byte manipulation over the
 * anchor_link.h wire structs, decoupled from the real transport
 * (anchor_link_uart.c) exactly like drivers/dw1000/uwb_twr_codec.c is
 * decoupled from dw1000_ranging.c.
 *
 * Reuses uwb_ts_write40()/uwb_ts_read40() (drivers/dw1000/uwb_twr_codec.h)
 * for the REPORT_TDOA payload's 40-bit DW1000 RX timestamp field -- same
 * LE40 wire representation as contracts/uwb/uwb_frames.h, so no second
 * implementation of that helper is warranted.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include "anchor_link_codec.h"

#include <errno.h>
#include <string.h>

#include "uwb_twr_codec.h" /* uwb_ts_read40() / uwb_ts_write40() -- shared LE40 helper */

/* ---------------------------------------------------------------------------
 * Local little-endian primitive helpers.
 *
 * anchor_link.h's wire structs already store multi-byte fields as
 * uint8_t[] arrays (no host-endianness dependence in the struct layout
 * itself); these helpers convert between that byte-array form and ordinary
 * C integer/float values. Float encode/decode assumes a little-endian,
 * IEEE-754 binary32 host -- true for both build targets this repo compiles
 * for (nRF52832 Cortex-M4F and the native 'unit_testing' host), matching
 * contracts/anchor-link/validate.py's struct.pack/unpack("<f", ...).
 * ------------------------------------------------------------------------- */

static void put_u16le(uint8_t dst[2], uint16_t v)
{
    dst[0] = (uint8_t)(v & 0xFFU);
    dst[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static uint16_t get_u16le(const uint8_t src[2])
{
    return (uint16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8));
}

static void put_u32le(uint8_t dst[4], uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFU);
    dst[1] = (uint8_t)((v >> 8) & 0xFFU);
    dst[2] = (uint8_t)((v >> 16) & 0xFFU);
    dst[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint32_t get_u32le(const uint8_t src[4])
{
    return (uint32_t)src[0] | ((uint32_t)src[1] << 8) | ((uint32_t)src[2] << 16) |
           ((uint32_t)src[3] << 24);
}

static void put_f32le(uint8_t dst[4], float v)
{
    uint32_t bits;

    memcpy(&bits, &v, sizeof(bits));
    put_u32le(dst, bits);
}

/* Not yet called by any encoder/decoder in this file (all current wire
 * float fields are TX-side only, nRF -> Pi) -- kept for symmetry with
 * put_f32le() and reserved for a future REPORT_* decoder. Marked "maybe
 * unused" so -Wunused-function (clang; gcc does not warn on an unused
 * static function that isn't 'static inline' at this translation-unit
 * scope) does not trip -Werror, same rationale as anchor_link.h's
 * ANCHOR_LINK_MAYBE_UNUSED. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((unused))
#endif
static float get_f32le(const uint8_t src[4])
{
    uint32_t bits = get_u32le(src);
    float v;

    memcpy(&v, &bits, sizeof(v));
    return v;
}

/* ---------------------------------------------------------------------------
 * Frame envelope
 * ------------------------------------------------------------------------- */

int anchor_link_codec_encode_frame(uint8_t *out, size_t out_cap,
                                    uint8_t msg_type,
                                    const uint8_t *payload, uint16_t payload_len,
                                    size_t *out_len)
{
    size_t total;

    if (out == NULL || (payload == NULL && payload_len != 0U)) {
        return -EINVAL;
    }
    if (payload_len > ANCHOR_LINK_MAX_PAYLOAD_SIZE) {
        return -EMSGSIZE;
    }

    total = (size_t)ANCHOR_LINK_HDR_SIZE + payload_len + ANCHOR_LINK_CRC_SIZE;
    if (out_cap < total) {
        return -ENOSPC;
    }

    out[ANCHOR_LINK_OFF_MAGIC + 0] = ANCHOR_LINK_MAGIC_0;
    out[ANCHOR_LINK_OFF_MAGIC + 1] = ANCHOR_LINK_MAGIC_1;
    out[ANCHOR_LINK_OFF_MAGIC + 2] = ANCHOR_LINK_MAGIC_2;
    out[ANCHOR_LINK_OFF_MAGIC + 3] = ANCHOR_LINK_MAGIC_3;
    out[ANCHOR_LINK_OFF_VER_MAJOR] = (uint8_t)ANCHOR_LINK_PROTOCOL_VERSION_MAJOR;
    out[ANCHOR_LINK_OFF_VER_MINOR] = (uint8_t)ANCHOR_LINK_PROTOCOL_VERSION_MINOR;
    out[ANCHOR_LINK_OFF_MSG_TYPE] = msg_type;
    out[ANCHOR_LINK_OFF_RESERVED] = 0U;
    put_u16le(&out[ANCHOR_LINK_OFF_PAYLOAD_LEN], payload_len);

    if (payload_len != 0U) {
        memcpy(&out[ANCHOR_LINK_OFF_PAYLOAD], payload, payload_len);
    }

    uint16_t crc = anchor_link_crc16_ccitt(out, (size_t)ANCHOR_LINK_HDR_SIZE + payload_len);

    put_u16le(&out[ANCHOR_LINK_HDR_SIZE + payload_len], crc);

    if (out_len != NULL) {
        *out_len = total;
    }
    return 0;
}

int anchor_link_codec_decode_frame(const uint8_t *buf, size_t buf_len,
                                    anchor_link_decoded_frame_t *out)
{
    uint16_t payload_len;
    size_t total_len;
    uint16_t crc_received;
    uint16_t crc_computed;

    if (buf == NULL || out == NULL) {
        return -EINVAL;
    }
    if (buf_len < ANCHOR_LINK_HDR_SIZE) {
        return -EMSGSIZE;
    }
    if (buf[ANCHOR_LINK_OFF_MAGIC + 0] != ANCHOR_LINK_MAGIC_0 ||
        buf[ANCHOR_LINK_OFF_MAGIC + 1] != ANCHOR_LINK_MAGIC_1 ||
        buf[ANCHOR_LINK_OFF_MAGIC + 2] != ANCHOR_LINK_MAGIC_2 ||
        buf[ANCHOR_LINK_OFF_MAGIC + 3] != ANCHOR_LINK_MAGIC_3) {
        return -EPROTO;
    }

    payload_len = get_u16le(&buf[ANCHOR_LINK_OFF_PAYLOAD_LEN]);

    /* MUST be checked before any "is the buffer long enough" check below --
     * see anchor_link.h's "Maximum frame / payload size bound" section. */
    if (payload_len > ANCHOR_LINK_MAX_PAYLOAD_SIZE) {
        return -EMSGSIZE;
    }

    if (buf[ANCHOR_LINK_OFF_VER_MAJOR] != (uint8_t)ANCHOR_LINK_PROTOCOL_VERSION_MAJOR) {
        return -EPROTO;
    }

    total_len = (size_t)ANCHOR_LINK_HDR_SIZE + payload_len + ANCHOR_LINK_CRC_SIZE;
    if (buf_len < total_len) {
        return -EMSGSIZE;
    }

    crc_received = get_u16le(&buf[ANCHOR_LINK_HDR_SIZE + payload_len]);
    crc_computed = anchor_link_crc16_ccitt(buf, (size_t)ANCHOR_LINK_HDR_SIZE + payload_len);
    if (crc_received != crc_computed) {
        return -EPROTO;
    }

    out->msg_type = buf[ANCHOR_LINK_OFF_MSG_TYPE];
    out->version_major = buf[ANCHOR_LINK_OFF_VER_MAJOR];
    out->version_minor = buf[ANCHOR_LINK_OFF_VER_MINOR];
    out->payload = &buf[ANCHOR_LINK_OFF_PAYLOAD];
    out->payload_len = payload_len;
    return 0;
}

/* ---------------------------------------------------------------------------
 * CONFIG (0x10) -- Pi -> nRF, decode only
 * ------------------------------------------------------------------------- */

int anchor_link_codec_decode_config(const uint8_t *payload, uint16_t payload_len,
                                     anchor_link_config_t *out)
{
    if (payload == NULL || out == NULL) {
        return -EINVAL;
    }
    if (payload_len != ANCHOR_LINK_CONFIG_PAYLOAD_SIZE) {
        return -EMSGSIZE;
    }

    out->positioning_mode = payload[0];
    out->role = payload[1];
    out->own_anchor_addr = get_u16le(&payload[2]);
    out->clock_master = (payload[4] & ANCHOR_LINK_CONFIG_FLAG_CLOCK_MASTER) != 0U;
    memcpy(out->session_id, &payload[5], ANCHOR_LINK_SESSION_ID_SIZE);
    out->slot_idx = payload[21];
    out->slot_count = payload[22];
    out->slot_duration_us = get_u16le(&payload[23]);
    out->guard_time_us = get_u16le(&payload[25]);
    out->antenna_delay_dtu = get_u16le(&payload[27]);
    out->phase = payload[29];
    out->tag_slot_count = payload[30];
    out->base_reply_delay_dtu = get_u32le(&payload[31]);
    out->poll_airtime_dtu = get_u32le(&payload[35]);
    out->final_airtime_dtu = get_u32le(&payload[39]);
    return 0;
}

/* ---------------------------------------------------------------------------
 * STATUS (0x20) -- nRF -> Pi, encode only ("heartbeat", ADR-049 Sec2)
 * ------------------------------------------------------------------------- */

int anchor_link_codec_encode_status(uint8_t *out, size_t out_cap,
                                     const anchor_link_status_t *status,
                                     size_t *out_len)
{
    if (out == NULL || status == NULL) {
        return -EINVAL;
    }
    if (out_cap < ANCHOR_LINK_STATUS_PAYLOAD_SIZE) {
        return -ENOSPC;
    }

    out[0] = status->fw_version_major;
    out[1] = status->fw_version_minor;
    out[2] = status->fw_version_patch;
    out[3] = status->health_flags;
    put_u32le(&out[4], status->uptime_s);

    if (out_len != NULL) {
        *out_len = ANCHOR_LINK_STATUS_PAYLOAD_SIZE;
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * REPORT_DS_TWR (0x01) -- nRF -> Pi, encode only (stub, UWB-369 wires real data)
 * ------------------------------------------------------------------------- */

int anchor_link_codec_encode_report_ds_twr(uint8_t *out, size_t out_cap,
                                            uint16_t tag_addr, uint8_t exchange_seq,
                                            const anchor_link_range_entry_val_t *ranges,
                                            uint8_t range_count,
                                            size_t *out_len)
{
    size_t total;

    if (out == NULL || (ranges == NULL && range_count != 0U)) {
        return -EINVAL;
    }
    if (range_count > ANCHOR_LINK_DS_TWR_MAX_RANGES) {
        return -EMSGSIZE;
    }

    total = ANCHOR_LINK_REPORT_DS_TWR_PAYLOAD_SIZE(range_count);
    if (out_cap < total) {
        return -ENOSPC;
    }

    put_u16le(&out[0], tag_addr);
    out[2] = exchange_seq;
    out[3] = range_count;

    for (uint8_t i = 0; i < range_count; i++) {
        uint8_t *entry = &out[ANCHOR_LINK_REPORT_DS_TWR_FIXED_SIZE + (16U * i)];
        const anchor_link_range_entry_val_t *e = &ranges[i];
        uint8_t quality_flags = 0U;

        if (e->quality_present) {
            quality_flags |= ANCHOR_LINK_QUALITY_FLAG_PRESENT;
        }
        if (e->nlos_present) {
            quality_flags |= ANCHOR_LINK_QUALITY_FLAG_NLOS_PRESENT;
            if (e->nlos_suspect) {
                quality_flags |= ANCHOR_LINK_QUALITY_FLAG_NLOS_SUSPECT;
            }
        }

        /* contracts/anchor-link/validate.py's encode_report_ds_twr() always
         * writes 0.0 for fp_index_db/rx_power_db when quality is not present
         * (its RangeEntry.fp_index_db/.rx_power_db are None), REGARDLESS of
         * whatever the caller happened to leave in those fields -- byte-exact
         * conformance with that canonical reference requires the same here.
         * Not conditioning this on e->quality_present was a UWB-368 stub-only
         * gap (the stub was never called with meaningful float garbage);
         * fixed as part of UWB-369 wiring a real encoder caller. */
        put_u16le(&entry[0], e->anchor_addr);
        put_u32le(&entry[2], e->range_mm);
        put_f32le(&entry[6], e->quality_present ? e->fp_index_db : 0.0f);
        put_f32le(&entry[10], e->quality_present ? e->rx_power_db : 0.0f);
        entry[14] = quality_flags;
        entry[15] = e->valid ? 1U : 0U;
    }

    if (out_len != NULL) {
        *out_len = total;
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * REPORT_TDOA (0x02) -- nRF -> Pi, encode only (stub, UWB-370 wires real data)
 * ------------------------------------------------------------------------- */

int anchor_link_codec_encode_report_tdoa(uint8_t *out, size_t out_cap,
                                          uint16_t tag_addr, uint16_t blink_count,
                                          uint64_t rx_ts,
                                          bool quality_present,
                                          float fp_index_db, float rx_power_db,
                                          bool nlos_present, bool nlos_suspect,
                                          size_t *out_len)
{
    size_t total;
    uint8_t quality_flags = 0U;

    if (out == NULL) {
        return -EINVAL;
    }

    total = quality_present ? ANCHOR_LINK_REPORT_TDOA_MAX_PAYLOAD_SIZE
                             : ANCHOR_LINK_REPORT_TDOA_MIN_PAYLOAD_SIZE;
    if (out_cap < total) {
        return -ENOSPC;
    }

    if (quality_present) {
        quality_flags |= ANCHOR_LINK_QUALITY_FLAG_PRESENT;
    }
    if (nlos_present) {
        quality_flags |= ANCHOR_LINK_QUALITY_FLAG_NLOS_PRESENT;
        if (nlos_suspect) {
            quality_flags |= ANCHOR_LINK_QUALITY_FLAG_NLOS_SUSPECT;
        }
    }

    put_u16le(&out[0], tag_addr);
    put_u16le(&out[2], blink_count);
    uwb_ts_write40(&out[4], rx_ts);
    out[9] = quality_flags;

    if (quality_present) {
        put_f32le(&out[10], fp_index_db);
        put_f32le(&out[14], rx_power_db);
    }

    if (out_len != NULL) {
        *out_len = total;
    }
    return 0;
}
