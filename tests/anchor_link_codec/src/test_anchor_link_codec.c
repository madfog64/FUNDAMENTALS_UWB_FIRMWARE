/*! ----------------------------------------------------------------------------
 * @file    test_anchor_link_codec.c
 * @brief   ztest suite: Pi<->nRF anchor-link frame codec (UWB-368, ADR-049)
 *
 * Platform: unit_testing (native-hosted, no Zephyr kernel, no real UART/USB).
 *
 * Golden-byte fixtures below were generated with the independent Python
 * reference codec, contracts/anchor-link/validate.py (FUNDAMENTALS_SPORTS
 * repo, pinned at ANCHOR_LINK_PROTOCOL_VERSION "0.4" -- see this repo's
 * CONTRACTS_VERSION), via a small ad hoc script that imports validate.py and
 * calls its encode_frame()/encode_config()/encode_status()/
 * encode_report_ds_twr()/encode_report_tdoa() for the field values commented
 * next to each fixture below, e.g.:
 *
 *   import sys; sys.path.insert(0, "contracts/anchor-link")
 *   import validate as v
 *   cfg = v.Config(positioning_mode=v.POSITIONING_MODE_TDOA, ...)
 *   frame = v.encode_frame(v.MSG_CONFIG, v.encode_config(cfg))
 *   print(', '.join('0x%02X' % b for b in frame))
 *
 * This gives byte-exact conformance against the contract's second,
 * language-independent source of truth, exactly as
 * contracts/anchor-link/README.md's "Round-trip conformance check" section
 * intends for consuming repos.
 *
 * CONFIG fixtures were regenerated for v0.4 (UWB-385/UWB-386: CONFIG's phase
 * byte, appended v0.3, plus the four appended DS-TWR superframe schedule
 * fields -- tag_slot_count/base_reply_delay_dtu/poll_airtime_dtu/
 * final_airtime_dtu, appended v0.4 -- grow the payload from 29 to 43 bytes).
 * This repo jumped directly from the previously-pinned v0.2 to v0.4 (see
 * CONTRACTS_VERSION), so these fixtures now also exercise the phase byte for
 * the first time.
 *
 * Covers:
 *   1-2.   anchor_link_codec_encode_frame() -- envelope round trip, and
 *          payload_len/out_cap bounds rejection.
 *   3-8.   anchor_link_codec_decode_frame() -- valid decode of every golden
 *          fixture (msg_type/version/payload_len/payload all correct), and
 *          malformed-frame rejection (empty, truncated header, truncated
 *          payload/CRC, bad magic, bad major version, bad CRC, oversized
 *          payload_len claim independent of buffer length).
 *   9-13.  anchor_link_codec_decode_config() -- byte-exact field decode
 *          against three CONFIG fixtures (tdoa/responder/small values with
 *          all-zero v0.4 schedule fields, ds_twr/responder/max values
 *          including max v0.4 schedule fields, ds_twr/coordinator/
 *          non-trivial schedule values), and truncated-payload rejection.
 *   12-15. anchor_link_codec_encode_status() -- byte-exact frame against the
 *          STATUS fixture, and out_cap-too-small rejection.
 *   16-20. anchor_link_codec_encode_report_ds_twr() -- byte-exact frame for
 *          range_count=0 (the stub-report case), range_count=1 with quality
 *          present, and range_count=1 with quality NOT present (UWB-369
 *          regression: garbage fp_index_db/rx_power_db must not leak onto
 *          the wire -- see the UWB-368 review nit comment on the fixture),
 *          plus range_count-too-large and out_cap-too-small rejection.
 *   20-22. anchor_link_codec_encode_report_tdoa() -- byte-exact frame with
 *          and without the optional quality block, plus out_cap-too-small
 *          rejection.
 *   23.    NULL-argument rejection across all encode/decode entry points.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/ztest.h>

#include "anchor_link.h"
#include "anchor_link_codec.h"

ZTEST_SUITE(anchor_link_codec, NULL, NULL, NULL, NULL, NULL);

/* ---------------------------------------------------------------------------
 * Golden fixtures (see file header comment for how these were generated)
 * ------------------------------------------------------------------------- */

/* CONFIG: tdoa / responder / own_anchor_addr=7 / clock_master=False /
 * session_id=0102...10 / slot_idx=3 / slot_count=24 / slot_duration_us=500 /
 * guard_time_us=50 / antenna_delay_dtu=16450 / phase=TRACKING /
 * tag_slot_count=0 / base_reply_delay_dtu=0 / poll_airtime_dtu=0 /
 * final_airtime_dtu=0 (v0.4 schedule fields are meaningless in tdoa mode --
 * see anchor_link.h's CONFIG payload doc block -- so this fixture keeps them
 * all-zero, matching what a real tdoa-mode gateway would send) */
static const uint8_t FIXTURE_CONFIG_TDOA[55] = {
    0x41, 0x4C, 0x4E, 0x4B, 0x00, 0x04, 0x10, 0x00, 0x2B, 0x00, 0x00, 0x00, 0x07, 0x00,
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D,
    0x0E, 0x0F, 0x10, 0x03, 0x18, 0xF4, 0x01, 0x32, 0x00, 0x42, 0x40, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2E, 0x76,
};

