/*! ----------------------------------------------------------------------------
 * @file    test_ds_twr_responder.c
 * @brief   ztest suite: DS-TWR tracking responder state machine, anchor side
 *          (UWB-369, RESPONSE reply-delay schedule fixed by UWB-384,
 *          single-sourced from a caller-supplied slot_map_config by UWB-386)
 *
 * Platform: unit_testing (native-hosted, no Zephyr kernel, no real SPI).
 * Compiles the real ds_twr_responder.c + dw1000_ranging.c (UWB-231) +
 * ds_twr_response_slot_map.h (UWB-370, header-only) + uwb_track_codec.c
 * (UWB-357/UWB-369) against the extended deca_driver mock (see
 * mock_deca_driver.h) -- an RX *queue*, since a single
 * ds_twr_responder_run_once() attempt can call dw1000_rx() up to twice
 * (TRACK_POLL wait, TRACK_FINAL wait).
 *
 * Covers:
 *   - Full round happy path: TRACK_POLL -> TRACK_RESPONSE scheduled in this
 *     anchor's provisioned sub-slot with the right round_seq/T2/T3, matching
 *     TRACK_FINAL -> T1/T5 extracted, this anchor's T4 located, T6 captured,
 *     ds_twr_range_mm() applied -- range matches a hand-calc fixture.
 *   - out == NULL does not crash the happy path.
 *   - resp_slot_idx >= slot_map_config->anchor_count ->
 *     DS_TWR_RESPONDER_INVALID_ARGS, no RX attempted.
 *   - slot_map_config == NULL -> DS_TWR_RESPONDER_INVALID_ARGS, no RX
 *     attempted (UWB-386: this module no longer builds its own slot map from
 *     Kconfig, so a NULL caller-supplied config is now a distinct failure
 *     mode from an out-of-range resp_slot_idx).
 *   - No POLL heard (timeout) -> DS_TWR_RESPONDER_NO_POLL, no RESPONSE built.
 *   - Malformed/wrong-frame-type frame while waiting for POLL ->
 *     DS_TWR_RESPONDER_FOREIGN_FRAME.
 *   - RESPONSE scheduling fails (HPDWARN) -> DS_TWR_RESPONDER_TX_ERROR, no
 *     FINAL wait attempted.
 *   - POLL answered but no FINAL before timeout -> DS_TWR_RESPONDER_NO_FINAL.
 *   - FINAL heard but tag_addr/round_seq does not match the pending round ->
 *     DS_TWR_RESPONDER_FINAL_ROUND_MISMATCH.
 *   - FINAL heard and matches the round, but does not include this anchor's
 *     own RESPONSE entry -> DS_TWR_RESPONDER_NOT_HEARD.
 *   - UWB-384: scheduled T3 matches
 *     ds_twr_response_reply_delay_dtu()'s shared formula (nonzero base +
 *     resp_slot_idx * sub_slot spacing) for a couple of resp_slot_idx values,
 *     including resp_slot_idx == 0 (T3 must NOT equal T2) -- guards against
 *     ds_twr_responder.c drifting back to a different (or missing) reply
 *     delay than the shared ds_twr_response_slot_map.h seam.
 *   - ds_twr_range_mm() as a pure function: UWB-358 golden vectors (ordinary
 *     exchange, 40-bit wrap, larger magnitude), degenerate zero-denominator
 *     (all timestamps equal, and a non-trivial zero-interval case), negative
 *     ToF rejected.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <string.h>

#include <zephyr/ztest.h>

#include "deca_device_api.h"
#include "deca_regs.h"
#include "ds_twr_response_slot_map.h"
#include "ds_twr_responder.h"
#include "dw1000_ranging.h"
#include "mock_deca_driver.h"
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

ZTEST_SUITE(ds_twr_responder, NULL, NULL, before_each, NULL, NULL);

/* ---------------------------------------------------------------------------
 * Test helpers
 * --------------------------------------------------------------------------- */

static uint16_t local_read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/* Test-suite equivalent of main.c's current_ds_twr_slot_map_config() bring-up
 * fallback (UWB-386): since UWB-386, ds_twr_responder_run_once() no longer
 * builds this itself from Kconfig -- the CALLER (anchor_firmware/src/main.c
 * in production, this suite in tests) is responsible for supplying it. The
 * CONFIG_UWB_DS_TWR_RESPONSE_BASE_REPLY_DELAY_DTU /
 * CONFIG_UWB_DS_TWR_RESPONSE_SUB_SLOT_DURATION_DTU compile definitions this
 * suite's CMakeLists.txt injects are exactly the documented pre-CONFIG-
 * schedule bring-up defaults (drivers/dw1000/Kconfig) -- used here as a
 * stand-in for a CONFIG-derived ds_twr_round_schedule_t (which lives in
 * anchor_firmware/, not this driver-level test), so this suite can keep
 * exercising ds_twr_responder.c in isolation. */
