/*! ----------------------------------------------------------------------------
 * @file    test_track_codec.c
 * @brief   ztest suite: DS-TWR tracking frame codec (UWB-357)
 *
 * Platform: unit_testing (native-hosted, no Zephyr kernel, no real SPI).
 *
 * Covers:
 *   1–3.  uwb_build_track_poll() — round-trip, golden-byte comparison at the
 *         contract offset (round_seq @ 10), NULL buf rejection.
 *   4–8.  uwb_parse_track_response() — valid parse, and rejection (negative
 *         return) of wrong length / wrong frame_type / wrong PAN ID / NULL
 *         buf.
 *   9–15. uwb_build_track_final() — round-trip at response_count = 0, 1, and
 *         UWB_TRACK_FINAL_MAX_RESPONSES; golden-byte comparison of the fixed
 *         portion + one entry; returned length matches
 *         UWB_TRACK_FINAL_FRAME_SIZE(n); rejection of response_count >
 *         UWB_TRACK_FINAL_MAX_RESPONSES, NULL buf, and NULL responses with
 *         response_count > 0.
 *  16–19. uwb_parse_track_poll() (UWB-369, anchor side) — valid parse, and
 *         rejection of wrong length / wrong frame_type / NULL buf.
 *  20–21. uwb_build_track_response() (UWB-369, anchor side) — round-trip,
 *         golden-byte comparison.
 *  22–27. uwb_parse_track_final() (UWB-369, anchor side) — self_found=true
 *         when this anchor's entry is present, self_found=false when it is
 *         not (frame still parses OK), rejection of a too-short/oversized/
 *         mismatched-length frame and NULL buf/self_found.
 *
 * No mocks are needed: uwb_track_codec.c does not touch SPI, GPIO, or
 * deca_driver — it is pure byte manipulation over the uwb_frames.h structs.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <zephyr/ztest.h>

#include "uwb_frames.h"
#include "uwb_track_codec.h"
#include "uwb_twr_codec.h"

ZTEST_SUITE(track_codec, NULL, NULL, NULL, NULL, NULL);

/* ---------------------------------------------------------------------------
 * Local helpers — only used to construct raw test buffers; not exported by
 * the module under test.
 * --------------------------------------------------------------------------- */

