/*! ----------------------------------------------------------------------------
 * @file    test_ds_twr_coordinator.c
 * @brief   ztest suite: DS-TWR mode coordinator schedule-beacon TX
 *          (UWB-370).
 *
 * Platform: unit_testing (native-hosted, no Zephyr kernel, no real SPI).
 * Links the real dw1000_ranging.c so dw1000_delayed_tx_time()/dw1000_tx_at()
 * (UWB-231) are exercised for real against a mocked deca_driver -- same
 * pattern as tests/twr_initiator, tests/twr_responder.
 *
 * Covers:
 *   - A non-coordinator instance is a safe no-op (no radio access).
 *   - NULL coord is rejected.
 *   - A coordinator instance with NULL now_get is rejected before any
 *     radio access.
 *   - A successful transmit: dw1000_delayed_tx_time()/dw1000_tx_at() are
 *     called with the expected arguments, the built frame is byte-exact
 *     (MAC header, frame_type, cycle_seq, master_tx_ts), starttx mode
 *     includes DWT_START_TX_DELAYED and NOT DWT_RESPONSE_EXPECTED, and
 *     cycle_seq/transmit_count advance as documented.
 *   - Two consecutive transmits advance cycle_seq/mac_seq_num/transmit_count
 *     monotonically.
 *   - A missed slot (-EIO from dw1000_tx_at()) still advances
 *     cycle_seq/mac_seq_num (matches the ported C++ original's
 *     unconditional pre-increment) but does NOT advance transmit_count.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/ztest.h>

#include "deca_device_api.h"
#include "deca_regs.h"
#include "ds_twr_coordinator.h"
#include "dw1000_ranging.h"
#include "mock_deca_driver.h"
#include "uwb_frames.h"
#include "uwb_twr_codec.h"

static void before_each(void *fixture)
{
    (void)fixture;
    mock_deca_reset();
}

ZTEST_SUITE(ds_twr_coordinator, NULL, NULL, before_each, NULL, NULL);

/* ---------------------------------------------------------------------------
 * Injected seam stub: now_get()
 * --------------------------------------------------------------------------- */

/* Fixed "now" reference -- dw1000_tx_at() is mocked, so no real hardware
 * timing constraint applies; any value inside the 40-bit range exercises the
 * dw1000_delayed_tx_time() computation deterministically. Mirrors
 * tests/twr_initiator/src/test_twr_initiator.c's stub_now_get(). */
static uint64_t stub_now_get(void)
{
    return 0x0000010000000000ULL >> 8; /* an arbitrary 40-bit-range value */
}

static uint16_t local_read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static ds_twr_coordinator_config_t make_default_cfg(void)
{
    ds_twr_coordinator_config_t cfg = {0};

    cfg.is_coordinator = true;
    cfg.src_addr = 0x0030;
    cfg.period_dtu = 1000000u;
    cfg.tx_antenna_delay_dtu = 16436u;
    cfg.now_get = stub_now_get;

    return cfg;
}

/* Marks a TXFRS-complete status so dw1000_tx_at()'s post-starttx poll loop
 * (which busy-waits for SYS_STATUS_TXFRS) returns immediately -- same
 * pre-condition tests/dw1000_ranging's TX-path tests set up. */
static void arm_tx_success(void)
{
    mock_reg_state.sys_status = SYS_STATUS_TXFRS;
}

