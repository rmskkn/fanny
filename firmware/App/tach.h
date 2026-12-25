/* SPDX-License-Identifier: GPL-3.0-only */
/* Fan tachometer: falling-edge count over a 1 s window. */
#ifndef TACH_H
#define TACH_H

#include <stdint.h>

#include "config.h"

static inline unsigned tach_calc_rpm(uint32_t pulses, uint32_t elapsed_us)
{
	if (elapsed_us == 0)
		return 0;
	return (unsigned)((uint64_t)pulses * 60000000u
			   / ((uint64_t)TACH_PULSES_PER_REV * elapsed_us));
}

void tach_init(void);
/* Call from the main loop; recomputes RPM once per window. The window is
 * timed with the DWT cycle counter, and the rate uses the exact elapsed
 * time, so main-loop delays don't skew it. A chopped dc-mode channel
 * reports its last pulse-stretch reading instead (tach_tick()). */
void tach_update(void);
/* Call at PWM_DC_TICK_HZ, after pwm_dc_tick(): runs pulse stretching on
 * chopped dc-mode channels (config.h DC_TACH_STRETCH_*). */
void tach_tick(void);
/* ch is 0-based. Resolution is 30 RPM from the window count; a stretch
 * reading is timed to 100 us per edge interval. */
unsigned tach_rpm(unsigned ch);

#endif
