/*! ----------------------------------------------------------------------------
 * @file    ds_twr_coordinator.c
 * @brief   DS-TWR mode coordinator: schedule-beacon TX (UWB-370). See
 *          ds_twr_coordinator.h for the full API doc, the port-vs-rewrite
 *          rationale, and the wire-field semantics.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include <errno.h>
#include <stddef.h>
#include <string.h>

#include "ds_twr_coordinator.h"
#include "dw1000_ranging.h"
#include "uwb_frames.h"
#include "uwb_twr_codec.h"

/* dw1000_tx_at()'s 'len' parameter follows deca_driver convention: the
 * TOTAL frame length INCLUDING the 2-byte CRC the DW1000 hardware appends
 * automatically on TX (the buffer itself must NOT contain the CRC bytes) --
 * see dw1000_ranging.h's dw1000_tx_at() doc comment. Same convention as
 * twr_initiator.c's TWR_INITIATOR_CRC_LEN. */
#define DS_TWR_COORDINATOR_CRC_LEN 2u

/* No reply is expected to a schedule beacon in ds_twr mode. */
#define DS_TWR_COORDINATOR_TX_EXPECT_RESPONSE false

/* DW1000 system time counter is 40 bits wide -- same mask dw1000_ranging.c
 * applies internally; duplicated here (rather than exposed from that file)
 * because this is the only place in this module that needs it, to compute
 * master_tx_ts BEFORE calling dw1000_tx_at() (the payload must already be
 * finalised when dw1000_tx_at() is called -- see dw1000_ranging.h's "the
 * physical antenna departure time is the programmed (truncated) time PLUS
 * the TX antenna delay" note). */
#define DS_TWR_COORDINATOR_TS_MASK_40BIT ((uint64_t)0xFFFFFFFFFFULL)

static void write_le16(uint8_t out[2], uint16_t v)
{
    out[0] = (uint8_t)(v & 0xFFU);
    out[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void fill_mac_hdr(uwb_mac_hdr_t *mac, uint16_t dest_addr, uint16_t src_addr,
                          uint8_t seq)
{
    mac->frame_ctrl[0] = UWB_FRAME_CTRL_LOW;
    mac->frame_ctrl[1] = UWB_FRAME_CTRL_HIGH;
    mac->seq_num = seq;
    write_le16(mac->pan_id, UWB_PAN_ID);
    write_le16(mac->dest_addr, dest_addr);
    write_le16(mac->src_addr, src_addr);
}

void ds_twr_coordinator_init(ds_twr_coordinator_t *coord,
                              const ds_twr_coordinator_config_t *config)
{
    if (coord == NULL || config == NULL) {
        return;
    }

    coord->config = *config;
    coord->cycle_seq = 0;
    coord->mac_seq_num = 0;
    coord->transmit_count = 0;
}

int ds_twr_coordinator_transmit(ds_twr_coordinator_t *coord)
{
    uint64_t now_ts;
    uint64_t tx_time_dtu;
    uint64_t master_tx_ts;
    uwb_sync_frame_t frame;
    int ret;

    if (coord == NULL) {
        return -EINVAL;
    }

    if (!coord->config.is_coordinator) {
        /* Mirrors SyncTransmitter/DsTwrCoordinator's no-op behaviour for a
         * non-coordinator instance: touches nothing on the radio. */
        return 0;
    }

    if (coord->config.now_get == NULL) {
        return -EINVAL;
    }

    /* Schedule coord->config.period_dtu (device time units) ahead of "now"
     * so dw1000_tx_at()'s delayed TX has time to actually fire -- a delayed
     * TX whose time has already passed by the time dwt_starttx() runs
     * fails (see dw1000_ranging.h's dw1000_tx_at() doc). */
    now_ts = coord->config.now_get();
    tx_time_dtu = dw1000_delayed_tx_time(now_ts, coord->config.period_dtu);

    /* The physical antenna departure time is the programmed (truncated)
     * tx_time_dtu PLUS the configured TX antenna delay -- the same offset
     * dw1000_read_tx_timestamp() would report after the fact. This must be
     * computed here, before dw1000_tx_at() fires the frame, because the
     * value has to already be embedded in the payload before that point
     * (see dw1000_ranging.h's dw1000_tx_at() timing/antenna-delay note). */
    master_tx_ts = (tx_time_dtu + (uint64_t)coord->config.tx_antenna_delay_dtu) &
                   DS_TWR_COORDINATOR_TS_MASK_40BIT;

    /* Advance the per-cycle counter and MAC sequence number unconditionally
     * before attempting TX -- matches the ported C++ original
     * (SyncTransmitter::transmit()), which increments cycle_seq_ before
     * building the frame regardless of the eventual TX outcome. Both wrap
     * naturally (uint16_t 0xFFFF->0x0000, uint8_t 0xFF->0x00). */
    coord->cycle_seq++;

    memset(&frame, 0, sizeof(frame));
    fill_mac_hdr(&frame.hdr.mac, UWB_ADDR_BROADCAST, coord->config.src_addr,
                 coord->mac_seq_num++);
    frame.hdr.frame_type = UWB_FRAME_TYPE_SYNC;
    write_le16(frame.payload.cycle_seq, coord->cycle_seq);
    uwb_ts_write40(frame.payload.master_tx_ts, master_tx_ts);

    ret = dw1000_tx_at((const uint8_t *)&frame,
                        (uint16_t)(UWB_SYNC_FRAME_SIZE + DS_TWR_COORDINATOR_CRC_LEN),
                        tx_time_dtu, DS_TWR_COORDINATOR_TX_EXPECT_RESPONSE);
    if (ret != 0) {
        /* A missed slot (-EIO) or a rejected frame (-EINVAL, should not
         * happen given the fixed-size buffer above) -- transmit_count is
         * deliberately NOT incremented (unlike the C++ original's
         * fireDelayedTx(), whose return value is ignored; see
         * ds_twr_coordinator.h's transmit_count doc comment for why this
         * port keeps the counter meaning its own name: "actually sent"). */
        return ret;
    }

    coord->transmit_count++;

    return 0;
}
