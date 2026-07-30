/*! ----------------------------------------------------------------------------
 * @file    test_twr_initiator.c
 * @brief   ztest suite: DS-TWR tracking initiator (tag) state machine (UWB-357)
 *
 * Platform: unit_testing (native-hosted, no Zephyr kernel, no real SPI).
 * Compiles the real twr_initiator.c + dw1000_ranging.c (UWB-231) +
 * uwb_track_codec.c / uwb_twr_codec.c (UWB-357/UWB-230) against the extended
 * deca_driver mock (see mock_deca_driver.h) — an RX queue (a round can call
 * dw1000_rx() up to cfg.expected_anchor_count times) PLUS a TX queue (a round
 * always calls dw1000_tx_at() exactly twice: TRACK_POLL, then TRACK_FINAL).
 *
 * Covers, per the UWB-357 acceptance criteria:
 *   - Full round happy path: TRACK_POLL scheduled at
 *     dw1000_delayed_tx_time(now_get(), poll_tx_margin_dtu) (T1), two
 *     TRACK_RESPONSEs collected (anchor_addr + T4 = this tag's own RX
 *     timestamp), TRACK_FINAL scheduled at dw1000_delayed_tx_time(T1,
 *     final_delay_dtu) (T5) carrying T1/T5/the response list exactly as
 *     collected.
 *   - out == NULL does not crash.
 *   - A timed-out response sub-slot is skipped, not fatal -- remaining
 *     sub-slots still collected.
 *   - A foreign (wrong frame_type) frame during collection is ignored.
 *   - A round_seq mismatch is ignored.
 *   - A RESPONSE addressed to a different tag is ignored.
 *   - A duplicate anchor_addr within one round is ignored (list unchanged).
 *   - cfg.expected_anchor_count bounds the number of dw1000_rx() attempts.
 *   - A TRACK_POLL tx failure aborts the round before any RX is attempted.
 *   - A TRACK_FINAL tx failure still reports the responses collected so far.
 *   - NULL cfg / missing cfg.now_get is rejected without touching the radio.
 *   - Zero anchors heard still transmits a TRACK_FINAL with response_count=0.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <string.h>

#include <zephyr/ztest.h>

#include "deca_device_api.h"
#include "deca_regs.h"
#include "dw1000_ranging.h"
#include "mock_deca_driver.h"
#include "twr_initiator.h"
#include "uwb_frames.h"
#include "uwb_track_codec.h"
#include "uwb_twr_codec.h"

/* ---------------------------------------------------------------------------
 * Suite setup / teardown
 * --------------------------------------------------------------------------- */
static void before_each(void *fixture)
{
    (void)fixture;
    mock_deca_reset();
}

ZTEST_SUITE(twr_initiator, NULL, NULL, before_each, NULL, NULL);

/* ---------------------------------------------------------------------------
 * Injected seam stub: now_get()
 * --------------------------------------------------------------------------- */

/* Fixed "now" reference -- dw1000_tx_at() is mocked, so no real hardware
 * timing constraint applies; any value inside the 40-bit range exercises the
 * dw1000_delayed_tx_time() computation deterministically. Mirrors
 * tests/join/src/test_join.c's stub_now_get(). */
static uint64_t stub_now_get(void)
{
    return 0x0000010000000000ULL >> 8; /* an arbitrary 40-bit-range value */
}

static twr_initiator_config_t make_default_cfg(void)
{
    twr_initiator_config_t cfg = {0};

    cfg.now_get = stub_now_get;
    cfg.poll_tx_margin_dtu = 1000;
    cfg.final_delay_dtu = 200000;
    cfg.response_timeout_us = 1000;
    cfg.expected_anchor_count = 3;

    return cfg;
}

