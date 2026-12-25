/* SPDX-License-Identifier: GPL-3.0-only */
/* Tunable behavior knobs, gathered in one place. Hardware addresses,
 * protocol/buffer sizes, and values derived from the clock or a table are
 * not here; they stay next to the code that depends on them. */
#ifndef CONFIG_H
#define CONFIG_H

/* autocurve.c */
/* Readings this close to either rail mean the sensor is open or shorted,
 * not a real temperature. */
#define AIN_RAW_MIN_VALID 20u
#define AIN_RAW_MAX_VALID 4075u
#define UPDATE_INTERVAL_MS 1000u
#define CURVE_TEMP_MIN_C 0
#define CURVE_TEMP_MAX_C 200
/* Bounded by protocol.c's LINE_MAX: "curve 1 " plus this many "-40:100,"
 * points must fit in one line. */
#define MAX_CURVE_POINTS 6u

/* tach.h / tach.c */
#define TACH_PULSES_PER_REV 2u /* Intel 4-wire fan spec */
#define TACH_WINDOW_US      1000000u

/* fan.c: a stopped fan may not start at a low duty, so start it at
 * FAN_KICK_PCT for FAN_KICK_MS before dropping to the requested duty. */
#define FAN_KICK_PCT 30u
#define FAN_KICK_MS  2000u

/* thermal.c */
/* 12 V divider: 10k over 3.3k. */
#define V12_DIV_NUM 133u
#define V12_DIV_DEN 33u
/* IIR filter: acc holds 2^FILTER_SHIFT times the average. ~16 ms time constant. */
#define FILTER_SHIFT 4

/* safety.h / safety.c */
#define SAFETY_HOST_TIMEOUT_MS 20000u
#define SAFETY_STALL_S         3u

/* pwm.c: NF-P12 PWM neither starts nor keeps running below ~10 % real duty,
 * so 1..100 % is mapped linearly onto 10..100 %; 0 % stays off. */
#define PWM_MIN_PCT 10u

/* pwm.c / fan.c: dc-mode supply chop frequency, per channel, set with the
 * `dcfreq` command. At 25 kHz a 3-pin fan's input capacitor stays charged
 * and the fan runs near full speed at any duty above its stall point, so dc
 * mode chops slowly in software (PWM_DC_TICK_HZ ticks). The best value
 * depends on the fan. MAX keeps at least 10 ticks (10 % steps) per period. */
#define DC_FREQ_DEFAULT_HZ 25u
#define DC_FREQ_MIN_HZ     5u
#define DC_FREQ_MAX_HZ     1000u
/* tach.c: a chopped dc-mode fan has no steady tach signal, so every
 * STRETCH_EVERY_MS its supply is held on (pulse stretching) until
 * STRETCH_EDGES tach edges arrive or STRETCH_MAX_MS passes. RPM comes from
 * the edge spacing, skipping the first BLANK_US while the fan powers up. */
#define DC_TACH_STRETCH_EVERY_MS 2000u
#define DC_TACH_STRETCH_MAX_MS   500u
#define DC_TACH_STRETCH_EDGES    3u
#define DC_TACH_BLANK_US         1000u

#endif
