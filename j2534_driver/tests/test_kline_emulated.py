#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The real K-line driver on an emulated ECU, through the native driver over TCP.

The firmware core runs kline.c unchanged on a real thread (the threaded contract). Its wire is
test/host/fakes/fake_kline_phy.c: an ECU that answers the 5 baud address word, sends its key
bytes and answers KWP 14230 requests. Time is virtual. The ECU is a model written from ISO 9141-2
and ISO 14230, not a vehicle, so a pass is host emulator evidence only.
"""
import argparse
import ctypes as c
from pathlib import Path
import sys
import threading
import unittest

from firmware_peer import Firmware
from run_tests import add_library_arguments, add_shard_arguments, sharded_main
from test_kline_init import ISO9141, FIVE_BAUD_INIT, ByteArray, five_baud
from test_repeat_messages import require_success, open_session

LIBRARIES = None
FIRMWARE = None
ISO14230 = 4
ECU = 0x33
TESTER_PRESENT = bytes.fromhex("82 33 f1 3e 00")
TESTER_PRESENT_OK = bytes.fromhex("82 f1 33 7e 00")


TX_SUCCESS = 8
START = 2


def checksum(data):
    return bytes([sum(data) & 0xff])


def read_reply(session, reads=4):
    """The ECU's reply, past the transmit and start-of-message entries that come first.

    Those entries carry no data. Anything else in front of the reply fails the test.
    """
    for _ in range(reads):
        status, count, data, rx_status = session.read(timeout=500)
        require_success(status, "ReadMsgs")
        if data:
            return count, data
        if count != 1 or rx_status & ~(TX_SUCCESS | START):
            raise AssertionError(f"Unexpected entry before the reply: RxStatus 0x{rx_status:02x}")
    raise AssertionError(f"No reply after {reads} entries")


class ContractLock:
    """The firmware lock for the threaded contract: the K-line worker runs only inside it.

    Entered once per outermost use. Leaving settles the worker, so each call sees the
    firmware at rest.
    """

    def __init__(self, core):
        self.core = core
        self.inner = threading.RLock()
        self.depth = 0

    def __enter__(self):
        self.inner.acquire()
        if self.depth == 0:
            self.core.driver_rtos_enter()
        self.depth += 1

    def __exit__(self, *exc):
        self.depth -= 1
        if self.depth == 0:
            self.core.driver_rtos_leave()
        self.inner.release()


class EmulatedFirmware(Firmware):
    EXTRA_SIGNATURES = {
        "contract_kline_set_ecu": (None, [c.c_uint8, c.c_uint8, c.c_uint8]),
        "contract_kline_add_exchange": (None, [c.c_void_p, c.c_size_t, c.c_void_p, c.c_size_t]),
        "contract_kline_decoded_address": (c.c_int, []),
        "contract_kline_frames_received": (c.c_int, []),
        "contract_kline_frame": (c.c_int, [c.c_uint, c.c_void_p, c.c_size_t]),
        "driver_rtos_enter": (None, []),
        "driver_rtos_leave": (None, []),
        "driver_rtos_advance_us": (None, [c.c_int64]),
        "driver_rtos_advance_step_us": (None, [c.c_int64]),
    }

    def _make_lock(self):
        return ContractLock(self.core)

    def _advance_ms(self, milliseconds):
        self.core.driver_rtos_advance_us(milliseconds * 1000)

    def _advance_until(self, microseconds):
        """Stops at each event, so the held request is polled as each one delivers."""
        self.core.driver_rtos_advance_step_us(microseconds)

    def set_ecu(self, address, kb1=0x08, kb2=0x08):
        with self.lock:
            self.core.contract_kline_set_ecu(address, kb1, kb2)

    def add_exchange(self, request, response):
        with self.lock:
            self.core.contract_kline_add_exchange(request, len(request), response, len(response))

    def decoded_address(self):
        with self.lock:
            return self.core.contract_kline_decoded_address()

    def ecu_frames(self):
        """Every complete frame the ECU received, checksum included."""
        with self.lock:
            count = self.core.contract_kline_frames_received()
            frames = []
            for index in range(count):
                buffer = c.create_string_buffer(64)
                size = self.core.contract_kline_frame(index, buffer, len(buffer))
                if size < 0:
                    raise RuntimeError("Cannot read an ECU frame")
                frames.append(buffer.raw[:size])
            return frames


class EmulatedKlineTests(unittest.TestCase):
    def session(self, protocol=ISO9141):
        return open_session(LIBRARIES, FIRMWARE, protocol, "0500", None, EmulatedFirmware)

    def test_five_baud_init_reaches_the_emulated_ecu(self):
        with self.session() as (session, firmware):
            firmware.set_ecu(ECU)
            status, keys = five_baud(session, ECU)
            require_success(status, "FIVE_BAUD_INIT")
            self.assertEqual(keys, bytes.fromhex("08 08"))
            self.assertEqual(firmware.decoded_address(), ECU)

    def test_init_at_another_address_fails_and_the_ecu_stays_silent(self):
        with self.session() as (session, firmware):
            firmware.set_ecu(0x10)
            status, _ = five_baud(session, ECU)
            self.assertNotEqual(status, 0)
            self.assertEqual(firmware.decoded_address(), ECU)
            self.assertEqual(firmware.ecu_frames(), [])

    def test_kwp_request_gets_the_ecu_reply_through_the_driver(self):
        with self.session(ISO14230) as (session, firmware):
            firmware.set_ecu(ECU)
            firmware.add_exchange(TESTER_PRESENT, TESTER_PRESENT_OK)
            # A J2534 channel queues only the frames a pass filter accepts.
            session.filter()
            require_success(five_baud(session, ECU)[0], "FIVE_BAUD_INIT")
            session.write(TESTER_PRESENT)
            count, data = read_reply(session)
            self.assertEqual(count, 1)
            # The frontend checks the reply's checksum and strips it, as J2534 data excludes it.
            self.assertEqual(data, TESTER_PRESENT_OK)
            self.assertEqual(firmware.ecu_frames(), [TESTER_PRESENT + checksum(TESTER_PRESENT)])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    add_library_arguments(parser)
    parser.add_argument("--firmware", type=Path, required=True)
    add_shard_arguments(parser)
    args, remaining = parser.parse_known_args()
    LIBRARIES = args.native.resolve(), args.legacy.resolve()
    FIRMWARE = args.firmware.resolve()
    sys.exit(sharded_main(__file__,
                          ["--native", str(LIBRARIES[0]), "--legacy", str(LIBRARIES[1]),
                           "--firmware", str(FIRMWARE)],
                          remaining,
                          args,
                          verbosity=2))