static void local_write_le16(uint8_t out[2], uint16_t v)
{
    out[0] = (uint8_t)(v & 0xFFU);
    out[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static uint16_t local_read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/* Hand-built TRACK_RESPONSE — no build_track_response() API exists in scope
 * (that is the anchor's responsibility); construct raw bytes here to
 * exercise uwb_parse_track_response(). Mirrors
 * tests/twr_codec/src/test_twr_codec.c's build_poll_frame()/build_final_frame(). */
static void build_response_frame(uint8_t out[UWB_TRACK_RESPONSE_FRAME_SIZE],
                                  uint16_t tag_addr, uint16_t anchor_addr,
                                  uint8_t seq, uint16_t round_seq,
                                  uint64_t poll_rx_ts, uint64_t resp_tx_ts,
                                  uint8_t resp_slot_idx)
{
    uwb_track_resp_frame_t *frame = (uwb_track_resp_frame_t *)out;

    frame->hdr.mac.frame_ctrl[0] = UWB_FRAME_CTRL_LOW;
    frame->hdr.mac.frame_ctrl[1] = UWB_FRAME_CTRL_HIGH;
    frame->hdr.mac.seq_num = seq;
    local_write_le16(frame->hdr.mac.pan_id, UWB_PAN_ID);
    local_write_le16(frame->hdr.mac.dest_addr, tag_addr);
    local_write_le16(frame->hdr.mac.src_addr, anchor_addr);
    frame->hdr.frame_type = (uint8_t)UWB_FRAME_TYPE_TRACK_RESPONSE;
    local_write_le16(frame->payload.round_seq, round_seq);
    uwb_ts_write40(frame->payload.poll_rx_ts, poll_rx_ts);
    uwb_ts_write40(frame->payload.resp_tx_ts, resp_tx_ts);
    frame->payload.resp_slot_idx = resp_slot_idx;
}

/* ---------------------------------------------------------------------------
 * Tests 1–3 — uwb_build_track_poll()
 * --------------------------------------------------------------------------- */

ZTEST(track_codec, test_build_track_poll_round_trip)
{
    uint8_t buf[UWB_TRACK_POLL_FRAME_SIZE];
    const uint16_t tag_addr = 0x1234;
    const uint8_t seq = 0x07;
    const uint16_t round_seq = 0xABCD;

    int ret = uwb_build_track_poll(buf, tag_addr, seq, round_seq);

    zassert_equal(ret, (int)UWB_TRACK_POLL_FRAME_SIZE,
        "expected %d, got %d", (int)UWB_TRACK_POLL_FRAME_SIZE, ret);

    const uwb_track_poll_frame_t *frame = (const uwb_track_poll_frame_t *)buf;

    zassert_equal(frame->hdr.mac.frame_ctrl[0], UWB_FRAME_CTRL_LOW, "FC low byte");
    zassert_equal(frame->hdr.mac.frame_ctrl[1], UWB_FRAME_CTRL_HIGH, "FC high byte");
    zassert_equal(frame->hdr.mac.seq_num, seq, "seq_num");
    zassert_equal(local_read_le16(frame->hdr.mac.pan_id), UWB_PAN_ID, "PAN ID");
    zassert_equal(local_read_le16(frame->hdr.mac.dest_addr), UWB_ADDR_BROADCAST,
        "dest_addr must be broadcast");
    zassert_equal(local_read_le16(frame->hdr.mac.src_addr), tag_addr,
        "src_addr must be the tag address");
    zassert_equal(frame->hdr.frame_type, (uint8_t)UWB_FRAME_TYPE_TRACK_POLL, "frame_type");
    zassert_equal(local_read_le16(frame->payload.round_seq), round_seq, "round_seq");
}

ZTEST(track_codec, test_build_track_poll_golden_bytes)
{
    uint8_t buf[UWB_TRACK_POLL_FRAME_SIZE];

    int ret = uwb_build_track_poll(buf, 0x5678, 0x03, 0x0102);

    zassert_equal(ret, 12, "UWB_TRACK_POLL_FRAME_SIZE must be 12 bytes");

    static const uint8_t golden[UWB_TRACK_POLL_FRAME_SIZE] = {
        0x41, 0x88,             /* Frame Control (LE 0x8841) */
        0x03,                   /* Sequence Number */
        0xEA, 0x5E,             /* PAN ID (LE 0x5EEA) */
        0xFF, 0xFF,             /* Destination Addr = broadcast */
        0x78, 0x56,             /* Source Addr = tag (LE 0x5678) */
        0x30,                   /* Frame Type = UWB_FRAME_TYPE_TRACK_POLL (0x30) */
        0x02, 0x01,             /* round_seq (LE 0x0102) @ offset 10 */
    };

    zassert_mem_equal(buf, golden, sizeof(golden),
        "built TRACK_POLL frame does not match the golden buffer");
}

ZTEST(track_codec, test_build_track_poll_null_buf)
{
    int ret = uwb_build_track_poll(NULL, 1, 2, 3);

    zassert_true(ret < 0, "expected negative return for NULL buf, got %d", ret);
}

/* ---------------------------------------------------------------------------
 * Tests 4–8 — uwb_parse_track_response()
 * --------------------------------------------------------------------------- */

ZTEST(track_codec, test_parse_track_response_valid)
{
    uint8_t buf[UWB_TRACK_RESPONSE_FRAME_SIZE];
    const uint16_t tag_addr = 0xAAAA;
    const uint16_t anchor_addr = 0xBBBB;
    const uint16_t round_seq = 0x5555;
    const uint64_t poll_rx_ts = 0x0102030405ULL;
    const uint64_t resp_tx_ts = 0x0A0B0C0D0EULL;
    const uint8_t resp_slot_idx = 3;

    build_response_frame(buf, tag_addr, anchor_addr, 0x01, round_seq,
                          poll_rx_ts, resp_tx_ts, resp_slot_idx);

    uint16_t got_anchor = 0;
    uint16_t got_round_seq = 0;
    uint64_t got_poll_rx_ts = 0;
    uint64_t got_resp_tx_ts = 0;
    uint8_t got_slot_idx = 0;

    int ret = uwb_parse_track_response(buf, sizeof(buf), &got_anchor, &got_round_seq,
                                        &got_poll_rx_ts, &got_resp_tx_ts, &got_slot_idx);

    zassert_equal(ret, 0, "expected 0, got %d", ret);
    zassert_equal(got_anchor, anchor_addr, "anchor_addr");
    zassert_equal(got_round_seq, round_seq, "round_seq");
    zassert_equal(got_poll_rx_ts, poll_rx_ts,
        "poll_rx_ts: expected 0x%llX, got 0x%llX",
        (unsigned long long)poll_rx_ts, (unsigned long long)got_poll_rx_ts);
    zassert_equal(got_resp_tx_ts, resp_tx_ts,
        "resp_tx_ts: expected 0x%llX, got 0x%llX",
        (unsigned long long)resp_tx_ts, (unsigned long long)got_resp_tx_ts);
    zassert_equal(got_slot_idx, resp_slot_idx, "resp_slot_idx");
}

ZTEST(track_codec, test_parse_track_response_wrong_length)
{
    uint8_t buf[UWB_TRACK_RESPONSE_FRAME_SIZE];

    build_response_frame(buf, 0x1111, 0x2222, 0x01, 0x3333, 1ULL, 2ULL, 0);

    int ret = uwb_parse_track_response(buf, sizeof(buf) - 1, NULL, NULL, NULL, NULL, NULL);

    zassert_true(ret < 0, "expected negative return for wrong length, got %d", ret);
}

ZTEST(track_codec, test_parse_track_response_wrong_frame_type)
{
    uint8_t buf[UWB_TRACK_RESPONSE_FRAME_SIZE];

    build_response_frame(buf, 0x1111, 0x2222, 0x01, 0x3333, 1ULL, 2ULL, 0);
    buf[UWB_OFF_FRAME_TYPE] = (uint8_t)UWB_FRAME_TYPE_TRACK_POLL;

    int ret = uwb_parse_track_response(buf, sizeof(buf), NULL, NULL, NULL, NULL, NULL);

    zassert_true(ret < 0, "expected negative return for wrong frame_type, got %d", ret);
}

ZTEST(track_codec, test_parse_track_response_wrong_pan)
{
    uint8_t buf[UWB_TRACK_RESPONSE_FRAME_SIZE];

    build_response_frame(buf, 0x1111, 0x2222, 0x01, 0x3333, 1ULL, 2ULL, 0);
    buf[UWB_OFF_PAN_ID] = 0x00;
    buf[UWB_OFF_PAN_ID + 1] = 0x00;

    int ret = uwb_parse_track_response(buf, sizeof(buf), NULL, NULL, NULL, NULL, NULL);

    zassert_true(ret < 0, "expected negative return for wrong PAN ID, got %d", ret);
}

ZTEST(track_codec, test_parse_track_response_null_buf)
{
    int ret = uwb_parse_track_response(NULL, UWB_TRACK_RESPONSE_FRAME_SIZE,
                                        NULL, NULL, NULL, NULL, NULL);

    zassert_true(ret < 0, "expected negative return for NULL buf, got %d", ret);
}

/* ---------------------------------------------------------------------------
 * Tests 9–15 — uwb_build_track_final()
 * --------------------------------------------------------------------------- */

ZTEST(track_codec, test_build_track_final_zero_responses)
{
    uint8_t buf[UWB_TRACK_FINAL_FIXED_SIZE];
    const uint16_t tag_addr = 0x1234;
    const uint16_t round_seq = 0x0102;
    const uint64_t poll_tx_ts = 0x0102030405ULL;
    const uint64_t final_tx_ts = 0x1112131415ULL;

    int ret = uwb_build_track_final(buf, tag_addr, 0x09, round_seq, poll_tx_ts,
                                     final_tx_ts, NULL, 0);

    zassert_equal(ret, (int)UWB_TRACK_FINAL_FRAME_SIZE(0),
        "expected %d, got %d", (int)UWB_TRACK_FINAL_FRAME_SIZE(0), ret);
    zassert_equal(ret, (int)UWB_TRACK_FINAL_FIXED_SIZE,
        "response_count=0 must produce exactly the fixed-size portion");

    const uwb_track_final_frame_t *frame = (const uwb_track_final_frame_t *)buf;

    zassert_equal(frame->hdr.frame_type, (uint8_t)UWB_FRAME_TYPE_TRACK_FINAL, "frame_type");
    zassert_equal(local_read_le16(frame->hdr.mac.dest_addr), UWB_ADDR_BROADCAST,
        "dest_addr must be broadcast");
    zassert_equal(local_read_le16(frame->hdr.mac.src_addr), tag_addr, "src_addr");
    zassert_equal(local_read_le16(frame->payload.round_seq), round_seq, "round_seq");
    zassert_equal(uwb_ts_read40(frame->payload.poll_tx_ts), poll_tx_ts,
        "poll_tx_ts (T1)");
    zassert_equal(uwb_ts_read40(frame->payload.final_tx_ts), final_tx_ts,
        "final_tx_ts (T5)");
    zassert_equal(frame->payload.response_count, 0, "response_count");
}

ZTEST(track_codec, test_build_track_final_one_response_golden_bytes)
{
    uint8_t buf[UWB_TRACK_FINAL_FRAME_SIZE(1)];
    const uint16_t tag_addr = 0x5678;
    const uint16_t round_seq = 0x0304;
    const uint64_t poll_tx_ts = 0x0102030405ULL;
    const uint64_t final_tx_ts = 0x1112131415ULL;

    const uwb_track_final_entry_t entries[1] = {
        { .anchor_addr = 0x2222, .resp_rx_ts = 0x2122232425ULL },
    };

    int ret = uwb_build_track_final(buf, tag_addr, 0x0A, round_seq, poll_tx_ts,
                                     final_tx_ts, entries, 1);

    zassert_equal(ret, (int)UWB_TRACK_FINAL_FRAME_SIZE(1),
        "expected %d, got %d", (int)UWB_TRACK_FINAL_FRAME_SIZE(1), ret);
    zassert_equal(ret, 30, "UWB_TRACK_FINAL_FRAME_SIZE(1) must be 30 bytes "
        "(23 fixed + 7 per entry)");

    static const uint8_t golden[UWB_TRACK_FINAL_FRAME_SIZE(1)] = {
        0x41, 0x88,             /* Frame Control (LE 0x8841) */
        0x0A,                   /* Sequence Number */
        0xEA, 0x5E,             /* PAN ID (LE 0x5EEA) */
        0xFF, 0xFF,             /* Destination Addr = broadcast */
        0x78, 0x56,             /* Source Addr = tag (LE 0x5678) */
        0x32,                   /* Frame Type = UWB_FRAME_TYPE_TRACK_FINAL (0x32) */
        0x04, 0x03,             /* round_seq (LE 0x0304) @ offset 10 */
        0x05, 0x04, 0x03, 0x02, 0x01, /* poll_tx_ts T1 (LE 0x0102030405) @ offset 12 */
        0x15, 0x14, 0x13, 0x12, 0x11, /* final_tx_ts T5 (LE 0x1112131415) @ offset 17 */
        0x01,                   /* response_count = 1 @ offset 22 */
        0x22, 0x22,             /* entry[0].anchor_addr (LE 0x2222) @ offset 23 */
        0x25, 0x24, 0x23, 0x22, 0x21, /* entry[0].resp_rx_ts T4 (LE 0x2122232425) @ offset 25 */
    };

    zassert_mem_equal(buf, golden, sizeof(golden),
        "built TRACK_FINAL frame does not match the golden buffer");
}

ZTEST(track_codec, test_build_track_final_max_responses)
{
    uint8_t buf[UWB_TRACK_FINAL_MAX_FRAME_SIZE];
    uwb_track_final_entry_t entries[UWB_TRACK_FINAL_MAX_RESPONSES];

    for (uint8_t i = 0; i < UWB_TRACK_FINAL_MAX_RESPONSES; i++) {
        entries[i].anchor_addr = (uint16_t)(0x1000u + i);
        entries[i].resp_rx_ts = (uint64_t)(0x0100000000ULL + i);
    }

    int ret = uwb_build_track_final(buf, 0x0001, 0x00, 0x0000, 100ULL, 200ULL,
                                     entries, (uint8_t)UWB_TRACK_FINAL_MAX_RESPONSES);

    zassert_equal(ret, (int)UWB_TRACK_FINAL_MAX_FRAME_SIZE,
        "expected %d, got %d", (int)UWB_TRACK_FINAL_MAX_FRAME_SIZE, ret);

    const uwb_track_final_frame_t *frame = (const uwb_track_final_frame_t *)buf;

    zassert_equal(frame->payload.response_count, (uint8_t)UWB_TRACK_FINAL_MAX_RESPONSES,
        "response_count");

    for (uint8_t i = 0; i < UWB_TRACK_FINAL_MAX_RESPONSES; i++) {
        uint16_t got_addr = local_read_le16(frame->payload.responses[i].anchor_addr);
        uint64_t got_ts = uwb_ts_read40(frame->payload.responses[i].resp_rx_ts);

        zassert_equal(got_addr, entries[i].anchor_addr,
            "responses[%u].anchor_addr", (unsigned)i);
        zassert_equal(got_ts, entries[i].resp_rx_ts,
            "responses[%u].resp_rx_ts", (unsigned)i);
    }
}

ZTEST(track_codec, test_build_track_final_rejects_oversized_response_count)
{
    uint8_t buf[UWB_TRACK_FINAL_MAX_FRAME_SIZE + UWB_TRACK_FINAL_RESPONSE_SIZE];
    uwb_track_final_entry_t entries[1] = {
        { .anchor_addr = 0x0001, .resp_rx_ts = 1ULL },
    };

    int ret = uwb_build_track_final(buf, 0x0001, 0x00, 0x0000, 1ULL, 2ULL, entries,
                                     (uint8_t)(UWB_TRACK_FINAL_MAX_RESPONSES + 1));

    zassert_true(ret < 0,
        "expected negative return for response_count > UWB_TRACK_FINAL_MAX_RESPONSES, got %d",
        ret);
}

ZTEST(track_codec, test_build_track_final_null_buf)
{
    int ret = uwb_build_track_final(NULL, 1, 2, 3, 4ULL, 5ULL, NULL, 0);

    zassert_true(ret < 0, "expected negative return for NULL buf, got %d", ret);
}

ZTEST(track_codec, test_build_track_final_null_responses_with_nonzero_count)
{
    uint8_t buf[UWB_TRACK_FINAL_FRAME_SIZE(1)];

    int ret = uwb_build_track_final(buf, 1, 2, 3, 4ULL, 5ULL, NULL, 1);

    zassert_true(ret < 0,
        "expected negative return for NULL responses with response_count > 0, got %d", ret);
}

/* ---------------------------------------------------------------------------
 * Tests 16–19 — uwb_parse_track_poll() (UWB-369, anchor side)
 *
 * Built via uwb_build_track_poll() (already covered above, and a distinct
 * function from the one under test here -- not tautological), parsed with
 * uwb_parse_track_poll().
 * --------------------------------------------------------------------------- */

ZTEST(track_codec, test_parse_track_poll_valid)
{
    uint8_t buf[UWB_TRACK_POLL_FRAME_SIZE];
    const uint16_t tag_addr = 0x9ABC;
    const uint16_t round_seq = 0x0708;

    int build_ret = uwb_build_track_poll(buf, tag_addr, 0x05, round_seq);

    zassert_equal(build_ret, (int)UWB_TRACK_POLL_FRAME_SIZE, "fixture build failed");

    uint16_t got_tag = 0;
    uint16_t got_round_seq = 0;
    int ret = uwb_parse_track_poll(buf, sizeof(buf), &got_tag, &got_round_seq);

    zassert_equal(ret, 0, "expected 0, got %d", ret);
    zassert_equal(got_tag, tag_addr, "tag_addr");
    zassert_equal(got_round_seq, round_seq, "round_seq");
}

ZTEST(track_codec, test_parse_track_poll_wrong_length)
{
    uint8_t buf[UWB_TRACK_POLL_FRAME_SIZE];

    uwb_build_track_poll(buf, 0x1111, 0x01, 0x2222);

    int ret = uwb_parse_track_poll(buf, sizeof(buf) - 1, NULL, NULL);

    zassert_true(ret < 0, "expected negative return for wrong length, got %d", ret);
}

ZTEST(track_codec, test_parse_track_poll_wrong_frame_type)
{
    uint8_t buf[UWB_TRACK_POLL_FRAME_SIZE];

    uwb_build_track_poll(buf, 0x1111, 0x01, 0x2222);
    buf[UWB_OFF_FRAME_TYPE] = (uint8_t)UWB_FRAME_TYPE_TRACK_RESPONSE;

    int ret = uwb_parse_track_poll(buf, sizeof(buf), NULL, NULL);

    zassert_true(ret < 0, "expected negative return for wrong frame_type, got %d", ret);
}

ZTEST(track_codec, test_parse_track_poll_null_buf)
{
    int ret = uwb_parse_track_poll(NULL, UWB_TRACK_POLL_FRAME_SIZE, NULL, NULL);

    zassert_true(ret < 0, "expected negative return for NULL buf, got %d", ret);
}

/* ---------------------------------------------------------------------------
 * Tests 20–21 — uwb_build_track_response() (UWB-369, anchor side)
 * --------------------------------------------------------------------------- */

ZTEST(track_codec, test_build_track_response_round_trip)
{
    uint8_t buf[UWB_TRACK_RESPONSE_FRAME_SIZE];
    const uint16_t tag_addr = 0x9ABC;
    const uint16_t anchor_addr = 0x1234;
    const uint8_t seq = 0x05;
    const uint16_t round_seq = 0x0708;
    const uint64_t poll_rx_ts = 0x0102030405ULL;
    const uint64_t resp_tx_ts = 0x1112131415ULL;
    const uint8_t resp_slot_idx = 2;

    int ret = uwb_build_track_response(buf, tag_addr, anchor_addr, seq, round_seq,
                                        poll_rx_ts, resp_tx_ts, resp_slot_idx);

    zassert_equal(ret, (int)UWB_TRACK_RESPONSE_FRAME_SIZE,
        "expected %d, got %d", (int)UWB_TRACK_RESPONSE_FRAME_SIZE, ret);

    const uwb_track_resp_frame_t *frame = (const uwb_track_resp_frame_t *)buf;

    zassert_equal(frame->hdr.mac.frame_ctrl[0], UWB_FRAME_CTRL_LOW, "FC low byte");
    zassert_equal(frame->hdr.mac.frame_ctrl[1], UWB_FRAME_CTRL_HIGH, "FC high byte");
    zassert_equal(frame->hdr.mac.seq_num, seq, "seq_num");
    zassert_equal(local_read_le16(frame->hdr.mac.pan_id), UWB_PAN_ID, "PAN ID");
    zassert_equal(local_read_le16(frame->hdr.mac.dest_addr), tag_addr,
        "dest_addr must be the polling tag's address");
    zassert_equal(local_read_le16(frame->hdr.mac.src_addr), anchor_addr,
        "src_addr must be this anchor's address");
    zassert_equal(frame->hdr.frame_type, (uint8_t)UWB_FRAME_TYPE_TRACK_RESPONSE, "frame_type");
    zassert_equal(local_read_le16(frame->payload.round_seq), round_seq, "round_seq");
    zassert_equal(uwb_ts_read40(frame->payload.poll_rx_ts), poll_rx_ts,
        "poll_rx_ts (T2)");
    zassert_equal(uwb_ts_read40(frame->payload.resp_tx_ts), resp_tx_ts,
        "resp_tx_ts (T3)");
    zassert_equal(frame->payload.resp_slot_idx, resp_slot_idx, "resp_slot_idx");

    /* Cross-check against uwb_parse_track_response() (already tested above,
     * a distinct function) for an independent round-trip. */
    uint16_t got_anchor = 0;
    uint16_t got_round_seq = 0;
    uint64_t got_poll_rx_ts = 0;
    uint64_t got_resp_tx_ts = 0;
    uint8_t got_slot_idx = 0;
    int parse_ret = uwb_parse_track_response(buf, sizeof(buf), &got_anchor, &got_round_seq,
                                              &got_poll_rx_ts, &got_resp_tx_ts, &got_slot_idx);

    zassert_equal(parse_ret, 0, "uwb_parse_track_response() failed: %d", parse_ret);
    zassert_equal(got_anchor, anchor_addr, "round-trip anchor_addr");
    zassert_equal(got_round_seq, round_seq, "round-trip round_seq");
    zassert_equal(got_poll_rx_ts, poll_rx_ts, "round-trip poll_rx_ts");
    zassert_equal(got_resp_tx_ts, resp_tx_ts, "round-trip resp_tx_ts");
    zassert_equal(got_slot_idx, resp_slot_idx, "round-trip resp_slot_idx");
}

ZTEST(track_codec, test_build_track_response_golden_bytes)
{
    uint8_t buf[UWB_TRACK_RESPONSE_FRAME_SIZE];

    int ret = uwb_build_track_response(buf, 0x9ABC, 0x1234, 0x05, 0x0708,
                                        0x0102030405ULL, 0x1112131415ULL, 2);

    zassert_equal(ret, 23, "UWB_TRACK_RESPONSE_FRAME_SIZE must be 23 bytes");

    static const uint8_t golden[UWB_TRACK_RESPONSE_FRAME_SIZE] = {
        0x41, 0x88,                   /* Frame Control (LE 0x8841) */
        0x05,                         /* Sequence Number */
        0xEA, 0x5E,                   /* PAN ID (LE 0x5EEA) */
        0xBC, 0x9A,                   /* Destination Addr = tag (LE 0x9ABC) */
        0x34, 0x12,                   /* Source Addr = anchor (LE 0x1234) */
        0x31,                         /* Frame Type = UWB_FRAME_TYPE_TRACK_RESPONSE (0x31) */
        0x08, 0x07,                   /* round_seq (LE 0x0708) @ offset 10 */
        0x05, 0x04, 0x03, 0x02, 0x01, /* poll_rx_ts T2 (LE 0x0102030405) @ offset 12 */
        0x15, 0x14, 0x13, 0x12, 0x11, /* resp_tx_ts T3 (LE 0x1112131415) @ offset 17 */
        0x02,                         /* resp_slot_idx @ offset 22 */
    };

    zassert_mem_equal(buf, golden, sizeof(golden),
        "built TRACK_RESPONSE frame does not match the golden buffer");
}

/* ---------------------------------------------------------------------------
 * Tests 22–27 — uwb_parse_track_final() (UWB-369, anchor side)
 *
 * Built via uwb_build_track_final() (already covered above, and a distinct
 * function from the one under test here -- not tautological).
 * --------------------------------------------------------------------------- */

ZTEST(track_codec, test_parse_track_final_self_found)
{
    uint8_t buf[UWB_TRACK_FINAL_FRAME_SIZE(3)];
    const uint16_t tag_addr = 0x5678;
    const uint16_t round_seq = 0x0304;
    const uint64_t poll_tx_ts = 0x0102030405ULL;
    const uint64_t final_tx_ts = 0x1112131415ULL;
    const uint16_t self_addr = 0x2222;

    const uwb_track_final_entry_t entries[3] = {
        { .anchor_addr = 0x1111, .resp_rx_ts = 0x0A0A0A0A0AULL },
        { .anchor_addr = self_addr, .resp_rx_ts = 0x2122232425ULL },
        { .anchor_addr = 0x3333, .resp_rx_ts = 0x0B0B0B0B0BULL },
    };

    int build_ret = uwb_build_track_final(buf, tag_addr, 0x0A, round_seq, poll_tx_ts,
                                           final_tx_ts, entries, 3);

    zassert_equal(build_ret, (int)UWB_TRACK_FINAL_FRAME_SIZE(3), "fixture build failed");

    uint16_t got_tag = 0;
    uint16_t got_round_seq = 0;
    uint64_t got_poll_tx_ts = 0;
    uint64_t got_final_tx_ts = 0;
    uint64_t got_resp_rx_ts = 0;
    bool self_found = false;

    int ret = uwb_parse_track_final(buf, sizeof(buf), self_addr, &got_tag, &got_round_seq,
                                     &got_poll_tx_ts, &got_final_tx_ts, &got_resp_rx_ts,
                                     &self_found);

    zassert_equal(ret, 0, "expected 0, got %d", ret);
    zassert_true(self_found, "expected self_found=true");
    zassert_equal(got_tag, tag_addr, "tag_addr");
    zassert_equal(got_round_seq, round_seq, "round_seq");
    zassert_equal(got_poll_tx_ts, poll_tx_ts, "poll_tx_ts (T1)");
    zassert_equal(got_final_tx_ts, final_tx_ts, "final_tx_ts (T5)");
    zassert_equal(got_resp_rx_ts, entries[1].resp_rx_ts, "resp_rx_ts (T4)");
}

ZTEST(track_codec, test_parse_track_final_self_not_found)
{
    uint8_t buf[UWB_TRACK_FINAL_FRAME_SIZE(2)];
    const uwb_track_final_entry_t entries[2] = {
        { .anchor_addr = 0x1111, .resp_rx_ts = 1ULL },
        { .anchor_addr = 0x3333, .resp_rx_ts = 2ULL },
    };

    int build_ret = uwb_build_track_final(buf, 0x5678, 0x0A, 0x0304, 10ULL, 20ULL,
                                           entries, 2);

    zassert_equal(build_ret, (int)UWB_TRACK_FINAL_FRAME_SIZE(2), "fixture build failed");

    bool self_found = true; /* deliberately pre-set to prove it gets cleared */
    int ret = uwb_parse_track_final(buf, sizeof(buf), 0x2222, NULL, NULL, NULL, NULL, NULL,
                                     &self_found);

    zassert_equal(ret, 0, "expected 0 (frame is well-formed), got %d", ret);
    zassert_false(self_found, "expected self_found=false when this anchor's entry is absent");
}

ZTEST(track_codec, test_parse_track_final_too_short)
{
    uint8_t buf[UWB_TRACK_FINAL_FIXED_SIZE];

    uwb_build_track_final(buf, 0x5678, 0x0A, 0x0304, 10ULL, 20ULL, NULL, 0);

    bool self_found = false;
    int ret = uwb_parse_track_final(buf, UWB_TRACK_FINAL_FIXED_SIZE - 1, 0x2222, NULL, NULL,
                                     NULL, NULL, NULL, &self_found);

    zassert_true(ret < 0, "expected negative return for too-short frame, got %d", ret);
}

ZTEST(track_codec, test_parse_track_final_oversized_response_count)
{
    uint8_t buf[UWB_TRACK_FINAL_FIXED_SIZE];

    uwb_build_track_final(buf, 0x5678, 0x0A, 0x0304, 10ULL, 20ULL, NULL, 0);
    /* Corrupt the on-wire response_count byte to exceed the max. */
    buf[UWB_OFF_TRACK_FINAL_RESPONSE_COUNT] = (uint8_t)(UWB_TRACK_FINAL_MAX_RESPONSES + 1);

    bool self_found = false;
    int ret = uwb_parse_track_final(buf, sizeof(buf), 0x2222, NULL, NULL, NULL, NULL, NULL,
                                     &self_found);

    zassert_true(ret < 0, "expected negative return for oversized response_count, got %d", ret);
}

ZTEST(track_codec, test_parse_track_final_length_mismatch)
{
    uint8_t buf[UWB_TRACK_FINAL_FRAME_SIZE(1)];
    const uwb_track_final_entry_t entries[1] = {
        { .anchor_addr = 0x1111, .resp_rx_ts = 1ULL },
    };

    uwb_build_track_final(buf, 0x5678, 0x0A, 0x0304, 10ULL, 20ULL, entries, 1);

    bool self_found = false;
    /* response_count byte says 1 entry (7 bytes) follows, but only the fixed
     * portion is handed to the parser -- length mismatch. */
    int ret = uwb_parse_track_final(buf, UWB_TRACK_FINAL_FIXED_SIZE, 0x2222, NULL, NULL,
                                     NULL, NULL, NULL, &self_found);

    zassert_true(ret < 0, "expected negative return for length/response_count mismatch, got %d",
        ret);
}

ZTEST(track_codec, test_parse_track_final_null_args)
{
    uint8_t buf[UWB_TRACK_FINAL_FIXED_SIZE];
    bool self_found = false;

    uwb_build_track_final(buf, 0x5678, 0x0A, 0x0304, 10ULL, 20ULL, NULL, 0);

    int ret1 = uwb_parse_track_final(NULL, sizeof(buf), 0x2222, NULL, NULL, NULL, NULL, NULL,
                                      &self_found);
    zassert_true(ret1 < 0, "expected negative return for NULL buf, got %d", ret1);

    int ret2 = uwb_parse_track_final(buf, sizeof(buf), 0x2222, NULL, NULL, NULL, NULL, NULL,
                                      NULL);
    zassert_true(ret2 < 0, "expected negative return for NULL self_found, got %d", ret2);
}
