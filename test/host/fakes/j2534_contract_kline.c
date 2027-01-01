/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The J2534 contract with the real K-line driver on the emulated wire
 * (fake_kline_phy.c). The core, vif and the contract functions are the ones
 * j2534_contract_firmware.c provides; this file adds the wire's reset and the
 * ECU hooks the TCP tests drive. Times are virtual, as in the emulation suite.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "fake_kline_phy.h"

/* Declared here rather than through driver_rtos.h, which needs the driver
 * stubs' headers and this file is built with the contract's. */
void contract_wire_reset(void) { fake_kline_phy_reset(); }

void contract_kline_set_ecu(uint8_t address, uint8_t kb1, uint8_t kb2) {
    fake_kline_phy_set_ecu(address, kb1, kb2);
}

void contract_kline_add_exchange(const uint8_t *req, size_t req_len,
                                 const uint8_t *rsp, size_t rsp_len) {
    fake_kline_phy_add_exchange(req, req_len, rsp, rsp_len);
}

/* The address the ECU decoded from the last 5 baud word, or -1. */
int contract_kline_decoded_address(void) {
    return fake_kline_phy_decoded_address();
}

int contract_kline_frames_received(void) {
    return fake_kline_phy_frames_received();
}

/* Complete frame @p index the ECU received, checksum included. Its length, or
 * -1. */
int contract_kline_frame(unsigned index, uint8_t *data, size_t cap) {
    size_t len;
    const uint8_t *frame = fake_kline_phy_frame((int)index, &len);

    if (!frame || cap < len)
        return -1;
    memcpy(data, frame, len);
    return (int)len;
}
