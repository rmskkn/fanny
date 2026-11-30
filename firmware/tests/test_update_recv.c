/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Host-side tests for Bootloader/update_recv.c's own frame protocol, its
 * manifest reply and its plan receive loop, run against the real
 * update_recv.c + fw_image.c + chunky's format2.c/sha256.c/util.c.
 * Everything that touches real hardware is faked below: USB CDC (an RX
 * byte queue a test feeds, a TX buffer it inspects), the app region
 * (a plain buffer instead of flash registers), and PC13/clock/reset
 * (libopencm3 calls the real chip would make, recorded instead of run).
 *
 * update_recv_run() never returns on real hardware -- a successful
 * transfer resets into the new app, a failed one loops back to wait for
 * another request. setjmp/longjmp stands in for that reset: the fake
 * scb_reset_system() jumps out on success, and the fake usb_cdc_poll()
 * jumps out after the RX queue sits empty for a while, which is the
 * NAK case's only way back to a test since nothing else in the real
 * loop ever gives up (see update_recv.h's own comment on that).
 */
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <libopencm3/cm3/scb.h>
#include <libopencm3/stm32/gpio.h>
#include <libopencm3/stm32/rcc.h>

#include "board.h"
#include "boot_state.h"
#include "chunky_format.h"
#include "flash_layout.h"
#include "format2.h"
#include "update_recv.h"
#include "usb_cdc.h"
#include "util.h" /* chunky_bootloader/lib/util.h: crc32_buf(), same CRC the device checks frames with */

#include "build_test_image.h"

/* Bootloader/boot_main.c's crash-loop counter, cleared by update_recv.c
 * on a successful update; this test only needs it to link. */
volatile struct boot_state g_boot_state;

/* Mirrors Bootloader/update_recv.c's own private frame format (not
 * exposed by update_recv.h, so duplicated here the same way
 * host/fwtool.py duplicates it on the real host side). */
#define FU_MAGIC0 0xA5
#define FU_MAGIC1 0x5A
#define FU_MAX_PAYLOAD 256
enum { FU_DATA = 2, FU_ACK = 3, FU_NAK = 4, FU_PLAN_BEGIN = 5, FU_MANIFEST = 6 };

/* ---- fake app region (Core/flash_port_stm32.c) ---- */

static uint8_t fake_flash[APP_SIZE];

void flash_image_read(uint32_t addr, void *buf, size_t len)
{
	memcpy(buf, fake_flash + (addr - APP_BASE), len);
}

void flash_image_erase(uint32_t addr, size_t len)
{
	memset(fake_flash + (addr - APP_BASE), 0xFF, len);
}

void flash_image_write(uint32_t addr, const void *buf, size_t len)
{
	memcpy(fake_flash + (addr - APP_BASE), buf, len);
}

/* ---- fake millis() (Core/main.c's SysTick, Bootloader has no main.c of
 * its own): advances on every poll so FAULT_BLINK_MS actually elapses. ---- */

static uint32_t fake_now;

uint32_t millis(void)
{
	return fake_now;
}

/* ---- fake USB CDC: an RX queue a test fills, a TX buffer it reads back ---- */

static const uint8_t *rx_buf;
static size_t rx_len, rx_pos;
static uint8_t tx_buf[2 * APP_SIZE];
static size_t tx_len;
static int starved_polls;
static int gpio_toggle_calls;

static jmp_buf escape;
enum { ESCAPE_NONE = 0, ESCAPE_RESET, ESCAPE_STARVED };
static int escape_reason;

void usb_cdc_init(void) {}
void usb_cdc_detach(void) {}

void usb_cdc_poll(void)
{
	fake_now += 20; /* ms per poll: a few hundred polls cover FAULT_BLINK_MS */
	if (rx_pos >= rx_len) {
		if (++starved_polls > 200) {
			escape_reason = ESCAPE_STARVED;
			longjmp(escape, 1);
		}
	} else {
		starved_polls = 0;
	}
}

bool usb_cdc_getc(uint8_t *c)
{
	if (rx_pos >= rx_len)
		return false;
	*c = rx_buf[rx_pos++];
	return true;
}

void usb_cdc_write_bytes(const void *data, size_t len)
{
	memcpy(tx_buf + tx_len, data, len);
	tx_len += len;
}

/* ---- fake libopencm3 calls (no real register access on a host build) ---- */

void rcc_periph_clock_enable(enum rcc_periph_clken clken) { (void)clken; }
void gpio_set(uint32_t gpioport, uint16_t gpios) { (void)gpioport; (void)gpios; }
void gpio_set_mode(uint32_t gpioport, uint8_t mode, uint8_t cnf, uint16_t gpios)
{
	(void)gpioport; (void)mode; (void)cnf; (void)gpios;
}
void gpio_toggle(uint32_t gpioport, uint16_t gpios)
{
	(void)gpioport; (void)gpios;
	gpio_toggle_calls++;
}

void scb_reset_system(void)
{
	escape_reason = ESCAPE_RESET;
	longjmp(escape, 1);
}

/* ---- harness ---- */

static uint8_t stream[3 * APP_SIZE];
static size_t stream_len;

static void stream_reset(void)
{
	stream_len = 0;
}

static void stream_frame(uint8_t type, const uint8_t *payload, uint16_t len)
{
	uint8_t hdr[3] = { type, (uint8_t)(len & 0xFFu), (uint8_t)(len >> 8) };
	uint8_t chk[3 + FU_MAX_PAYLOAD];
	uint32_t crc;

	memcpy(chk, hdr, 3);
	if (len)
		memcpy(chk + 3, payload, len);
	crc = crc32_buf(chk, 3u + len);

	stream[stream_len++] = FU_MAGIC0;
	stream[stream_len++] = FU_MAGIC1;
	memcpy(stream + stream_len, hdr, 3);
	stream_len += 3;
	if (len) {
		memcpy(stream + stream_len, payload, len);
		stream_len += len;
	}
	memcpy(stream + stream_len, &crc, 4);
	stream_len += 4;
}

/* ---- plan building (mirrors host/fwtool.py's build_plan(), SPEC.md 5/8.4) ---- */

static uint8_t plan_body[FANNY_BLOCKS * 3u + FANNY_CHUNKS * (13u + FANNY_CHUNK_LEN)];

static void plan_append_erase(size_t *len, uint16_t block)
{
	plan_body[(*len)++] = CHUNKY_STEP_ERASE;
	plan_body[(*len)++] = (uint8_t)(block & 0xFFu);
	plan_body[(*len)++] = (uint8_t)(block >> 8);
}

static void plan_append_write(size_t *len, uint16_t chunk, const uint8_t *data)
{
	uint8_t hash[8];

	format2_chunk_hash(data, FANNY_CHUNK_LEN, hash);
	plan_body[(*len)++] = CHUNKY_STEP_WRITE;
	plan_body[(*len)++] = (uint8_t)(chunk & 0xFFu);
	plan_body[(*len)++] = (uint8_t)(chunk >> 8);
	plan_body[(*len)++] = (uint8_t)(FANNY_CHUNK_LEN & 0xFFu);
	plan_body[(*len)++] = (uint8_t)(FANNY_CHUNK_LEN >> 8);
	memcpy(plan_body + *len, hash, sizeof hash);
	*len += sizeof hash;
	memcpy(plan_body + *len, data, FANNY_CHUNK_LEN);
	*len += FANNY_CHUNK_LEN;
}

/* src is a chunk index; hash is the chunk hash the source must have. */
static void plan_append_copy(size_t *len, uint16_t dst, uint16_t src, const uint8_t *hash)
{
	plan_body[(*len)++] = CHUNKY_STEP_COPY;
	plan_body[(*len)++] = (uint8_t)(dst & 0xFFu);
	plan_body[(*len)++] = (uint8_t)(dst >> 8);
	plan_body[(*len)++] = (uint8_t)(src & 0xFFu);
	plan_body[(*len)++] = (uint8_t)(src >> 8);
	memcpy(plan_body + *len, hash, 8);
	*len += 8;
}

/* One ERASE per block that differs between old_image and new_image, then
 * a COPY per chunk whose bytes sit in old_image in a later block, else a
 * WRITE -- same plan host/fwtool.py's build_plan() computes. */
static size_t build_plan_body(const uint8_t *old_image, const uint8_t *new_image, uint32_t *step_count_out)
{
	size_t len = 0;
	uint32_t step_count = 0;

	for (uint32_t block = 0; block < FANNY_BLOCKS; block++) {
		uint32_t off = block * FANNY_ERASE_LEN;

		if (memcmp(old_image + off, new_image + off, FANNY_ERASE_LEN) == 0)
			continue;
		plan_append_erase(&len, (uint16_t)block);
		step_count++;
		for (uint32_t c = block * FANNY_CHUNKS_PER_BLOCK; c < (block + 1) * FANNY_CHUNKS_PER_BLOCK; c++) {
			const uint8_t *data = new_image + c * FANNY_CHUNK_LEN;
			uint32_t s;

			for (s = (block + 1) * FANNY_CHUNKS_PER_BLOCK; s < FANNY_CHUNKS; s++) {
				if (memcmp(old_image + s * FANNY_CHUNK_LEN, data, FANNY_CHUNK_LEN) == 0)
					break;
			}
			if (s < FANNY_CHUNKS) {
				uint8_t hash[8];

				format2_chunk_hash(data, FANNY_CHUNK_LEN, hash);
				plan_append_copy(&len, (uint16_t)c, (uint16_t)s, hash);
			} else {
				plan_append_write(&len, (uint16_t)c, data);
			}
			step_count++;
		}
	}
	*step_count_out = step_count;
	return len;
}

/* Same as build_plan_body(), but erases and rewrites every block
 * unconditionally -- for testing a full-coverage plan on its own, not
 * the diff that would normally produce one. */
static size_t build_full_plan_body(const uint8_t *new_image, uint32_t *step_count_out)
{
	size_t len = 0;
	uint32_t step_count = 0;

	for (uint32_t block = 0; block < FANNY_BLOCKS; block++) {
		plan_append_erase(&len, (uint16_t)block);
		step_count++;
		for (uint32_t c = block * FANNY_CHUNKS_PER_BLOCK; c < (block + 1) * FANNY_CHUNKS_PER_BLOCK; c++) {
			plan_append_write(&len, (uint16_t)c, new_image + c * FANNY_CHUNK_LEN);
			step_count++;
		}
	}
	*step_count_out = step_count;
	return len;
}

static void seed_flash(const uint8_t *image)
{
	memcpy(fake_flash, image, APP_SIZE);
}

/* FU_PLAN_BEGIN then the 145-byte header and body as FU_MAX_PAYLOAD-sized
 * FU_DATA frames, as host/fwtool.py's flash() streams it.
 * header_geometry_id and header_body_len go into the header as given,
 * separately from geometry_id/body_len bytes actually streamed below --
 * for testing a header that doesn't match what follows it. */
static void stream_plan_ex(const uint8_t *new_image, uint32_t header_geometry_id, uint32_t step_count,
                           uint32_t header_body_len, size_t body_len)
{
	uint8_t header[CHUNKY_PLAN_HEADER_LEN];

	memcpy(header, "CKP2", 4);
	header[4] = 2;
	put_test_u32(header + 5, header_geometry_id);
	put_test_u32(header + 9, step_count);
	put_test_u32(header + 13, header_body_len);
	memcpy(header + 17, new_image + APP_IMAGE_LEN, 128); /* the target's own descriptor */

	stream_frame(FU_PLAN_BEGIN, NULL, 0);
	for (size_t off = 0; off < sizeof header; off += FU_MAX_PAYLOAD) {
		size_t n = sizeof header - off < FU_MAX_PAYLOAD ? sizeof header - off : FU_MAX_PAYLOAD;
		stream_frame(FU_DATA, header + off, (uint16_t)n);
	}
	for (size_t off = 0; off < body_len; off += FU_MAX_PAYLOAD) {
		size_t n = body_len - off < FU_MAX_PAYLOAD ? body_len - off : FU_MAX_PAYLOAD;
		stream_frame(FU_DATA, plan_body + off, (uint16_t)n);
	}
}

static void stream_plan(const uint8_t *new_image, uint32_t step_count, size_t body_len)
{
	stream_plan_ex(new_image, FANNY_GEOMETRY_ID, step_count, (uint32_t)body_len, body_len);
}

static int failures;

#define CHECK(cond) do { \
	if (!(cond)) { \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		failures++; \
	} \
} while (0)

