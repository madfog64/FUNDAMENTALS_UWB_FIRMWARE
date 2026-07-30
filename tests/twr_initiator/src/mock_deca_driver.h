/*! ----------------------------------------------------------------------------
 * @file    mock_deca_driver.h
 * @brief   Mock state for the deca_driver API functions called by
 *          dw1000_ranging.c (UWB-231) and exercised transitively by
 *          twr_initiator.c (UWB-357 unit tests).
 *
 * Adapted from tests/twr_responder/src/mock_deca_driver.{c,h} (same RX-queue
 * approach, since twr_initiator_run_round() can call dw1000_rx() up to
 * cfg->expected_anchor_count times while collecting TRACK_RESPONSEs) with one
 * addition: a TX *queue* (mock_tx_queue_state), because a single
 * twr_initiator_run_round() call transmits TWO frames (TRACK_POLL then
 * TRACK_FINAL) via two separate dw1000_tx_at() calls, and tests need to
 * inspect each one's contents independently -- unlike twr_responder.c, which
 * transmits at most one frame (RESPONSE) per attempt.
 *
 * Reset by mock_deca_reset() before each test. Tests push the RX events they
 * want dw1000_rx() to observe (in call order) via mock_rx_queue_push() and/or
 * configure TX-side return values (mock_starttx_state.fail_at_call), then
 * assert on the captured TX queue entries / call arguments.
 *
 * Note: dw1000_ranging.c's dw1000_rx() and dw1000_tx_at() both poll the same
 * hardware register (SYS_STATUS_ID) for different bits (RXFCG/timeout/error
 * vs TXFRS). The mock therefore models a single "live" SYS_STATUS value
 * internally (loaded from the active RX event on dwt_rxenable(), OR'd with
 * TXFRS by a successful dwt_starttx(), and write-1-to-clear on
 * dwt_write32bitoffsetreg()) -- see mock_deca_driver.c.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#ifndef MOCK_DECA_DRIVER_H_
#define MOCK_DECA_DRIVER_H_

#include "deca_device_api.h"

/** Size of the scratch buffers used to capture RX/TX payload bytes. */
#define MOCK_MAX_FRAME_LEN  128

/** Max number of RX events a single test can program -- one per response
 *  sub-slot attempt, plus a little margin for tests that call
 *  twr_initiator_run_round() more than once in a row. */
#define MOCK_RX_QUEUE_DEPTH  20

/** Max number of TX calls (dw1000_tx_at() invocations) a single
 *  twr_initiator_run_round() call can make: exactly two (TRACK_POLL,
 *  TRACK_FINAL) per round, with margin for repeated-call tests. */
#define MOCK_TX_QUEUE_DEPTH  4

/**
 * One programmed dw1000_rx() outcome: what SYS_STATUS / RX_FINFO /
 * dwt_readrxdata() / dwt_readrxtimestamp() should report for one call to
 * dw1000_rx().
 */
struct mock_rx_event {
    uint32 sys_status;                    /**< e.g. SYS_STATUS_RXFCG / *_RXRFTO / *_RXFCE. */
    uint32 rx_finfo;                       /**< Reported frame length (RX_FINFO_RXFLEN_MASK bits). */
    uint8  payload[MOCK_MAX_FRAME_LEN];    /**< Frame bytes dwt_readrxdata() copies out. */
    uint16 payload_len;                    /**< Valid bytes in payload[] (informational). */
    uint8  rx_ts_bytes[5];                 /**< 40-bit RX timestamp, little-endian. */
};

/**
 * Queue of programmed RX events, served strictly in order: each dwt_rxenable()
 * call (exactly one per dw1000_rx() call) advances to the next queued event.
 * If dw1000_rx() is called more times than were programmed, unprogrammed
 * calls report a frame-wait timeout (SYS_STATUS_RXRFTO) -- see
 * mock_deca_reset()/dwt_rxenable() in mock_deca_driver.c.
 */
struct mock_rx_queue_state {
    struct mock_rx_event events[MOCK_RX_QUEUE_DEPTH];
    int count;        /**< Number of events pushed via mock_rx_queue_push(). */
    int next_index;   /**< Index of the next event dwt_rxenable() will serve. */
};

/** State captured from mock dwt_setrxtimeout() call. .called counts every
 *  invocation; .time holds the most recent 'time' argument. */
struct mock_rxtimeout_state {
    int    called;
    uint16 time;
};

/**
 * State captured from mock dwt_rxenable() calls, and its configurable return
 * value. .called counts every invocation -- also used as the RX-queue
 * advance trigger (see mock_rx_queue_state).
 */
struct mock_rxenable_state {
    int called;
    int mode;           /**< Most recent 'mode' argument passed. */
    int return_value;   /**< Value dwt_rxenable() should return (default DWT_SUCCESS). */
};

/** Call counter for mock dwt_forcetrxoff(). */
struct mock_forcetrxoff_state {
    int called;
};