/* CONFIG: ds_twr / responder / own_anchor_addr=65535 / clock_master=False /
 * session_id=all-zero (no active session) / slot_idx=255 / slot_count=255 /
 * slot_duration_us=65535 / guard_time_us=65535 / antenna_delay_dtu=65535 /
 * phase=TRACKING / tag_slot_count=255 / base_reply_delay_dtu=0xFFFFFFFF /
 * poll_airtime_dtu=0xFFFFFFFF / final_airtime_dtu=0xFFFFFFFF (v0.4 schedule
 * fields pushed to every anchor, not just the coordinator -- responders must
 * decode them too even though only the coordinator consumes them to build
 * the schedule, ds_twr_config_schedule.c) */
static const uint8_t FIXTURE_CONFIG_MAX[55] = {
    0x41, 0x4C, 0x4E, 0x4B, 0x00, 0x04, 0x10, 0x00, 0x2B, 0x00, 0x01, 0x00, 0xFF, 0xFF,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x72, 0xED,
};

/* CONFIG: ds_twr / coordinator / own_anchor_addr=100 / clock_master=True /
 * session_id=0x33 x16 / slot_idx=0 / slot_count=8 (per-round ANCHOR sub-slot
 * count) / slot_duration_us=200 (one anchor RESPONSE sub-slot) /
 * guard_time_us=50 / antenna_delay_dtu=16450 / phase=TRACKING /
 * tag_slot_count=12 / base_reply_delay_dtu=25000 / poll_airtime_dtu=1100 /
 * final_airtime_dtu=1300 -- a non-trivial, non-boundary v0.4 schedule (mirrors
 * contracts/anchor-link/validate.py's own "DS-TWR superframe schedule
 * fixture"), the shape ds_twr_config_schedule_from_config() consumes to build
 * the coordinator/responder shared ds_twr_round_schedule_t (UWB-386). */
static const uint8_t FIXTURE_CONFIG_DS_TWR_SCHEDULE[55] = {
    0x41, 0x4C, 0x4E, 0x4B, 0x00, 0x04, 0x10, 0x00, 0x2B, 0x00, 0x01, 0x01, 0x64, 0x00,
    0x01, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33,
    0x33, 0x33, 0x33, 0x00, 0x08, 0xC8, 0x00, 0x32, 0x00, 0x42, 0x40, 0x00, 0x0C, 0xA8,
    0x61, 0x00, 0x00, 0x4C, 0x04, 0x00, 0x00, 0x14, 0x05, 0x00, 0x00, 0xBE, 0x46,
};

/* STATUS: fw 0.1.0 / health_flags=DW1000_OK / uptime_s=42
 *
 * Every fixture below was regenerated for v0.4 (UWB-386): even fixtures
 * whose message TYPE is untouched by v0.4 (STATUS/REPORT_DS_TWR/REPORT_TDOA)
 * still change on the wire, because anchor_link_codec_encode_frame() writes
 * the CURRENT ANCHOR_LINK_PROTOCOL_VERSION_MINOR (now 4, was 2) into every
 * outgoing frame's header regardless of message type -- and the CRC covers
 * that header byte, so the trailing CRC bytes change too. Decoding is
 * unaffected (anchor_link_codec_decode_frame() only checks version_MAJOR,
 * per README.md's "Version pinning" section), which is why only the
 * CONFIG-payload fixtures needed new trailing bytes in the v0.3 jump but
 * EVERY encode-side golden fixture needs regenerating here. */
static const uint8_t FIXTURE_STATUS[20] = {
    0x41, 0x4C, 0x4E, 0x4B, 0x00, 0x04, 0x20, 0x00, 0x08, 0x00, 0x00, 0x01, 0x00, 0x01,
    0x2A, 0x00, 0x00, 0x00, 0x75, 0x2D,
};

/* REPORT_DS_TWR: tag_addr=1 / exchange_seq=0 / range_count=0 (the stub-report
 * case an anchor with nothing to report yet sends) */
static const uint8_t FIXTURE_REPORT_DS_TWR_EMPTY[16] = {
    0x41, 0x4C, 0x4E, 0x4B, 0x00, 0x04, 0x01, 0x00, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,
    0xCD, 0x55,
};

/* REPORT_DS_TWR: tag_addr=1 / exchange_seq=7 / one range entry
 * (anchor_addr=100, range_mm=4321, quality present, fp_index_db=-82.5,
 * rx_power_db=-80.25, nlos_suspect=False, valid=True) */
static const uint8_t FIXTURE_REPORT_DS_TWR_ONE[32] = {
    0x41, 0x4C, 0x4E, 0x4B, 0x00, 0x04, 0x01, 0x00, 0x14, 0x00, 0x01, 0x00, 0x07, 0x01,
    0x64, 0x00, 0xE1, 0x10, 0x00, 0x00, 0x00, 0x00, 0xA5, 0xC2, 0x00, 0x80, 0xA0, 0xC2,
    0x03, 0x01, 0x62, 0x6D,
};

/* REPORT_DS_TWR: tag_addr=1 / exchange_seq=3 / one range entry
 * (anchor_addr=200, range_mm=1500, quality NOT present, valid=True) --
 * regression fixture for the UWB-368 review nit fixed in UWB-369: the
 * encoder must write 0.0 for fp_index_db/rx_power_db when quality is not
 * present, matching contracts/anchor-link/validate.py's canonical
 * RangeEntry(fp_index_db=None, rx_power_db=None) encoding byte-for-byte. */
