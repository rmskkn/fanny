/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Host-side tests for the command protocol and the pure conversion helpers.
 * Hardware modules are replaced by the fakes below.
 */
#include <stdio.h>
#include <string.h>

#include "autocurve.h"
#include "board.h"
#include "fan.h"
#include "fw_update.h"
#include "protocol.h"
#include "safety.h"
#include "tach.h"
#include "thermal.h"

/* ---- fakes ---- */

static unsigned duties[FAN_COUNT] = { 100, 100, 100, 100 };
static enum fan_mode modes[FAN_COUNT];
static unsigned dc_freqs[FAN_COUNT] = { 25, 25, 25, 25 };
static int host_seen;
static bool autocurve_on;
static bool host_check_enabled = true;

uint32_t millis(void) { return 0; }
bool fan_set_duty(unsigned ch, unsigned d) { duties[ch] = d; return true; }
bool fan_set_mode(unsigned ch, enum fan_mode m) { modes[ch] = m; return true; }
bool fan_set_dc_freq(unsigned ch, unsigned hz) { dc_freqs[ch] = hz; return true; }
unsigned fan_duty(unsigned ch) { return duties[ch]; }
enum fan_mode fan_mode(unsigned ch) { return modes[ch]; }
unsigned fan_dc_freq(unsigned ch) { return dc_freqs[ch]; }
unsigned tach_rpm(unsigned ch) { return 1200 + 30 * ch; }
unsigned thermal_ain_raw(unsigned k) { return 2048 + k; }
unsigned thermal_ain_mv(unsigned k) { return 1650 + k; }
unsigned thermal_v12_raw(void) { return 2988; }
unsigned thermal_v12_mv(void) { return 12050; }
unsigned thermal_vdda_mv(void) { return 3300; }
int thermal_mcu_temp_decic(void) { return -5; }
void safety_host_seen(void) { host_seen++; }
bool safety_failsafe_active(void) { return false; }
bool safety_fan_stalled(unsigned ch) { return ch == 3; }
void safety_set_host_check(bool enabled) { host_check_enabled = enabled; }
void autocurve_set(bool on) { autocurve_on = on; }
bool autocurve_active(void) { return autocurve_on; }
static int fw_update_starts;
void fw_update_start(void) { fw_update_starts++; }
static enum curve_status curve_stat[FAN_COUNT];
/* A fixed canned table stands in for whatever text was actually sent: this
 * file tests protocol dispatch, not curve parsing (test_autocurve.c covers
 * that), so the round-trip through emit_curve() only needs stable values. */
static const int fake_temp[2] = { 10, 20 };
static const unsigned fake_duty[2] = { 30, 40 };
const char *autocurve_set_curve(unsigned ch, const char *text)
{
	if (strcmp(text, "bad") == 0)
		return "bad point, want temp:duty";
	curve_stat[ch] = CURVE_OK;
	return NULL;
}
enum curve_status autocurve_curve_status(unsigned ch) { return curve_stat[ch]; }
unsigned autocurve_curve_count(unsigned ch) { (void)ch; return 2; }
int autocurve_curve_temp(unsigned ch, unsigned i) { (void)ch; return fake_temp[i]; }
unsigned autocurve_curve_duty(unsigned ch, unsigned i) { (void)ch; return fake_duty[i]; }
int autocurve_ntc_temp_c(unsigned ch, bool *valid)
{
	static const int temps[] = { 25, -7, 0, 0 };

	*valid = ch != 3;
	return temps[ch];
}

/* ---- harness ---- */

static char out[2048];
static int failures;

static void capture(const char *line)
{
	strcat(out, line);
	strcat(out, "\n");
}

static void run(const char *input)
{
	out[0] = '\0';
	for (const char *p = input; *p; p++)
		protocol_feed(*p);
}

#define CHECK(cond) do { \
	if (!(cond)) { \
		printf("FAIL %s:%d: %s\n  output: %s\n", __FILE__, __LINE__, #cond, out); \
		failures++; \
	} \
} while (0)

