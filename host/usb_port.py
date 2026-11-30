#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Finds the board's own USB-CDC port.

A debug probe's virtual COM port (e.g. ST-Link) also shows up as a
/dev/ttyACM* device and can grab ttyACM0 before the board does, so a
fixed "ttyACM0" default is wrong whenever a probe is attached. The
board's own idVendor/idProduct (firmware/USB_DEVICE/usb_cdc.c) are ST's
generic demo IDs too, so they don't disambiguate either -- match on the
iProduct string instead.
"""

BOARD_PRODUCT = "STM32 PWM Fan Controller"


def find_board_port(fallback):
    """Returns the one port whose USB product string is the board's own,
    or fallback if none, more than one, or pyserial can't enumerate."""
    try:
        from serial.tools import list_ports
        matches = [p.device for p in list_ports.comports() if p.product == BOARD_PRODUCT]
    except Exception:
        return fallback
    return matches[0] if len(matches) == 1 else fallback