static ds_twr_response_slot_map_config_t make_slot_map_config(uint8_t anchor_count)
{
    const ds_twr_response_slot_map_config_t config = {
        .anchor_count = anchor_count,
        .base_reply_delay_dtu = CONFIG_UWB_DS_TWR_RESPONSE_BASE_REPLY_DELAY_DTU,
        .sub_slot_duration_dtu = CONFIG_UWB_DS_TWR_RESPONSE_SUB_SLOT_DURATION_DTU,
    };

    return config;
}

/* Computes the exact T3 the production code will schedule via the shared
 * ds_twr_response_reply_delay_dtu() formula (ds_twr_response_slot_map.h,
 * UWB-370), without hardcoding a value that would silently drift if either
 * constant ever changed. */
static uint64_t expected_response_tx_time(uint64_t t2, uint8_t resp_slot_idx,
                                           uint8_t anchor_count)
{
    const ds_twr_response_slot_map_config_t config = make_slot_map_config(anchor_count);

    return dw1000_delayed_tx_time(t2, ds_twr_response_reply_delay_dtu(&config, resp_slot_idx));
}

static void push_good_frame(const uint8_t *buf, uint16_t len, uint64_t rx_ts)
{
    uint8_t ts_bytes[5];

    uwb_ts_write40(ts_bytes, rx_ts);
    mock_rx_queue_push(SYS_STATUS_RXFCG, (uint32)len, buf, len, ts_bytes);
}

