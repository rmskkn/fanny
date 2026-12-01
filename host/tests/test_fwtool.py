# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for fwtool.py. No hardware needed: serial.Serial is replaced
with a mock, same approach as test_fanctl.py."""
import hashlib
import io
import itertools
import struct
import unittest
from unittest.mock import MagicMock, mock_open, patch

import serial as pyserial

import fwtool


def _serial_mock():
    """A MagicMock standing in for a pyserial Serial: real Serial objects
    are context managers whose __enter__ returns self, which MagicMock
    does not do by default."""
    ser = MagicMock()
    ser.__enter__.return_value = ser
    return ser


def _reader(data):
    """A MagicMock.read side_effect that serves `data` in order, like
    pyserial does, instead of all at once."""
    pos = 0

    def read(n):
        nonlocal pos
        chunk = data[pos:pos + n]
        pos += len(chunk)
        return chunk

    return read


def _wire_frame(type_, payload=b""):
    """The exact bytes send_frame() would write for one frame, built
    against a throwaway MagicMock so the test doesn't duplicate the
    framing math fwtool.py already has."""
    ser = MagicMock()
    fwtool.send_frame(ser, type_, payload)
    return ser.write.call_args[0][0]


class BuildImageTest(unittest.TestCase):
    def test_length_and_padding(self):
        bin_bytes = b"\x10\x20\x30" * 100
        image = fwtool.build_image(bin_bytes, version=1)
        self.assertEqual(len(image), fwtool.APP_SIZE)
        self.assertEqual(image[:len(bin_bytes)], bin_bytes)
        self.assertEqual(image[len(bin_bytes):fwtool.APP_IMAGE_LEN], b"\xFF" * (fwtool.APP_IMAGE_LEN - len(bin_bytes)))

    def test_too_big_raises(self):
        with self.assertRaises(ValueError):
            fwtool.build_image(b"\x00" * (fwtool.APP_IMAGE_LEN + 1), version=1)

    def test_descriptor_fields(self):
        image = fwtool.build_image(b"\xAB" * 10, version=7)
        body = image[fwtool.APP_IMAGE_LEN:fwtool.APP_IMAGE_LEN + 64]
        self.assertEqual(body[0:4], b"CKY2")
        self.assertEqual(body[4], 2)  # format
        self.assertEqual(body[5], 2)  # CHUNKY_SCHEME_UNSIGNED
        self.assertEqual(body[6:8], b"\x00\x00")  # reserved
        product_id, version, security_counter, image_len, geometry_id = struct.unpack_from("<IIIII", body, 8)
        self.assertEqual(product_id, fwtool.FANNY_PRODUCT_ID)
        self.assertEqual(version, 7)
        self.assertEqual(security_counter, 7)  # defaults to version, matches chunky's own convention
        self.assertEqual(image_len, fwtool.APP_IMAGE_LEN)
        self.assertEqual(geometry_id, fwtool.FANNY_GEOMETRY_ID)
        self.assertEqual(body[60:64], b"\x00\x00\x00\x00")  # reserved_end

    def test_security_counter_override(self):
        image = fwtool.build_image(b"\xAB" * 10, version=7, security_counter=3)
        body = image[fwtool.APP_IMAGE_LEN:fwtool.APP_IMAGE_LEN + 64]
        self.assertEqual(struct.unpack_from("<I", body, 16)[0], 3)

    def test_image_sha256_matches(self):
        bin_bytes = b"\xAB" * 10
        image = fwtool.build_image(bin_bytes, version=1)
        region = image[:fwtool.APP_IMAGE_LEN]
        body = image[fwtool.APP_IMAGE_LEN:fwtool.APP_IMAGE_LEN + 64]
        self.assertEqual(body[28:60], hashlib.sha256(region).digest())

    def test_seal_matches_domain_and_body(self):
        image = fwtool.build_image(b"\xAB" * 10, version=1)
        descriptor = image[fwtool.APP_IMAGE_LEN:]
        body, seal = descriptor[:64], descriptor[64:]
        self.assertEqual(seal[:32], hashlib.sha256(fwtool.SEAL_DOMAIN + body).digest())
        self.assertEqual(seal[32:], b"\x00" * 32)


_plan_steps = fwtool.plan_steps


def _hashes(image):
    """What the bootloader's manifest reports for a flashed image."""
    return [fwtool.chunk_hash(image[c * fwtool.CHUNK_LEN:(c + 1) * fwtool.CHUNK_LEN]) for c in range(fwtool.CHUNKS)]


