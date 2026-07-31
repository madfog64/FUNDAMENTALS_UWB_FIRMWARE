/*! ----------------------------------------------------------------------------
 * @file    test_ds_twr_calibration.c
 * @brief   ztest suite: Phase-1 anchor calibration ranging role (UWB-381)
 *
 * Platform: unit_testing (native-hosted, no Zephyr kernel, no real SPI).
 * Compiles the real ds_twr_calibration.c against ds_twr_responder.c (UWB-369,
 * reused unchanged for the responder half + ds_twr_range_mm()) and
 * twr_initiator.c (UWB-357, reused unchanged for the initiator half) over the
 * extended deca_driver mock (RX queue + TX queue -- see mock_deca_driver.h),
 * plus anchor_link_codec.c for the REPORT_DS_TWR round-trip test.
 *
 * Covers, per the UWB-381 acceptance criteria:
 *   1. ds_twr_calibration_is_my_turn() -- pure round-robin turn decision,
 *      several slot_idx/slot_count/round_counter combinations, wraparound,
 *      and the slot_count == 0 edge case.
 *   2. ds_twr_calibration_phase_is_active() / ds_twr_calibration_antenna_delay_dtu()
 *      -- the CONFIG.phase fail-safe gate: ONLY an explicit
 *      ANCHOR_LINK_PHASE_CALIBRATION match suppresses antenna delay; tracking
 *      AND every unrecognized/future phase byte fall back to the configured
 *      (tracking) antenna_delay_dtu, unchanged, per the UWB-380 review's
 *      fail-safe requirement.
 *   3. ds_twr_range_mm() reuse -- the range math applies NO antenna-delay
 *      correction (no such parameter exists on its signature); a canned
 *      vector identical to tests/ds_twr_responder's UWB-358 golden vector
 *      confirms this module links against and reuses that exact function
 *      (not a reimplementation), with antenna delay conceptually "0" for
 *      calibration (see ds_twr_calibration_antenna_delay_dtu() above -- the
 *      only place antenna delay could enter the picture at all is the
 *      DW1000 hardware registers, which this pure function never touches).
 *   4. ds_twr_calibration_run_round(): initiator-turn round -- broadcasts
 *      TRACK_POLL (src_addr = self_addr, round_seq = the local round
 *      counter) then TRACK_FINAL, exactly like twr_initiator_run_round();
 *      DS_TWR_CALIBRATION_INITIATED, no range/report on this side.
 *   5. ds_twr_calibration_run_round(): responder-turn round -- a peer's
 *      TRACK_POLL/TRACK_FINAL round trip computes a range exactly like
 *      ds_twr_responder_run_once(); DS_TWR_CALIBRATION_RESPONDED_RANGE,
 *      out.initiator_addr = the peer's address.
 *   6. round_counter advances on every call regardless of outcome; turn
 *      alternates correctly across consecutive calls.
 *   7. CONFIG.phase == CALIBRATION -> initiate/respond -> REPORT_DS_TWR round
 *      trip: the responder-turn round's output (test 5) encoded via
 *      anchor_link_codec_encode_report_ds_twr() produces a frame whose
 *      tag_addr is the initiator's address and ranges[0].anchor_addr is this
 *      anchor's own address (contracts/anchor-link's calibration-phase field
 *      reinterpretation, UWB-380).
 *   8. NULL cal / slot_count == 0 rejected before any radio access.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <string.h>

#include <zephyr/ztest.h>

#include "anchor_link.h"
#include "anchor_link_codec.h"
#include "deca_device_api.h"
#include "deca_regs.h"
#include "ds_twr_calibration.h"
#include "ds_twr_responder.h"
#include "ds_twr_response_slot_map.h"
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

ZTEST_SUITE(ds_twr_calibration, NULL, NULL, before_each, NULL, NULL);

/* ---------------------------------------------------------------------------
 * 1. ds_twr_calibration_is_my_turn() -- pure round-robin decision
 * --------------------------------------------------------------------------- */

