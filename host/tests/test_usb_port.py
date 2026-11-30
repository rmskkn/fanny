# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for usb_port.py. No hardware needed: list_ports.comports is
replaced with a mock, same approach as test_fanctl.py."""
import unittest
from types import SimpleNamespace
from unittest.mock import patch

import usb_port


def _port(device, product):
    return SimpleNamespace(device=device, product=product)


class FindBoardPortTest(unittest.TestCase):
    def test_returns_the_one_matching_port(self):
        ports = [_port("/dev/ttyACM0", "STM32 STLink"),
                 _port("/dev/ttyACM1", usb_port.BOARD_PRODUCT)]
        with patch("serial.tools.list_ports.comports", return_value=ports):
            self.assertEqual(usb_port.find_board_port("/dev/ttyACM0"), "/dev/ttyACM1")

    def test_falls_back_when_none_match(self):
        ports = [_port("/dev/ttyACM0", "STM32 STLink")]
        with patch("serial.tools.list_ports.comports", return_value=ports):
            self.assertEqual(usb_port.find_board_port("/dev/ttyACM0"), "/dev/ttyACM0")

    def test_falls_back_when_more_than_one_match(self):
        ports = [_port("/dev/ttyACM1", usb_port.BOARD_PRODUCT),
                 _port("/dev/ttyACM2", usb_port.BOARD_PRODUCT)]
        with patch("serial.tools.list_ports.comports", return_value=ports):
            self.assertEqual(usb_port.find_board_port("/dev/ttyACM0"), "/dev/ttyACM0")

    def test_falls_back_when_enumeration_raises(self):
        with patch("serial.tools.list_ports.comports", side_effect=OSError("no sysfs")):
            self.assertEqual(usb_port.find_board_port("/dev/ttyACM0"), "/dev/ttyACM0")


if __name__ == "__main__":
    unittest.main()