def _manifest(image):
    """The manifest bytes Bootloader/update_recv.c's send_manifest() sends."""
    out = bytearray(b"CKM2" + bytes([2, 1, 2]) + struct.pack("<IH", fwtool.FANNY_GEOMETRY_ID, fwtool.CHUNKS))
    for _ in range(2):
        for h in _hashes(image):
            out += bytes([fwtool.ENTRY_BLANK]) if h == fwtool.BLANK_HASH else bytes([fwtool.ENTRY_HASH]) + h
    return bytes(out)


def _chunky_bin(n_chunks):
    """A raw app binary whose chunk k is filled with byte k+1, so every
    chunk is distinct and none is blank."""
    return b"".join(bytes([k + 1]) * fwtool.CHUNK_LEN for k in range(n_chunks))


class BuildPlanTest(unittest.TestCase):
    def test_identical_old_and_new_yields_header_only_plan(self):
        bin_bytes = b"\xAB" * 10
        old_image = fwtool.build_image(bin_bytes, version=1)
        plan = fwtool.build_plan(fwtool.build_image(bin_bytes, version=1), _hashes(old_image))
        self.assertEqual(len(plan), fwtool.PLAN_HEADER_LEN)
        step_count, body_len = struct.unpack_from("<II", plan, 9)
        self.assertEqual(step_count, 0)
        self.assertEqual(body_len, 0)

    def test_one_changed_byte_touches_exactly_two_blocks(self):
        old_bin = b"\xAB" * 10
        new_bin = bytearray(old_bin)
        new_bin[5] = 0xCD  # byte 5: well inside block 0
        old_image = fwtool.build_image(old_bin, version=1)
        plan = fwtool.build_plan(fwtool.build_image(bytes(new_bin), version=2), _hashes(old_image))

        step_count, body_len = struct.unpack_from("<II", plan, 9)
        # block 0 (the flipped byte) and block 42 (the descriptor's own
        # block, which always differs: version/security_counter/hash change
        # on every reseal even when the payload doesn't) -- 2 blocks, each
        # 1 ERASE + CHUNKS_PER_BLOCK WRITEs
        self.assertEqual(step_count, 2 * (1 + fwtool.CHUNKS_PER_BLOCK))
        self.assertEqual(len(plan), fwtool.PLAN_HEADER_LEN + body_len)
        erased = [a for op, a, _ in _plan_steps(plan) if op == fwtool.CHUNKY_STEP_ERASE]
        self.assertEqual(erased, [0, fwtool.BLOCKS - 1])

    def test_copy_used_when_chunk_exists_in_a_later_block(self):
        old_bin = _chunky_bin(24)
        new_bin = bytearray(old_bin)
        c20 = slice(20 * fwtool.CHUNK_LEN, 21 * fwtool.CHUNK_LEN)
        new_bin[4 * fwtool.CHUNK_LEN:5 * fwtool.CHUNK_LEN] = old_bin[c20]  # chunk 4 (block 1) := old chunk 20 (block 5)
        old_image = fwtool.build_image(old_bin, version=1)
        plan = fwtool.build_plan(fwtool.build_image(bytes(new_bin), version=2), _hashes(old_image))

        self.assertIn((fwtool.CHUNKY_STEP_COPY, 4, 20), _plan_steps(plan))

    def test_copy_never_reads_from_same_or_earlier_block(self):
        old_bin = _chunky_bin(24)
        new_bin = bytearray(old_bin)
        # chunk 20 (block 5) := old chunk 4 (block 1): bytes exist only in an
        # earlier block, already rewritten by the time block 5 is applied
        new_bin[20 * fwtool.CHUNK_LEN:21 * fwtool.CHUNK_LEN] = old_bin[4 * fwtool.CHUNK_LEN:5 * fwtool.CHUNK_LEN]
        old_image = fwtool.build_image(old_bin, version=1)
        plan = fwtool.build_plan(fwtool.build_image(bytes(new_bin), version=2), _hashes(old_image))

        steps = _plan_steps(plan)
        self.assertIn((fwtool.CHUNKY_STEP_WRITE, 20, None), steps)
        for op, dst, src in steps:
            if op == fwtool.CHUNKY_STEP_COPY:
                self.assertGreater(src // fwtool.CHUNKS_PER_BLOCK, dst // fwtool.CHUNKS_PER_BLOCK)

    def test_wrong_manifest_length_raises(self):
        with self.assertRaises(ValueError):
            fwtool.build_plan(fwtool.build_image(b"\xAB" * 10, version=1), [fwtool.BLANK_HASH] * 10)

    def test_plan_header_descriptor_matches_new_image_tail(self):
        old_image = fwtool.build_image(b"\x00" * 10, version=1)
        new_bin = b"\xAB" * 10
        plan = fwtool.build_plan(fwtool.build_image(new_bin, version=2), _hashes(old_image))
        new_image = fwtool.build_image(new_bin, version=2)
        self.assertEqual(plan[17:fwtool.PLAN_HEADER_LEN], new_image[fwtool.APP_IMAGE_LEN:])

    def test_blank_board_writes_only_blocks_with_data(self):
        plan = fwtool.build_plan(fwtool.build_image(b"\xAB" * 10, version=1), [fwtool.BLANK_HASH] * fwtool.CHUNKS)
        erased = [a for op, a, _ in _plan_steps(plan) if op == fwtool.CHUNKY_STEP_ERASE]
        self.assertEqual(erased, [0, fwtool.BLOCKS - 1])  # the payload and the descriptor

    def test_unreadable_chunk_forces_its_block(self):
        image = fwtool.build_image(b"\xAB" * 10, version=1)
        active = _hashes(image)
        active[40] = None  # chunk 40, block 10
        erased = [a for op, a, _ in _plan_steps(fwtool.build_plan(image, active)) if op == fwtool.CHUNKY_STEP_ERASE]
        self.assertEqual(erased, [10])

    def test_header_fields(self):
        old_image = fwtool.build_image(b"\x00" * 10, version=1)
        plan = fwtool.build_plan(fwtool.build_image(b"\xAB" * 10, version=2), _hashes(old_image))
        self.assertEqual(plan[0:4], b"CKP2")
        self.assertEqual(plan[4], 2)  # format
        geometry_id = struct.unpack_from("<I", plan, 5)[0]
        self.assertEqual(geometry_id, fwtool.FANNY_GEOMETRY_ID)


class ManifestTest(unittest.TestCase):
    def test_round_trip(self):
        image = fwtool.build_image(b"\xAB" * 10, version=1)
        self.assertEqual(fwtool.parse_manifest(_manifest(image)), _hashes(image))

    def test_bad_magic_raises(self):
        with self.assertRaises(ValueError):
            fwtool.parse_manifest(b"XXXX" + _manifest(fwtool.build_image(b"", version=1))[4:])

    def test_other_geometry_raises(self):
        data = bytearray(_manifest(fwtool.build_image(b"", version=1)))
        struct.pack_into("<I", data, 7, fwtool.FANNY_GEOMETRY_ID + 1)
        with self.assertRaises(ValueError):
            fwtool.parse_manifest(bytes(data))


def _manifest_reply(image):
    """The frames the bootloader answers FU_MANIFEST with."""
    data = _manifest(image)
    return b"".join(_wire_frame(fwtool.FU_DATA, data[o:o + fwtool.FU_MAX_PAYLOAD])
                    for o in range(0, len(data), fwtool.FU_MAX_PAYLOAD)) + _wire_frame(fwtool.FU_ACK)


class FlashTest(unittest.TestCase):
    def setUp(self):
        self.old = fwtool.build_image(b"\x00" * 10, version=1)
        self.new = fwtool.build_image(b"\xAB" * 10, version=2)

    def test_reads_manifest_then_streams_plan_then_checks_ack(self):
        app_ser, boot_ser = _serial_mock(), _serial_mock()
        boot_ser.read.side_effect = _reader(_manifest_reply(self.old) + _wire_frame(fwtool.FU_ACK))

        with patch("fwtool.serial.Serial", side_effect=[app_ser, boot_ser]):
            fwtool.flash("/dev/fake", self.new, None, reboot_timeout=1.0)

        app_ser.write.assert_called_once_with(b"update\n")
        frames = [c.args[0] for c in boot_ser.write.call_args_list]
        self.assertEqual(frames[0][2], fwtool.FU_MANIFEST)
        self.assertEqual(frames[1][2], fwtool.FU_PLAN_BEGIN)
        plan = fwtool.build_plan(self.new, _hashes(self.old))
        self.assertEqual(b"".join(f[5:-4] for f in frames[2:]), plan)

    def test_raises_on_nak(self):
        app_ser, boot_ser = _serial_mock(), _serial_mock()
        boot_ser.read.side_effect = _reader(_manifest_reply(self.old) + _wire_frame(fwtool.FU_NAK))

        with patch("fwtool.serial.Serial", side_effect=[app_ser, boot_ser]):
            with self.assertRaises(RuntimeError):
                fwtool.flash("/dev/fake", self.new, None, reboot_timeout=1.0)

    def test_trace_logs_frames_manifest_and_plan(self):
        app_ser, boot_ser = _serial_mock(), _serial_mock()
        boot_ser.read.side_effect = _reader(_manifest_reply(self.old) + _wire_frame(fwtool.FU_ACK))
        log = io.StringIO()

        with patch("fwtool.serial.Serial", side_effect=[app_ser, boot_ser]), patch("fwtool._trace", log):
            fwtool.flash("/dev/fake", self.new, None, reboot_timeout=1.0)

        text = log.getvalue()
        for want in ("host->app 'update'", "host->dev MANIFEST len=0", "dev->host DATA len=",
                     "manifest: 172 chunks", "manifest: chunk   0 ", "plan: ", "plan: ERASE block 0",
                     "host->dev PLAN_BEGIN", "dev->host ACK"):
            self.assertIn(want, text)

    def test_times_out_if_port_never_comes_back(self):
        app_ser = _serial_mock()
        # the retry loop calls serial.Serial() until reboot_timeout elapses;
        # with sleep mocked out it can run many times in that real-time window
        never_comes_back = itertools.chain([app_ser], itertools.repeat(pyserial.SerialException("busy")))
        with patch("fwtool.serial.Serial", side_effect=never_comes_back), \
             patch("fwtool.time.sleep"):
            with self.assertRaises(TimeoutError):
                fwtool.flash("/dev/fake", self.new, None, reboot_timeout=0.01)

    def test_rejects_wrong_size_raw_bin_without_version(self):
        app_ser, boot_ser = _serial_mock(), _serial_mock()
        boot_ser.read.side_effect = _reader(_manifest_reply(self.old))

        with patch("fwtool.serial.Serial", side_effect=[app_ser, boot_ser]):
            with self.assertRaisesRegex(ValueError, "not a sealed"):
                fwtool.flash("/dev/fake", b"\xAB" * 10, None, reboot_timeout=1.0)


class FrameTest(unittest.TestCase):
    def test_send_frame_bytes(self):
        ser = MagicMock()
        fwtool.send_frame(ser, fwtool.FU_DATA, b"hello")
        written = ser.write.call_args[0][0]
        self.assertEqual(written[0:2], fwtool.FU_MAGIC)
        self.assertEqual(written[2], fwtool.FU_DATA)
        self.assertEqual(written[3:5], (5).to_bytes(2, "little"))
        self.assertEqual(written[5:10], b"hello")
        self.assertEqual(struct.unpack("<I", written[10:14])[0], fwtool._frame_crc(fwtool.FU_DATA, b"hello"))

    def test_send_frame_empty_payload(self):
        ser = MagicMock()
        fwtool.send_frame(ser, fwtool.FU_PLAN_BEGIN)
        written = ser.write.call_args[0][0]
        self.assertEqual(len(written), 9)  # magic(2) + hdr(3) + crc(4), no payload

    def test_recv_frame_round_trip(self):
        ser = MagicMock()
        ser.read.side_effect = _reader(_wire_frame(fwtool.FU_ACK))
        type_, payload = fwtool.recv_frame(ser)
        self.assertEqual(type_, fwtool.FU_ACK)
        self.assertEqual(payload, b"")

    def test_recv_frame_round_trip_with_payload(self):
        ser = MagicMock()
        ser.read.side_effect = _reader(_wire_frame(fwtool.FU_DATA, b"hello"))
        type_, payload = fwtool.recv_frame(ser)
        self.assertEqual(type_, fwtool.FU_DATA)
        self.assertEqual(payload, b"hello")

    def test_recv_frame_bad_crc_raises(self):
        ser = MagicMock()
        frame = bytearray(_wire_frame(fwtool.FU_NAK))
        frame[-1] ^= 0x01  # flip a bit of the CRC
        ser.read.side_effect = _reader(bytes(frame))
        with self.assertRaises(ValueError):
            fwtool.recv_frame(ser)

    def test_recv_frame_bad_magic_raises(self):
        ser = MagicMock()
        ser.read.side_effect = _reader(b"\x00" * 16)
        with self.assertRaises(ValueError):
            fwtool.recv_frame(ser)

    def test_recv_frame_timeout(self):
        ser = MagicMock()
        ser.read.return_value = b""  # nothing ever arrives
        with self.assertRaises(TimeoutError):
            fwtool.recv_frame(ser, timeout=0.05)


class MainTest(unittest.TestCase):
    def test_build_writes_sealed_image(self):
        handle = mock_open(read_data=b"\xAB" * 10)
        with patch("builtins.open", handle), \
             patch("sys.argv", ["fwtool.py", "build", "app.bin", "-v", "3", "-o", "out.img"]):
            fwtool.main()
        written = b"".join(c.args[0] for c in handle().write.call_args_list)
        self.assertEqual(len(written), fwtool.APP_SIZE)

    def test_flash_seals_bin_with_version(self):
        # Sealing itself now happens inside flash(), once the device's own
        # geometry is known (test_rejects_wrong_size_raw_bin_without_version
        # and friends in FlashTest cover that) -- main() just forwards the
        # raw bytes and version through.
        handle = mock_open(read_data=b"\xAB" * 10)
        with patch("builtins.open", handle), \
             patch("fwtool.flash") as flash_fn, \
             patch("fwtool.usb_port.find_board_port", return_value=fwtool.DEFAULT_PORT), \
             patch("sys.argv", ["fwtool.py", "flash", "app.bin", "-v", "2"]):
            fwtool.main()
        port, bin_bytes, version = flash_fn.call_args[0]
        self.assertEqual(port, fwtool.DEFAULT_PORT)
        self.assertEqual(bin_bytes, b"\xAB" * 10)
        self.assertEqual(version, 2)

    def test_flash_dash_p_overrides_autodetect(self):
        handle = mock_open(read_data=b"\xAB" * 10)
        with patch("builtins.open", handle), \
             patch("fwtool.flash") as flash_fn, \
             patch("fwtool.usb_port.find_board_port") as find_fn, \
             patch("sys.argv", ["fwtool.py", "-p", "/dev/ttyACM9", "flash", "app.bin", "-v", "2"]):
            fwtool.main()
        find_fn.assert_not_called()
        self.assertEqual(flash_fn.call_args[0][0], "/dev/ttyACM9")

    def test_flash_takes_already_sealed_image_without_version(self):
        image = fwtool.build_image(b"\xAB" * 10, version=7)
        handle = mock_open(read_data=image)
        with patch("builtins.open", handle), \
             patch("fwtool.flash") as flash_fn, \
             patch("sys.argv", ["fwtool.py", "flash", "fanny_ota.bin"]):
            fwtool.main()
        self.assertEqual(flash_fn.call_args[0][1], image)

    def test_flash_nak_propagates_from_main(self):
        # main() itself doesn't catch anything -- that's the __main__
        # guard's job (sys.exit(str(e))), which calling main() directly
        # bypasses, same as every other test in this class.
        handle = mock_open(read_data=b"\xAB" * 10)
        with patch("builtins.open", handle), \
             patch("fwtool.flash", side_effect=RuntimeError("bootloader rejected the update (NAK)")), \
             patch("sys.argv", ["fwtool.py", "flash", "app.bin", "-v", "2"]):
            with self.assertRaisesRegex(RuntimeError, "NAK"):
                fwtool.main()


if __name__ == "__main__":
    unittest.main()