ZTEST(ds_twr_calibration, test_is_my_turn_round_robin)
{
    /* slot_count = 4: round_counter 0,1,2,3,4,5,... maps to slot_idx
     * 0,1,2,3,0,1,... */
    zassert_true(ds_twr_calibration_is_my_turn(0, 0, 4), "round 0 -> slot 0");
    zassert_false(ds_twr_calibration_is_my_turn(0, 1, 4), "round 0 -> not slot 1");
    zassert_true(ds_twr_calibration_is_my_turn(1, 1, 4), "round 1 -> slot 1");
    zassert_true(ds_twr_calibration_is_my_turn(3, 3, 4), "round 3 -> slot 3");
    zassert_true(ds_twr_calibration_is_my_turn(4, 0, 4), "round 4 wraps -> slot 0 again");
    zassert_true(ds_twr_calibration_is_my_turn(5, 1, 4), "round 5 wraps -> slot 1 again");
    zassert_false(ds_twr_calibration_is_my_turn(5, 2, 4), "round 5 -> not slot 2");
}

ZTEST(ds_twr_calibration, test_is_my_turn_single_anchor_always_its_turn)
{
    /* slot_count = 1: every round is slot 0's turn. */
    for (uint16_t r = 0; r < 5; r++) {
        zassert_true(ds_twr_calibration_is_my_turn(r, 0, 1),
            "slot_count=1: round %u should always be slot 0's turn", (unsigned)r);
    }
}

ZTEST(ds_twr_calibration, test_is_my_turn_zero_slot_count_never_claims_turn)
{
    zassert_false(ds_twr_calibration_is_my_turn(0, 0, 0),
        "slot_count=0 must never claim a turn (provisioning error, not a divide-by-zero)");
}

/* ---------------------------------------------------------------------------
 * 2. CONFIG.phase fail-safe gate
 * --------------------------------------------------------------------------- */

ZTEST(ds_twr_calibration, test_phase_is_active_only_for_explicit_calibration)
{
    zassert_true(ds_twr_calibration_phase_is_active(ANCHOR_LINK_PHASE_CALIBRATION),
        "explicit CALIBRATION must be active");
    zassert_false(ds_twr_calibration_phase_is_active(ANCHOR_LINK_PHASE_TRACKING),
        "explicit TRACKING must not be active");

    /* Fail-safe: every unrecognized/future byte the tolerant CONFIG decoder
     * lets through raw must resolve to "not calibration". */
    for (int phase = 2; phase <= 255; phase++) {
        zassert_false(ds_twr_calibration_phase_is_active((uint8_t)phase),
            "unrecognized phase 0x%02X must NOT be treated as calibration", phase);
    }
}

ZTEST(ds_twr_calibration, test_antenna_delay_suppressed_only_for_calibration)
{
    const uint16_t configured = 16436u;

    zassert_equal(ds_twr_calibration_antenna_delay_dtu(ANCHOR_LINK_PHASE_CALIBRATION, configured),
        0, "calibration phase must suppress antenna delay to 0, regardless of configured value");
    zassert_equal(ds_twr_calibration_antenna_delay_dtu(ANCHOR_LINK_PHASE_TRACKING, configured),
        configured, "tracking phase must apply the configured antenna delay unchanged");

    /* Fail-safe: an unrecognized phase byte must behave like tracking, not
     * silently suppress antenna delay. */
    zassert_equal(ds_twr_calibration_antenna_delay_dtu(0xAAu, configured), configured,
        "unrecognized phase 0xAA must apply the configured antenna delay unchanged "
        "(fail-safe -- never silently suppress antenna delay for an unknown phase)");
}

/* ---------------------------------------------------------------------------
 * 3. ds_twr_range_mm() reuse -- no antenna-delay parameter, canned vector
 *    identical to tests/ds_twr_responder's UWB-358 golden vector
 * --------------------------------------------------------------------------- */