/* ---------------------------------------------------------------------------
 * Test 1 -- full round happy path
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_responder, test_full_round_builds_response_and_computes_range)
{
    const uint16_t self_addr = 0x0002;
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0x1234;
    const uint8_t resp_slot_idx = 2;
    const uint8_t anchor_count = 4;

    /* T2: this anchor's POLL RX timestamp -- arbitrary but realistic
     * magnitude (well below the 40-bit range, no wraparound). */
    const uint64_t t2 = 1000000ULL;

    /* T3 is *derived*, not chosen: ds_twr_responder.c computes it via
     * dw1000_delayed_tx_time(T2, ds_twr_response_reply_delay_dtu(...))
     * (ds_twr_response_slot_map.h, UWB-370/UWB-384) -- calling the identical
     * formula here (already unit-tested in tests/dw1000_ranging and
     * tests/ds_twr_response_slot_map) keeps this fixture correct even if the
     * Kconfig-independent slot math changes. */
    const uint64_t t3 = expected_response_tx_time(t2, resp_slot_idx, anchor_count);

    /* Construct T1/T4/T5/T6 for a clean hand-calc ToF, same construction
     * twr_responder.c's test uses: mirror the tag's reply delay (T5-T4)
     * against this anchor's own (T3-T2), and use the same round-trip
     * (T4-T1 == T6-T3) on both sides. Under that symmetry the DS-TWR formula
     * collapses to ToF = (T_round - T_reply)/2; T_round = T_reply + 2000
     * ticks gives an exact ToF = 1000 ticks. */
    const uint64_t t_reply = t3 - t2;
    const uint64_t desired_tof_ticks = 1000ULL;
    const uint64_t t_round = t_reply + (2ULL * desired_tof_ticks);

    const uint64_t t1 = 500000ULL;    /* tag's POLL TX timestamp */
    const uint64_t t4 = t1 + t_round; /* tag's RESPONSE RX timestamp */
    const uint64_t t5 = t4 + t_reply; /* tag's scheduled FINAL TX timestamp */
    const uint64_t t6 = t3 + t_round; /* this anchor's FINAL RX timestamp */

    uint8_t poll_buf[UWB_TRACK_POLL_FRAME_SIZE];
    uint8_t final_buf[UWB_TRACK_FINAL_FRAME_SIZE(1)];

    uwb_build_track_poll(poll_buf, tag_addr, 0x01, round_seq);
    push_good_frame(poll_buf, sizeof(poll_buf), t2);

    const uwb_track_final_entry_t responses[1] = {
        { .anchor_addr = self_addr, .resp_rx_ts = t4 },
    };

    uwb_build_track_final(final_buf, tag_addr, 0x02, round_seq, t1, t5, responses, 1);
    push_good_frame(final_buf, sizeof(final_buf), t6);

    const ds_twr_response_slot_map_config_t slot_map_config = make_slot_map_config(anchor_count);
    ds_twr_responder_round_t out;
    ds_twr_responder_status_t status =
        ds_twr_responder_run_once(self_addr, resp_slot_idx, &slot_map_config, &out);

    zassert_equal(status, DS_TWR_RESPONDER_ROUND_OK,
        "expected DS_TWR_RESPONDER_ROUND_OK, got %d", (int)status);

    zassert_equal(mock_rxenable_state.called, 2,
        "expected two dw1000_rx() attempts (POLL wait + FINAL wait); got %d",
        mock_rxenable_state.called);

    /* --- RESPONSE scheduling: right round_seq, T2, T3=slot-scheduled ----- */
    zassert_equal(mock_delayedtrxtime_state.called, 1,
        "expected dwt_setdelayedtrxtime() called once; got %d",
        mock_delayedtrxtime_state.called);
    zassert_equal(mock_delayedtrxtime_state.starttime, (uint32)(t3 >> 8),
        "dwt_setdelayedtrxtime(): expected high 32 bits of T3 (0x%08X); got 0x%08X",
        (unsigned)(t3 >> 8), (unsigned)mock_delayedtrxtime_state.starttime);

    zassert_equal(mock_tx_state.writetxdata_called, 1,
        "expected dwt_writetxdata() called once; got %d",
        mock_tx_state.writetxdata_called);
    zassert_equal(mock_tx_state.writetxdata_len,
        (uint16)(UWB_TRACK_RESPONSE_FRAME_SIZE + 2u),
        "writetxdata length must be the RESPONSE PSDU size + 2-byte CRC");

    const uint8_t *resp = mock_tx_state.writetxdata_buf;

    zassert_equal(local_read_le16(&resp[UWB_OFF_DEST_ADDR]), tag_addr,
        "RESPONSE dest_addr must be the polling tag's address");
    zassert_equal(local_read_le16(&resp[UWB_OFF_SRC_ADDR]), self_addr,
        "RESPONSE src_addr must be this anchor's address");
    zassert_equal(resp[UWB_OFF_FRAME_TYPE], (uint8_t)UWB_FRAME_TYPE_TRACK_RESPONSE,
        "RESPONSE frame_type");
    zassert_equal(local_read_le16(&resp[UWB_OFF_TRACK_RESP_ROUND_SEQ]), round_seq,
        "RESPONSE round_seq must echo the POLL's round_seq");
    zassert_equal(uwb_ts_read40(&resp[UWB_OFF_TRACK_RESP_POLL_RX_TS]), t2,
        "RESPONSE poll_rx_ts (T2)");
    zassert_equal(uwb_ts_read40(&resp[UWB_OFF_TRACK_RESP_RESP_TX_TS]), t3,
        "RESPONSE resp_tx_ts (T3)");
    zassert_equal(resp[UWB_OFF_TRACK_RESP_SLOT_IDX], resp_slot_idx,
        "RESPONSE resp_slot_idx");

    zassert_equal(mock_starttx_state.called, 1,
        "expected dwt_starttx() called once; got %d", mock_starttx_state.called);
    zassert_true((mock_starttx_state.mode & (uint8_t)DWT_START_TX_DELAYED) != 0,
        "dwt_starttx() mode must include DWT_START_TX_DELAYED");
    zassert_true((mock_starttx_state.mode & (uint8_t)DWT_RESPONSE_EXPECTED) == 0,
        "dwt_starttx() mode must NOT include DWT_RESPONSE_EXPECTED -- the "
        "matching FINAL is an independent broadcast, not a direct reply");

    /* --- FINAL capture + range -------------------------------------------- */
    zassert_equal(out.tag_addr, tag_addr, "out.tag_addr");
    zassert_equal(out.round_seq, round_seq, "out.round_seq");
    zassert_true(out.range_valid, "expected out.range_valid = true");

    /* 1000 ticks * 4.691763 mm/tick = 4691.763 mm, rounds to 4692 (unlike
     * the calibration exchange's uwb_twr_range_mm(), which truncates --
     * ds_twr_range_mm() rounds to nearest, per UWB-358). Allow +/-1mm for
     * any double-rounding difference. */
    const uint32_t expected_range_mm = 4692;
    int32_t diff = (int32_t)out.range_mm - (int32_t)expected_range_mm;

    if (diff < 0) {
        diff = -diff;
    }
    zassert_true(diff <= 1,
        "range_mm: expected ~%u mm, got %u mm",
        (unsigned)expected_range_mm, (unsigned)out.range_mm);
}

