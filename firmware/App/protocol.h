/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Line-based text protocol over USB CDC. Lines end with LF (CR ignored).
 *
 *   get                      status dump, ends with "ok"
 *   set <1-4|all> <0-100>    fan duty in percent
 *   mode <1-4|all> pwm|dc    pwm: 4-pin fan, dc: 3-pin fan (supply chopping)
 *   dcfreq <1-4|all> <hz>    dc-mode supply chop frequency, 5-1000 Hz
 *                              (default 25, back to default on reset)
 *   auto on|off              autonomous mode: no host needed, see autocurve.h
 *   update                   resets into the bootloader's update receiver
 *                              (App/fw_update.c): never returns, no "ok"
 *   curve <1-4|all> [t:d,...]  set, or with no table, read back that
 *                              channel's auto-mode temp(C)->duty(%) table
 *   ping                     keepalive
 *   version
 *   help
 *
 * Every command answers "ok" or "err <reason>" as its last line.
 * Valid commands reset the host-loss failsafe timer.
 */
#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdbool.h>

typedef void (*protocol_emit_fn)(const char *line);

void protocol_init(protocol_emit_fn emit);
void protocol_feed(char c);

/* True once after a line from the host finishes processing, then clears
 * itself. Lets the caller flash an activity LED without protocol.c knowing
 * about any hardware. */
bool protocol_activity_pending(void);

/* Runs one command line (modified in place). Exposed for tests. */
void protocol_exec(char *line);

#endif
