/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * @file fake_kline_phy.h
 * @brief The K-line wire and an ECU on it, under the real kline.c.
 *
 * kline.c runs unchanged. What it touches on the wire (its UART, the TX, RX
 * and L-line pins) is replaced here, and an ECU model answers on it. Timing is
 * virtual: bytes and edges arrive at the times the model schedules them, on the
 * fake clock (fake_clock_at).
 *
 * The ECU is an assumption, not a vehicle. It is written from ISO 9141-2 as the
 * driver reads it: it answers a 5 baud address word with its own address, sends
 * the sync byte and its key bytes, and then, only once the tester's inverted
 * key byte arrives, its inverted address. Every value here is the model's.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** Clear the wire and the ECU. Call after fake_clock_reset(). */
void fake_kline_phy_reset(void);

/** The ECU's address, and its key bytes. ISO 9141-2 uses 0x08 0x08. */
void fake_kline_phy_set_ecu(uint8_t address, uint8_t kb1, uint8_t kb2);

/**
 * Whether the ECU answers only after the tester's inverted key byte (ISO 9141-2
 * behaviour, the default). Off models an ECU that does not wait for it.
 */
void fake_kline_phy_require_inverse_kb2(bool require);

/**
 * A request the ECU answers with @p rsp after P2. Both exclude the checksum,
 * which the model appends and checks. Requests are KWP 14230 frames: the format
 * byte gives the data length.
 */
void fake_kline_phy_add_exchange(const uint8_t *req, size_t req_len,
                                 const uint8_t *rsp, size_t rsp_len);

/** The address the ECU decoded from the last 5 baud pattern, or -1. */
int fake_kline_phy_decoded_address(void);

/** Complete frames the ECU has received, checksum included. */
int fake_kline_phy_frames_received(void);
const uint8_t *fake_kline_phy_frame(int index, size_t *len);
