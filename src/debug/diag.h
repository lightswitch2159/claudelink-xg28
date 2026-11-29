/*
 * Remote-debugging support: unit identity, crash and hang capture,
 * watchdog, lifetime counters in flash, stack/heap/temperature readings.
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef DIAG_H
#define DIAG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum diag_heartbeat {
	DIAG_HB_FUEL_GAUGE,
	DIAG_HB_INDICATOR,
	DIAG_HB_COUNT,
};

/* Reads the crash record a previous boot left in RAM, updates the lifetime
 * counters in flash and logs what it found. Call from app_init() right
 * after dbg_log_init().
 */
void diag_early_init(void);

/* Starts the watchdog and the supervisor task that feeds it. Call last in
 * app_init(), after every monitored task exists.
 */
void diag_start(void);

/* Registers a task stack (created with OS_OPT_TASK_STK_CLR) so the diag
 * report can show how much of it was ever used.
 */
void diag_register_stack(const char *name, const void *stack, uint32_t elems);

/* A periodic task reports it is still running. */
void diag_heartbeat(enum diag_heartbeat which);

/* The APS task started (true) or finished (false) a host command. */
void diag_aps_busy(bool busy);

/* True while the APS task is running a host command with a finite timeout
 * (indefinite listens are excluded -- see aps.c).
 */
bool diag_aps_is_busy(void);

/* Seconds since boot. */
uint32_t diag_uptime_s(void);

/* Short unit ID: the low 24 bits of the chip's EUI-64, which are also the
 * last three bytes of its Bluetooth address.
 */
uint32_t diag_unit_id(void);

/* Board revision name (see drivers/board/board.c). */
const char *diag_board_rev(void);

/* Chip temperature in tenths of a degree C. */
int32_t diag_temp_c10(void);

/* Appends the status report's lifetime/crash/temperature lines. */
void diag_status_append(char *buf, size_t size, size_t *pos);

/* Writes the full diagnostics report (NUS "diag") into @p buf. */
size_t diag_text(char *buf, size_t size);

#endif