/* ---------------------------------------------------------------------------
 * Test frame builders / RX queue helpers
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

static void ts_to_le5(uint8_t out[5], uint64_t ts)
{
    uwb_ts_write40(out, ts);
}

/* Hand-packed TRACK_RESPONSE -- deliberately independent of
 * uwb_build_track_poll()/uwb_build_track_final() so these tests do not
 * become tautological. Mirrors tests/track_codec's build_response_frame(). */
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

static void push_good_response(uint16_t tag_addr, uint16_t anchor_addr,
                                uint16_t round_seq, uint64_t rx_ts)
{
    uint8_t buf[UWB_TRACK_RESPONSE_FRAME_SIZE];
    uint8_t ts_bytes[5];

    build_response_frame(buf, tag_addr, anchor_addr, 0x01, round_seq,
                          rx_ts - 100ULL, rx_ts - 50ULL, 0);
    ts_to_le5(ts_bytes, rx_ts);
    mock_rx_queue_push(SYS_STATUS_RXFCG, (uint32)sizeof(buf), buf, sizeof(buf), ts_bytes);
}

static void push_timeout(void)
{
    mock_rx_queue_push(SYS_STATUS_RXRFTO, 0u, NULL, 0u, NULL);
}

/* ---------------------------------------------------------------------------
 * Test 1 -- full round: TRACK_POLL, two TRACK_RESPONSEs, TRACK_FINAL
 * --------------------------------------------------------------------------- */