ZTEST(ds_twr_calibration, test_range_mm_reused_unchanged_golden_vector)
{
    /* Same fixture as tests/ds_twr_responder/src/test_ds_twr_responder.c's
     * test_range_mm_ordinary_exchange_golden_vector() -- proves this module
     * links against and reuses the SAME ds_twr_range_mm() (not a
     * reimplementation), and that its signature carries no antenna-delay
     * parameter at all: the "no antenna-delay correction" requirement for
     * calibration ranges is satisfied structurally, not by an extra
     * argument this test could set to 0. */
    uint32_t range_mm = 0;
    bool ok = ds_twr_range_mm(1000ULL, 2000ULL, 2100ULL, 3000ULL, 3100ULL, 4000ULL, &range_mm);

    zassert_true(ok, "expected a usable range");
    zassert_equal(range_mm, 4337u, "expected 4337 mm, got %u", (unsigned)range_mm);
}

/* ---------------------------------------------------------------------------
 * Shared config/frame helpers
 * --------------------------------------------------------------------------- */

static uint64_t stub_now_get(void)
{
    return 0x0000010000000000ULL >> 8; /* an arbitrary 40-bit-range value */
}

static ds_twr_calibration_config_t make_default_cfg(uint16_t self_addr, uint8_t slot_idx,
                                                      uint8_t slot_count)
{
    ds_twr_calibration_config_t cfg = {0};

    cfg.self_addr = self_addr;
    cfg.slot_idx = slot_idx;
    cfg.slot_count = slot_count;

    /* Mirrors main.c's current_ds_twr_slot_map_config() pre-CONFIG-schedule
     * bring-up fallback (UWB-386): anchor_count = slot_count, reply-delay
     * constants from the same CONFIG_UWB_DS_TWR_RESPONSE_* Kconfig values.
     * Without this, ds_twr_responder_run_once() sees a zero-initialised
     * slot_map_config (anchor_count == 0) and rejects every resp_slot_idx as
     * out of range (DS_TWR_RESPONDER_INVALID_ARGS) before any RX -- see
     * expected_response_t3() below, which independently builds the identical
     * config to compute the expected T3. */
    cfg.slot_map_config.anchor_count = slot_count;
    cfg.slot_map_config.base_reply_delay_dtu = CONFIG_UWB_DS_TWR_RESPONSE_BASE_REPLY_DELAY_DTU;
    cfg.slot_map_config.sub_slot_duration_dtu = CONFIG_UWB_DS_TWR_RESPONSE_SUB_SLOT_DURATION_DTU;

    cfg.initiator.now_get = stub_now_get;
    cfg.initiator.poll_tx_margin_dtu = 1000;
    cfg.initiator.final_delay_dtu = 200000;
    cfg.initiator.response_timeout_us = 1000;
    cfg.initiator.expected_anchor_count = 3;

    return cfg;
}

static uint16_t local_read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/* Mirrors ds_twr_responder.c's T3 scheduling formula (UWB-384): T3 = T2 +
 * ds_twr_response_reply_delay_dtu(slot_map_config, resp_slot_idx), where
 * slot_map_config.anchor_count = anchor_count (== slot_count here) and
 * base_reply_delay_dtu/sub_slot_duration_dtu come from the same
 * CONFIG_UWB_DS_TWR_RESPONSE_* Kconfig values injected below (see
 * CMakeLists.txt) -- ds_twr_calibration.c's responder-turn dispatch reuses
 * ds_twr_responder_run_once() unchanged, so this suite's expected-T3
 * fixtures must use the identical formula, not the retired TDMA tag-blink
 * stride. */