/**
 * Captured register-write state (SYS_STATUS / TXFRS clears etc.) -- write
 * side only. Read side (SYS_STATUS_ID / RX_FINFO_ID) is served from the
 * active mock_rx_event during dw1000_rx()'s polling loop instead; see
 * mock_deca_driver.c.
 */
struct mock_reg_state {
    uint32 last_write_reg;
    uint32 last_write_val;
    int    write_count;
};

/** Captured dwt_readrxdata() call arguments (payload bytes themselves come
 *  from the active mock_rx_event, not stored here). */
struct mock_readrxdata_state {
    int    called;
    uint16 length;
    uint16 offset;
};

/** Captured dwt_readrxtimestamp() / dwt_readtxtimestamp() call counts. */
struct mock_timestamp_state {
    uint8 tx_ts_bytes[5];
    int   rx_called;
    int   tx_called;
};

/**
 * One captured TX call (one dw1000_tx_at() invocation, i.e. one
 * dwt_setdelayedtrxtime() + dwt_writetxdata() + dwt_writetxfctrl() +
 * dwt_starttx() sequence). Populated in call order by
 * mock_tx_queue_state.calls[].
 */
struct mock_tx_call {
    uint32 delayed_starttime;              /**< dwt_setdelayedtrxtime() argument. */
    uint16 writetxdata_len;                 /**< dwt_writetxdata() txFrameLength. */
    uint8  writetxdata_buf[MOCK_MAX_FRAME_LEN]; /**< dwt_writetxdata() txFrameBytes copy. */
    uint16 writetxfctrl_len;                /**< dwt_writetxfctrl() txFrameLength. */
    int    writetxfctrl_ranging;            /**< dwt_writetxfctrl() ranging argument. */
    uint8  starttx_mode;                    /**< dwt_starttx() mode argument. */
};

/**
 * Queue of captured TX calls, one entry per completed dw1000_tx_at()
 * invocation (i.e. one entry per dwt_starttx() call, success or failure).
 */
struct mock_tx_queue_state {
    struct mock_tx_call calls[MOCK_TX_QUEUE_DEPTH];
    int count;
};

/**
 * State captured from mock dwt_writetxdata() calls, and its configurable
 * return value (shared across every TX call in a test -- twr_initiator.c
 * treats any writetxdata failure as an unconditional abort, so no per-call
 * override is needed).
 */
struct mock_tx_state {
    int writetxdata_called;
    int writetxdata_return_value;
    int writetxfctrl_called;
};

/**
 * State captured from mock dwt_starttx() calls, and a configurable
 * "fail at this call number" override so tests can make e.g. only the
 * SECOND dw1000_tx_at() call (TRACK_FINAL) fail while the first (TRACK_POLL)
 * succeeds.
 */
struct mock_starttx_state {
    int    called;
    int    fail_at_call;   /**< 0 = never fail; N = the Nth call (1-based)
                                 returns DWT_ERROR; every other call
                                 succeeds. */
};

extern struct mock_rx_queue_state        mock_rx_queue_state;
extern struct mock_rxtimeout_state       mock_rxtimeout_state;
extern struct mock_rxenable_state        mock_rxenable_state;
extern struct mock_forcetrxoff_state     mock_forcetrxoff_state;
extern struct mock_reg_state             mock_reg_state;
extern struct mock_readrxdata_state      mock_readrxdata_state;
extern struct mock_timestamp_state       mock_timestamp_state;
extern struct mock_tx_queue_state        mock_tx_queue_state;
extern struct mock_tx_state              mock_tx_state;
extern struct mock_starttx_state         mock_starttx_state;

/** Reset all captured/configurable state to defaults (all-success, all-zero,
 *  empty RX/TX queues). */
void mock_deca_reset(void);

/**
 * @brief Program the outcome of the next (not-yet-served) dw1000_rx() call.
 *
 * Push events in the order the code under test is expected to call
 * dw1000_rx() -- one per response sub-slot attempt.
 *
 * @param sys_status    SYS_STATUS bits dw1000_rx()'s polling loop should see
 *                       (e.g. SYS_STATUS_RXFCG for a good frame,
 *                       SYS_STATUS_RXRFTO for a timeout, SYS_STATUS_RXFCE for
 *                       an RX/FCS error).
 * @param rx_finfo       Value RX_FINFO should report (frame length in the
 *                       RX_FINFO_RXFLEN_MASK bits). Ignored for
 *                       timeout/error events.
 * @param payload        Frame bytes dwt_readrxdata() should copy out (may be
 *                       NULL for timeout/error events).
 * @param payload_len    Number of valid bytes in @p payload (also informs
 *                       the copy length; capped to MOCK_MAX_FRAME_LEN).
 * @param rx_ts_bytes    5-byte little-endian RX timestamp dwt_readrxtimestamp()
 *                       should report (may be NULL -- treated as all-zero).
 */
void mock_rx_queue_push(uint32 sys_status, uint32 rx_finfo,
                         const uint8 *payload, uint16 payload_len,
                         const uint8 rx_ts_bytes[5]);

#endif /* MOCK_DECA_DRIVER_H_ */