/* ---------------------------------------------------------------------------
 * Test 2 -- out == NULL does not crash the happy path
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_responder, test_full_round_with_null_out_does_not_crash)
{
    const uint16_t self_addr = 0x0002;
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0x0042;
    const uint8_t resp_slot_idx = 0;
    const uint8_t anchor_count = 1;
    const uint64_t t2 = 2000000ULL;
    const uint64_t t3 = expected_response_tx_time(t2, resp_slot_idx, anchor_count);

    uint8_t poll_buf[UWB_TRACK_POLL_FRAME_SIZE];
    uint8_t final_buf[UWB_TRACK_FINAL_FRAME_SIZE(1)];

    uwb_build_track_poll(poll_buf, tag_addr, 0x01, round_seq);
    push_good_frame(poll_buf, sizeof(poll_buf), t2);

    const uwb_track_final_entry_t responses[1] = {
        { .anchor_addr = self_addr, .resp_rx_ts = t3 + 200ULL },
    };

    uwb_build_track_final(final_buf, tag_addr, 0x02, round_seq, 100ULL, t3 + 300ULL,
                           responses, 1);
    push_good_frame(final_buf, sizeof(final_buf), t3 + 400ULL);

    const ds_twr_response_slot_map_config_t slot_map_config = make_slot_map_config(anchor_count);
    ds_twr_responder_status_t status =
        ds_twr_responder_run_once(self_addr, resp_slot_idx, &slot_map_config, NULL);

    zassert_equal(status, DS_TWR_RESPONDER_ROUND_OK,
        "expected DS_TWR_RESPONDER_ROUND_OK with out=NULL, got %d", (int)status);
}

/* ---------------------------------------------------------------------------
 * Test 3 -- resp_slot_idx >= anchor_count: rejected up front
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_responder, test_invalid_slot_idx_rejected_before_any_rx)
{
    const ds_twr_response_slot_map_config_t slot_map_config = make_slot_map_config(4);
    ds_twr_responder_round_t out;
    ds_twr_responder_status_t status = ds_twr_responder_run_once(0x0002, 4, &slot_map_config, &out);

    zassert_equal(status, DS_TWR_RESPONDER_INVALID_ARGS,
        "expected DS_TWR_RESPONDER_INVALID_ARGS, got %d", (int)status);
    zassert_equal(mock_rxenable_state.called, 0,
        "no RX should be attempted for an invalid slot configuration; got %d",
        mock_rxenable_state.called);
}

/* Also exercise the NULL slot_map_config guard (UWB-386): a caller bug (or
 * an unpopulated schedule) must not crash the responder. */
ZTEST(ds_twr_responder, test_null_slot_map_config_rejected_before_any_rx)
{
    ds_twr_responder_round_t out;
    ds_twr_responder_status_t status = ds_twr_responder_run_once(0x0002, 0, NULL, &out);

    zassert_equal(status, DS_TWR_RESPONDER_INVALID_ARGS,
        "expected DS_TWR_RESPONDER_INVALID_ARGS for a NULL slot_map_config, got %d",
        (int)status);
    zassert_equal(mock_rxenable_state.called, 0,
        "no RX should be attempted for a NULL slot_map_config; got %d",
        mock_rxenable_state.called);
}

/* ---------------------------------------------------------------------------
 * Test 4 -- no POLL heard before the RX timeout: stays armed, no error
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_responder, test_no_poll_returns_no_poll_and_does_not_tx)
{
    /* No RX events pushed -- dwt_rxenable()'s first call falls through to
     * the mock's default frame-wait-timeout event. */
    const ds_twr_response_slot_map_config_t slot_map_config = make_slot_map_config(4);
    ds_twr_responder_round_t out;
    ds_twr_responder_status_t status = ds_twr_responder_run_once(0x0002, 0, &slot_map_config, &out);

    zassert_equal(status, DS_TWR_RESPONDER_NO_POLL,
        "expected DS_TWR_RESPONDER_NO_POLL, got %d", (int)status);
    zassert_equal(mock_rxenable_state.called, 1,
        "expected exactly one dw1000_rx() attempt; got %d",
        mock_rxenable_state.called);
    zassert_equal(mock_delayedtrxtime_state.called, 0,
        "no RESPONSE should be scheduled when no POLL was heard");
    zassert_equal(mock_tx_state.writetxdata_called, 0,
        "no RESPONSE should be built/sent when no POLL was heard");

    /* out must be left zeroed (memset at function entry). */
    zassert_equal(out.tag_addr, 0, "out must be zeroed on DS_TWR_RESPONDER_NO_POLL");
    zassert_equal(out.round_seq, 0, "out must be zeroed on DS_TWR_RESPONDER_NO_POLL");
    zassert_false(out.range_valid, "out must be zeroed on DS_TWR_RESPONDER_NO_POLL");
}