ZTEST(twr_initiator, test_full_round_two_anchors_builds_poll_and_final)
{
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0x2222;
    const uint16_t anchor_a = 0x0010;
    const uint16_t anchor_b = 0x0020;
    const uint64_t t4_a = 500000ULL;
    const uint64_t t4_b = 600000ULL;

    twr_initiator_config_t cfg = make_default_cfg();

    cfg.expected_anchor_count = 2;

    push_good_response(tag_addr, anchor_a, round_seq, t4_a);
    push_good_response(tag_addr, anchor_b, round_seq, t4_b);

    twr_initiator_round_t out;
    twr_initiator_status_t status = twr_initiator_run_round(tag_addr, round_seq, &cfg, &out);

    zassert_equal(status, TWR_INITIATOR_ROUND_OK,
        "expected TWR_INITIATOR_ROUND_OK, got %d", (int)status);
    zassert_equal(mock_rxenable_state.called, 2,
        "expected two dw1000_rx() attempts (one per anchor); got %d",
        mock_rxenable_state.called);
    zassert_equal(mock_tx_queue_state.count, 2,
        "expected two dw1000_tx_at() calls (POLL, FINAL); got %d",
        mock_tx_queue_state.count);

    const uint64_t expected_t1 = dw1000_delayed_tx_time(stub_now_get(), cfg.poll_tx_margin_dtu);
    const uint64_t expected_t5 = dw1000_delayed_tx_time(expected_t1, cfg.final_delay_dtu);

    /* --- TX call 0: TRACK_POLL ------------------------------------------- */
    const struct mock_tx_call *poll_call = &mock_tx_queue_state.calls[0];

    zassert_equal(poll_call->delayed_starttime, (uint32)(expected_t1 >> 8),
        "TRACK_POLL dwt_setdelayedtrxtime(): expected high 32 bits of T1 (0x%08X); got 0x%08X",
        (unsigned)(expected_t1 >> 8), (unsigned)poll_call->delayed_starttime);
    zassert_equal(poll_call->writetxdata_len, (uint16)(UWB_TRACK_POLL_FRAME_SIZE + 2u),
        "TRACK_POLL writetxdata length must be PSDU size + 2-byte CRC");

    const uwb_track_poll_frame_t *poll_frame =
        (const uwb_track_poll_frame_t *)poll_call->writetxdata_buf;

    zassert_equal(poll_frame->hdr.frame_type, (uint8_t)UWB_FRAME_TYPE_TRACK_POLL,
        "TRACK_POLL frame_type");
    zassert_equal(local_read_le16(poll_frame->hdr.mac.dest_addr), UWB_ADDR_BROADCAST,
        "TRACK_POLL dest_addr must be broadcast");
    zassert_equal(local_read_le16(poll_frame->hdr.mac.src_addr), tag_addr,
        "TRACK_POLL src_addr must be this tag");
    zassert_equal(local_read_le16(poll_frame->payload.round_seq), round_seq,
        "TRACK_POLL round_seq");
    zassert_true((poll_call->starttx_mode & (uint8_t)DWT_START_TX_DELAYED) != 0,
        "TRACK_POLL dwt_starttx() mode must include DWT_START_TX_DELAYED");
    zassert_true((poll_call->starttx_mode & (uint8_t)DWT_RESPONSE_EXPECTED) == 0,
        "TRACK_POLL must NOT set DWT_RESPONSE_EXPECTED -- this module arms its "
        "own listen per response sub-slot");

    /* --- TX call 1: TRACK_FINAL -------------------------------------------- */
    const struct mock_tx_call *final_call = &mock_tx_queue_state.calls[1];

    zassert_equal(final_call->delayed_starttime, (uint32)(expected_t5 >> 8),
        "TRACK_FINAL dwt_setdelayedtrxtime(): expected high 32 bits of T5 (0x%08X); got 0x%08X",
        (unsigned)(expected_t5 >> 8), (unsigned)final_call->delayed_starttime);
    zassert_equal(final_call->writetxdata_len, (uint16)(UWB_TRACK_FINAL_FRAME_SIZE(2) + 2u),
        "TRACK_FINAL writetxdata length must be PSDU size (N=2) + 2-byte CRC");

    const uwb_track_final_frame_t *final_frame =
        (const uwb_track_final_frame_t *)final_call->writetxdata_buf;

    zassert_equal(final_frame->hdr.frame_type, (uint8_t)UWB_FRAME_TYPE_TRACK_FINAL,
        "TRACK_FINAL frame_type");
    zassert_equal(local_read_le16(final_frame->hdr.mac.dest_addr), UWB_ADDR_BROADCAST,
        "TRACK_FINAL dest_addr must be broadcast");
    zassert_equal(local_read_le16(final_frame->hdr.mac.src_addr), tag_addr,
        "TRACK_FINAL src_addr must be this tag");
    zassert_equal(local_read_le16(final_frame->payload.round_seq), round_seq,
        "TRACK_FINAL round_seq");
    zassert_equal(uwb_ts_read40(final_frame->payload.poll_tx_ts), expected_t1,
        "TRACK_FINAL poll_tx_ts (T1)");
    zassert_equal(uwb_ts_read40(final_frame->payload.final_tx_ts), expected_t5,
        "TRACK_FINAL final_tx_ts (T5)");
    zassert_equal(final_frame->payload.response_count, 2, "TRACK_FINAL response_count");
    zassert_equal(local_read_le16(final_frame->payload.responses[0].anchor_addr), anchor_a,
        "TRACK_FINAL responses[0].anchor_addr");
    zassert_equal(uwb_ts_read40(final_frame->payload.responses[0].resp_rx_ts), t4_a,
        "TRACK_FINAL responses[0].resp_rx_ts (T4)");
    zassert_equal(local_read_le16(final_frame->payload.responses[1].anchor_addr), anchor_b,
        "TRACK_FINAL responses[1].anchor_addr");
    zassert_equal(uwb_ts_read40(final_frame->payload.responses[1].resp_rx_ts), t4_b,
        "TRACK_FINAL responses[1].resp_rx_ts (T4)");

    /* --- out struct --------------------------------------------------------- */
    zassert_equal(out.round_seq, round_seq, "out.round_seq");
    zassert_equal(out.poll_tx_ts, expected_t1, "out.poll_tx_ts (T1)");
    zassert_equal(out.final_tx_ts, expected_t5, "out.final_tx_ts (T5)");
    zassert_equal(out.response_count, 2, "out.response_count");
    zassert_equal(out.responses[0].anchor_addr, anchor_a, "out.responses[0].anchor_addr");
    zassert_equal(out.responses[0].resp_rx_ts, t4_a, "out.responses[0].resp_rx_ts");
    zassert_equal(out.responses[1].anchor_addr, anchor_b, "out.responses[1].anchor_addr");
    zassert_equal(out.responses[1].resp_rx_ts, t4_b, "out.responses[1].resp_rx_ts");
}

