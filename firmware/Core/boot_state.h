/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef BOOT_STATE_H
#define BOOT_STATE_H
#include <stdint.h>

struct boot_state {
	uint32_t magic;
	uint32_t fail_magic;
	uint32_t fail_count;
};

/* Shared across app and bootloader at a fixed linker-assigned address
 * (see the two .ld files); see Bootloader/boot_main.c for the fields. */
extern volatile struct boot_state g_boot_state;

#endif