/* ---------------------------------------------------------------------------
 * Test 5 -- malformed / wrong-frame-type frame heard while waiting for POLL
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_responder, test_wrong_frame_type_while_waiting_for_poll_is_foreign_frame)
{
    uint8_t poll_buf[UWB_TRACK_POLL_FRAME_SIZE];

    uwb_build_track_poll(poll_buf, 0x0001, 0x01, 0x5555);
    /* Corrupt the frame_type so uwb_parse_track_poll() rejects it. */
    poll_buf[UWB_OFF_FRAME_TYPE] = (uint8_t)UWB_FRAME_TYPE_TRACK_RESPONSE;
    push_good_frame(poll_buf, sizeof(poll_buf), 12345ULL);

    const ds_twr_response_slot_map_config_t slot_map_config = make_slot_map_config(4);
    ds_twr_responder_status_t status = ds_twr_responder_run_once(0x0002, 0, &slot_map_config, NULL);

    zassert_equal(status, DS_TWR_RESPONDER_FOREIGN_FRAME,
        "expected DS_TWR_RESPONDER_FOREIGN_FRAME for a malformed POLL, got %d",
        (int)status);
    zassert_equal(mock_delayedtrxtime_state.called, 0,
        "no RESPONSE should be scheduled for a malformed POLL");
}

/* ---------------------------------------------------------------------------
 * Test 6 -- a valid POLL is heard but dw1000_tx_at() misses the scheduled
 * slot (HPDWARN): abort, no FINAL wait attempted
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_responder, test_response_tx_failure_aborts_without_waiting_for_final)
{
    uint8_t poll_buf[UWB_TRACK_POLL_FRAME_SIZE];

    uwb_build_track_poll(poll_buf, 0x0001, 0x01, 0x7777);
    push_good_frame(poll_buf, sizeof(poll_buf), 999ULL);

    mock_starttx_state.return_value = DWT_ERROR;

    const ds_twr_response_slot_map_config_t slot_map_config = make_slot_map_config(4);
    ds_twr_responder_status_t status = ds_twr_responder_run_once(0x0002, 0, &slot_map_config, NULL);

    zassert_equal(status, DS_TWR_RESPONDER_TX_ERROR,
        "expected DS_TWR_RESPONDER_TX_ERROR, got %d", (int)status);
    zassert_equal(mock_starttx_state.called, 1,
        "expected dwt_starttx() called once; got %d", mock_starttx_state.called);
    zassert_equal(mock_rxenable_state.called, 1,
        "no FINAL wait should be attempted after a failed RESPONSE tx; "
        "expected exactly one dw1000_rx() attempt, got %d",
        mock_rxenable_state.called);
}

/* ---------------------------------------------------------------------------
 * Test 7 -- POLL answered, but no FINAL heard before the RX timeout
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_responder, test_no_final_after_response_returns_no_final)
{
    uint8_t poll_buf[UWB_TRACK_POLL_FRAME_SIZE];

    uwb_build_track_poll(poll_buf, 0x0001, 0x01, 0x8888);
    push_good_frame(poll_buf, sizeof(poll_buf), 555ULL);
    /* No second event pushed -- the FINAL-wait dw1000_rx() call falls
     * through to the mock's default frame-wait-timeout event. */

    const ds_twr_response_slot_map_config_t slot_map_config = make_slot_map_config(4);
    ds_twr_responder_status_t status = ds_twr_responder_run_once(0x0002, 0, &slot_map_config, NULL);

    zassert_equal(status, DS_TWR_RESPONDER_NO_FINAL,
        "expected DS_TWR_RESPONDER_NO_FINAL, got %d", (int)status);
    zassert_equal(mock_rxenable_state.called, 2,
        "expected two dw1000_rx() attempts (POLL wait + FINAL wait); got %d",
        mock_rxenable_state.called);
    zassert_equal(mock_tx_state.writetxdata_called, 1,
        "RESPONSE must still have been sent before the FINAL wait; got %d",
        mock_tx_state.writetxdata_called);
}