int main(void)
{
	protocol_init(capture);

	run("set 2 40\n");
	CHECK(strcmp(out, "ok\n") == 0);
	CHECK(duties[1] == 40 && duties[0] == 100);
	CHECK(host_seen == 1);

	run("set all 0\r\n");
	CHECK(strcmp(out, "ok\n") == 0);
	CHECK(duties[0] == 0 && duties[3] == 0);

	run("  set   3   70 \n");
	CHECK(strcmp(out, "ok\n") == 0);
	CHECK(duties[2] == 70 && duties[1] == 0);

	run("  mode   3   dc \n");
	CHECK(strcmp(out, "ok\n") == 0);
	CHECK(modes[2] == FAN_MODE_DC && modes[1] == FAN_MODE_PWM);

	run("dcfreq 3 100\n");
	CHECK(strcmp(out, "ok\n") == 0);
	CHECK(dc_freqs[2] == 100 && dc_freqs[1] == 25);
	run("dcfreq all 5\n");
	CHECK(strcmp(out, "ok\n") == 0);
	CHECK(dc_freqs[0] == 5 && dc_freqs[3] == 5);
	run("dcfreq all 1000\n");
	CHECK(strcmp(out, "ok\n") == 0);
	run("dcfreq 2 4\n");
	CHECK(strcmp(out, "err dcfreq must be 5-1000\n") == 0);
	run("dcfreq 2 1001\n");
	CHECK(strcmp(out, "err dcfreq must be 5-1000\n") == 0);
	CHECK(dc_freqs[1] == 1000); /* rejected values leave it unchanged */
	run("dcfreq 5 100\n");
	CHECK(strcmp(out, "err usage: dcfreq <1-4|all> <5-1000>\n") == 0);
	run("dcfreq 3 25\n");
	CHECK(strcmp(out, "ok\n") == 0);

	run("auto on\n");
	CHECK(strcmp(out, "ok\n") == 0);
	CHECK(autocurve_on && !host_check_enabled);
	run("auto off\n");
	CHECK(strcmp(out, "ok\n") == 0);
	CHECK(!autocurve_on && host_check_enabled);
	run("auto sideways\n");
	CHECK(strcmp(out, "err auto must be on or off\n") == 0);

	run("update\n");
	CHECK(out[0] == '\0'); /* no "ok": fw_update_start() never returns on real hardware */
	CHECK(fw_update_starts == 1);

	host_seen = 0;
	run("set 5 10\n");
	CHECK(strncmp(out, "err ", 4) == 0);
	run("set 1 101\n");
	CHECK(strcmp(out, "err duty must be 0-100\n") == 0);
	run("set 1 -1\n");
	CHECK(strncmp(out, "err ", 4) == 0);
	run("mode 1 fast\n");
	CHECK(strcmp(out, "err mode must be pwm or dc\n") == 0);
	run("mode 5 dc\n");
	CHECK(strncmp(out, "err ", 4) == 0);
	run("frobnicate\n");
	CHECK(strcmp(out, "err unknown command\n") == 0);
	run("set 1 2 3\n");
	CHECK(strcmp(out, "err too many arguments\n") == 0);
	CHECK(host_seen == 0); /* errors are not keepalives */

	run("\n");
	CHECK(out[0] == '\0');

	char longline[100];
	memset(longline, 'x', sizeof(longline) - 2);
	longline[sizeof(longline) - 2] = '\n';
	longline[sizeof(longline) - 1] = '\0';
	run(longline);
	CHECK(strcmp(out, "err line too long\n") == 0);
	run("ping\n"); /* parser recovers after overflow */
	CHECK(strcmp(out, "ok\n") == 0);

	run("curve 1 30:20,40:35,50:55,60:75,70:100\n");
	CHECK(strcmp(out, "ok\n") == 0);
	run("curve 2 bad\n");
	CHECK(strcmp(out, "err bad point, want temp:duty\n") == 0);
	CHECK(curve_stat[1] == CURVE_NONE); /* rejected table leaves it unset */
	run("curve 2\n"); /* query: rejected above, so still unset */
	CHECK(strcmp(out, "curve 2 none\nok\n") == 0);
	run("curve 5 30:20\n");
	CHECK(strncmp(out, "err ", 4) == 0);
	run("curve 5\n");
	CHECK(strncmp(out, "err ", 4) == 0);
	run("curve all 10:5\n");
	CHECK(strcmp(out, "ok\n") == 0);

	run("curve 1\n"); /* query: no points arg, echoes the stored table */
	CHECK(strcmp(out, "curve 1 10:30,20:40\nok\n") == 0);
	run("curve 2\n"); /* "curve all" above set it too */
	CHECK(strcmp(out, "curve 2 10:30,20:40\nok\n") == 0);

	run("get\n");
	CHECK(strstr(out, "fan 1 mode=pwm duty=0 rpm=1200 stall=0 curve=ok dcfreq=1000\n") != NULL);
	CHECK(strstr(out, "fan 2 mode=pwm duty=0 rpm=1230 stall=0 curve=ok dcfreq=1000\n") != NULL);
	CHECK(strstr(out, "fan 3 mode=dc duty=70 rpm=1260 stall=0 curve=ok dcfreq=25\n") != NULL);
	CHECK(strstr(out, "fan 4 mode=pwm duty=0 rpm=1290 stall=1 curve=ok dcfreq=1000\n") != NULL);
	CHECK(strstr(out, "ain 4 raw=2051 mv=1653\n") != NULL);
	CHECK(strstr(out, "v12 raw=2988 mv=12050\n") != NULL);
	CHECK(strstr(out, "ntc 1 temp=25\n") != NULL);
	CHECK(strstr(out, "ntc 2 temp=-7\n") != NULL);
	CHECK(strstr(out, "ntc 4 temp=NA\n") != NULL);
	CHECK(strstr(out, "mcu temp=-0.5\n") != NULL);
	CHECK(strstr(out, "failsafe=0\nauto=0\nok\n") != NULL);

	/* conversion helpers */
	CHECK(tach_calc_rpm(40, 1000000) == 1200);
	CHECK(tach_calc_rpm(0, 1000000) == 0);
	CHECK(tach_calc_rpm(5, 0) == 0);
	CHECK(thermal_vdda_from_vref(1489) == 3300);
	CHECK(thermal_raw_to_mv(4095, 3300) == 3300);
	CHECK(thermal_mcu_decic(1430) == 250);
	CHECK(thermal_mcu_decic(1344) == 450);

	if (failures) {
		printf("%d check(s) failed\n", failures);
		return 1;
	}
	printf("all protocol tests passed\n");
	return 0;
}