static const uint8_t FIXTURE_REPORT_DS_TWR_NO_QUALITY[32] = {
    0x41, 0x4C, 0x4E, 0x4B, 0x00, 0x04, 0x01, 0x00, 0x14, 0x00, 0x01, 0x00, 0x03, 0x01,
    0xC8, 0x00, 0xDC, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0xD9, 0x2F,
};

/* REPORT_TDOA: tag_addr=1 / blink_count=0 / rx_ts=0 / no quality block
 * (the stub-report case, and the common "no NLOS reporting yet" case) */
static const uint8_t FIXTURE_REPORT_TDOA_NO_QUALITY[22] = {
    0x41, 0x4C, 0x4E, 0x4B, 0x00, 0x04, 0x02, 0x00, 0x0A, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x62, 0xBC,
};

/* REPORT_TDOA: tag_addr=7 / blink_count=100 / rx_ts=0xABCDEF0123 / quality
 * present, fp_index_db=-84.5, rx_power_db=-79.0, nlos_suspect=True */
static const uint8_t FIXTURE_REPORT_TDOA_QUALITY[30] = {
    0x41, 0x4C, 0x4E, 0x4B, 0x00, 0x04, 0x02, 0x00, 0x12, 0x00, 0x07, 0x00, 0x64, 0x00,
    0x23, 0x01, 0xEF, 0xCD, 0xAB, 0x07, 0x00, 0x00, 0xA9, 0xC2, 0x00, 0x00, 0x9E, 0xC2,
    0xAC, 0xD7,
};

/* Malformed-frame fixtures, derived from a good STATUS frame
 * (fw 1.2.3 / health_flags=DW1000_OK / uptime_s=100). */
static const uint8_t FIXTURE_GOOD_STATUS_ALT[20] = {
    0x41, 0x4C, 0x4E, 0x4B, 0x00, 0x04, 0x20, 0x00, 0x08, 0x00, 0x01, 0x02, 0x03, 0x01,
    0x64, 0x00, 0x00, 0x00, 0x02, 0xB0,
};
static const uint8_t FIXTURE_BAD_MAGIC[20] = {
    0x58, 0x58, 0x58, 0x58, 0x00, 0x04, 0x20, 0x00, 0x08, 0x00, 0x01, 0x02, 0x03, 0x01,
    0x64, 0x00, 0x00, 0x00, 0x02, 0xB0,
};
static const uint8_t FIXTURE_BAD_VERSION[20] = {
    0x41, 0x4C, 0x4E, 0x4B, 0x01, 0x04, 0x20, 0x00, 0x08, 0x00, 0x01, 0x02, 0x03, 0x01,
    0x64, 0x00, 0x00, 0x00, 0x02, 0xB0,
};
static const uint8_t FIXTURE_BAD_CRC[20] = {
    0x41, 0x4C, 0x4E, 0x4B, 0x00, 0x04, 0x20, 0x00, 0x08, 0x00, 0x01, 0x02, 0x03, 0x01,
    0x64, 0x00, 0x00, 0x00, 0xFD, 0xB0,
};

/* ---------------------------------------------------------------------------
 * 1-2. anchor_link_codec_encode_frame()
 * ------------------------------------------------------------------------- */

ZTEST(anchor_link_codec, test_encode_frame_status_byte_exact)
{
    uint8_t status_payload[ANCHOR_LINK_STATUS_PAYLOAD_SIZE];
    anchor_link_status_t status = {
        .fw_version_major = 0,
        .fw_version_minor = 1,
        .fw_version_patch = 0,
        .health_flags = ANCHOR_LINK_HEALTH_FLAG_DW1000_OK,
        .uptime_s = 42,
    };
    size_t payload_len;
    int ret;

    ret = anchor_link_codec_encode_status(status_payload, sizeof(status_payload), &status,
                                           &payload_len);
    zassert_equal(ret, 0, "encode_status failed: %d", ret);
    zassert_equal(payload_len, ANCHOR_LINK_STATUS_PAYLOAD_SIZE, "unexpected payload length");

    uint8_t frame[ANCHOR_LINK_MAX_FRAME_SIZE];
    size_t frame_len;

    ret = anchor_link_codec_encode_frame(frame, sizeof(frame), ANCHOR_LINK_MSG_STATUS,
                                          status_payload, (uint16_t)payload_len, &frame_len);
    zassert_equal(ret, 0, "encode_frame failed: %d", ret);
    zassert_equal(frame_len, sizeof(FIXTURE_STATUS), "unexpected frame length");
    zassert_mem_equal(frame, FIXTURE_STATUS, sizeof(FIXTURE_STATUS),
                       "STATUS frame is not byte-exact vs fixture");
}

ZTEST(anchor_link_codec, test_encode_frame_rejects_oversized_payload)
{
    uint8_t out[ANCHOR_LINK_MAX_FRAME_SIZE + 16];
    uint8_t payload[ANCHOR_LINK_MAX_PAYLOAD_SIZE + 1];
    int ret;

    memset(payload, 0, sizeof(payload));
    ret = anchor_link_codec_encode_frame(out, sizeof(out), ANCHOR_LINK_MSG_STATUS, payload,
                                          sizeof(payload), NULL);
    zassert_equal(ret, -EMSGSIZE, "expected -EMSGSIZE, got %d", ret);
}

