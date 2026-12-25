/* SPDX-License-Identifier: GPL-3.0-only */
#include <libopencm3/stm32/gpio.h>
#include <libopencm3/stm32/rcc.h>
#include <libopencm3/stm32/timer.h>

#include "board.h"
#include "config.h"
#include "pwm.h"

/* Timer clock is 72 MHz (APB1 x2). */
#define SIGNAL_PERIOD (72000000u / 25000u)        /* 25 kHz per Intel 4-wire fan spec */

/*
 * TIM4_CH1 (PB6) and TIM4_CH3 (PB8) are crossed on the PCB: PB6 drives the
 * FAN3 header and PB8 drives the FAN1 header. This array maps fan index
 * (0-based, fan N = index N-1) to the TIM4 channel that actually reaches
 * that fan's header; see hardware/kicad schematic nets FANn_PWM_OUT.
 */
static const enum tim_oc_id oc[FAN_COUNT] = { TIM_OC3, TIM_OC2, TIM_OC1, TIM_OC4 };

/* FANn_DCEN, in fan order (board.h). Gates Q_inv's drive; see 3pin_dc_mode_plan.md. */
static const uint32_t dcen_port[FAN_COUNT] = { GPIOA, GPIOA, GPIOA, GPIOB };
static const uint16_t dcen_pin[FAN_COUNT]  = { GPIO6, GPIO7, GPIO8, GPIO1 };

static unsigned signal_pct[FAN_COUNT];
/* Shared with pwm_dc_tick() (SysTick ISR). */
static volatile bool dc_enabled[FAN_COUNT];
static volatile unsigned dc_period_ticks[FAN_COUNT];
static volatile unsigned dc_on_ticks[FAN_COUNT];
static unsigned dc_phase[FAN_COUNT]; /* ISR only */
static bool dc_hold[FAN_COUNT];      /* ISR only, see pwm_dc_hold() */

static void timer_start(uint32_t tim, uint32_t period, const enum tim_oc_id *ocs)
{
	timer_set_mode(tim, TIM_CR1_CKD_CK_INT, TIM_CR1_CMS_EDGE, TIM_CR1_DIR_UP);
	timer_set_prescaler(tim, 0);
	timer_set_period(tim, period - 1);
	timer_enable_preload(tim);
	for (unsigned ch = 0; ch < FAN_COUNT; ch++) {
		timer_set_oc_mode(tim, ocs[ch], TIM_OCM_PWM2);
		timer_enable_oc_preload(tim, ocs[ch]);
		timer_set_oc_value(tim, ocs[ch], period); /* 100 % */
		timer_enable_oc_output(tim, ocs[ch]);
	}
	timer_generate_event(tim, TIM_EGR_UG);
	timer_enable_counter(tim);
}

void pwm_init(void)
{
	rcc_periph_clock_enable(RCC_GPIOA);
	rcc_periph_clock_enable(RCC_GPIOB);
	rcc_periph_clock_enable(RCC_TIM4);

	/*
	 * PWM2: output high while CNT >= CCR. The BSS138 signal transistor
	 * inverts once, so the fan's PWM line is high for CCR/period, i.e. the
	 * requested duty. The same net also drives the motor switch's Q_inv
	 * gate; FANn_DCEN decides whether that drive reaches Q_hs (see
	 * 3pin_dc_mode_plan.md).
	 */
	timer_start(TIM4, SIGNAL_PERIOD, oc);

	/* Only now take the pin: until here the board pull-up holds the fan at full speed. */
	gpio_set_mode(GPIOB, GPIO_MODE_OUTPUT_10_MHZ, GPIO_CNF_OUTPUT_ALTFN_PUSHPULL,
		      GPIO6 | GPIO7 | GPIO8 | GPIO9);

	/* DC-mode enable: push-pull, default low (pwm mode) before any fan_set_mode() call. */
	for (unsigned ch = 0; ch < FAN_COUNT; ch++) {
		gpio_clear(dcen_port[ch], dcen_pin[ch]);
		gpio_set_mode(dcen_port[ch], GPIO_MODE_OUTPUT_2_MHZ, GPIO_CNF_OUTPUT_PUSHPULL,
			      dcen_pin[ch]);
	}
}

/* dc mode holds the TIM4 output high (CCR 0 in PWM2), so Q_inv stays on and
 * the chop runs through Q_en alone. Pin 4 sits low then (Q10 on), which a
 * 3-pin fan does not have. */
static void write_signal(unsigned ch)
{
	unsigned pct = signal_pct[ch];
	uint32_t ccr = 0;

	if (!dc_enabled[ch] && pct > 0)
		ccr = SIGNAL_PERIOD * (PWM_MIN_PCT * 99u + (pct - 1u) * (100u - PWM_MIN_PCT))
		      / (100u * 99u);
	timer_set_oc_value(TIM4, oc[ch], ccr);
}

void pwm_set_signal(unsigned ch, unsigned pct)
{
	signal_pct[ch] = pct;
	dc_on_ticks[ch] = pct * dc_period_ticks[ch] / 100u;
	write_signal(ch);
}

void pwm_set_dc_enable(unsigned ch, bool enable)
{
	dc_enabled[ch] = enable;
	write_signal(ch);
	if (!enable)
		gpio_clear(dcen_port[ch], dcen_pin[ch]);
}

void pwm_set_dc_freq(unsigned ch, unsigned hz)
{
	dc_period_ticks[ch] = PWM_DC_TICK_HZ / hz;
	dc_on_ticks[ch] = signal_pct[ch] * dc_period_ticks[ch] / 100u;
}

/* FANn_DCEN high = Q_en on = Q_hs off = fan unpowered. */
void pwm_dc_tick(void)
{
	for (unsigned ch = 0; ch < FAN_COUNT; ch++) {
		if (!dc_enabled[ch])
			continue;
		if (++dc_phase[ch] >= dc_period_ticks[ch])
			dc_phase[ch] = 0;
		if (dc_hold[ch] || dc_phase[ch] < dc_on_ticks[ch])
			gpio_clear(dcen_port[ch], dcen_pin[ch]);
		else
			gpio_set(dcen_port[ch], dcen_pin[ch]);
	}
}

bool pwm_dc_chopping(unsigned ch)
{
	return dc_enabled[ch] && dc_on_ticks[ch] < dc_period_ticks[ch];
}

void pwm_dc_hold(unsigned ch, bool hold)
{
	dc_hold[ch] = hold;
}
