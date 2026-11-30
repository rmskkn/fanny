/* SPDX-License-Identifier: GPL-3.0-only */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <libopencm3/cm3/scb.h>
#include <libopencm3/stm32/gpio.h>
#include <libopencm3/stm32/rcc.h>

#include "board.h"
#include "boot_state.h"
#include "chunky_format.h"
#include "flash_layout.h"
#include "flash_port_stm32.h"
#include "format2.h"
#include "fw_image.h"
#include "update_recv.h"
#include "usb_cdc.h"
#include "util.h" /* chunky_bootloader/lib/util.h: crc32_buf(), geometry-free */

/* FU_PLAN_BEGIN then FU_DATA frames carry a chunky plan (SPEC.md 5).
 * FU_MANIFEST (TEMPORARY, see send_manifest()) returns FU_DATA then FU_ACK.
 * Type 1, the old raw-image begin, stays unused so an old host is ignored. */
#define FU_MAGIC0 0xA5
#define FU_MAGIC1 0x5A
#define FU_MAX_PAYLOAD 256
enum { FU_DATA = 2, FU_ACK = 3, FU_NAK = 4, FU_PLAN_BEGIN = 5, FU_MANIFEST = 6 };

/* PC13 (active low), same cadence as App/safety.c's host-timeout failsafe
 * (README.md's "Failsafe behaviour" table): a fast, even blink reads as a
 * fault from across a room, unlike the app's comms-activity flicker. Only
 * armed when update_recv_run(true) ran because fw_image_verify() failed --
 * not for a plain host-requested update, where the app was fine. */
#define FAULT_BLINK_MS 150
static bool g_fault_blink;

static uint8_t rx_byte(void)
{
	uint8_t c;

	for (;;) {
		usb_cdc_poll();
		if (usb_cdc_getc(&c))
			return c;
		if (g_fault_blink) {
			static uint32_t toggled_at;
			uint32_t now = millis();

			if (ms_since(toggled_at, now) >= FAULT_BLINK_MS) {
				gpio_toggle(GPIOC, GPIO13);
				toggled_at = now;
			}
		}
	}
}

static int recv_frame(uint8_t *type, uint8_t *payload, uint16_t *len)
{
	uint8_t hdr[3]; /* type, len lo, len hi -- magic is read separately */
	uint8_t crc_buf[4];
	uint8_t chk[3 + FU_MAX_PAYLOAD];
	uint32_t want, got;

	if (rx_byte() != FU_MAGIC0)
		return -1;
	if (rx_byte() != FU_MAGIC1)
		return -1;
	hdr[0] = rx_byte();
	hdr[1] = rx_byte();
	hdr[2] = rx_byte();
	*type = hdr[0];
	*len = (uint16_t)(hdr[1] | ((uint16_t)hdr[2] << 8));
	if (*len > FU_MAX_PAYLOAD)
		return -1;
	for (uint16_t i = 0; i < *len; i++)
		payload[i] = rx_byte();
	for (int i = 0; i < 4; i++)
		crc_buf[i] = rx_byte();

	memcpy(chk, hdr, 3);
	if (*len)
		memcpy(chk + 3, payload, *len);
	got = crc32_buf(chk, 3u + *len);
	memcpy(&want, crc_buf, 4);
	return got == want ? 0 : -1;
}

static void send_frame(uint8_t type, const void *payload, uint16_t len)
{
	uint8_t hdr[5];
	uint8_t chk[3 + FU_MAX_PAYLOAD];
	uint32_t crc;
	uint8_t crc_buf[4];

	hdr[0] = FU_MAGIC0;
	hdr[1] = FU_MAGIC1;
	hdr[2] = type;
	hdr[3] = (uint8_t)(len & 0xFFu);
	hdr[4] = (uint8_t)(len >> 8);
	memcpy(chk, hdr + 2, 3);
	if (len)
		memcpy(chk + 3, payload, len);
	crc = crc32_buf(chk, 3u + len);
	memcpy(crc_buf, &crc, 4);

	usb_cdc_write_bytes(hdr, sizeof hdr);
	if (len)
		usb_cdc_write_bytes(payload, len);
	usb_cdc_write_bytes(crc_buf, sizeof crc_buf);
}

/* TEMPORARY: lets the host plan against untracked debug builds. Normal
 * flow: the server diffs known release versions, the device only gets the
 * plan. SPEC.md 7 layout; in place the second half repeats the first. */