ZTEST(anchor_link_codec, test_encode_frame_rejects_small_out_cap)
{
    uint8_t status_payload[ANCHOR_LINK_STATUS_PAYLOAD_SIZE] = {0};
    uint8_t out[4]; /* smaller than any legal frame */
    int ret;

    ret = anchor_link_codec_encode_frame(out, sizeof(out), ANCHOR_LINK_MSG_STATUS,
                                          status_payload, sizeof(status_payload), NULL);
    zassert_equal(ret, -ENOSPC, "expected -ENOSPC, got %d", ret);
}

/* ---------------------------------------------------------------------------
 * 3-8. anchor_link_codec_decode_frame()
 * ------------------------------------------------------------------------- */

ZTEST(anchor_link_codec, test_decode_frame_status_fixture)
{
    anchor_link_decoded_frame_t decoded;
    int ret;

    ret = anchor_link_codec_decode_frame(FIXTURE_STATUS, sizeof(FIXTURE_STATUS), &decoded);
    zassert_equal(ret, 0, "decode_frame failed: %d", ret);
    zassert_equal(decoded.msg_type, ANCHOR_LINK_MSG_STATUS, "wrong msg_type");
    zassert_equal(decoded.version_major, ANCHOR_LINK_PROTOCOL_VERSION_MAJOR, "wrong version_major");
    zassert_equal(decoded.version_minor, ANCHOR_LINK_PROTOCOL_VERSION_MINOR, "wrong version_minor");
    zassert_equal(decoded.payload_len, ANCHOR_LINK_STATUS_PAYLOAD_SIZE, "wrong payload_len");
    zassert_mem_equal(decoded.payload, &FIXTURE_STATUS[ANCHOR_LINK_HDR_SIZE],
                       ANCHOR_LINK_STATUS_PAYLOAD_SIZE, "payload view mismatch");
}

ZTEST(anchor_link_codec, test_decode_frame_empty_buffer)
{
    anchor_link_decoded_frame_t decoded;
    int ret = anchor_link_codec_decode_frame((const uint8_t *)"", 0, &decoded);

    zassert_equal(ret, -EMSGSIZE, "expected -EMSGSIZE, got %d", ret);
}

ZTEST(anchor_link_codec, test_decode_frame_truncated_header)
{
    anchor_link_decoded_frame_t decoded;
    int ret = anchor_link_codec_decode_frame(FIXTURE_STATUS, ANCHOR_LINK_HDR_SIZE - 1, &decoded);

    zassert_equal(ret, -EMSGSIZE, "expected -EMSGSIZE, got %d", ret);
}

ZTEST(anchor_link_codec, test_decode_frame_truncated_payload_crc)
{
    anchor_link_decoded_frame_t decoded;
    int ret =
        anchor_link_codec_decode_frame(FIXTURE_STATUS, sizeof(FIXTURE_STATUS) - 1, &decoded);

    zassert_equal(ret, -EMSGSIZE, "expected -EMSGSIZE, got %d", ret);
}

ZTEST(anchor_link_codec, test_decode_frame_bad_magic)
{
    anchor_link_decoded_frame_t decoded;
    int ret =
        anchor_link_codec_decode_frame(FIXTURE_BAD_MAGIC, sizeof(FIXTURE_BAD_MAGIC), &decoded);

    zassert_equal(ret, -EPROTO, "expected -EPROTO, got %d", ret);
}

ZTEST(anchor_link_codec, test_decode_frame_bad_version)
{
    anchor_link_decoded_frame_t decoded;
    int ret = anchor_link_codec_decode_frame(FIXTURE_BAD_VERSION, sizeof(FIXTURE_BAD_VERSION),
                                              &decoded);

    zassert_equal(ret, -EPROTO, "expected -EPROTO, got %d", ret);
}

ZTEST(anchor_link_codec, test_decode_frame_bad_crc)
{
    anchor_link_decoded_frame_t decoded;
    int ret = anchor_link_codec_decode_frame(FIXTURE_BAD_CRC, sizeof(FIXTURE_BAD_CRC), &decoded);

    zassert_equal(ret, -EPROTO, "expected -EPROTO, got %d", ret);
}

ZTEST(anchor_link_codec, test_decode_frame_good_alt_fixture_sanity)
{
    /* The FIXTURE_BAD_* cases above are all single-byte mutations of this
     * frame -- prove the unmutated frame decodes cleanly first, so a
     * mutation test failure can't be blamed on a bad fixture itself. */
    anchor_link_decoded_frame_t decoded;
    int ret = anchor_link_codec_decode_frame(FIXTURE_GOOD_STATUS_ALT,
                                              sizeof(FIXTURE_GOOD_STATUS_ALT), &decoded);

    zassert_equal(ret, 0, "decode_frame failed on the unmutated fixture: %d", ret);
    zassert_equal(decoded.payload[0], 1, "fw_version_major mismatch");
    zassert_equal(decoded.payload[1], 2, "fw_version_minor mismatch");
    zassert_equal(decoded.payload[2], 3, "fw_version_patch mismatch");
}