/* True if tx_buf's last frame (its last 9+ bytes) is an empty-payload
 * frame of the given type: magic, type, len=0, then its CRC. */
static bool last_frame_is(uint8_t type)
{
	uint8_t want[3] = { type, 0, 0 };
	uint32_t crc = crc32_buf(want, 3);
	uint8_t tail[9];

	if (tx_len < sizeof tail)
		return false;
	memcpy(tail, tx_buf + tx_len - sizeof tail, sizeof tail);
	return tail[0] == FU_MAGIC0 && tail[1] == FU_MAGIC1 && tail[2] == type &&
	       tail[3] == 0 && tail[4] == 0 && memcmp(tail + 5, &crc, 4) == 0;
}

static void run_update_recv(bool fault)
{
	rx_buf = stream;
	rx_len = stream_len;
	rx_pos = 0;
	tx_len = 0;
	starved_polls = 0;
	gpio_toggle_calls = 0;
	fake_now = 0;
	escape_reason = ESCAPE_NONE;

	if (!setjmp(escape))
		update_recv_run(fault);
}

int main(void)
{
	static const uint8_t payload[] = "pretend app binary bytes, not a real .bin";
	uint8_t valid_image[APP_SIZE];
	uint8_t bad_image[APP_SIZE];

	build_test_image(valid_image, payload, sizeof payload, 3u, 3u, FANNY_PRODUCT_ID, FANNY_GEOMETRY_ID);
	build_test_image(bad_image, payload, sizeof payload, 3u, 3u, FANNY_PRODUCT_ID, FANNY_GEOMETRY_ID);
	bad_image[0] ^= 0x01u; /* same seal, wrong image: fails fw_image_verify() */

	/* fault=true (boot_main.c's "no bootable app" path): blinks while it
	 * waits, same as a corrupted board sitting with no host connected. */
	stream_reset();
	run_update_recv(true);
	CHECK(escape_reason == ESCAPE_STARVED);
	CHECK(gpio_toggle_calls > 0);

	/* FU_MANIFEST: the reply is the SPEC.md 7 manifest of what's flashed,
	 * as FU_DATA frames then FU_ACK -- a hash per chunk, blank chunks as a
	 * bare tag, ACTIVE then the (same, in place) update slot. */
	seed_flash(valid_image);
	stream_reset();
	stream_frame(FU_MANIFEST, NULL, 0);
	run_update_recv(false);
	CHECK(escape_reason == ESCAPE_STARVED);
	{
		static uint8_t got[13 + 2 * FANNY_CHUNKS * 9], want[sizeof got];
		size_t got_len = 0, want_len = 13, p = 0;
		bool acked = false;

		while (p + 9 <= tx_len) { /* concatenate FU_DATA payloads up to FU_ACK */
			uint8_t type = tx_buf[p + 2];
			uint16_t n = (uint16_t)(tx_buf[p + 3] | (tx_buf[p + 4] << 8));

			if (type == FU_ACK) {
				acked = true;
				break;
			}
			memcpy(got + got_len, tx_buf + p + 5, n);
			got_len += n;
			p += 9u + n;
		}
		CHECK(acked);

		memcpy(want, "CKM2", 4);
		want[4] = 2;
		want[5] = 1;
		want[6] = CHUNKY_SCHEME_UNSIGNED;
		put_test_u32(want + 7, FANNY_GEOMETRY_ID);
		want[11] = (uint8_t)(FANNY_CHUNKS & 0xFFu);
		want[12] = (uint8_t)(FANNY_CHUNKS >> 8);
		for (uint32_t e = 0; e < 2u * FANNY_CHUNKS; e++) {
			const uint8_t *chunk = valid_image + (e % FANNY_CHUNKS) * FANNY_CHUNK_LEN;
			bool blank = true;

			for (uint32_t i = 0; i < FANNY_CHUNK_LEN; i++)
				blank = blank && chunk[i] == 0xFFu;
			if (blank) {
				want[want_len++] = CHUNKY_CHUNK_ENTRY_BLANK;
			} else {
				want[want_len++] = CHUNKY_CHUNK_ENTRY_HASH;
				format2_chunk_hash(chunk, FANNY_CHUNK_LEN, want + want_len);
				want_len += 8;
			}
		}
		CHECK(got_len == want_len);
		CHECK(memcmp(got, want, want_len) == 0);
	}

	/* A frame with a flipped CRC bit in the plan stream: refused before
	 * the header is even complete, so no flash is touched. */
	seed_flash(valid_image);
	stream_reset();
	stream_frame(FU_PLAN_BEGIN, NULL, 0);
	stream_frame(FU_DATA, valid_image, 64);
	stream[stream_len - 1] ^= 0x01u; /* last CRC byte of that DATA frame */
	run_update_recv(false);
	CHECK(escape_reason == ESCAPE_STARVED);
	CHECK(last_frame_is(FU_NAK));
	CHECK(memcmp(fake_flash, valid_image, sizeof valid_image) == 0);

	/* ---- plan apply (FU_PLAN_BEGIN, SPEC.md 5/8.4) ---- */

	{
		uint8_t payload2[sizeof payload];
		uint8_t valid_image_v2[APP_SIZE];
		uint32_t step_count;
		size_t body_len;

		memcpy(payload2, payload, sizeof payload);
		payload2[5] ^= 0x01u; /* a byte well inside block 0 */
		build_test_image(valid_image_v2, payload2, sizeof payload2, 4u, 4u, FANNY_PRODUCT_ID, FANNY_GEOMETRY_ID);

		/* 1. A full-coverage plan (every block) reproduces the target
		 * exactly, same as a full-image transfer would. */
		memset(fake_flash, 0xFF, sizeof fake_flash);
		stream_reset();
		body_len = build_full_plan_body(valid_image, &step_count);
		stream_plan(valid_image, step_count, body_len);
		run_update_recv(false);
		CHECK(escape_reason == ESCAPE_RESET);
		CHECK(last_frame_is(FU_ACK));
		CHECK(memcmp(fake_flash, valid_image, sizeof valid_image) == 0);
		CHECK(gpio_toggle_calls == 0); /* fault=false: no blink */

		/* 1b. Every step checks out but the resulting image doesn't match
		 * the sealed descriptor (same seal, one payload bit flipped):
		 * refused at the finish check, SPEC.md 6.3.2. */
		memset(fake_flash, 0xFF, sizeof fake_flash);
		stream_reset();
		body_len = build_full_plan_body(bad_image, &step_count);
		stream_plan(bad_image, step_count, body_len);
		run_update_recv(false);
		CHECK(escape_reason == ESCAPE_STARVED);
		CHECK(last_frame_is(FU_NAK));

		/* 2. A targeted plan from valid_image to valid_image_v2 (one byte
		 * in block 0 plus the descriptor's own block, always resealed)
		 * touches only those two blocks: the result matches the new
		 * target exactly, and an untouched middle block (20) is proven
		 * byte-identical to its *original* content, never rewritten. */
		seed_flash(valid_image);
		stream_reset();
		body_len = build_plan_body(valid_image, valid_image_v2, &step_count);
		CHECK(step_count == 2u * (1u + FANNY_CHUNKS_PER_BLOCK));
		stream_plan(valid_image_v2, step_count, body_len);
		run_update_recv(false);
		CHECK(escape_reason == ESCAPE_RESET);
		CHECK(last_frame_is(FU_ACK));
		CHECK(memcmp(fake_flash, valid_image_v2, sizeof valid_image_v2) == 0);
		CHECK(memcmp(fake_flash + 20u * FANNY_ERASE_LEN, valid_image + 20u * FANNY_ERASE_LEN, FANNY_ERASE_LEN) == 0);

		/* 3. A zero-step plan against an already-correct image is a
		 * no-op success: nothing to resend doesn't stall or NAK. */
		seed_flash(valid_image);
		stream_reset();
		stream_plan(valid_image, 0, 0);
		run_update_recv(false);
		CHECK(escape_reason == ESCAPE_RESET);
		CHECK(last_frame_is(FU_ACK));
		CHECK(memcmp(fake_flash, valid_image, sizeof valid_image) == 0);

		/* 4. A WRITE whose data was corrupted after its hash was computed:
		 * DataMismatch, NAK, partial apply left as-is (no revert, same as
		 * the full-image path's existing failure semantics). */
		seed_flash(valid_image);
		stream_reset();
		body_len = build_plan_body(valid_image, valid_image_v2, &step_count);
		plan_body[16] ^= 0x01u; /* first WRITE's data, offset 3 (ERASE) + 13 (WRITE head) */
		stream_plan(valid_image_v2, step_count, body_len);
		run_update_recv(false);
		CHECK(escape_reason == ESCAPE_STARVED); /* NAKed, then no next BEGIN ever comes */
		CHECK(last_frame_is(FU_NAK));

		/* 5. Steps whose positions don't strictly increase are refused
		 * (SPEC.md 5.4/6.2.6) before the offending step touches flash. */
		seed_flash(valid_image);
		stream_reset();
		{
			size_t len = 0;

			plan_append_erase(&len, 5);
			plan_append_erase(&len, 2); /* out of order: block 2 after block 5 */
			stream_plan_ex(valid_image, FANNY_GEOMETRY_ID, 2, (uint32_t)len, len);
		}
		run_update_recv(false);
		CHECK(escape_reason == ESCAPE_STARVED);
		CHECK(last_frame_is(FU_NAK));

		/* 6. A header body_len that doesn't match what the steps actually
		 * consume is refused at the finish check (SPEC.md 6.3.1), even
		 * though every individual step was otherwise well-formed. */
		seed_flash(valid_image);
		stream_reset();
		body_len = build_plan_body(valid_image, valid_image_v2, &step_count);
		stream_plan_ex(valid_image_v2, FANNY_GEOMETRY_ID, step_count, (uint32_t)body_len + 1u, body_len);
		run_update_recv(false);
		CHECK(escape_reason == ESCAPE_STARVED);
		CHECK(last_frame_is(FU_NAK));

		/* 7. A header whose geometry id doesn't match is refused outright,
		 * before any flash is touched. */
		seed_flash(valid_image);
		stream_reset();
		stream_plan_ex(valid_image, FANNY_GEOMETRY_ID + 1u, 0, 0, 0);
		run_update_recv(false);
		CHECK(escape_reason == ESCAPE_STARVED);
		CHECK(last_frame_is(FU_NAK));
		CHECK(memcmp(fake_flash, valid_image, sizeof valid_image) == 0); /* untouched */

		/* 8. COPY: chunk 4 (block 1) of the new image is old chunk 20
		 * (block 5), so the plan copies it from flash instead of sending
		 * its bytes, and the result still matches the new target. */
		{
			static uint8_t old_payload[24 * FANNY_CHUNK_LEN], new_payload[24 * FANNY_CHUNK_LEN];
			static uint8_t old_img[APP_SIZE], new_img[APP_SIZE];
			uint8_t hash[8];
			bool saw_copy = false;

			for (uint32_t k = 0; k < 24; k++)
				memset(old_payload + k * FANNY_CHUNK_LEN, (int)(k + 1), FANNY_CHUNK_LEN);
			memcpy(new_payload, old_payload, sizeof new_payload);
			memcpy(new_payload + 4 * FANNY_CHUNK_LEN, old_payload + 20 * FANNY_CHUNK_LEN, FANNY_CHUNK_LEN);
			build_test_image(old_img, old_payload, sizeof old_payload, 3u, 3u, FANNY_PRODUCT_ID, FANNY_GEOMETRY_ID);
			build_test_image(new_img, new_payload, sizeof new_payload, 4u, 4u, FANNY_PRODUCT_ID, FANNY_GEOMETRY_ID);

			seed_flash(old_img);
			stream_reset();
			body_len = build_plan_body(old_img, new_img, &step_count);
			for (size_t p = 0; p + 4 < body_len;) { /* look for COPY dst 4 src 20 */
				uint8_t op = plan_body[p];

				if (op == CHUNKY_STEP_COPY && plan_body[p + 1] == 4 && plan_body[p + 3] == 20)
					saw_copy = true;
				p += op == CHUNKY_STEP_ERASE ? 3u : op == CHUNKY_STEP_COPY ? 13u : 13u + FANNY_CHUNK_LEN;
			}
			CHECK(saw_copy);
			stream_plan(new_img, step_count, body_len);
			run_update_recv(false);
			CHECK(escape_reason == ESCAPE_RESET);
			CHECK(last_frame_is(FU_ACK));
			CHECK(memcmp(fake_flash, new_img, sizeof new_img) == 0);

			/* 9. A COPY whose source is in the same block as its
			 * destination is refused: that block's own ERASE already
			 * destroyed the source (SPEC.md 8.4 rule 1). */
			seed_flash(old_img);
			stream_reset();
			{
				size_t len = 0;

				format2_chunk_hash(old_img + 5 * FANNY_CHUNK_LEN, FANNY_CHUNK_LEN, hash);
				plan_append_erase(&len, 1);
				plan_append_copy(&len, 4, 5, hash); /* chunk 5 is block 1 too */
				stream_plan_ex(new_img, FANNY_GEOMETRY_ID, 2, (uint32_t)len, len);
			}
			run_update_recv(false);
			CHECK(escape_reason == ESCAPE_STARVED);
			CHECK(last_frame_is(FU_NAK));

			/* 10. A COPY whose source doesn't have the step's hash
			 * (SourceMismatch) is refused before programming. */
			seed_flash(old_img);
			stream_reset();
			{
				size_t len = 0;

				format2_chunk_hash(old_img + 20 * FANNY_CHUNK_LEN, FANNY_CHUNK_LEN, hash);
				hash[0] ^= 0x01u;
				plan_append_erase(&len, 1);
				plan_append_copy(&len, 4, 20, hash);
				stream_plan_ex(new_img, FANNY_GEOMETRY_ID, 2, (uint32_t)len, len);
			}
			run_update_recv(false);
			CHECK(escape_reason == ESCAPE_STARVED);
			CHECK(last_frame_is(FU_NAK));
			CHECK(fake_flash[4 * FANNY_CHUNK_LEN] == 0xFFu); /* erased, never programmed */
		}
	}

	if (failures) {
		printf("%d check(s) failed\n", failures);
		return 1;
	}
	printf("all update_recv tests passed\n");
	return 0;
}
