#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build and flash a firmware update for the fan controller's USB-CDC
bootloader (firmware/Bootloader/update_recv.c).

Builds the format2-sealed image blob itself (SPEC.md 4.1/4.2, scheme 2
unsigned -- see firmware/Core/flash_layout.h and
firmware/Bootloader/chunky/lib/format2_image.c, which this reimplements
in Python to avoid a second native build; the byte layout and the
CRC-32/SHA-256 math must match those C sources exactly). Pure stdlib
plus pyserial, no chunky checkout needed at run time.

Examples:
    fwtool.py build firmware/build/fanny_app.bin -v 2 -o update.img
    fwtool.py flash firmware/build/fanny_app.bin -v 2
    fwtool.py flash fanny_ota.img              # already sealed, e.g. a release asset
    fwtool.py flash fanny_ota.img -t ota.log   # also trace every frame, manifest and plan

flash sends "update" over the running app's ASCII protocol (same as
fanctl.py's command link) to reboot into the bootloader, asks it for its
manifest (SPEC.md 7: a hash per chunk of what's flashed), and streams a
chunky plan (SPEC.md 5, 8.4) that resends only the erase blocks that
differ.

TEMPORARY: the manifest request exists so untracked debug builds can be
updated. The normal flow is a server that diffs two known release
versions and sends only the plan; the device never sends a manifest.
"""
import argparse
import hashlib
import struct
import sys
import time
import zlib

import serial

import usb_port

DEFAULT_PORT = "/dev/ttyACM0"

# update_recv_run() (Bootloader/update_recv.c) blocks on flash erase/program
# per frame with no flow control back to the host; blasting FU_DATA frames
# back-to-back overruns its USB CDC RX side (observed: CRC/framing desync,
# NAK or a timeout on the next attempt). This small a gap was enough to
# make the stream reliable in testing.
FRAME_PACING_S = 0.002

# firmware/Core/flash_layout.h
BOOTLOADER_SIZE = 20 * 1024
APP_SIZE = 43 * 1024
DESCRIPTOR_LEN = 128
APP_IMAGE_LEN = APP_SIZE - DESCRIPTOR_LEN
FANNY_PRODUCT_ID = 0x46414E31  # "FAN1"
FANNY_GEOMETRY_ID = 0x00000001

# firmware/Core/flash_layout.h's chunky geometry terms (SPEC.md 2), for
# the plan's delta updates
CHUNK_LEN = 256
ERASE_LEN = 1024  # FLASH_PAGE_SIZE
CHUNKS_PER_BLOCK = ERASE_LEN // CHUNK_LEN
BLOCKS = APP_SIZE // ERASE_LEN
CHUNKS = APP_SIZE // CHUNK_LEN

# chunky_format.h (rust/chunky_format/c/chunky_format.h)
DESCRIPTOR_BODY_LEN = 64
SEAL_DOMAIN = b"chunky image descriptor v2"
assert len(SEAL_DOMAIN) == 26
PLAN_HEADER_LEN = 145
CHUNKY_STEP_ERASE, CHUNKY_STEP_COPY, CHUNKY_STEP_WRITE = 1, 2, 3

# Bootloader/update_recv.c's own frame format, not chunky's protocol.h
FU_MAGIC = bytes([0xA5, 0x5A])
FU_MAX_PAYLOAD = 256
FU_DATA, FU_ACK, FU_NAK, FU_PLAN_BEGIN, FU_MANIFEST = 2, 3, 4, 5, 6

# chunky manifest (SPEC.md 7)
MANIFEST_HEADER_LEN = 13
ENTRY_HASH, ENTRY_BLANK, ENTRY_UNREADABLE = 0, 1, 2


def build_image(bin_bytes, version, security_counter=None):
    """Returns the APP_SIZE-byte blob update_recv.c expects to receive:
    bin, 0xFF-padded to APP_IMAGE_LEN, then the 128 B sealed descriptor."""
    if len(bin_bytes) > APP_IMAGE_LEN:
        raise ValueError(f"{len(bin_bytes)} B app exceeds {APP_IMAGE_LEN} B app region")
    if security_counter is None:
        security_counter = version  # matches chunky's server_session.c/flash_file.c convention

    image = bin_bytes + b"\xFF" * (APP_IMAGE_LEN - len(bin_bytes))
    image_sha256 = hashlib.sha256(image).digest()

    body = bytearray(DESCRIPTOR_BODY_LEN)
    body[0:4] = b"CKY2"
    body[4] = 2  # format
    body[5] = 2  # CHUNKY_SCHEME_UNSIGNED
    # offset 6, 2 B reserved: left zero
    struct.pack_into("<I", body, 8, FANNY_PRODUCT_ID)
    struct.pack_into("<I", body, 12, version)
    struct.pack_into("<I", body, 16, security_counter)
    struct.pack_into("<I", body, 20, APP_IMAGE_LEN)
    struct.pack_into("<I", body, 24, FANNY_GEOMETRY_ID)
    body[28:60] = image_sha256
    # offset 60, 4 B reserved_end: left zero

    seal_hash = hashlib.sha256(SEAL_DOMAIN + bytes(body)).digest()
    descriptor = bytes(body) + seal_hash + b"\x00" * 32
    assert len(descriptor) == DESCRIPTOR_LEN

    return image + descriptor


def chunk_hash(data):
    """SPEC.md 2: the first 8 bytes of SHA-256 over the chunk."""
    return hashlib.sha256(data).digest()[:8]


BLANK_HASH = chunk_hash(b"\xFF" * CHUNK_LEN)


def parse_manifest(data):
    """SPEC.md 7: returns the chunk hashes of ACTIVE, in chunk order, with a
    blank chunk as BLANK_HASH and an unreadable one as None."""
    if len(data) < MANIFEST_HEADER_LEN or data[0:4] != b"CKM2" or data[4] != 2:
        raise ValueError("not a chunky format-2 manifest")
    geometry_id, chunks = struct.unpack_from("<IH", data, 7)
    if geometry_id != FANNY_GEOMETRY_ID or chunks != CHUNKS:
        raise ValueError("manifest is for a different flash geometry")
    hashes, pos = [], MANIFEST_HEADER_LEN
    for _ in range(2 * chunks):
        tag = data[pos]
        if tag == ENTRY_HASH:
            hashes.append(data[pos + 1:pos + 9])
            pos += 9
        elif tag in (ENTRY_BLANK, ENTRY_UNREADABLE):
            hashes.append(BLANK_HASH if tag == ENTRY_BLANK else None)
            pos += 1
        else:
            raise ValueError(f"unknown manifest entry tag {tag}")
    if pos != len(data):
        raise ValueError("trailing bytes after the manifest")
    return hashes[:chunks]


def build_plan(new_image, active):
    """Returns a chunky-style plan (SPEC.md 5) that turns the flash the
    device described in its manifest (active: one chunk hash per chunk, as
    parse_manifest() returns) into new_image, a sealed APP_SIZE-byte image:
    one ERASE per erase block that differs (SPEC.md 8.4 rule 2), then one
    step per chunk in it. A chunk the device already holds in a later block
    is a 13-byte COPY; anything else is a WRITE carrying its data."""
    if len(new_image) != APP_SIZE:
        raise ValueError(f"new image is {len(new_image)} B, not the {APP_SIZE} B slot size")
    if len(active) != CHUNKS:
        raise ValueError(f"manifest has {len(active)} chunks, not {CHUNKS}")

    sources = {}
    for c, h in enumerate(active):
        if h is not None:
            sources.setdefault(h, []).append(c)

    body = bytearray()
    step_count = 0
    for block in range(BLOCKS):
        chunks = range(block * CHUNKS_PER_BLOCK, (block + 1) * CHUNKS_PER_BLOCK)
        new_hashes = [chunk_hash(new_image[c * CHUNK_LEN:(c + 1) * CHUNK_LEN]) for c in chunks]
        if all(active[c] == h for c, h in zip(chunks, new_hashes)):
            continue
        body += bytes([CHUNKY_STEP_ERASE]) + struct.pack("<H", block)
        step_count += 1
        for c, h in zip(chunks, new_hashes):
            data = new_image[c * CHUNK_LEN:(c + 1) * CHUNK_LEN]
            # In place, steps run in ascending order, so only a source in a
            # later block is still intact when this step runs (SPEC.md 8.4 rule 1).
            src = next((s for s in sources.get(h, ()) if s // CHUNKS_PER_BLOCK > block), None)
            if src is not None:
                body += bytes([CHUNKY_STEP_COPY]) + struct.pack("<HH", c, src) + h
            else:
                body += bytes([CHUNKY_STEP_WRITE]) + struct.pack("<HH", c, CHUNK_LEN) + h + data
            step_count += 1

    descriptor = new_image[APP_IMAGE_LEN:APP_SIZE]
    header = (b"CKP2" + bytes([2])
              + struct.pack("<III", FANNY_GEOMETRY_ID, step_count, len(body))
              + descriptor)
    assert len(header) == PLAN_HEADER_LEN
    return bytes(header) + bytes(body)


def plan_steps(plan):
    """Decodes a plan body into (op, dst_or_block, src_or_None) tuples."""
    body = plan[PLAN_HEADER_LEN:]
    steps, pos = [], 0
    while pos < len(body):
        op = body[pos]
        if op == CHUNKY_STEP_ERASE:
            steps.append((op, struct.unpack_from("<H", body, pos + 1)[0], None))
            pos += 3
        elif op == CHUNKY_STEP_COPY:
            dst, src = struct.unpack_from("<HH", body, pos + 1)
            steps.append((op, dst, src))
            pos += 13
        else:
            dst, count = struct.unpack_from("<HH", body, pos + 1)
            steps.append((op, dst, None))
            pos += 13 + count
    return steps


# --trace: every frame both ways plus the decoded manifest and plan, for
# offline analysis of an update. None when tracing is off.
_trace = None
_trace_t0 = 0.0
FRAME_NAMES = {FU_DATA: "DATA", FU_ACK: "ACK", FU_NAK: "NAK", FU_PLAN_BEGIN: "PLAN_BEGIN", FU_MANIFEST: "MANIFEST"}


def _t(line):
    if _trace is not None:
        _trace.write(f"{time.time() - _trace_t0:9.3f} {line}\n")
        _trace.flush()


def _t_frame(direction, type_, payload):
    _t(f"{direction} {FRAME_NAMES.get(type_, type_)} len={len(payload)} {payload.hex()}".rstrip())


def _t_manifest(active):
    blank = sum(h == BLANK_HASH for h in active)
    unreadable = sum(h is None for h in active)
    _t(f"manifest: {len(active)} chunks, {blank} blank, {unreadable} unreadable")
    for c, h in enumerate(active):
        _t(f"manifest: chunk {c:3d} {'unreadable' if h is None else 'blank' if h == BLANK_HASH else h.hex()}")


def _t_plan(plan):
    steps = plan_steps(plan)
    count = {op: sum(s[0] == op for s in steps) for op in (CHUNKY_STEP_ERASE, CHUNKY_STEP_COPY, CHUNKY_STEP_WRITE)}
    _t(f"plan: {len(plan)} B, {count[CHUNKY_STEP_ERASE]} ERASE, {count[CHUNKY_STEP_COPY]} COPY, "
       f"{count[CHUNKY_STEP_WRITE]} WRITE")
    for op, a, src in steps:
        if op == CHUNKY_STEP_ERASE:
            _t(f"plan: ERASE block {a}")
        elif op == CHUNKY_STEP_COPY:
            _t(f"plan: COPY  chunk {a} <- chunk {src}")
        else:
            _t(f"plan: WRITE chunk {a}")


def _frame_crc(type_, payload):
    return zlib.crc32(bytes([type_, len(payload) & 0xFF, len(payload) >> 8]) + payload) & 0xFFFFFFFF


def send_frame(ser, type_, payload=b""):
    hdr = bytes([type_, len(payload) & 0xFF, len(payload) >> 8])
    crc = _frame_crc(type_, payload)
    _t_frame("host->dev", type_, payload)
    ser.write(FU_MAGIC + hdr + payload + struct.pack("<I", crc))


def recv_frame(ser, timeout=5.0):
    """Blocks for one frame; raises TimeoutError or ValueError (bad CRC/magic)."""
    deadline = time.time() + timeout

    def read(n):
        buf = b""
        while len(buf) < n:
            if time.time() > deadline:
                raise TimeoutError("bootloader did not reply in time")
            chunk = ser.read(n - len(buf))
            if not chunk:
                continue
            buf += chunk
        return buf

    if read(1) != FU_MAGIC[0:1] or read(1) != FU_MAGIC[1:2]:
        raise ValueError("bad frame magic")
    hdr = read(3)
    type_, length = hdr[0], hdr[1] | (hdr[2] << 8)
    payload = read(length) if length else b""
    crc_got = struct.unpack("<I", read(4))[0]
    if crc_got != _frame_crc(type_, payload):
        _t(f"dev->host bad CRC, type={type_} len={length}")
        raise ValueError("bad frame CRC")
    _t_frame("dev->host", type_, payload)
    return type_, payload


def _wait_for_port(port, timeout):
    """Polls for the device node to re-enumerate; returns the open Serial,
    or None if it didn't come back within timeout."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            return serial.Serial(port, 115200, timeout=1.0)
        except serial.SerialException:
            time.sleep(0.2)
    return None


def read_manifest(ser):
    """TEMPORARY (see module docstring): asks the bootloader for its
    manifest, answered as FU_DATA frames then FU_ACK."""
    send_frame(ser, FU_MANIFEST)
    data = b""
    while True:
        type_, payload = recv_frame(ser, timeout=10.0)
        if type_ == FU_ACK:
            active = parse_manifest(data)
            _t_manifest(active)
            return active
        if type_ != FU_DATA:
            raise RuntimeError(f"unexpected frame {type_} while reading the manifest")
        data += payload


def flash(port, new_image, reboot_timeout=5.0):
    with serial.Serial(port, 115200, timeout=1.0) as ser:
        ser.reset_input_buffer()
        _t("host->app 'update' (reboot into the bootloader)")
        ser.write(b"update\n")
        # The app resets into the bootloader on this command and never
        # replies "ok" (App/protocol.c) -- the CDC link itself drops and
        # the bootloader's own usb_cdc_init() brings it back on the same
        # device node, so just wait for the port to come back.
        time.sleep(0.3)

    ser = _wait_for_port(port, reboot_timeout)
    if ser is None:
        raise TimeoutError(f"{port} did not come back after 'update'")

    with ser:
        plan_bytes = build_plan(new_image, read_manifest(ser))
        _t_plan(plan_bytes)
        send_frame(ser, FU_PLAN_BEGIN)
        for off in range(0, len(plan_bytes), FU_MAX_PAYLOAD):
            send_frame(ser, FU_DATA, plan_bytes[off:off + FU_MAX_PAYLOAD])
            time.sleep(FRAME_PACING_S)
        try:
            type_, _ = recv_frame(ser, timeout=10.0)
        except serial.SerialException:
            # update_recv_run() only tears down USB right after sending
            # FU_ACK, just before scb_reset_system() -- a NAK loops back
            # to wait for the next FU_PLAN_BEGIN and never disconnects. So a
            # mid-read disconnect here means the update landed; confirm
            # the reboot instead of reporting this as a failure.
            _t("dev disconnected waiting for ACK: expected after a good update's reset")
            if _wait_for_port(port, reboot_timeout) is not None:
                return len(plan_bytes)
            raise
        if type_ != FU_ACK:
            raise RuntimeError("bootloader rejected the update (NAK)")
        return len(plan_bytes)


def _load_image(path, version):
    """A sealed APP_SIZE-byte image: sealed here from a raw app binary when
    version is given, else read as an already-sealed one."""
    with open(path, "rb") as f:
        data = f.read()
    if version is not None:
        return build_image(data, version)
    if len(data) != APP_SIZE:
        raise ValueError(f"{len(data)} B is not a sealed {APP_SIZE} B image; pass -v to seal {path} first")
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-p", "--port", default=None,
                        help="default: auto-detect the board's own CDC port, "
                             f"else {DEFAULT_PORT}")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_build = sub.add_parser("build", help="write the sealed update image to a file")
    p_build.add_argument("bin", help="raw app binary, e.g. firmware/build/fanny_app.bin")
    p_build.add_argument("-v", "--version", type=int, required=True)
    p_build.add_argument("-o", "--out", required=True)

    p_flash = sub.add_parser("flash", help="update the board over USB CDC")
    p_flash.add_argument("bin", help="raw app binary (with -v), or an already-sealed "
                                      "image such as a release's fanny_ota.img (without -v)")
    p_flash.add_argument("-v", "--version", type=int)
    p_flash.add_argument("-t", "--trace", nargs="?", const="-", metavar="FILE",
                         help="log every frame, the decoded manifest and the plan (to FILE, or stdout)")

    args = parser.parse_args()
    if args.port is None:
        args.port = usb_port.find_board_port(DEFAULT_PORT)

    if args.cmd == "build":
        with open(args.bin, "rb") as f:
            bin_bytes = f.read()
        image = build_image(bin_bytes, args.version)
        with open(args.out, "wb") as f:
            f.write(image)
        print(f"wrote {len(image)} B to {args.out}")
    elif args.cmd == "flash":
        global _trace, _trace_t0
        image = _load_image(args.bin, args.version)
        if args.trace is not None:
            _trace = sys.stdout if args.trace == "-" else open(args.trace, "w")
            _trace_t0 = time.time()
        try:
            sent = flash(args.port, image)
        finally:
            if _trace not in (None, sys.stdout):
                _trace.close()
            _trace = None
        print(f"update flashed and verified ({sent} B plan)")


if __name__ == "__main__":
    try:
        main()
    except (ValueError, RuntimeError, TimeoutError, OSError) as e:
        sys.exit(str(e))