static uint64_t expected_response_t3(uint64_t t2, uint8_t resp_slot_idx, uint8_t anchor_count)
{
    const ds_twr_response_slot_map_config_t slot_map_config = {
        .anchor_count = anchor_count,
        .base_reply_delay_dtu = CONFIG_UWB_DS_TWR_RESPONSE_BASE_REPLY_DELAY_DTU,
        .sub_slot_duration_dtu = CONFIG_UWB_DS_TWR_RESPONSE_SUB_SLOT_DURATION_DTU,
    };

    return dw1000_delayed_tx_time(
        t2, ds_twr_response_reply_delay_dtu(&slot_map_config, resp_slot_idx));
}

static void push_good_frame(const uint8_t *buf, uint16_t len, uint64_t rx_ts)
{
    uint8_t ts_bytes[5];

    uwb_ts_write40(ts_bytes, rx_ts);
    mock_rx_queue_push(SYS_STATUS_RXFCG, (uint32)len, buf, len, ts_bytes);
}

/* ---------------------------------------------------------------------------
 * 4. Initiator-turn round
 * --------------------------------------------------------------------------- */

ZTEST(ds_twr_calibration, test_initiator_turn_broadcasts_poll_and_final)
{
    const uint16_t self_addr = 0x0010;

    /* slot_idx=0, slot_count=3: round_counter starts at 0 -> is_my_turn. */
    ds_twr_calibration_config_t cfg = make_default_cfg(self_addr, 0, 3);
    ds_twr_calibration_t cal;

    ds_twr_calibration_init(&cal, &cfg);

    ds_twr_calibration_round_t round;
    ds_twr_calibration_outcome_t outcome = ds_twr_calibration_run_round(&cal, &round);

    zassert_equal(outcome, DS_TWR_CALIBRATION_INITIATED,
        "expected DS_TWR_CALIBRATION_INITIATED, got %d", (int)outcome);
    zassert_true(round.initiator_turn, "round.initiator_turn must be true");
    zassert_equal(round.initiator_status, TWR_INITIATOR_ROUND_OK,
        "expected TWR_INITIATOR_ROUND_OK, got %d", (int)round.initiator_status);
    zassert_equal(round.round_seq, 0, "first round_seq must be 0 (round_counter starts at 0)");
    zassert_false(round.range_valid, "no range should be computed on an initiator-turn round");
    zassert_equal(round.range_mm, 0, "no range_mm on an initiator-turn round");

    /* Exactly two TX calls: TRACK_POLL then TRACK_FINAL, mirroring
     * tests/twr_initiator's happy-path assertions. */
    zassert_equal(mock_tx_queue_state.count, 2,
        "expected two dw1000_tx_at() calls (POLL, FINAL); got %d", mock_tx_queue_state.count);

    const uint8_t *poll = mock_tx_queue_state.calls[0].writetxdata_buf;

    zassert_equal(local_read_le16(&poll[UWB_OFF_SRC_ADDR]), self_addr,
        "TRACK_POLL src_addr must be this anchor's own address");
    zassert_equal(poll[UWB_OFF_FRAME_TYPE], (uint8_t)UWB_FRAME_TYPE_TRACK_POLL,
        "TRACK_POLL frame_type");

    const uint8_t *final_frame = mock_tx_queue_state.calls[1].writetxdata_buf;

    zassert_equal(local_read_le16(&final_frame[UWB_OFF_SRC_ADDR]), self_addr,
        "TRACK_FINAL src_addr must be this anchor's own address");
    zassert_equal(final_frame[UWB_OFF_FRAME_TYPE], (uint8_t)UWB_FRAME_TYPE_TRACK_FINAL,
        "TRACK_FINAL frame_type");

    zassert_equal(cal.round_counter, 1, "round_counter must advance by 1");
}

/* ---------------------------------------------------------------------------
 * 5. Responder-turn round -- peer POLL/FINAL round trip computes a range
 * --------------------------------------------------------------------------- */