/* ---------------------------------------------------------------------------
 * Test 8 -- a FINAL is heard, but its tag_addr/round_seq does not match the
 * pending round: ignored
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_responder, test_final_round_mismatch_is_ignored)
{
    const uint16_t self_addr = 0x0002;
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0x1111;
    const uint16_t wrong_round_seq = 0x2222;

    uint8_t poll_buf[UWB_TRACK_POLL_FRAME_SIZE];
    uint8_t final_buf[UWB_TRACK_FINAL_FRAME_SIZE(1)];

    uwb_build_track_poll(poll_buf, tag_addr, 0x01, round_seq);
    push_good_frame(poll_buf, sizeof(poll_buf), 111ULL);

    const uwb_track_final_entry_t responses[1] = {
        { .anchor_addr = self_addr, .resp_rx_ts = 20ULL },
    };

    uwb_build_track_final(final_buf, tag_addr, 0x02, wrong_round_seq, 10ULL, 30ULL,
                           responses, 1);
    push_good_frame(final_buf, sizeof(final_buf), 40ULL);

    const ds_twr_response_slot_map_config_t slot_map_config = make_slot_map_config(4);
    ds_twr_responder_status_t status =
        ds_twr_responder_run_once(self_addr, 0, &slot_map_config, NULL);

    zassert_equal(status, DS_TWR_RESPONDER_FINAL_ROUND_MISMATCH,
        "expected DS_TWR_RESPONDER_FINAL_ROUND_MISMATCH, got %d", (int)status);
}

/* ---------------------------------------------------------------------------
 * Test 9 -- a well-formed, correctly-matched FINAL does not include this
 * anchor's own RESPONSE entry
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_responder, test_final_without_self_entry_is_not_heard)
{
    const uint16_t self_addr = 0x0002;
    const uint16_t tag_addr = 0x0001;
    const uint16_t round_seq = 0x3333;

    uint8_t poll_buf[UWB_TRACK_POLL_FRAME_SIZE];
    uint8_t final_buf[UWB_TRACK_FINAL_FRAME_SIZE(1)];

    uwb_build_track_poll(poll_buf, tag_addr, 0x01, round_seq);
    push_good_frame(poll_buf, sizeof(poll_buf), 111ULL);

    /* Some OTHER anchor's entry, not self_addr's. */
    const uwb_track_final_entry_t responses[1] = {
        { .anchor_addr = 0x00AA, .resp_rx_ts = 20ULL },
    };

    uwb_build_track_final(final_buf, tag_addr, 0x02, round_seq, 10ULL, 30ULL, responses, 1);
    push_good_frame(final_buf, sizeof(final_buf), 40ULL);

    const ds_twr_response_slot_map_config_t slot_map_config = make_slot_map_config(4);
    ds_twr_responder_round_t out;
    ds_twr_responder_status_t status =
        ds_twr_responder_run_once(self_addr, 0, &slot_map_config, &out);

    zassert_equal(status, DS_TWR_RESPONDER_NOT_HEARD,
        "expected DS_TWR_RESPONDER_NOT_HEARD, got %d", (int)status);
    zassert_equal(out.tag_addr, tag_addr, "out.tag_addr must still be populated");
    zassert_equal(out.round_seq, round_seq, "out.round_seq must still be populated");
    zassert_false(out.range_valid, "out.range_valid must be false");
    zassert_equal(out.range_mm, 0, "out.range_mm must be 0");
}

