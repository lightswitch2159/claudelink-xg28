/*
 * Board revision identity and per-revision defaults.
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * The revision is a uint16 in the user data page, written once at
 * provisioning (see board.c). Each revision in board.c's table carries its
 * own defaults, so a new revision is one table entry and older boards keep
 * working unchanged.
 */
#ifndef BOARD_H
#define BOARD_H

#include <stdbool.h>
#include <stdint.h>

/* Applies the revision's defaults (crystal CTUNE). Call first thing in
 * app_init(), before the radio starts.
 */
void board_init(void);

/* Revision name, e.g. "Mk2". */
const char *board_name(void);

/* True if the revision came from the user data page; false if it was not
 * provisioned and the current default revision is assumed.
 */
bool board_rev_provisioned(void);

/* CTUNE in use, and whether it came from the per-board user data value
 * (true) or the revision's default (false).
 */
uint32_t board_ctune(bool *per_board);

#endif