ZTEST(ds_twr_calibration, test_responder_turn_computes_range_from_peer_exchange)
{
    const uint16_t self_addr = 0x0002;
    const uint16_t initiator_addr = 0x0001; /* a peer anchor OR a reference tag */
    const uint16_t round_seq = 0x1234;
    const uint8_t slot_idx = 2;
    const uint8_t slot_count = 4;

    /* slot_idx != 0 -> round_counter 0 is NOT this anchor's turn -> responds. */
    ds_twr_calibration_config_t cfg = make_default_cfg(self_addr, slot_idx, slot_count);
    ds_twr_calibration_t cal;

    ds_twr_calibration_init(&cal, &cfg);

    zassert_false(ds_twr_calibration_is_my_turn(0, slot_idx, slot_count),
        "test precondition: round 0 must NOT be slot %u's turn", (unsigned)slot_idx);

    /* Same T1..T6 construction as tests/ds_twr_responder's happy-path test:
     * mirror the peer's reply delay against this anchor's own, giving a
     * clean ToF = 1000 ticks -> 4692 mm (rounds-to-nearest). */
    const uint64_t t2 = 1000000ULL;
    const uint64_t t3 = expected_response_t3(t2, slot_idx, slot_count);
    const uint64_t t_reply = t3 - t2;
    const uint64_t desired_tof_ticks = 1000ULL;
    const uint64_t t_round = t_reply + (2ULL * desired_tof_ticks);
    const uint64_t t1 = 500000ULL;
    const uint64_t t4 = t1 + t_round;
    const uint64_t t5 = t4 + t_reply;
    const uint64_t t6 = t3 + t_round;

    uint8_t poll_buf[UWB_TRACK_POLL_FRAME_SIZE];
    uint8_t final_buf[UWB_TRACK_FINAL_FRAME_SIZE(1)];

    uwb_build_track_poll(poll_buf, initiator_addr, 0x01, round_seq);
    push_good_frame(poll_buf, sizeof(poll_buf), t2);

    const uwb_track_final_entry_t responses[1] = {
        { .anchor_addr = self_addr, .resp_rx_ts = t4 },
    };

    uwb_build_track_final(final_buf, initiator_addr, 0x02, round_seq, t1, t5, responses, 1);
    push_good_frame(final_buf, sizeof(final_buf), t6);

    ds_twr_calibration_round_t round;
    ds_twr_calibration_outcome_t outcome = ds_twr_calibration_run_round(&cal, &round);

    zassert_equal(outcome, DS_TWR_CALIBRATION_RESPONDED_RANGE,
        "expected DS_TWR_CALIBRATION_RESPONDED_RANGE, got %d", (int)outcome);
    zassert_false(round.initiator_turn, "round.initiator_turn must be false");
    zassert_equal(round.responder_status, DS_TWR_RESPONDER_ROUND_OK,
        "expected DS_TWR_RESPONDER_ROUND_OK, got %d", (int)round.responder_status);
    zassert_equal(round.initiator_addr, initiator_addr,
        "initiator_addr must be the peer/reference-tag that initiated this exchange");
    zassert_equal(round.round_seq, round_seq,
        "round_seq must be the peer's echoed round_seq, not the local dispatch counter");
    zassert_true(round.range_valid, "expected a valid range");

    const uint32_t expected_range_mm = 4692;
    int32_t diff = (int32_t)round.range_mm - (int32_t)expected_range_mm;

    if (diff < 0) {
        diff = -diff;
    }
    zassert_true(diff <= 1, "range_mm: expected ~%u mm, got %u mm", (unsigned)expected_range_mm,
        (unsigned)round.range_mm);

    zassert_equal(cal.round_counter, 1, "round_counter must advance by 1");
}

/* ---------------------------------------------------------------------------
 * 6. round_counter advances regardless of outcome; turn alternates correctly
 * --------------------------------------------------------------------------- */