static void send_manifest(void)
{
	uint8_t out[FU_MAX_PAYLOAD];
	uint8_t chunk[FANNY_CHUNK_LEN];
	uint16_t n = 0;

	memcpy(out, "CKM2", 4);
	out[4] = 2u;                       /* format */
	out[5] = 1u;                       /* backend: the bootloader copies */
	out[6] = CHUNKY_SCHEME_UNSIGNED;
	out[7] = (uint8_t)(FANNY_GEOMETRY_ID & 0xFFu);
	out[8] = (uint8_t)((FANNY_GEOMETRY_ID >> 8) & 0xFFu);
	out[9] = (uint8_t)((FANNY_GEOMETRY_ID >> 16) & 0xFFu);
	out[10] = (uint8_t)(FANNY_GEOMETRY_ID >> 24);
	out[11] = (uint8_t)(FANNY_CHUNKS & 0xFFu);
	out[12] = (uint8_t)(FANNY_CHUNKS >> 8);
	n = 13;

	for (uint32_t e = 0; e < 2u * FANNY_CHUNKS; e++) {
		bool blank = true;

		flash_image_read(APP_BASE + (e % FANNY_CHUNKS) * FANNY_CHUNK_LEN, chunk, sizeof chunk);
		for (uint16_t b = 0; b < sizeof chunk; b++) {
			if (chunk[b] != 0xFFu) {
				blank = false;
				break;
			}
		}
		if (n + 9u > sizeof out) {
			send_frame(FU_DATA, out, n);
			n = 0;
		}
		if (blank) {
			out[n++] = CHUNKY_CHUNK_ENTRY_BLANK;
		} else {
			out[n++] = CHUNKY_CHUNK_ENTRY_HASH;
			format2_chunk_hash(chunk, sizeof chunk, out + n);
			n += 8;
		}
	}
	send_frame(FU_DATA, out, n);
	send_frame(FU_ACK, NULL, 0);
}

/* Unwraps FU_DATA frames into a continuous byte stream for the plan
 * decoder below, never buffering more than one frame's payload at a
 * time -- same role rx_byte() plays for the frame layer itself. */
struct plan_src {
	uint8_t buf[FU_MAX_PAYLOAD];
	uint16_t len;
	uint16_t pos;
};

static bool plan_byte(struct plan_src *s, uint8_t *out)
{
	uint8_t type;

	while (s->pos >= s->len) {
		if (recv_frame(&type, s->buf, &s->len) < 0 || type != FU_DATA)
			return false;
		s->pos = 0;
		if (s->len == 0)
			return false; /* an empty FU_DATA frame can't make progress */
	}
	*out = s->buf[s->pos++];
	return true;
}

static bool plan_read(struct plan_src *s, uint8_t *dst, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (!plan_byte(s, &dst[i]))
			return false;
	}
	return true;
}

/* SPEC.md 6.2.7: program a chunk only if it reads blank, then read it
 * back and check the step's hash. */
static bool program_chunk(uint16_t dst, const uint8_t *data, const uint8_t *hash)
{
	uint32_t addr = APP_BASE + (uint32_t)dst * FANNY_CHUNK_LEN;
	uint8_t cur[FANNY_CHUNK_LEN];
	uint8_t got[8];

	flash_image_read(addr, cur, sizeof cur);
	for (uint16_t b = 0; b < sizeof cur; b++) {
		if (cur[b] != 0xFFu)
			return false; /* NotBlank */
	}
	flash_image_write(addr, data, FANNY_CHUNK_LEN);
	flash_image_read(addr, cur, sizeof cur);
	format2_chunk_hash(cur, sizeof cur, got);
	return memcmp(got, hash, sizeof got) == 0; /* VerifyFailed */
}

/* Streams and applies a chunky-style delta plan (SPEC.md 5, 8.4) step by
 * step as it arrives: the whole body doesn't fit in RAM, so
 * format2_plan_walk() (one in-memory buffer) isn't usable here. COPY reads
 * its source from this same slot, so it must come from a block after the
 * destination's -- one no earlier step has erased yet (SPEC.md 8.4 rule 1). */