/* ---------------------------------------------------------------------------
 * Test 10 -- UWB-384: scheduled T3 uses the shared
 * ds_twr_response_reply_delay_dtu() formula (ds_twr_response_slot_map.h,
 * UWB-370) with a nonzero base reply delay, for a couple of resp_slot_idx
 * values -- guards against ds_twr_responder.c drifting back to a different
 * (or entirely missing) reply-delay source, e.g. the TDoA TDMA tag-blink
 * stride (uwb_slot_timing.h) this module used before UWB-384, which both
 * omitted a base delay (making resp_slot_idx=0's T3 == T2, a timestamp
 * already in the past by the time dw1000_tx_at() runs on real hardware) and
 * used the wrong (~500 us tag-slot, not ~200 us anchor sub-slot) spacing.
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_responder, test_response_reply_delay_incorporates_resp_slot_idx_via_shared_slot_map_formula)
{
    const uint16_t self_addr = 0x0002;
    const uint16_t tag_addr = 0x0001;
    const uint8_t anchor_count = 6;
    const uint64_t t2 = 3000000ULL;

    /* --- resp_slot_idx == 0: T3 must still be strictly AFTER T2 (a nonzero
     * base reply delay), not T3 == T2 (UWB-384's bug #1). --------------- */
    {
        const uint8_t resp_slot_idx = 0;
        const uint16_t round_seq = 0xAAAA;
        const uint64_t expected_t3 = expected_response_tx_time(t2, resp_slot_idx, anchor_count);

        zassert_true(expected_t3 > t2,
            "resp_slot_idx=0 must schedule T3 strictly after T2 (nonzero base "
            "reply delay) -- got T3=%llu, T2=%llu",
            (unsigned long long)expected_t3, (unsigned long long)t2);

        uint8_t poll_buf[UWB_TRACK_POLL_FRAME_SIZE];

        uwb_build_track_poll(poll_buf, tag_addr, 0x01, round_seq);
        push_good_frame(poll_buf, sizeof(poll_buf), t2);
        /* No FINAL pushed -- this test only cares about the scheduled
         * RESPONSE, so let the FINAL wait time out (DS_TWR_RESPONDER_NO_FINAL
         * is expected and fine here). */

        const ds_twr_response_slot_map_config_t slot_map_config =
            make_slot_map_config(anchor_count);
        ds_twr_responder_status_t status =
            ds_twr_responder_run_once(self_addr, resp_slot_idx, &slot_map_config, NULL);

        zassert_equal(status, DS_TWR_RESPONDER_NO_FINAL,
            "expected DS_TWR_RESPONDER_NO_FINAL (RESPONSE sent, no FINAL "
            "pushed), got %d", (int)status);
        zassert_equal(mock_delayedtrxtime_state.starttime, (uint32)(expected_t3 >> 8),
            "resp_slot_idx=0: dwt_setdelayedtrxtime() must match the shared "
            "ds_twr_response_reply_delay_dtu() formula's T3 (0x%08X); got "
            "0x%08X", (unsigned)(expected_t3 >> 8),
            (unsigned)mock_delayedtrxtime_state.starttime);
    }

    mock_deca_reset();

    /* --- resp_slot_idx == 3: base + 3 * sub_slot_duration_dtu. ---------- */
    {
        const uint8_t resp_slot_idx = 3;
        const uint16_t round_seq = 0xBBBB;
        const uint64_t expected_t3 = expected_response_tx_time(t2, resp_slot_idx, anchor_count);

        uint8_t poll_buf[UWB_TRACK_POLL_FRAME_SIZE];

        uwb_build_track_poll(poll_buf, tag_addr, 0x01, round_seq);
        push_good_frame(poll_buf, sizeof(poll_buf), t2);

        const ds_twr_response_slot_map_config_t slot_map_config =
            make_slot_map_config(anchor_count);
        ds_twr_responder_status_t status =
            ds_twr_responder_run_once(self_addr, resp_slot_idx, &slot_map_config, NULL);

        zassert_equal(status, DS_TWR_RESPONDER_NO_FINAL,
            "expected DS_TWR_RESPONDER_NO_FINAL (RESPONSE sent, no FINAL "
            "pushed), got %d", (int)status);
        zassert_equal(mock_delayedtrxtime_state.starttime, (uint32)(expected_t3 >> 8),
            "resp_slot_idx=3: dwt_setdelayedtrxtime() must match the shared "
            "ds_twr_response_reply_delay_dtu() formula's T3 (0x%08X); got "
            "0x%08X", (unsigned)(expected_t3 >> 8),
            (unsigned)mock_delayedtrxtime_state.starttime);

        /* And it must differ from resp_slot_idx=0's delay by exactly
         * 3 * sub_slot_duration_dtu -- the divergence this test guards
         * against would most likely collapse this spacing (e.g. back to the
         * unrelated ~500 us TDMA tag-slot stride) rather than drop it
         * entirely, so this cross-check is deliberately independent of the
         * absolute value assertion above. */
        const uint64_t expected_t3_slot0 = expected_response_tx_time(t2, 0, anchor_count);
        const uint32_t expected_spacing =
            (uint32_t)resp_slot_idx * (uint32_t)CONFIG_UWB_DS_TWR_RESPONSE_SUB_SLOT_DURATION_DTU;

        zassert_equal((uint32_t)(expected_t3 - expected_t3_slot0), expected_spacing,
            "resp_slot_idx=3 vs. resp_slot_idx=0 T3 spacing must be exactly "
            "3 * CONFIG_UWB_DS_TWR_RESPONSE_SUB_SLOT_DURATION_DTU");
    }
}

/* ---------------------------------------------------------------------------
 * Test 11 -- ds_twr_range_mm(): pure function, UWB-358 golden vectors
 *
 * Ported verbatim from FUNDAMENTALS_ANCHOR's tests/test_ds_twr_range.cpp
 * (UWB-358) -- same six-timestamp fixtures, same expected millimetre values.
 * --------------------------------------------------------------------------- */

ZTEST(ds_twr_responder, test_range_mm_ordinary_exchange_golden_vector)
{
    /* T_round1 = 3000-1000 = 2000, T_reply1 = 2100-2000 = 100,
     * T_round2 = 4000-2100 = 1900, T_reply2 = 3100-3000 = 100.
     * ToF = (2000*1900 - 100*100) / (2000+1900+100+100) = 3'790'000 / 4100
     *     = 924.390243902439... ticks
     * distance_mm = 924.390243902439 * 4.691763 = 4337.019943902439... -> 4337 */
    uint32_t range_mm = 0;
    bool ok = ds_twr_range_mm(1000ULL, 2000ULL, 2100ULL, 3000ULL, 3100ULL, 4000ULL, &range_mm);

    zassert_true(ok, "expected a usable range");
    zassert_equal(range_mm, 4337u, "expected 4337 mm, got %u", (unsigned)range_mm);
}

