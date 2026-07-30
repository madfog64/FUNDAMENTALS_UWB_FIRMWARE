/*! ----------------------------------------------------------------------------
 * @file    anchor_link_uart.c
 * @brief   Zephyr UART transport for the anchor-link protocol (UWB-368, ADR-049).
 *
 * See anchor_link_uart.h for the API contract and rationale. Interrupt-driven
 * RX accumulates bytes into a small fixed-size buffer; anchor_link_uart_recv_frame()
 * (called from the main loop, thread context) scans it for the frame magic,
 * resynchronising past any leading garbage, and hands a complete frame to
 * anchor_link_codec_decode_frame().
 *
 * Concurrency: the RX ISR and anchor_link_uart_recv_frame() share rx_buf/
 * rx_len. Both access it only inside an irq_lock()/irq_unlock() critical
 * section -- raw interrupt masking (not a k_mutex) because the RX callback
 * may run in true interrupt context on this driver, where a mutex that can
 * block is not safe to take. The critical section in
 * anchor_link_uart_recv_frame() briefly blocks new UART RX (a few hundred
 * bytes' worth of scan+decode work, low-microsecond scale at this frame
 * size, ANCHOR_LINK_MAX_FRAME_SIZE = 80 bytes) -- acceptable for this link's
 * heartbeat-scale cadence; revisit with a lock-free ring buffer if a future
 * ticket needs report-rate throughput on this path.
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#include "anchor_link_uart.h"

#include <errno.h>
#include <string.h>

#include <zephyr/drivers/uart.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>

#include "anchor_link.h"

LOG_MODULE_REGISTER(anchor_link_uart, LOG_LEVEL_INF);

/* Room for more than one max-size frame, so a burst of small frames (e.g.
 * a CONFIG frame quickly followed by nothing else) never forces the
 * ISR's drop-oldest-half fallback under normal operation. */
#define ANCHOR_LINK_UART_RX_BUF_SIZE (ANCHOR_LINK_MAX_FRAME_SIZE * 2)

static const struct device *s_uart_dev;
static uint8_t rx_buf[ANCHOR_LINK_UART_RX_BUF_SIZE];
static size_t rx_len;

/* Runs in the UART driver's RX-ready callback context (may be true
 * interrupt context on this driver) -- keep this fast and allocation-free. */
static void anchor_link_uart_isr(const struct device *dev, void *user_data)
{
    ARG_UNUSED(user_data);

    if (!uart_irq_update(dev)) {
        return;
    }
    if (!uart_irq_rx_ready(dev)) {
        return;
    }

    uint8_t tmp[32];
    int n;

    while ((n = uart_fifo_read(dev, tmp, sizeof(tmp))) > 0) {
        for (int i = 0; i < n; i++) {
            if (rx_len >= ANCHOR_LINK_UART_RX_BUF_SIZE) {
                /* Buffer full -- a stuck/garbage stream must not stall
                 * forever. Drop the oldest half rather than the newest
                 * byte, so a resync (anchor_link_uart_recv_frame()) has the
                 * best chance of finding a real frame boundary in what's
                 * left. */
                size_t drop = ANCHOR_LINK_UART_RX_BUF_SIZE / 2;

                memmove(rx_buf, &rx_buf[drop], ANCHOR_LINK_UART_RX_BUF_SIZE - drop);
                rx_len = ANCHOR_LINK_UART_RX_BUF_SIZE - drop;
            }
            rx_buf[rx_len] = tmp[i];
            rx_len++;
        }
    }
}

int anchor_link_uart_init(const struct device *uart_dev)
{
    if (uart_dev == NULL || !device_is_ready(uart_dev)) {
        return -EINVAL;
    }

    s_uart_dev = uart_dev;
    rx_len = 0;

    uart_irq_callback_user_data_set(uart_dev, anchor_link_uart_isr, NULL);
    uart_irq_rx_enable(uart_dev);

    LOG_INF("anchor-link UART transport up on %s", uart_dev->name);
    return 0;
}