ZTEST(anchor_link_codec, test_decode_frame_oversized_payload_len_claim)
{
    /* payload_len claims MAX_PAYLOAD_SIZE + 1, buffer padded long enough to
     * satisfy that claim -- must still be rejected (checked independently
     * of, and before, any "is the buffer long enough" check). */
    uint8_t buf[ANCHOR_LINK_HDR_SIZE + ANCHOR_LINK_MAX_PAYLOAD_SIZE + 1 + ANCHOR_LINK_CRC_SIZE];
    anchor_link_decoded_frame_t decoded;

    memset(buf, 0, sizeof(buf));
    buf[0] = ANCHOR_LINK_MAGIC_0;
    buf[1] = ANCHOR_LINK_MAGIC_1;
    buf[2] = ANCHOR_LINK_MAGIC_2;
    buf[3] = ANCHOR_LINK_MAGIC_3;
    buf[4] = (uint8_t)ANCHOR_LINK_PROTOCOL_VERSION_MAJOR;
    buf[5] = (uint8_t)ANCHOR_LINK_PROTOCOL_VERSION_MINOR;
    buf[6] = ANCHOR_LINK_MSG_STATUS;
    buf[7] = 0;
    uint16_t oversized_len = ANCHOR_LINK_MAX_PAYLOAD_SIZE + 1;

    buf[8] = (uint8_t)(oversized_len & 0xFFU);
    buf[9] = (uint8_t)((oversized_len >> 8) & 0xFFU);

    int ret = anchor_link_codec_decode_frame(buf, sizeof(buf), &decoded);

    zassert_equal(ret, -EMSGSIZE, "expected -EMSGSIZE, got %d", ret);
}

/* ---------------------------------------------------------------------------
 * 9-11. anchor_link_codec_decode_config()
 * ------------------------------------------------------------------------- */

ZTEST(anchor_link_codec, test_decode_config_tdoa_fixture)
{
    anchor_link_decoded_frame_t frame;
    anchor_link_config_t cfg;
    int ret;

    ret = anchor_link_codec_decode_frame(FIXTURE_CONFIG_TDOA, sizeof(FIXTURE_CONFIG_TDOA),
                                          &frame);
    zassert_equal(ret, 0, "decode_frame failed: %d", ret);
    zassert_equal(frame.msg_type, ANCHOR_LINK_MSG_CONFIG, "wrong msg_type");

    ret = anchor_link_codec_decode_config(frame.payload, frame.payload_len, &cfg);
    zassert_equal(ret, 0, "decode_config failed: %d", ret);

    zassert_equal(cfg.positioning_mode, ANCHOR_LINK_POSITIONING_MODE_TDOA, "positioning_mode");
    zassert_equal(cfg.role, ANCHOR_LINK_ROLE_RESPONDER, "role");
    zassert_equal(cfg.own_anchor_addr, 7, "own_anchor_addr");
    zassert_false(cfg.clock_master, "clock_master should be false");
    for (int i = 0; i < ANCHOR_LINK_SESSION_ID_SIZE; i++) {
        zassert_equal(cfg.session_id[i], (uint8_t)(i + 1), "session_id[%d]", i);
    }
    zassert_equal(cfg.slot_idx, 3, "slot_idx");
    zassert_equal(cfg.slot_count, 24, "slot_count");
    zassert_equal(cfg.slot_duration_us, 500, "slot_duration_us");
    zassert_equal(cfg.guard_time_us, 50, "guard_time_us");
    zassert_equal(cfg.antenna_delay_dtu, 16450, "antenna_delay_dtu");
    zassert_equal(cfg.phase, ANCHOR_LINK_PHASE_TRACKING, "phase");
    zassert_equal(cfg.tag_slot_count, 0, "tag_slot_count");
    zassert_equal(cfg.base_reply_delay_dtu, 0, "base_reply_delay_dtu");
    zassert_equal(cfg.poll_airtime_dtu, 0, "poll_airtime_dtu");
    zassert_equal(cfg.final_airtime_dtu, 0, "final_airtime_dtu");
}

ZTEST(anchor_link_codec, test_decode_config_max_values_fixture)
{
    anchor_link_decoded_frame_t frame;
    anchor_link_config_t cfg;
    int ret;

    ret = anchor_link_codec_decode_frame(FIXTURE_CONFIG_MAX, sizeof(FIXTURE_CONFIG_MAX), &frame);
    zassert_equal(ret, 0, "decode_frame failed: %d", ret);

    ret = anchor_link_codec_decode_config(frame.payload, frame.payload_len, &cfg);
    zassert_equal(ret, 0, "decode_config failed: %d", ret);

    zassert_equal(cfg.positioning_mode, ANCHOR_LINK_POSITIONING_MODE_DS_TWR, "positioning_mode");
    zassert_equal(cfg.role, ANCHOR_LINK_ROLE_RESPONDER, "role");
    zassert_equal(cfg.own_anchor_addr, 65535, "own_anchor_addr");
    zassert_false(cfg.clock_master, "clock_master should be false");
    for (int i = 0; i < ANCHOR_LINK_SESSION_ID_SIZE; i++) {
        zassert_equal(cfg.session_id[i], 0, "session_id[%d] should be all-zero", i);
    }
    zassert_equal(cfg.slot_idx, 255, "slot_idx");
    zassert_equal(cfg.slot_count, 255, "slot_count");
    zassert_equal(cfg.slot_duration_us, 65535, "slot_duration_us");
    zassert_equal(cfg.guard_time_us, 65535, "guard_time_us");
    zassert_equal(cfg.antenna_delay_dtu, 65535, "antenna_delay_dtu");
    zassert_equal(cfg.phase, ANCHOR_LINK_PHASE_TRACKING, "phase");
    zassert_equal(cfg.tag_slot_count, 255, "tag_slot_count");
    zassert_equal(cfg.base_reply_delay_dtu, 0xFFFFFFFFu, "base_reply_delay_dtu");
    zassert_equal(cfg.poll_airtime_dtu, 0xFFFFFFFFu, "poll_airtime_dtu");
    zassert_equal(cfg.final_airtime_dtu, 0xFFFFFFFFu, "final_airtime_dtu");
}

