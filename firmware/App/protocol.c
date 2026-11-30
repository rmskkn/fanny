/* SPDX-License-Identifier: GPL-3.0-only */
#include <stdbool.h>
#include <string.h>

#include "autocurve.h"
#include "board.h"
#include "fan.h"
#include "fw_update.h"
#include "protocol.h"
#include "safety.h"
#include "tach.h"
#include "thermal.h"

#define FW_VERSION "fanctl 2.1"
/* Build identity, not the wire-protocol version above: "fanny_<x.y.z>_<git
 * hash>", injected by firmware/Makefile's $(FANNY_VERSION) (git describe's
 * nearest tag + the short commit hash) for the real target build. Host
 * builds (make test, make analyze) get this fallback instead -- they don't
 * need, and shouldn't force, a git-derived string. */
#ifndef FANNY_VERSION_STRING
#define FANNY_VERSION_STRING "fanny_0.0.0_unknown"
#endif
#define LINE_MAX   64
#define MAX_ARGS   3

static protocol_emit_fn emit;
static char line[LINE_MAX];
static unsigned line_len;
static bool line_overflow;
static bool activity_flag;

static char *put_str(char *p, const char *s)
{
	while (*s)
		*p++ = *s++;
	/* cppcheck can't see that p only ever gets written through, never
	 * read, so it mistakes the caller's uninitialized scratch buffer
	 * for an uninitialized pointer. */
	// cppcheck-suppress uninitvar
	return p;
}

