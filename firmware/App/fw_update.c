/* SPDX-License-Identifier: GPL-3.0-only */
#include <stdint.h>

#include <libopencm3/cm3/scb.h>

#include "boot_state.h"
#include "fw_update.h"
#include "usb_cdc.h"

/* g_boot_state is at a fixed linker-assigned address (Core/boot_state.h);
 * only .magic is this side's business. */
#define BOOT_MAGIC 0x5A5AA5A5u

void fw_update_start(void)
{
	/* Nothing is in flight on the CDC link for "update" (App/protocol.c
	 * never replies "ok" to it), so detach can run right before the
	 * reset with no drain wait. */
	usb_cdc_detach();
	g_boot_state.magic = BOOT_MAGIC;
	scb_reset_system();
}
