/*! ----------------------------------------------------------------------------
 * @file    anchor_link_uart.h
 * @brief   Zephyr UART transport for the anchor-link protocol (UWB-368, ADR-049).
 *
 * Carries contracts/anchor-link framed protocol bytes over the nRF52832's
 * UART0 peripheral, which the DWM1001-DEV/nrf52dk_nrf52832 board's onboard
 * SEGGER debug-probe bridges to a genuine CDC-ACM enumeration on the Pi
 * (/dev/ttyACM*) -- see this app's prj.conf and README.md for why this is
 * the real anchor-link carrier on this SoC (no native USB device stack).
 *
 * This module is Zephyr-hardware-only (interrupt-driven UART RX/TX) and is
 * NOT unit-tested -- same split this repo already uses elsewhere (e.g.
 * battery_zephyr.c / ble_adv_policy_zephyr.c): the pure, host-testable
 * codec lives in anchor_link_codec.{h,c} (tests/anchor_link_codec/); this
 * module only moves bytes between the UART FIFO and a small resync-capable
 * receive buffer, then hands complete frames to anchor_link_codec_decode_frame().
 *
 * @attention
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2024 Fundamentals UWB project contributors.
 */

#ifndef ANCHOR_LINK_UART_H_
#define ANCHOR_LINK_UART_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>

#include "anchor_link_codec.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialise the anchor-link UART transport.
 *
 * Registers the interrupt-driven RX callback and enables RX interrupts on
 * @p uart_dev. Must be called once, from thread context, before
 * anchor_link_uart_recv_frame() or anchor_link_uart_send_frame().
 *
 * @param uart_dev  The UART device carrying the anchor-link byte stream
 *                  (UART0 on this board -- see boards/nrf52dk_nrf52832.overlay
 *                  and prj.conf's header comment for why this is UART0, not
 *                  a USB CDC-ACM device node).
 * @return  0 on success.
 * @return  -EINVAL  @p uart_dev is NULL or not ready.
 */
int anchor_link_uart_init(const struct device *uart_dev);

/**
 * @brief Pop one complete, CRC-valid anchor-link frame if one is buffered.
 *
 * Non-blocking: returns immediately whether or not a frame is available.
 * Scans the internal receive buffer for the frame magic, discarding any
 * leading garbage bytes (resynchronisation, per contracts/anchor-link's
 * "receiver that loses frame alignment" convention), then attempts
 * anchor_link_codec_decode_frame(). On success the frame's payload is
 * copied into @p payload_buf (since the internal receive buffer is about to
 * be compacted / overwritten by further RX) and @p hdr_out is filled in
 * with @p hdr_out->payload pointing at @p payload_buf.
 *
 * Call this repeatedly from the main loop (it only pops at most one frame
 * per call) until it returns 0, to drain multiple back-to-back frames.
 *
 * @param payload_buf      Destination for the decoded frame's payload bytes.
 * @param payload_cap        Capacity of @p payload_buf; must be >=
 *                          ANCHOR_LINK_MAX_PAYLOAD_SIZE to guarantee no
 *                          frame is ever rejected purely for lack of room.
 * @param[out] hdr_out        Filled in on success.
 * @return  1   A frame was popped and decoded successfully.
 * @return  0   No complete frame is buffered yet (wait and call again).
 * @return  -EINVAL   @p payload_buf or @p hdr_out is NULL.
 * @return  -ENOSPC   @p payload_cap is too small for the decoded frame's
 *                    payload. The frame is still CONSUMED from the internal
 *                    receive buffer before returning (it is a valid, fully
 *                    decoded frame -- just undeliverable to this caller) --
 *                    the next call proceeds to whatever follows on the
 *                    stream rather than re-rejecting the same frame forever.
 */
int anchor_link_uart_recv_frame(uint8_t *payload_buf, size_t payload_cap,
                                 anchor_link_decoded_frame_t *hdr_out);

/**
 * @brief Transmit a complete, already-framed anchor-link buffer.
 *
 * Blocking (uart_poll_out() per byte) -- acceptable given anchor-link's
 * heartbeat-scale cadence (ANCHOR_LINK_HEARTBEAT_INTERVAL_MS, default 1 s)
 * and small max frame size (ANCHOR_LINK_MAX_FRAME_SIZE, 80 bytes); revisit
 * with the interrupt-driven TX FIFO API if a future ticket needs
 * report-rate (tens of Hz) throughput on this path.
 *
 * @param frame  A complete frame, e.g. from anchor_link_codec_encode_frame().
 * @param len     Frame length in bytes.
 * @return  0 on success.
 * @return  -EINVAL  @p frame is NULL, or the transport was never initialised.
 */
int anchor_link_uart_send_frame(const uint8_t *frame, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* ANCHOR_LINK_UART_H_ */