ZTEST(anchor_link_codec, test_decode_config_ds_twr_schedule_fixture)
{
    anchor_link_decoded_frame_t frame;
    anchor_link_config_t cfg;
    int ret;

    ret = anchor_link_codec_decode_frame(FIXTURE_CONFIG_DS_TWR_SCHEDULE,
                                          sizeof(FIXTURE_CONFIG_DS_TWR_SCHEDULE), &frame);
    zassert_equal(ret, 0, "decode_frame failed: %d", ret);

    ret = anchor_link_codec_decode_config(frame.payload, frame.payload_len, &cfg);
    zassert_equal(ret, 0, "decode_config failed: %d", ret);

    zassert_equal(cfg.positioning_mode, ANCHOR_LINK_POSITIONING_MODE_DS_TWR, "positioning_mode");
    zassert_equal(cfg.role, ANCHOR_LINK_ROLE_COORDINATOR, "role");
    zassert_equal(cfg.own_anchor_addr, 100, "own_anchor_addr");
    zassert_true(cfg.clock_master, "clock_master should be true");
    for (int i = 0; i < ANCHOR_LINK_SESSION_ID_SIZE; i++) {
        zassert_equal(cfg.session_id[i], 0x33, "session_id[%d]", i);
    }
    zassert_equal(cfg.slot_idx, 0, "slot_idx");
    zassert_equal(cfg.slot_count, 8, "slot_count");
    zassert_equal(cfg.slot_duration_us, 200, "slot_duration_us");
    zassert_equal(cfg.guard_time_us, 50, "guard_time_us");
    zassert_equal(cfg.antenna_delay_dtu, 16450, "antenna_delay_dtu");
    zassert_equal(cfg.phase, ANCHOR_LINK_PHASE_TRACKING, "phase");
    zassert_equal(cfg.tag_slot_count, 12, "tag_slot_count");
    zassert_equal(cfg.base_reply_delay_dtu, 25000, "base_reply_delay_dtu");
    zassert_equal(cfg.poll_airtime_dtu, 1100, "poll_airtime_dtu");
    zassert_equal(cfg.final_airtime_dtu, 1300, "final_airtime_dtu");
}

ZTEST(anchor_link_codec, test_decode_config_wrong_payload_length)
{
    uint8_t short_payload[ANCHOR_LINK_CONFIG_PAYLOAD_SIZE - 1] = {0};
    anchor_link_config_t cfg;
    int ret = anchor_link_codec_decode_config(short_payload, sizeof(short_payload), &cfg);

    zassert_equal(ret, -EMSGSIZE, "expected -EMSGSIZE, got %d", ret);
}

/* ---------------------------------------------------------------------------
 * 12-15. anchor_link_codec_encode_status()
 * ------------------------------------------------------------------------- */

ZTEST(anchor_link_codec, test_encode_status_rejects_small_out_cap)
{
    uint8_t out[ANCHOR_LINK_STATUS_PAYLOAD_SIZE - 1];
    anchor_link_status_t status = {0};
    int ret = anchor_link_codec_encode_status(out, sizeof(out), &status, NULL);

    zassert_equal(ret, -ENOSPC, "expected -ENOSPC, got %d", ret);
}

/* ---------------------------------------------------------------------------
 * 16-19. anchor_link_codec_encode_report_ds_twr()
 * ------------------------------------------------------------------------- */

ZTEST(anchor_link_codec, test_encode_report_ds_twr_empty_stub_byte_exact)
{
    uint8_t payload[ANCHOR_LINK_REPORT_DS_TWR_MAX_PAYLOAD_SIZE];
    size_t payload_len;
    int ret;

    ret = anchor_link_codec_encode_report_ds_twr(payload, sizeof(payload), 1, 0, NULL, 0,
                                                  &payload_len);
    zassert_equal(ret, 0, "encode failed: %d", ret);
    zassert_equal(payload_len, ANCHOR_LINK_REPORT_DS_TWR_FIXED_SIZE, "unexpected payload length");

    uint8_t frame[ANCHOR_LINK_MAX_FRAME_SIZE];
    size_t frame_len;

    ret = anchor_link_codec_encode_frame(frame, sizeof(frame), ANCHOR_LINK_MSG_REPORT_DS_TWR,
                                          payload, (uint16_t)payload_len, &frame_len);
    zassert_equal(ret, 0, "encode_frame failed: %d", ret);
    zassert_equal(frame_len, sizeof(FIXTURE_REPORT_DS_TWR_EMPTY), "unexpected frame length");
    zassert_mem_equal(frame, FIXTURE_REPORT_DS_TWR_EMPTY, sizeof(FIXTURE_REPORT_DS_TWR_EMPTY),
                       "REPORT_DS_TWR (empty) frame is not byte-exact vs fixture");
}