int anchor_link_uart_recv_frame(uint8_t *payload_buf, size_t payload_cap,
                                 anchor_link_decoded_frame_t *hdr_out)
{
    if (payload_buf == NULL || hdr_out == NULL) {
        return -EINVAL;
    }

    unsigned int key = irq_lock();

    /* Resynchronise: find the frame magic, discarding any leading bytes
     * before it (contracts/anchor-link/README.md's resync convention). */
    size_t scan = 0;

    while (scan + ANCHOR_LINK_HDR_SIZE <= rx_len) {
        if (rx_buf[scan] == ANCHOR_LINK_MAGIC_0 && rx_buf[scan + 1] == ANCHOR_LINK_MAGIC_1 &&
            rx_buf[scan + 2] == ANCHOR_LINK_MAGIC_2 && rx_buf[scan + 3] == ANCHOR_LINK_MAGIC_3) {
            break;
        }
        scan++;
    }
    if (scan > 0) {
        memmove(rx_buf, &rx_buf[scan], rx_len - scan);
        rx_len -= scan;
    }

    if (rx_len < ANCHOR_LINK_HDR_SIZE) {
        irq_unlock(key);
        return 0; /* not enough header bytes yet */
    }

    anchor_link_decoded_frame_t decoded;
    int ret = anchor_link_codec_decode_frame(rx_buf, rx_len, &decoded);

    if (ret == -EMSGSIZE) {
        /* Header (and possibly the oversized-claim guard) parsed, but the
         * full frame isn't buffered yet -- wait for more bytes. The ISR's
         * drop-oldest-half fallback above prevents this from stalling
         * forever on a stuck stream. */
        irq_unlock(key);
        return 0;
    }
    if (ret != 0) {
        /* Bad major version or CRC failure at a position that looked like a
         * frame start (a real magic match, but not a valid frame) -- per
         * contracts/anchor-link/README.md, this also means "not actually a
         * frame start here": drop the false-start magic byte and let the
         * next call rescan from the next byte. */
        LOG_WRN("anchor-link: dropping false frame start (decode ret=%d)", ret);
        memmove(rx_buf, &rx_buf[1], rx_len - 1);
        rx_len -= 1;
        irq_unlock(key);
        return 0;
    }

    size_t frame_len = (size_t)ANCHOR_LINK_HDR_SIZE + decoded.payload_len + ANCHOR_LINK_CRC_SIZE;

    if (decoded.payload_len > payload_cap) {
        /* The frame itself is valid -- envelope, declared length, and CRC16
         * were already verified by anchor_link_codec_decode_frame() above --
         * it is simply too large for this caller's buffer. It MUST still be
         * consumed from rx_buf here: leaving it in place would make every
         * subsequent call re-decode and re-reject the exact same frame
         * forever, wedging the stream for a future smaller-buffer caller (no
         * later, bigger frame could ever be reached). Drop it and let the
         * caller pick up the next frame on its next call. */
        memmove(rx_buf, &rx_buf[frame_len], rx_len - frame_len);
        rx_len -= frame_len;
        irq_unlock(key);
        return -ENOSPC;
    }

    memcpy(payload_buf, decoded.payload, decoded.payload_len);
    hdr_out->msg_type = decoded.msg_type;
    hdr_out->version_major = decoded.version_major;
    hdr_out->version_minor = decoded.version_minor;
    hdr_out->payload_len = decoded.payload_len;
    hdr_out->payload = payload_buf;

    memmove(rx_buf, &rx_buf[frame_len], rx_len - frame_len);
    rx_len -= frame_len;

    irq_unlock(key);
    return 1;
}

int anchor_link_uart_send_frame(const uint8_t *frame, size_t len)
{
    if (frame == NULL || s_uart_dev == NULL) {
        return -EINVAL;
    }

    for (size_t i = 0; i < len; i++) {
        uart_poll_out(s_uart_dev, frame[i]);
    }
    return 0;
}
