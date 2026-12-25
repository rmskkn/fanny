/* SPDX-License-Identifier: GPL-3.0-only */
/* Timer and GPIO outputs for the fan control paths. Duty is in percent, 0..100. */
#ifndef PWM_H
#define PWM_H

#include <stdbool.h>

/* Rate pwm_dc_tick() must be called at (Core/main.c's SysTick). */
#define PWM_DC_TICK_HZ 10000u

/* Starts the signal timer at 100 % on every channel and DC-mode enable low, then hands the pins to them. */
void pwm_init(void);

/*
 * Channel duty. pwm mode: 4-pin fan PWM line duty as seen by the fan (high
 * time), TIM4, 25 kHz. dc mode: motor supply on-time, chopped at
 * pwm_set_dc_freq()'s rate by pwm_dc_tick() (see hardware/3pin_dc_mode_plan.md).
 */
void pwm_set_signal(unsigned ch, unsigned pct);

/*
 * false = pwm mode: chop path blocked (Q_en off), Q_hs stays on via R_gpd.
 * true = dc mode: TIM4 holds Q_inv on and pwm_dc_tick() chops Q_hs through
 * Q_en (FANn_DCEN) at pwm_set_signal()'s duty.
 */
void pwm_set_dc_enable(unsigned ch, bool enable);

/* dc-mode chop frequency in Hz, 1..PWM_DC_TICK_HZ (caller range-checks). */
void pwm_set_dc_freq(unsigned ch, unsigned hz);

/* Software chop of FANn_DCEN for dc-mode channels. Call at PWM_DC_TICK_HZ. */
void pwm_dc_tick(void);

/* True if ch is in dc mode and its supply is switching (duty below 100 %). */
bool pwm_dc_chopping(unsigned ch);

/* Holds ch's supply on (tach pulse stretching) while true. Call from the
 * SysTick ISR, like pwm_dc_tick(). */
void pwm_dc_hold(unsigned ch, bool hold);

#endif