ZTEST(anchor_link_codec, test_encode_report_ds_twr_one_entry_byte_exact)
{
    anchor_link_range_entry_val_t entry = {
        .anchor_addr = 100,
        .range_mm = 4321,
        .quality_present = true,
        .fp_index_db = -82.5f,
        .rx_power_db = -80.25f,
        .nlos_present = true,
        .nlos_suspect = false,
        .valid = true,
    };
    uint8_t payload[ANCHOR_LINK_REPORT_DS_TWR_MAX_PAYLOAD_SIZE];
    size_t payload_len;
    int ret;

    ret = anchor_link_codec_encode_report_ds_twr(payload, sizeof(payload), 1, 7, &entry, 1,
                                                  &payload_len);
    zassert_equal(ret, 0, "encode failed: %d", ret);
    zassert_equal(payload_len, ANCHOR_LINK_REPORT_DS_TWR_PAYLOAD_SIZE(1), "unexpected payload length");

    uint8_t frame[ANCHOR_LINK_MAX_FRAME_SIZE];
    size_t frame_len;

    ret = anchor_link_codec_encode_frame(frame, sizeof(frame), ANCHOR_LINK_MSG_REPORT_DS_TWR,
                                          payload, (uint16_t)payload_len, &frame_len);
    zassert_equal(ret, 0, "encode_frame failed: %d", ret);
    zassert_equal(frame_len, sizeof(FIXTURE_REPORT_DS_TWR_ONE), "unexpected frame length");
    zassert_mem_equal(frame, FIXTURE_REPORT_DS_TWR_ONE, sizeof(FIXTURE_REPORT_DS_TWR_ONE),
                       "REPORT_DS_TWR (1 entry) frame is not byte-exact vs fixture");
}

ZTEST(anchor_link_codec, test_encode_report_ds_twr_no_quality_ignores_garbage_float_fields)
{
    /* Regression test for the UWB-368 review nit fixed in UWB-369: quality
     * fields must be forced to 0.0 on the wire when quality_present is
     * false, REGARDLESS of whatever the caller happened to leave in
     * fp_index_db/rx_power_db (deliberately non-zero "garbage" here) --
     * anything else diverges from contracts/anchor-link/validate.py's
     * canonical encoding. */
    anchor_link_range_entry_val_t entry = {
        .anchor_addr = 200,
        .range_mm = 1500,
        .quality_present = false,
        .fp_index_db = -999.25f,   /* garbage: must NOT reach the wire */
        .rx_power_db = 777.5f,     /* garbage: must NOT reach the wire */
        .nlos_present = false,
        .nlos_suspect = true,      /* garbage: NLOS_PRESENT is also clear */
        .valid = true,
    };
    uint8_t payload[ANCHOR_LINK_REPORT_DS_TWR_MAX_PAYLOAD_SIZE];
    size_t payload_len;
    int ret;

    ret = anchor_link_codec_encode_report_ds_twr(payload, sizeof(payload), 1, 3, &entry, 1,
                                                  &payload_len);
    zassert_equal(ret, 0, "encode failed: %d", ret);
    zassert_equal(payload_len, ANCHOR_LINK_REPORT_DS_TWR_PAYLOAD_SIZE(1), "unexpected payload length");

    uint8_t frame[ANCHOR_LINK_MAX_FRAME_SIZE];
    size_t frame_len;

    ret = anchor_link_codec_encode_frame(frame, sizeof(frame), ANCHOR_LINK_MSG_REPORT_DS_TWR,
                                          payload, (uint16_t)payload_len, &frame_len);
    zassert_equal(ret, 0, "encode_frame failed: %d", ret);
    zassert_equal(frame_len, sizeof(FIXTURE_REPORT_DS_TWR_NO_QUALITY), "unexpected frame length");
    zassert_mem_equal(frame, FIXTURE_REPORT_DS_TWR_NO_QUALITY,
                       sizeof(FIXTURE_REPORT_DS_TWR_NO_QUALITY),
                       "REPORT_DS_TWR (no quality) frame is not byte-exact vs fixture -- "
                       "garbage fp_index_db/rx_power_db leaked onto the wire");
}

ZTEST(anchor_link_codec, test_encode_report_ds_twr_rejects_too_many_ranges)
{
    anchor_link_range_entry_val_t entries[ANCHOR_LINK_DS_TWR_MAX_RANGES + 1] = {0};
    uint8_t payload[ANCHOR_LINK_REPORT_DS_TWR_MAX_PAYLOAD_SIZE + 32];
    int ret = anchor_link_codec_encode_report_ds_twr(
        payload, sizeof(payload), 1, 0, entries, ANCHOR_LINK_DS_TWR_MAX_RANGES + 1, NULL);

    zassert_equal(ret, -EMSGSIZE, "expected -EMSGSIZE, got %d", ret);
}

ZTEST(anchor_link_codec, test_encode_report_ds_twr_rejects_small_out_cap)
{
    uint8_t payload[1];
    int ret = anchor_link_codec_encode_report_ds_twr(payload, sizeof(payload), 1, 0, NULL, 0,
                                                       NULL);

    zassert_equal(ret, -ENOSPC, "expected -ENOSPC, got %d", ret);
}

/* ---------------------------------------------------------------------------
 * 20-22. anchor_link_codec_encode_report_tdoa()
 * ------------------------------------------------------------------------- */