static char *put_uint(char *p, unsigned v)
{
	char tmp[10];
	int n = 0;

	do {
		tmp[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	while (n)
		*p++ = tmp[--n];
	return p;
}

static char *put_kv(char *p, const char *key, unsigned v)
{
	*p++ = ' ';
	p = put_str(p, key);
	*p++ = '=';
	return put_uint(p, v);
}

static bool parse_uint(const char *s, unsigned *out)
{
	unsigned v = 0;

	if (!*s)
		return false;
	for (; *s; s++) {
		if (*s < '0' || *s > '9' || v > 100000)
			return false;
		v = v * 10 + (unsigned)(*s - '0');
	}
	*out = v;
	return true;
}

/* "1".."4" selects one channel, "all" selects every channel. Range is [*first, *last). */
static bool parse_channels(const char *s, unsigned *first, unsigned *last)
{
	unsigned n;

	if (strcmp(s, "all") == 0) {
		*first = 0;
		*last = FAN_COUNT;
		return true;
	}
	if (!parse_uint(s, &n) || n < 1 || n > FAN_COUNT)
		return false;
	*first = n - 1;
	*last = n;
	return true;
}

static void cmd_get(void)
{
	char out[LINE_MAX];
	char *p;

	for (unsigned ch = 0; ch < FAN_COUNT; ch++) {
		p = put_str(out, "fan ");
		p = put_uint(p, ch + 1);
		p = put_str(p, fan_mode(ch) == FAN_MODE_PWM ? " mode=pwm" : " mode=dc");
		p = put_kv(p, "duty", fan_duty(ch));
		p = put_kv(p, "rpm", tach_rpm(ch));
		p = put_kv(p, "stall", safety_fan_stalled(ch));
		p = put_str(p, " curve=");
		switch (autocurve_curve_status(ch)) {
		case CURVE_OK:
			p = put_str(p, "ok");
			break;
		case CURVE_BAD:
			p = put_str(p, "bad");
			break;
		default:
			p = put_str(p, "none");
			break;
		}
		*p = '\0';
		emit(out);
	}
	for (unsigned k = 0; k < AIN_COUNT; k++) {
		p = put_str(out, "ain ");
		p = put_uint(p, k + 1);
		p = put_kv(p, "raw", thermal_ain_raw(k));
		p = put_kv(p, "mv", thermal_ain_mv(k));
		*p = '\0';
		emit(out);
	}
	for (unsigned k = 0; k < AIN_COUNT; k++) {
		bool valid;
		int temp = autocurve_ntc_temp_c(k, &valid);

		p = put_str(out, "ntc ");
		p = put_uint(p, k + 1);
		p = put_str(p, " temp=");
		if (valid) {
			if (temp < 0) {
				*p++ = '-';
				temp = -temp;
			}
			p = put_uint(p, (unsigned)temp);
		} else {
			p = put_str(p, "NA");
		}
		*p = '\0';
		emit(out);
	}

	p = put_str(out, "v12");
	p = put_kv(p, "raw", thermal_v12_raw());
	p = put_kv(p, "mv", thermal_v12_mv());
	*p = '\0';
	emit(out);

	p = put_str(out, "vdda");
	p = put_kv(p, "mv", thermal_vdda_mv());
	*p = '\0';
	emit(out);

	int t = thermal_mcu_temp_decic();
	p = put_str(out, "mcu temp=");
	if (t < 0) {
		*p++ = '-';
		t = -t;
	}
	p = put_uint(p, (unsigned)t / 10);
	*p++ = '.';
	p = put_uint(p, (unsigned)t % 10);
	*p = '\0';
	emit(out);

	p = put_str(out, "failsafe");
	*p++ = '=';
	p = put_uint(p, safety_failsafe_active());
	*p = '\0';
	emit(out);

	p = put_str(out, "auto");
	*p++ = '=';
	p = put_uint(p, autocurve_active());
	*p = '\0';
	emit(out);
}

static const char *cmd_set(char **argv, int argc)
{
	unsigned first, last, duty;

	if (argc != 3 || !parse_channels(argv[1], &first, &last))
		return "usage: set <1-4|all> <0-100>";
	if (!parse_uint(argv[2], &duty) || duty > 100)
		return "duty must be 0-100";
	for (unsigned ch = first; ch < last; ch++)
		fan_set_duty(ch, duty);
	return NULL;
}

static const char *cmd_mode(char **argv, int argc)
{
	unsigned first, last;
	enum fan_mode mode;

	if (argc != 3 || !parse_channels(argv[1], &first, &last))
		return "usage: mode <1-4|all> pwm|dc";
	if (strcmp(argv[2], "pwm") == 0)
		mode = FAN_MODE_PWM;
	else if (strcmp(argv[2], "dc") == 0)
		mode = FAN_MODE_DC;
	else
		return "mode must be pwm or dc";
	for (unsigned ch = first; ch < last; ch++)
		fan_set_mode(ch, mode);
	return NULL;
}

/* Emits "curve <ch+1> <temp:duty,...>" for ch's stored table, or
 * "curve <ch+1> none"/"bad" when it is not usable, so a caller can send
 * this straight back as a `curve ch temp:duty,...` command. */
static void emit_curve(unsigned ch)
{
	char out[LINE_MAX];
	char *p = put_str(out, "curve ");
	const char *end = out + sizeof(out) - 1; /* leave room for the '\0' */
	enum curve_status status = autocurve_curve_status(ch);

	p = put_uint(p, ch + 1);
	*p++ = ' ';
	if (status != CURVE_OK) {
		p = put_str(p, status == CURVE_BAD ? "bad" : "none");
	} else {
		unsigned n = autocurve_curve_count(ch);

		for (unsigned i = 0; i < n; i++) {
			int temp = autocurve_curve_temp(ch, i);

			/* Worst case per point: ',' '-' 5 digits ':' 3 digits.
			 * Only reachable if a corrupted table coincidentally
			 * passed its CRC check; stop short rather than
			 * overflow `out` on whatever garbage is in it. */
			if (end - p < 11)
				break;
			if (i)
				*p++ = ',';
			if (temp < 0) {
				*p++ = '-';
				temp = -temp;
			}
			p = put_uint(p, (unsigned)temp);
			*p++ = ':';
			p = put_uint(p, autocurve_curve_duty(ch, i));
		}
	}
	*p = '\0';
	emit(out);
}

static const char *cmd_curve(char **argv, int argc)
{
	unsigned first, last;

	if ((argc != 2 && argc != 3) || !parse_channels(argv[1], &first, &last))
		return "usage: curve <1-4|all> [temp:duty,...]";
	if (argc == 2) {
		for (unsigned ch = first; ch < last; ch++)
			emit_curve(ch);
		return NULL;
	}
	for (unsigned ch = first; ch < last; ch++) {
		const char *err = autocurve_set_curve(ch, argv[2]);

		if (err)
			return err;
	}
	return NULL;
}

static const char *cmd_auto(char **argv, int argc)
{
	bool on;

	if (argc != 2)
		return "usage: auto on|off";
	if (strcmp(argv[1], "on") == 0)
		on = true;
	else if (strcmp(argv[1], "off") == 0)
		on = false;
	else
		return "auto must be on or off";
	autocurve_set(on);
	safety_set_host_check(!on);
	return NULL;
}

void protocol_exec(char *s)
{
	char *argv[MAX_ARGS];
	int argc = 0;
	const char *err = NULL;

	while (*s) {
		while (*s == ' ' || *s == '\t')
			*s++ = '\0';
		if (!*s)
			break;
		if (argc == MAX_ARGS) {
			emit("err too many arguments");
			return;
		}
		argv[argc++] = s;
		while (*s && *s != ' ' && *s != '\t')
			s++;
	}
	if (argc == 0)
		return;

	if (strcmp(argv[0], "update") == 0 && argc == 1) {
		/* Resets into the bootloader's update receiver (App/fw_update.c):
		 * never returns, so there is no "ok" to send. */
		fw_update_start();
		return;
	}

	if (strcmp(argv[0], "get") == 0 && argc == 1) {
		cmd_get();
	} else if (strcmp(argv[0], "set") == 0) {
		err = cmd_set(argv, argc);
	} else if (strcmp(argv[0], "mode") == 0) {
		err = cmd_mode(argv, argc);
	} else if (strcmp(argv[0], "curve") == 0) {
		err = cmd_curve(argv, argc);
	} else if (strcmp(argv[0], "auto") == 0) {
		err = cmd_auto(argv, argc);
	} else if (strcmp(argv[0], "ping") == 0 && argc == 1) {
	} else if (strcmp(argv[0], "version") == 0 && argc == 1) {
		emit(FW_VERSION);
	} else if (strcmp(argv[0], "fwver") == 0 && argc == 1) {
		emit(FANNY_VERSION_STRING);
	} else if (strcmp(argv[0], "help") == 0 && argc == 1) {
		emit("get | set <1-4|all> <0-100> | mode <1-4|all> pwm|dc | "
		     "curve <1-4|all> [t:d,...] | auto on|off | update | ping | version | fwver");
	} else {
		err = "unknown command";
	}

	if (err) {
		char out[LINE_MAX];
		char *p = put_str(out, "err ");

		p = put_str(p, err);
		*p = '\0';
		emit(out);
		return;
	}
	safety_host_seen();
	emit("ok");
}

void protocol_init(protocol_emit_fn fn)
{
	emit = fn;
	line_len = 0;
	line_overflow = false;
}

void protocol_feed(char c)
{
	if (c == '\r')
		return;
	if (c != '\n') {
		if (line_len < LINE_MAX - 1)
			line[line_len++] = c;
		else
			line_overflow = true;
		return;
	}

	line[line_len] = '\0';
	if (line_overflow)
		emit("err line too long");
	else
		protocol_exec(line);
	line_len = 0;
	line_overflow = false;
	activity_flag = true;
}

bool protocol_activity_pending(void)
{
	bool pending = activity_flag;

	activity_flag = false;
	return pending;
}
