/* SPDX-License-Identifier: GPL-3.0-only */
/* USB CDC-ACM virtual serial port (libopencm3, polled from the main loop). */
#ifndef USB_CDC_H
#define USB_CDC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void usb_cdc_init(void);
void usb_cdc_poll(void);

/* Pulls D+ low for ~10 ms so the host sees one clean disconnect instead
 * of whatever state the pin was left in across a reset. Call right
 * before scb_reset_system() when a reset will re-enumerate the device
 * (the "update" command, the bootloader's post-update boot into the
 * app) -- without it the external D+ pull-up can win the gap between
 * "this image stops driving the pin" and "the next image's own
 * usb_cdc_init() pulse runs", and the host can catch a glitch instead of
 * a clean detach/reattach (observed: the CDC device node's minor number
 * climbing on every reflash instead of being reused). */
void usb_cdc_detach(void);

/* Pops one received byte; false when the RX buffer is empty. */
bool usb_cdc_getc(uint8_t *c);

/* Sends len bytes, arbitrary content (App/fw_update.c's binary frames).
 * Dropped when no host has the port open (DTR low) or the host stops
 * reading. */
void usb_cdc_write_bytes(const void *data, size_t len);

/* Sends a NUL-terminated string; same drop behavior as above. */
void usb_cdc_write(const char *s);

#endif