ZTEST(ds_twr_calibration, test_round_counter_advances_and_turn_alternates)
{
    /* slot_idx=1, slot_count=2: round 0 -> responder (no POLL heard -> no
     * range, but round_counter still advances), round 1 -> initiator. */
    const uint16_t self_addr = 0x0003;
    ds_twr_calibration_config_t cfg = make_default_cfg(self_addr, 1, 2);
    ds_twr_calibration_t cal;

    ds_twr_calibration_init(&cal, &cfg);

    ds_twr_calibration_round_t round1;
    ds_twr_calibration_outcome_t outcome1 = ds_twr_calibration_run_round(&cal, &round1);

    zassert_equal(outcome1, DS_TWR_CALIBRATION_RESPONDED_NO_RANGE,
        "round 0 (not this anchor's turn, no POLL heard): expected "
        "DS_TWR_CALIBRATION_RESPONDED_NO_RANGE, got %d", (int)outcome1);
    zassert_equal(round1.responder_status, DS_TWR_RESPONDER_NO_POLL,
        "expected DS_TWR_RESPONDER_NO_POLL, got %d", (int)round1.responder_status);
    zassert_equal(cal.round_counter, 1, "round_counter must advance after round 0");

    ds_twr_calibration_round_t round2;
    ds_twr_calibration_outcome_t outcome2 = ds_twr_calibration_run_round(&cal, &round2);

    zassert_equal(outcome2, DS_TWR_CALIBRATION_INITIATED,
        "round 1 (this anchor's turn): expected DS_TWR_CALIBRATION_INITIATED, got %d",
        (int)outcome2);
    zassert_equal(round2.round_seq, 1, "round 1's round_seq must be 1");
    zassert_equal(cal.round_counter, 2, "round_counter must advance after round 1");
}

/* ---------------------------------------------------------------------------
 * 7. CONFIG.phase == CALIBRATION -> initiate/respond -> REPORT_DS_TWR round
 *    trip
 * --------------------------------------------------------------------------- */

ZTEST(ds_twr_calibration, test_responded_range_encodes_as_report_ds_twr)
{
    const uint16_t self_addr = 0x0002;
    const uint16_t initiator_addr = 0x0007; /* e.g. a reference tag */
    const uint8_t slot_idx = 1;
    const uint8_t slot_count = 2;

    ds_twr_calibration_config_t cfg = make_default_cfg(self_addr, slot_idx, slot_count);
    ds_twr_calibration_t cal;

    ds_twr_calibration_init(&cal, &cfg);

    const uint64_t t2 = 2000000ULL;
    const uint64_t t3 = expected_response_t3(t2, slot_idx, slot_count);
    const uint16_t round_seq = 0x0042;

    uint8_t poll_buf[UWB_TRACK_POLL_FRAME_SIZE];
    uint8_t final_buf[UWB_TRACK_FINAL_FRAME_SIZE(1)];

    uwb_build_track_poll(poll_buf, initiator_addr, 0x01, round_seq);
    push_good_frame(poll_buf, sizeof(poll_buf), t2);

    const uwb_track_final_entry_t responses[1] = {
        { .anchor_addr = self_addr, .resp_rx_ts = t3 + 200ULL },
    };

    uwb_build_track_final(final_buf, initiator_addr, 0x02, round_seq, 100ULL, t3 + 300ULL,
                           responses, 1);
    push_good_frame(final_buf, sizeof(final_buf), t3 + 400ULL);

    ds_twr_calibration_round_t round;
    ds_twr_calibration_outcome_t outcome = ds_twr_calibration_run_round(&cal, &round);

    zassert_equal(outcome, DS_TWR_CALIBRATION_RESPONDED_RANGE,
        "expected DS_TWR_CALIBRATION_RESPONDED_RANGE, got %d", (int)outcome);

    /* Encode exactly like anchor_firmware/src/main.c's send_report_ds_twr()
     * does: tag_addr = the exchange's initiator (contracts/anchor-link's
     * calibration-phase field reinterpretation), ranges[0].anchor_addr =
     * this anchor's own address. */
    anchor_link_range_entry_val_t entry = {
        .anchor_addr = self_addr,
        .range_mm = round.range_mm,
        .quality_present = false,
        .nlos_present = false,
        .valid = round.range_valid,
    };
    uint8_t payload[ANCHOR_LINK_REPORT_DS_TWR_PAYLOAD_SIZE(1)];
    size_t payload_len;
    int ret = anchor_link_codec_encode_report_ds_twr(
        payload, sizeof(payload), round.initiator_addr, (uint8_t)(round.round_seq & 0xFFU),
        &entry, 1, &payload_len);

    zassert_equal(ret, 0, "encode_report_ds_twr failed: %d", ret);
    zassert_equal(payload_len, ANCHOR_LINK_REPORT_DS_TWR_PAYLOAD_SIZE(1),
        "unexpected payload length");

    /* Decode it back and confirm the calibration-phase field mapping: this
     * is the acceptance-criterion round trip -- REPORT_DS_TWR.tag_addr is
     * the DS-TWR initiator (a reference tag here, NOT a tracked tag), and
     * ranges[0].anchor_addr is this reporting anchor's own address. */
    zassert_equal(local_read_le16(&payload[0]), initiator_addr,
        "REPORT_DS_TWR.tag_addr must be the exchange's initiator address");
    zassert_equal(payload[2], (uint8_t)(round_seq & 0xFFU), "REPORT_DS_TWR.exchange_seq");
    zassert_equal(payload[3], 1, "REPORT_DS_TWR.range_count must be 1");
    zassert_equal(local_read_le16(&payload[ANCHOR_LINK_REPORT_DS_TWR_FIXED_SIZE]), self_addr,
        "ranges[0].anchor_addr must be this reporting anchor's own address");
    zassert_equal(payload[ANCHOR_LINK_REPORT_DS_TWR_FIXED_SIZE + 15], 1,
        "ranges[0].valid must be 1 (round.range_valid was true)");
}

