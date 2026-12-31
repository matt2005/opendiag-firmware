/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * @file test_kline_emulation.c
 * @brief kline.c through its bus table, against an emulated ISO 9141-2 ECU.
 *
 * The driver is the real kline.c. The wire (UART and pins) and the ECU are the
 * model in fake_kline_phy.c, in virtual time. A pass says the driver's sequence
 * agrees with that model. It is host evidence, not bench or vehicle evidence.
 */

#include <string.h>

#include "bus.h"
#include "driver_rtos.h"
#include "fake_clock.h"
#include "fake_kline_phy.h"
#include "kline_codec.h"
#include "td_test.h"

extern const bus_ops_t kline_bus_ops;

/* A KWP 14230 TesterPresent to ECU 0x33 and its positive reply, without the
 * checksum. Format byte 0x82: two data bytes. */
static const uint8_t tester_present[] = {0x82, 0x33, 0xF1, 0x3E, 0x00};
static const uint8_t tester_present_ok[] = {0x82, 0xF1, 0x33, 0x7E, 0x00};

void td_setup(void) {
    fake_clock_reset();
    fake_kline_phy_reset();
    /* driver_rtos_reset() is not called: kline.c keeps its API and data locks
     * for the life of the process, as the chip does, so they must outlive a
     * case. The worker runs to its next wait when a caller blocks on it, the
     * way a command handed to the driver task completes in the real one. */
    driver_rtos_clear_worker_state();
    driver_exit_on_wait = true;
    driver_yield_on_select = true;
}

void td_teardown(void) {
    kline_bus_ops.close();
}

static void five_baud_init(uint32_t mod, bus_init_t *out) {
    bus_init_t init = {0};

    TEST_ASSERT_EQUAL_INT(0, kline_bus_ops.open(NULL));
    TEST_ASSERT_EQUAL_INT(0, kline_bus_ops.set_param(BUS_P_FIVE_BAUD_MOD, mod));
    init.address = KLINE_INIT_ADDR_OBD;
    int rc = kline_bus_ops.ioctl(BUS_IOCTL_FIVE_BAUD_INIT, &init, out);
    TEST_ASSERT_EQUAL_INT(0, rc);
}

TEST(five_baud_init_against_the_emulated_ecu_gets_keys_and_its_address) {
    bus_init_t out = {0};
    bus_link_t link = {0};

    five_baud_init(BUS_FIVE_BAUD_STD_INIT, &out);

    TEST_ASSERT_EQUAL_INT(0x33, fake_kline_phy_decoded_address());
    TEST_ASSERT_EQUAL_INT(0x08, out.key[0]);
    TEST_ASSERT_EQUAL_INT(0x08, out.key[1]);
    TEST_ASSERT_EQUAL_INT(0, kline_bus_ops.ioctl(BUS_IOCTL_GET_LINK, NULL,
                                                 &link));
    TEST_ASSERT_TRUE(link.connected);
    TEST_ASSERT_EQUAL_INT(0x33, link.address);
    TEST_ASSERT_EQUAL_INT(KLINE_VARIANT_ISO9141, link.variant);
}

TEST(five_baud_init_with_another_address_gets_no_sync_and_fails) {
    bus_init_t init = {0};
    bus_init_t out = {0};

    /* The ECU is at 0x10; the driver addresses 0x33. The ECU hears the
     * address, does not answer it, and the driver gets no sync. */
    fake_kline_phy_set_ecu(0x10, 0x08, 0x08);
    TEST_ASSERT_EQUAL_INT(0, kline_bus_ops.open(NULL));
    init.address = KLINE_INIT_ADDR_OBD;
    int rc = kline_bus_ops.ioctl(BUS_IOCTL_FIVE_BAUD_INIT, &init, &out);
    TEST_ASSERT_TRUE(rc != 0);
    TEST_ASSERT_EQUAL_INT(0x33, fake_kline_phy_decoded_address());
}

TEST(kwp_request_after_init_gets_the_ecu_reply_through_the_driver) {
    bus_init_t out = {0};
    uint8_t buf[16];
    bus_msg_t msg = {.data = (uint8_t *)tester_present,
                     .len = sizeof(tester_present)};
    bus_msg_t rx;

    fake_kline_phy_add_exchange(tester_present, sizeof(tester_present),
                                tester_present_ok, sizeof(tester_present_ok));
    five_baud_init(BUS_FIVE_BAUD_STD_INIT, &out);
    TEST_ASSERT_EQUAL_INT(0, kline_bus_ops.send(&msg, 0));

    bus_msg_init(&rx, buf, sizeof(buf));
    /* The driver checks the checksum (checksum_rx, its default) and hands the
     * frame up with the checksum byte on the end. */
    TEST_ASSERT_EQUAL_INT(sizeof(tester_present_ok) + 1,
                          kline_bus_ops.recv(&rx, 500));
    TEST_ASSERT_EQUAL_INT(0, memcmp(buf, tester_present_ok,
                                    sizeof(tester_present_ok)));
    TEST_ASSERT_EQUAL_INT(0x24, buf[sizeof(tester_present_ok)]);

    TEST_ASSERT_EQUAL_INT(1, fake_kline_phy_frames_received());
    size_t len;
    const uint8_t *frame = fake_kline_phy_frame(0, &len);
    TEST_ASSERT_EQUAL_INT(sizeof(tester_present) + 1, len);
    TEST_ASSERT_EQUAL_INT(0, memcmp(frame, tester_present,
                                    sizeof(tester_present)));
    TEST_ASSERT_EQUAL_INT(0xE4, frame[len - 1]);
}

TEST(std_init_without_the_inverse_kb2_gets_no_ecu_address_or_reply) {
    /* Mode 3 (9141_STD) sends no inverted key byte, and an ISO 9141-2 ECU
     * answers only after one. The reply never comes. */
    bus_init_t out = {0};
    uint8_t buf[16];
    bus_msg_t msg = {.data = (uint8_t *)tester_present,
                     .len = sizeof(tester_present)};
    bus_msg_t rx;

    five_baud_init(BUS_FIVE_BAUD_9141_STD, &out);
    TEST_ASSERT_EQUAL_INT(0, kline_bus_ops.send(&msg, 0));

    bus_msg_init(&rx, buf, sizeof(buf));
    int got = kline_bus_ops.recv(&rx, 500);
    TEST_ASSERT_TRUE(got != (int)sizeof(tester_present_ok));
    TEST_ASSERT_EQUAL_INT(0, fake_kline_phy_frames_received());
}