/* ---------------------------------------------------------------------------
 * Test 2 -- out == NULL does not crash
 * --------------------------------------------------------------------------- */
ZTEST(twr_initiator, test_full_round_with_null_out_does_not_crash)
{
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0x3333;

    twr_initiator_config_t cfg = make_default_cfg();

    cfg.expected_anchor_count = 1;
    push_good_response(tag_addr, 0x0099, round_seq, 12345ULL);

    twr_initiator_status_t status = twr_initiator_run_round(tag_addr, round_seq, &cfg, NULL);

    zassert_equal(status, TWR_INITIATOR_ROUND_OK,
        "expected TWR_INITIATOR_ROUND_OK with out=NULL, got %d", (int)status);
}

/* ---------------------------------------------------------------------------
 * Test 3 -- a timed-out response sub-slot is skipped, not fatal
 * --------------------------------------------------------------------------- */
ZTEST(twr_initiator, test_timed_out_subslot_is_skipped_not_fatal)
{
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0x4444;
    const uint16_t anchor_a = 0x0010;
    const uint16_t anchor_b = 0x0020;

    twr_initiator_config_t cfg = make_default_cfg();

    cfg.expected_anchor_count = 3;

    push_timeout();
    push_good_response(tag_addr, anchor_a, round_seq, 700000ULL);
    push_good_response(tag_addr, anchor_b, round_seq, 800000ULL);

    twr_initiator_round_t out;
    twr_initiator_status_t status = twr_initiator_run_round(tag_addr, round_seq, &cfg, &out);

    zassert_equal(status, TWR_INITIATOR_ROUND_OK, "expected ROUND_OK, got %d", (int)status);
    zassert_equal(mock_rxenable_state.called, 3, "expected three dw1000_rx() attempts");
    zassert_equal(out.response_count, 2,
        "expected 2 responses collected (one sub-slot timed out); got %u",
        (unsigned)out.response_count);
}

/* ---------------------------------------------------------------------------
 * Test 4 -- a foreign (wrong frame_type) frame during collection is ignored
 * --------------------------------------------------------------------------- */
ZTEST(twr_initiator, test_foreign_frame_type_during_collection_is_ignored)
{
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0x5555;
    const uint16_t anchor_a = 0x0010;

    twr_initiator_config_t cfg = make_default_cfg();

    cfg.expected_anchor_count = 2;

    /* A well-formed TRACK_POLL (wrong frame_type for this context) heard
     * while collecting responses. */
    uint8_t foreign_buf[UWB_TRACK_POLL_FRAME_SIZE];
    uint8_t ts_bytes[5];

    int build_ret = uwb_build_track_poll(foreign_buf, 0x00AA, 0x01, round_seq);

    zassert_true(build_ret > 0, "test setup: uwb_build_track_poll() failed");
    ts_to_le5(ts_bytes, 111ULL);
    mock_rx_queue_push(SYS_STATUS_RXFCG, (uint32)sizeof(foreign_buf), foreign_buf,
                        sizeof(foreign_buf), ts_bytes);

    push_good_response(tag_addr, anchor_a, round_seq, 900000ULL);

    twr_initiator_round_t out;
    twr_initiator_status_t status = twr_initiator_run_round(tag_addr, round_seq, &cfg, &out);

    zassert_equal(status, TWR_INITIATOR_ROUND_OK, "expected ROUND_OK, got %d", (int)status);
    zassert_equal(mock_rxenable_state.called, 2, "expected two dw1000_rx() attempts");
    zassert_equal(out.response_count, 1,
        "expected 1 response collected (foreign frame ignored); got %u",
        (unsigned)out.response_count);
    zassert_equal(out.responses[0].anchor_addr, anchor_a, "out.responses[0].anchor_addr");
}