static bool run_plan_apply(void)
{
	struct plan_src src = { 0 };
	uint8_t header[CHUNKY_PLAN_HEADER_LEN];
	chunky_plan_header_view_t h;
	chunky_descriptor_body_view_t body;
	uint32_t step_count, body_len, consumed, i;
	long long last_pos = -1;

	if (!plan_read(&src, header, sizeof header))
		return false;
	if (chunky_plan_header_view(header, sizeof header, &h) != 0)
		return false;
	if (memcmp(chunky_plan_header_magic(h), "CKP2", CHUNKY_PLAN_HEADER_MAGIC_COUNT) != 0)
		return false;
	if (chunky_plan_header_format(h) != 2u)
		return false;
	if (chunky_plan_header_geometry_id(h) != FANNY_GEOMETRY_ID)
		return false;

	step_count = chunky_plan_header_step_count(h);
	body_len = chunky_plan_header_body_len(h);
	if (step_count > (uint32_t)FANNY_BLOCKS + (uint32_t)FANNY_CHUNKS)
		return false;
	if (body_len > (uint32_t)FANNY_BLOCKS * 3u + (uint32_t)FANNY_CHUNKS * (13u + FANNY_CHUNK_LEN))
		return false;
	if (format2_descriptor_verify(chunky_plan_header_descriptor(h), FANNY_GEOMETRY_ID,
	                               FANNY_PRODUCT_ID, 0u, (uint32_t)APP_IMAGE_LEN, &body) != FORMAT2_OK)
		return false;

	consumed = 0;
	for (i = 0; i < step_count; i++) {
		uint8_t op;
		long long pos;

		if (!plan_read(&src, &op, 1))
			return false;
		consumed += 1;

		if (op == CHUNKY_STEP_ERASE) {
			uint8_t head[2];
			uint16_t block;

			if (!plan_read(&src, head, sizeof head))
				return false;
			consumed += sizeof head;

			block = (uint16_t)(head[0] | ((uint16_t)head[1] << 8));
			if (block >= FANNY_BLOCKS)
				return false;
			pos = 2ll * block * FANNY_CHUNKS_PER_BLOCK;
			if (pos <= last_pos)
				return false;
			last_pos = pos;

			flash_image_erase(APP_BASE + (uint32_t)block * FANNY_ERASE_LEN, FANNY_ERASE_LEN);
		} else if (op == CHUNKY_STEP_WRITE || op == CHUNKY_STEP_COPY) {
			/* dst u16, then WRITE's count or COPY's src u16, then hash[8] */
			uint8_t head[12];
			uint8_t data[FANNY_CHUNK_LEN];
			uint8_t got_hash[8];
			uint16_t dst, arg;

			if (!plan_read(&src, head, sizeof head))
				return false;
			consumed += sizeof head;

			dst = (uint16_t)(head[0] | ((uint16_t)head[1] << 8));
			arg = (uint16_t)(head[2] | ((uint16_t)head[3] << 8));
			if (dst >= FANNY_CHUNKS)
				return false;
			pos = 2ll * dst + 1;
			if (pos <= last_pos)
				return false;
			last_pos = pos;

			if (op == CHUNKY_STEP_WRITE) {
				if (arg != FANNY_CHUNK_LEN)
					return false; /* SPEC.md 5.3: refuse before reading any data */
				if (!plan_read(&src, data, sizeof data))
					return false;
				consumed += sizeof data;
			} else {
				if (arg >= FANNY_CHUNKS ||
				    arg / FANNY_CHUNKS_PER_BLOCK <= dst / FANNY_CHUNKS_PER_BLOCK)
					return false; /* source not in a still-intact later block */
				flash_image_read(APP_BASE + (uint32_t)arg * FANNY_CHUNK_LEN, data, sizeof data);
			}

			format2_chunk_hash(data, sizeof data, got_hash);
			if (memcmp(got_hash, head + 4, sizeof got_hash) != 0)
				return false; /* DataMismatch / SourceMismatch */
			if (!program_chunk(dst, data, head + 4))
				return false;
		} else {
			return false; /* unknown op: refuse, never guess */
		}

		if (consumed > body_len)
			return false;
	}

	return consumed == body_len && fw_image_verify(NULL);
}

void update_recv_run(bool fault)
{
	g_fault_blink = fault;
	rcc_periph_clock_enable(RCC_GPIOC);
	gpio_set(GPIOC, GPIO13);
	gpio_set_mode(GPIOC, GPIO_MODE_OUTPUT_2_MHZ, GPIO_CNF_OUTPUT_PUSHPULL, GPIO13);

	usb_cdc_init();

	for (;;) {
		uint8_t type;
		uint8_t payload[FU_MAX_PAYLOAD];
		uint16_t len;

		if (recv_frame(&type, payload, &len) < 0)
			continue;
		if (type == FU_MANIFEST) {
			send_manifest();
			continue;
		}
		if (type != FU_PLAN_BEGIN)
			continue;

		if (run_plan_apply()) {
			send_frame(FU_ACK, NULL, 0);
			/* Let the ACK actually reach the host before detaching. */
			for (uint32_t t0 = millis(); ms_since(t0, millis()) < 5;)
				usb_cdc_poll();
			g_boot_state.fail_magic = 0;
			usb_cdc_detach();
			scb_reset_system();
		}
		send_frame(FU_NAK, NULL, 0);
		/* loop back: wait for another FU_PLAN_BEGIN */
	}
}
