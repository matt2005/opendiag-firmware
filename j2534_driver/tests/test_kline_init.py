#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Five baud init and the first K-line frame through the native driver and the firmware core.

The driver talks to the firmware J2534 core over TCP. The K-line under the core is the
contract's fake bus: these tests check the request, the keys it returns, the failure path and
that a frame reaches the bus as written. The fake does not add the ISO 9141 checksum; kline.c
does, and test/host/suites/test_kline_emulation.c checks it against an emulated ECU. The
handshake timing is covered there too.
"""
import argparse
import ctypes as c
from pathlib import Path
import sys
import unittest

from run_tests import add_library_arguments, add_shard_arguments, sharded_main
from test_repeat_messages import PackedStructure, U32, open_session, require_success

LIBRARIES = None
FIRMWARE = None
ISO9141 = 3
FIVE_BAUD_INIT = 0x04
REQUEST = bytes.fromhex("68 6a f1 01 00")


class ByteArray(PackedStructure):
    _fields_ = [("NumOfBytes", U32), ("BytePtr", c.POINTER(c.c_ubyte))]


def five_baud(session, address):
    """The ioctl with the address word in and the two key bytes out: (status, keys)."""
    source = ByteArray(1, (c.c_ubyte * 1)(address))
    keys = (c.c_ubyte * 2)()
    output = ByteArray(2, keys)
    status = session.ioctl(FIVE_BAUD_INIT, source, output)
    return status, bytes(keys[:output.NumOfBytes])


class KlineInitTests(unittest.TestCase):
    def session(self, peer_factory=None):
        return open_session(LIBRARIES, FIRMWARE, ISO9141, "0500", peer_factory)

    def test_five_baud_init_sends_the_address_and_returns_the_keys(self):
        with self.session() as (session, firmware):
            status, keys = five_baud(session, 0x33)
            require_success(status, "FIVE_BAUD_INIT")
            self.assertEqual(keys, bytes.fromhex("08 08"))
            self.assertEqual(firmware.kline_last_address(), 0x33)
            self.assertEqual(firmware.calls[-1][0], "ioctl")

    def test_five_baud_init_failure_is_reported(self):
        with self.session() as (session, firmware):
            firmware.kline_connect_result(-1)
            status, _ = five_baud(session, 0x33)
            self.assertNotEqual(status, 0)

    def test_the_first_frame_after_init_reaches_the_bus(self):
        with self.session() as (session, firmware):
            require_success(five_baud(session, 0x33)[0], "FIVE_BAUD_INIT")
            session.write(REQUEST)
            self.assertEqual(firmware.sent(protocol=ISO9141), [REQUEST])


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