/* ---------------------------------------------------------------------------
 * Test 5 -- a round_seq mismatch is ignored
 * --------------------------------------------------------------------------- */
ZTEST(twr_initiator, test_round_seq_mismatch_is_ignored)
{
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0x6666;
    const uint16_t wrong_round_seq = 0x7777;
    const uint16_t anchor_a = 0x0010;

    twr_initiator_config_t cfg = make_default_cfg();

    cfg.expected_anchor_count = 2;

    push_good_response(tag_addr, 0x0099, wrong_round_seq, 111ULL);
    push_good_response(tag_addr, anchor_a, round_seq, 222ULL);

    twr_initiator_round_t out;
    twr_initiator_status_t status = twr_initiator_run_round(tag_addr, round_seq, &cfg, &out);

    zassert_equal(status, TWR_INITIATOR_ROUND_OK, "expected ROUND_OK, got %d", (int)status);
    zassert_equal(out.response_count, 1,
        "expected 1 response collected (mismatched round_seq ignored); got %u",
        (unsigned)out.response_count);
    zassert_equal(out.responses[0].anchor_addr, anchor_a, "out.responses[0].anchor_addr");
}

/* ---------------------------------------------------------------------------
 * Test 6 -- a RESPONSE addressed to a different tag is ignored
 * --------------------------------------------------------------------------- */
ZTEST(twr_initiator, test_wrong_dest_addr_is_ignored)
{
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0x8888;

    twr_initiator_config_t cfg = make_default_cfg();

    cfg.expected_anchor_count = 1;

    /* Addressed to 0x0099, but we run the initiator as tag_addr = 0x0001. */
    push_good_response(0x0099, 0x0010, round_seq, 333ULL);

    twr_initiator_round_t out;
    twr_initiator_status_t status = twr_initiator_run_round(tag_addr, round_seq, &cfg, &out);

    zassert_equal(status, TWR_INITIATOR_ROUND_OK, "expected ROUND_OK, got %d", (int)status);
    zassert_equal(out.response_count, 0,
        "expected 0 responses collected (wrong dest_addr ignored); got %u",
        (unsigned)out.response_count);
    /* TRACK_FINAL must still be sent, just with an empty list. */
    zassert_equal(mock_tx_queue_state.count, 2, "TRACK_FINAL must still be transmitted");
}

/* ---------------------------------------------------------------------------
 * Test 7 -- a duplicate anchor_addr within one round is ignored
 * --------------------------------------------------------------------------- */
ZTEST(twr_initiator, test_duplicate_anchor_addr_is_ignored)
{
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0x9999;
    const uint16_t anchor_a = 0x0010;

    twr_initiator_config_t cfg = make_default_cfg();

    cfg.expected_anchor_count = 2;

    push_good_response(tag_addr, anchor_a, round_seq, 444ULL);
    push_good_response(tag_addr, anchor_a, round_seq, 555ULL); /* duplicate anchor */

    twr_initiator_round_t out;
    twr_initiator_status_t status = twr_initiator_run_round(tag_addr, round_seq, &cfg, &out);

    zassert_equal(status, TWR_INITIATOR_ROUND_OK, "expected ROUND_OK, got %d", (int)status);
    zassert_equal(out.response_count, 1,
        "expected 1 response collected (duplicate anchor ignored); got %u",
        (unsigned)out.response_count);
    zassert_equal(out.responses[0].resp_rx_ts, 444ULL,
        "the FIRST occurrence's timestamp must be kept, not the duplicate's");
}

/* ---------------------------------------------------------------------------
 * Test 8 -- cfg.expected_anchor_count bounds the number of dw1000_rx() attempts
 * --------------------------------------------------------------------------- */