/* ---------------------------------------------------------------------------
 * 8. Invalid args
 * --------------------------------------------------------------------------- */

ZTEST(ds_twr_calibration, test_null_cal_rejected)
{
    ds_twr_calibration_round_t round;
    ds_twr_calibration_outcome_t outcome = ds_twr_calibration_run_round(NULL, &round);

    zassert_equal(outcome, DS_TWR_CALIBRATION_INVALID_ARGS,
        "expected DS_TWR_CALIBRATION_INVALID_ARGS, got %d", (int)outcome);
    zassert_equal(mock_rxenable_state.called, 0, "no radio access for a NULL cal");
    zassert_equal(mock_tx_queue_state.count, 0, "no radio access for a NULL cal");
}

ZTEST(ds_twr_calibration, test_zero_slot_count_rejected)
{
    ds_twr_calibration_config_t cfg = make_default_cfg(0x0001, 0, 0);
    ds_twr_calibration_t cal;

    ds_twr_calibration_init(&cal, &cfg);

    ds_twr_calibration_round_t round;
    ds_twr_calibration_outcome_t outcome = ds_twr_calibration_run_round(&cal, &round);

    zassert_equal(outcome, DS_TWR_CALIBRATION_INVALID_ARGS,
        "expected DS_TWR_CALIBRATION_INVALID_ARGS, got %d", (int)outcome);
    zassert_equal(mock_rxenable_state.called, 0, "no radio access for slot_count == 0");
    zassert_equal(mock_tx_queue_state.count, 0, "no radio access for slot_count == 0");
    zassert_equal(cal.round_counter, 0, "round_counter must not advance on invalid args");
}

ZTEST(ds_twr_calibration, test_init_null_args_does_not_crash)
{
    ds_twr_calibration_config_t cfg = make_default_cfg(0x0001, 0, 1);

    /* Neither call should crash; NULL cal/config is simply a no-op. */
    ds_twr_calibration_init(NULL, &cfg);
    ds_twr_calibration_init((ds_twr_calibration_t *)&cfg, NULL);
}
