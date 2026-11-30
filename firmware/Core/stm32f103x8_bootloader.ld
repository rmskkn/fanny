/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * STM32F103C8 bootloader image: USB CDC + format2 image verify/receive
 * (Bootloader/). ORIGIN/LENGTH must match Core/flash_layout.h's
 * BOOTLOADER_BASE/BOOTLOADER_SIZE by hand -- GNU ld cannot include that
 * header.
 */
MEMORY
{
	rom (rx)  : ORIGIN = 0x08000000, LENGTH = 20K
	ram (rwx) : ORIGIN = 0x20000000, LENGTH = 20K
}

/* Core/boot_state.h's g_boot_state, pinned to a fixed, explicit address
 * instead of relying on cortex-m-generic.ld's .noinit section happening
 * to be ram's first section. Must match Core/stm32f103x8_app.ld's copy
 * of this exactly -- GNU ld cannot share a symbol or a SECTIONS block
 * between two separate links. */
g_boot_state = ORIGIN(ram);

SECTIONS
{
	.boot_state_reserved (NOLOAD) : {
		. = . + 12; /* sizeof(struct boot_state); reserved ahead of cortex-m-generic.ld's own .data/.bss below */
	} >ram
}

INCLUDE cortex-m-generic.ld