ZTEST(twr_initiator, test_expected_anchor_count_bounds_rx_attempts)
{
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0xAAAA;

    twr_initiator_config_t cfg = make_default_cfg();

    cfg.expected_anchor_count = 2;

    /* Five anchors "available", but only 2 sub-slots are attempted. */
    push_good_response(tag_addr, 0x0010, round_seq, 1000ULL);
    push_good_response(tag_addr, 0x0020, round_seq, 2000ULL);
    push_good_response(tag_addr, 0x0030, round_seq, 3000ULL);
    push_good_response(tag_addr, 0x0040, round_seq, 4000ULL);
    push_good_response(tag_addr, 0x0050, round_seq, 5000ULL);

    twr_initiator_round_t out;
    twr_initiator_status_t status = twr_initiator_run_round(tag_addr, round_seq, &cfg, &out);

    zassert_equal(status, TWR_INITIATOR_ROUND_OK, "expected ROUND_OK, got %d", (int)status);
    zassert_equal(mock_rxenable_state.called, 2,
        "expected exactly cfg.expected_anchor_count (2) dw1000_rx() attempts; got %d",
        mock_rxenable_state.called);
    zassert_equal(out.response_count, 2, "out.response_count");
}

/* ---------------------------------------------------------------------------
 * Test 9 -- a TRACK_POLL tx failure aborts the round before any RX
 * --------------------------------------------------------------------------- */
ZTEST(twr_initiator, test_poll_tx_failure_aborts_before_any_rx)
{
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0xBBBB;

    twr_initiator_config_t cfg = make_default_cfg();

    mock_starttx_state.fail_at_call = 1; /* TRACK_POLL's dwt_starttx() fails */

    twr_initiator_round_t out;
    twr_initiator_status_t status = twr_initiator_run_round(tag_addr, round_seq, &cfg, &out);

    zassert_equal(status, TWR_INITIATOR_POLL_TX_ERROR,
        "expected TWR_INITIATOR_POLL_TX_ERROR, got %d", (int)status);
    zassert_equal(mock_rxenable_state.called, 0,
        "no response sub-slot should be attempted after a failed TRACK_POLL tx");
    zassert_equal(mock_tx_state.writetxdata_called, 1,
        "only the (failed) TRACK_POLL tx should have been attempted");

    zassert_equal(out.round_seq, 0, "out must be zeroed on TWR_INITIATOR_POLL_TX_ERROR");
    zassert_equal(out.poll_tx_ts, 0, "out must be zeroed on TWR_INITIATOR_POLL_TX_ERROR");
    zassert_equal(out.response_count, 0, "out must be zeroed on TWR_INITIATOR_POLL_TX_ERROR");
}

/* ---------------------------------------------------------------------------
 * Test 10 -- a TRACK_FINAL tx failure still reports what was collected
 * --------------------------------------------------------------------------- */
ZTEST(twr_initiator, test_final_tx_failure_still_reports_collected_responses)
{
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0xCCCC;
    const uint16_t anchor_a = 0x0010;

    twr_initiator_config_t cfg = make_default_cfg();

    cfg.expected_anchor_count = 1;
    mock_starttx_state.fail_at_call = 2; /* TRACK_FINAL's dwt_starttx() fails */

    push_good_response(tag_addr, anchor_a, round_seq, 666ULL);

    twr_initiator_round_t out;
    twr_initiator_status_t status = twr_initiator_run_round(tag_addr, round_seq, &cfg, &out);

    zassert_equal(status, TWR_INITIATOR_FINAL_TX_ERROR,
        "expected TWR_INITIATOR_FINAL_TX_ERROR, got %d", (int)status);
    zassert_equal(mock_tx_queue_state.count, 2,
        "both TRACK_POLL and (failed) TRACK_FINAL should have been attempted");

    const uint64_t expected_t1 = dw1000_delayed_tx_time(stub_now_get(), cfg.poll_tx_margin_dtu);
    const uint64_t expected_t5 = dw1000_delayed_tx_time(expected_t1, cfg.final_delay_dtu);

    zassert_equal(out.round_seq, round_seq, "out.round_seq must still be reported");
    zassert_equal(out.poll_tx_ts, expected_t1, "out.poll_tx_ts (T1) must still be reported");
    zassert_equal(out.final_tx_ts, expected_t5,
        "out.final_tx_ts (T5, scheduled but never transmitted) must still be reported");
    zassert_equal(out.response_count, 1,
        "the response collected before the failed FINAL tx must still be reported");
    zassert_equal(out.responses[0].anchor_addr, anchor_a, "out.responses[0].anchor_addr");
}

