/* SPDX-License-Identifier: GPL-3.0-only */
#include <stddef.h>
#include <stdint.h>

#include <libopencm3/cm3/scb.h>
#include <libopencm3/cm3/systick.h>
#include <libopencm3/stm32/rcc.h>

#include "boot_state.h"
#include "flash_layout.h"
#include "fw_image.h"
#include "update_recv.h"

/* USB_DEVICE/usb_cdc.c calls millis() (Core/board.h) for its D+ reset
 * pulldown delay and TX timeout; same SysTick setup as Core/main.c's,
 * since this binary has no main.c of its own. */
static volatile uint32_t ms_ticks;

void sys_tick_handler(void)
{
	ms_ticks = (ms_ticks + 1) & INT32_MAX;
}

uint32_t millis(void)
{
	return ms_ticks;
}

/* g_boot_state (Core/boot_state.h) is at the fixed address
 * Core/stm32f103x8_bootloader.ld assigns it. App/fw_update.c's "update"
 * command sets .magic and resets, asking this boot to run the update
 * receiver instead of verifying and jumping. .fail_magic/.fail_count
 * below are this side's own business (Bootloader/update_recv.c also
 * clears .fail_magic, on a successful update). */
#define BOOT_MAGIC 0x5A5AA5A5u

/* Counts consecutive jump_to_app() attempts; resets on an explicit
 * update. .fail_magic guards it like .magic guards BOOT_MAGIC above --
 * SRAM isn't zeroed by a warm reset, so without it garbage reads as
 * already-failed. */
#define MAX_APP_BOOT_FAILS 5u
#define FAIL_COUNT_MAGIC 0xFA110C0Du

/* Sets VTOR to the app region and jumps to its reset handler, exactly as
 * the hardware would on a cold reset from that address. Never returns. */
static void jump_to_app(void)
{
	uint32_t sp = ((const uint32_t *)APP_BASE)[0];
	uint32_t reset_handler = ((const uint32_t *)APP_BASE)[1];

	SCB_VTOR = APP_BASE;
	__asm__ volatile (
		"msr msp, %0\n"
		"bx %1\n"
		: : "r" (sp), "r" (reset_handler)
	);
	for (;;)
		; /* unreachable */
}

int main(void)
{
	rcc_clock_setup_pll(&rcc_hse_configs[RCC_CLOCK_HSE8_72MHZ]);
	systick_set_clocksource(STK_CSR_CLKSOURCE_AHB);
	systick_set_reload(rcc_ahb_frequency / 1000 - 1);
	systick_interrupt_enable();
	systick_counter_enable();

	if (g_boot_state.magic == BOOT_MAGIC) {
		g_boot_state.magic = 0;
		g_boot_state.fail_magic = 0; /* host-requested: give it a fresh set of tries */
		update_recv_run(false); /* never returns -- host-requested, app was fine */
	}

	{
		uint32_t fails = g_boot_state.fail_magic == FAIL_COUNT_MAGIC ? g_boot_state.fail_count : 0u;

		if (fw_image_verify(NULL) && fails < MAX_APP_BOOT_FAILS) {
			g_boot_state.fail_magic = FAIL_COUNT_MAGIC;
			g_boot_state.fail_count = fails + 1u;
			jump_to_app();
		}
	}

	/* No bootable app, or one that verifies but keeps resetting straight
	 * back here (crash loop): either way nothing left but an update. PC13
	 * blinks fast so this reads as a fault, not a normal update wait. */
	update_recv_run(true);
	return 0;
}