/* ---------------------------------------------------------------------------
 * Test 1 -- a non-coordinator instance is a safe no-op
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_coordinator, test_non_coordinator_is_a_no_op)
{
    ds_twr_coordinator_config_t cfg = make_default_cfg();

    cfg.is_coordinator = false;

    ds_twr_coordinator_t coord;

    ds_twr_coordinator_init(&coord, &cfg);

    int ret = ds_twr_coordinator_transmit(&coord);

    zassert_equal(ret, 0, "non-coordinator transmit() must return 0; got %d", ret);
    zassert_equal(mock_delayedtrxtime_state.called, 0,
        "non-coordinator transmit() must not touch the radio (setdelayedtrxtime)");
    zassert_equal(mock_tx_state.writetxdata_called, 0,
        "non-coordinator transmit() must not touch the radio (writetxdata)");
    zassert_equal(ds_twr_coordinator_cycle_seq(&coord), 0,
        "non-coordinator transmit() must not advance cycle_seq");
    zassert_equal(ds_twr_coordinator_transmit_count(&coord), 0,
        "non-coordinator transmit() must not advance transmit_count");
}

/* ---------------------------------------------------------------------------
 * Test 2 -- NULL coord is rejected
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_coordinator, test_null_coord_rejected)
{
    int ret = ds_twr_coordinator_transmit(NULL);

    zassert_equal(ret, -EINVAL, "NULL coord: expected -EINVAL; got %d", ret);
}

/* ---------------------------------------------------------------------------
 * Test 3 -- a coordinator instance with NULL now_get is rejected without
 * touching the radio
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_coordinator, test_missing_now_get_rejected_without_touching_radio)
{
    ds_twr_coordinator_config_t cfg = make_default_cfg();

    cfg.now_get = NULL;

    ds_twr_coordinator_t coord;

    ds_twr_coordinator_init(&coord, &cfg);

    int ret = ds_twr_coordinator_transmit(&coord);

    zassert_equal(ret, -EINVAL, "missing now_get: expected -EINVAL; got %d", ret);
    zassert_equal(mock_delayedtrxtime_state.called, 0,
        "missing now_get must not touch the radio");
    zassert_equal(ds_twr_coordinator_cycle_seq(&coord), 0,
        "missing now_get must not advance cycle_seq");
}

/* ---------------------------------------------------------------------------
 * Test 4 -- a successful transmit builds and schedules the expected
 * UWB_FRAME_TYPE_SYNC beacon
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_coordinator, test_successful_transmit_builds_expected_beacon)
{
    ds_twr_coordinator_config_t cfg = make_default_cfg();
    ds_twr_coordinator_t coord;

    ds_twr_coordinator_init(&coord, &cfg);
    arm_tx_success();

    int ret = ds_twr_coordinator_transmit(&coord);

    zassert_equal(ret, 0, "expected success; got %d", ret);

    const uint64_t expected_tx_time =
        dw1000_delayed_tx_time(stub_now_get(), cfg.period_dtu);
    const uint64_t expected_master_tx_ts =
        (expected_tx_time + (uint64_t)cfg.tx_antenna_delay_dtu) & 0xFFFFFFFFFFULL;

    zassert_equal(mock_delayedtrxtime_state.starttime, (uint32)(expected_tx_time >> 8),
        "dwt_setdelayedtrxtime(): expected high 32 bits of the scheduled TX time "
        "(0x%08X); got 0x%08X",
        (unsigned)(expected_tx_time >> 8), (unsigned)mock_delayedtrxtime_state.starttime);

    zassert_equal(mock_tx_state.writetxdata_len,
        (uint16)(UWB_SYNC_FRAME_SIZE + 2u),
        "writetxdata length must be PSDU size + 2-byte CRC");
    zassert_equal(mock_tx_state.writetxfctrl_ranging, 1,
        "writetxfctrl() ranging bit must be set -- this is a ranging-adjacent frame");

    zassert_true((mock_starttx_state.mode & (uint8_t)DWT_START_TX_DELAYED) != 0,
        "starttx mode must include DWT_START_TX_DELAYED");
    zassert_true((mock_starttx_state.mode & (uint8_t)DWT_RESPONSE_EXPECTED) == 0,
        "starttx mode must NOT set DWT_RESPONSE_EXPECTED -- no reply is expected "
        "to a schedule beacon");

    const uwb_sync_frame_t *frame = (const uwb_sync_frame_t *)mock_tx_state.writetxdata_buf;

    zassert_equal(frame->hdr.mac.frame_ctrl[0], UWB_FRAME_CTRL_LOW, "frame_ctrl low byte");
    zassert_equal(frame->hdr.mac.frame_ctrl[1], UWB_FRAME_CTRL_HIGH, "frame_ctrl high byte");
    zassert_equal(frame->hdr.mac.seq_num, 0, "first beacon's MAC seq_num must start at 0");
    zassert_equal(local_read_le16(frame->hdr.mac.pan_id), UWB_PAN_ID, "pan_id");
    zassert_equal(local_read_le16(frame->hdr.mac.dest_addr), UWB_ADDR_BROADCAST,
        "dest_addr must be broadcast");
    zassert_equal(local_read_le16(frame->hdr.mac.src_addr), cfg.src_addr,
        "src_addr must be this anchor's configured short address");
    zassert_equal(frame->hdr.frame_type, (uint8_t)UWB_FRAME_TYPE_SYNC,
        "frame_type must be UWB_FRAME_TYPE_SYNC -- reused, not a new frame type");
    zassert_equal(local_read_le16(frame->payload.cycle_seq), 1,
        "first beacon's cycle_seq must be 1 (pre-incremented from 0)");
    zassert_equal(uwb_ts_read40(frame->payload.master_tx_ts), expected_master_tx_ts,
        "master_tx_ts must equal the scheduled TX time plus the configured antenna delay");

    zassert_equal(ds_twr_coordinator_cycle_seq(&coord), 1, "cycle_seq accessor");
    zassert_equal(ds_twr_coordinator_transmit_count(&coord), 1, "transmit_count accessor");
}

/* ---------------------------------------------------------------------------
 * Test 5 -- two consecutive transmits advance cycle_seq / mac_seq_num /
 * transmit_count monotonically
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_coordinator, test_two_transmits_advance_counters_monotonically)
{
    ds_twr_coordinator_config_t cfg = make_default_cfg();
    ds_twr_coordinator_t coord;

    ds_twr_coordinator_init(&coord, &cfg);

    arm_tx_success();
    zassert_equal(ds_twr_coordinator_transmit(&coord), 0, "first transmit must succeed");
    zassert_equal(ds_twr_coordinator_cycle_seq(&coord), 1, "cycle_seq after first transmit");
    zassert_equal(ds_twr_coordinator_transmit_count(&coord), 1,
        "transmit_count after first transmit");

    const uwb_sync_frame_t *first_frame =
        (const uwb_sync_frame_t *)mock_tx_state.writetxdata_buf;
    zassert_equal(first_frame->hdr.mac.seq_num, 0, "first beacon's MAC seq_num");

    arm_tx_success();
    zassert_equal(ds_twr_coordinator_transmit(&coord), 0, "second transmit must succeed");
    zassert_equal(ds_twr_coordinator_cycle_seq(&coord), 2, "cycle_seq after second transmit");
    zassert_equal(ds_twr_coordinator_transmit_count(&coord), 2,
        "transmit_count after second transmit");

    const uwb_sync_frame_t *second_frame =
        (const uwb_sync_frame_t *)mock_tx_state.writetxdata_buf;
    zassert_equal(second_frame->hdr.mac.seq_num, 1, "second beacon's MAC seq_num");
    zassert_equal(local_read_le16(second_frame->payload.cycle_seq), 2,
        "second beacon's cycle_seq");
}

/* ---------------------------------------------------------------------------
 * Test 6 -- a missed slot (-EIO) still advances cycle_seq/mac_seq_num but
 * NOT transmit_count
 * --------------------------------------------------------------------------- */
ZTEST(ds_twr_coordinator, test_missed_slot_advances_cycle_seq_but_not_transmit_count)
{
    ds_twr_coordinator_config_t cfg = make_default_cfg();
    ds_twr_coordinator_t coord;

    ds_twr_coordinator_init(&coord, &cfg);

    mock_starttx_state.return_value = DWT_ERROR;

    int ret = ds_twr_coordinator_transmit(&coord);

    zassert_equal(ret, -EIO, "a missed slot must return -EIO; got %d", ret);
    zassert_equal(ds_twr_coordinator_cycle_seq(&coord), 1,
        "cycle_seq must still advance even on a missed slot (matches the ported "
        "C++ original's unconditional pre-increment)");
    zassert_equal(ds_twr_coordinator_transmit_count(&coord), 0,
        "transmit_count must NOT advance on a missed slot");
}