ZTEST(ds_twr_responder, test_range_mm_wraps_across_40bit_boundary)
{
    /* Same four intervals as the ordinary-exchange vector (T_round1 = 2000,
     * T_reply1 = 100, T_round2 = 1900, T_reply2 = 100), but every timestamp
     * is shifted so T1 sits just below the 40-bit wrap boundary and T2..T6
     * wrap around past it. Modulo-2^40 differencing must recover the
     * identical intervals -- and therefore the identical range. */
    const uint64_t mask40 = ((uint64_t)1 << 40) - 1;
    const uint64_t t1 = mask40 - 500;              /* 2^40 - 501 */
    const uint64_t t2 = (t1 + 1000) & mask40;       /* wraps past 0 */
    const uint64_t t3 = (t2 + 100) & mask40;
    const uint64_t t4 = (t1 + 2000) & mask40;       /* T_round1 = 2000, wraps past 0 */
    const uint64_t t5 = (t4 + 100) & mask40;        /* T_reply2 = 100 */
    const uint64_t t6 = (t3 + 1900) & mask40;       /* T_round2 = 1900 */

    uint32_t range_mm = 0;
    bool ok = ds_twr_range_mm(t1, t2, t3, t4, t5, t6, &range_mm);

    zassert_true(ok, "expected a usable range");
    zassert_equal(range_mm, 4337u, "expected 4337 mm, got %u", (unsigned)range_mm);
}

ZTEST(ds_twr_responder, test_range_mm_larger_magnitude_golden_vector)
{
    /* T_round1 = 1'200'000-500'000 = 700'000, T_reply1 = 763'898-700'000 = 63'898,
     * T_round2 = 1'950'000-763'898 = 1'186'102, T_reply2 = 1'263'898-1'200'000 = 63'898.
     * ToF = (700'000*1'186'102 - 63'898*63'898) / (700'000+1'186'102+63'898+63'898)
     *     = 826'188'445'596 / 2'013'898 = 410'243.44112561806... ticks
     * distance_mm = 410'243.44112561806 * 4.691763 = 1'924'764.998065853... -> 1'924'765 */
    uint32_t range_mm = 0;
    bool ok = ds_twr_range_mm(500000ULL, 700000ULL, 763898ULL, 1200000ULL, 1263898ULL,
                               1950000ULL, &range_mm);

    zassert_true(ok, "expected a usable range");
    zassert_equal(range_mm, 1924765u, "expected 1924765 mm, got %u", (unsigned)range_mm);
}

ZTEST(ds_twr_responder, test_range_mm_all_timestamps_equal_is_degenerate)
{
    uint32_t range_mm = 999;
    bool ok = ds_twr_range_mm(5000ULL, 5000ULL, 5000ULL, 5000ULL, 5000ULL, 5000ULL, &range_mm);

    zassert_false(ok, "expected false for a degenerate (all-equal) exchange");
}

ZTEST(ds_twr_responder, test_range_mm_zero_intervals_nonzero_offset_is_degenerate)
{
    /* T1 == T4 == T5 (T_round1 == T_reply2 == 0) and T2 == T3 == T6
     * (T_reply1 == T_round2 == 0) -- confirms the guard is about the derived
     * intervals summing to zero, not merely "every raw timestamp is
     * identical". */
    uint32_t range_mm = 999;
    bool ok = ds_twr_range_mm(42ULL, 99ULL, 99ULL, 42ULL, 42ULL, 99ULL, &range_mm);

    zassert_false(ok, "expected false for a zero-derived-interval exchange");
}

ZTEST(ds_twr_responder, test_range_mm_negative_tof_is_rejected_not_clamped)
{
    /* T_round1 = 100-0 = 100, T_reply1 = 200-0 = 200,
     * T_round2 = 300-200 = 100, T_reply2 = 300-100 = 200.
     * numerator = 100*100 - 200*200 = -30'000 (< 0). */
    uint32_t range_mm = 999;
    bool ok = ds_twr_range_mm(0ULL, 0ULL, 200ULL, 100ULL, 300ULL, 300ULL, &range_mm);

    zassert_false(ok, "expected false for a negative-ToF exchange");
}

ZTEST(ds_twr_responder, test_range_mm_null_out_does_not_crash)
{
    bool ok = ds_twr_range_mm(1000ULL, 2000ULL, 2100ULL, 3000ULL, 3100ULL, 4000ULL, NULL);

    zassert_true(ok, "expected true even with range_mm_out = NULL");
}