ZTEST(anchor_link_codec, test_encode_report_tdoa_no_quality_byte_exact)
{
    uint8_t payload[ANCHOR_LINK_REPORT_TDOA_MAX_PAYLOAD_SIZE];
    size_t payload_len;
    int ret;

    ret = anchor_link_codec_encode_report_tdoa(payload, sizeof(payload), 1, 0, 0, false, 0.0f,
                                                0.0f, false, false, &payload_len);
    zassert_equal(ret, 0, "encode failed: %d", ret);
    zassert_equal(payload_len, ANCHOR_LINK_REPORT_TDOA_MIN_PAYLOAD_SIZE, "unexpected payload length");

    uint8_t frame[ANCHOR_LINK_MAX_FRAME_SIZE];
    size_t frame_len;

    ret = anchor_link_codec_encode_frame(frame, sizeof(frame), ANCHOR_LINK_MSG_REPORT_TDOA,
                                          payload, (uint16_t)payload_len, &frame_len);
    zassert_equal(ret, 0, "encode_frame failed: %d", ret);
    zassert_equal(frame_len, sizeof(FIXTURE_REPORT_TDOA_NO_QUALITY), "unexpected frame length");
    zassert_mem_equal(frame, FIXTURE_REPORT_TDOA_NO_QUALITY, sizeof(FIXTURE_REPORT_TDOA_NO_QUALITY),
                       "REPORT_TDOA (no quality) frame is not byte-exact vs fixture");
}

ZTEST(anchor_link_codec, test_encode_report_tdoa_with_quality_byte_exact)
{
    uint8_t payload[ANCHOR_LINK_REPORT_TDOA_MAX_PAYLOAD_SIZE];
    size_t payload_len;
    int ret;

    ret = anchor_link_codec_encode_report_tdoa(payload, sizeof(payload), 7, 100, 0xABCDEF0123ULL,
                                                true, -84.5f, -79.0f, true, true, &payload_len);
    zassert_equal(ret, 0, "encode failed: %d", ret);
    zassert_equal(payload_len, ANCHOR_LINK_REPORT_TDOA_MAX_PAYLOAD_SIZE, "unexpected payload length");

    uint8_t frame[ANCHOR_LINK_MAX_FRAME_SIZE];
    size_t frame_len;

    ret = anchor_link_codec_encode_frame(frame, sizeof(frame), ANCHOR_LINK_MSG_REPORT_TDOA,
                                          payload, (uint16_t)payload_len, &frame_len);
    zassert_equal(ret, 0, "encode_frame failed: %d", ret);
    zassert_equal(frame_len, sizeof(FIXTURE_REPORT_TDOA_QUALITY), "unexpected frame length");
    zassert_mem_equal(frame, FIXTURE_REPORT_TDOA_QUALITY, sizeof(FIXTURE_REPORT_TDOA_QUALITY),
                       "REPORT_TDOA (quality) frame is not byte-exact vs fixture");
}

ZTEST(anchor_link_codec, test_encode_report_tdoa_rejects_small_out_cap)
{
    uint8_t payload[ANCHOR_LINK_REPORT_TDOA_MIN_PAYLOAD_SIZE - 1];
    int ret = anchor_link_codec_encode_report_tdoa(payload, sizeof(payload), 1, 0, 0, false, 0.0f,
                                                    0.0f, false, false, NULL);

    zassert_equal(ret, -ENOSPC, "expected -ENOSPC, got %d", ret);
}

/* ---------------------------------------------------------------------------
 * 23. NULL-argument rejection
 * ------------------------------------------------------------------------- */

ZTEST(anchor_link_codec, test_null_argument_rejection)
{
    uint8_t buf[ANCHOR_LINK_MAX_FRAME_SIZE] = {0};
    anchor_link_decoded_frame_t decoded;
    anchor_link_config_t cfg;
    anchor_link_status_t status = {0};

    zassert_equal(anchor_link_codec_encode_frame(NULL, sizeof(buf), 0, buf, 0, NULL), -EINVAL,
                  "encode_frame(NULL out)");
    zassert_equal(anchor_link_codec_decode_frame(NULL, sizeof(buf), &decoded), -EINVAL,
                  "decode_frame(NULL buf)");
    zassert_equal(anchor_link_codec_decode_frame(buf, sizeof(buf), NULL), -EINVAL,
                  "decode_frame(NULL out)");
    zassert_equal(anchor_link_codec_decode_config(NULL, ANCHOR_LINK_CONFIG_PAYLOAD_SIZE, &cfg),
                  -EINVAL, "decode_config(NULL payload)");
    zassert_equal(anchor_link_codec_decode_config(buf, ANCHOR_LINK_CONFIG_PAYLOAD_SIZE, NULL),
                  -EINVAL, "decode_config(NULL out)");
    zassert_equal(anchor_link_codec_encode_status(NULL, sizeof(buf), &status, NULL), -EINVAL,
                  "encode_status(NULL out)");
    zassert_equal(anchor_link_codec_encode_status(buf, sizeof(buf), NULL, NULL), -EINVAL,
                  "encode_status(NULL status)");
    zassert_equal(anchor_link_codec_encode_report_ds_twr(NULL, sizeof(buf), 1, 0, NULL, 0, NULL),
                  -EINVAL, "encode_report_ds_twr(NULL out)");
    zassert_equal(anchor_link_codec_encode_report_tdoa(NULL, sizeof(buf), 1, 0, 0, false, 0.0f,
                                                        0.0f, false, false, NULL),
                  -EINVAL, "encode_report_tdoa(NULL out)");
}