/* ---------------------------------------------------------------------------
 * Test 11 -- NULL cfg is rejected without touching the radio
 * --------------------------------------------------------------------------- */
ZTEST(twr_initiator, test_null_cfg_rejected_without_touching_radio)
{
    twr_initiator_round_t out;
    twr_initiator_status_t status = twr_initiator_run_round(0x0001, 0x0000, NULL, &out);

    zassert_equal(status, TWR_INITIATOR_INVALID_ARGS,
        "expected TWR_INITIATOR_INVALID_ARGS, got %d", (int)status);
    zassert_equal(mock_tx_queue_state.count, 0, "no TX should have been attempted");
    zassert_equal(mock_rxenable_state.called, 0, "no RX should have been attempted");
    zassert_equal(out.round_seq, 0, "out must be zeroed on TWR_INITIATOR_INVALID_ARGS");
}

/* ---------------------------------------------------------------------------
 * Test 12 -- missing cfg.now_get is rejected without touching the radio
 * --------------------------------------------------------------------------- */
ZTEST(twr_initiator, test_missing_now_get_rejected_without_touching_radio)
{
    twr_initiator_config_t cfg = make_default_cfg();

    cfg.now_get = NULL;

    twr_initiator_status_t status = twr_initiator_run_round(0x0001, 0x0000, &cfg, NULL);

    zassert_equal(status, TWR_INITIATOR_INVALID_ARGS,
        "expected TWR_INITIATOR_INVALID_ARGS, got %d", (int)status);
    zassert_equal(mock_tx_queue_state.count, 0, "no TX should have been attempted");
}

/* ---------------------------------------------------------------------------
 * Test 13 -- zero anchors heard still transmits a TRACK_FINAL (empty list)
 * --------------------------------------------------------------------------- */
ZTEST(twr_initiator, test_zero_anchors_heard_still_sends_final)
{
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0xDDDD;

    twr_initiator_config_t cfg = make_default_cfg();

    cfg.expected_anchor_count = 2;
    /* No RX events pushed -- every sub-slot times out. */

    twr_initiator_round_t out;
    twr_initiator_status_t status = twr_initiator_run_round(tag_addr, round_seq, &cfg, &out);

    zassert_equal(status, TWR_INITIATOR_ROUND_OK, "expected ROUND_OK, got %d", (int)status);
    zassert_equal(out.response_count, 0, "expected 0 responses heard");
    zassert_equal(mock_tx_queue_state.count, 2,
        "TRACK_POLL and TRACK_FINAL must both still be transmitted");

    const struct mock_tx_call *final_call = &mock_tx_queue_state.calls[1];
    const uwb_track_final_frame_t *final_frame =
        (const uwb_track_final_frame_t *)final_call->writetxdata_buf;

    zassert_equal(final_frame->payload.response_count, 0,
        "transmitted TRACK_FINAL must carry response_count = 0");
    zassert_equal(final_call->writetxdata_len, (uint16)(UWB_TRACK_FINAL_FRAME_SIZE(0) + 2u),
        "TRACK_FINAL writetxdata length must be the fixed-size PSDU + 2-byte CRC");
}
