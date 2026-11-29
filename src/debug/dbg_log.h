/*
 * Local, fetch-after-the-fact diagnostic log.
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * `commander rtt connect --noreset` repeatedly drops mid-session on this
 * board regardless of printf volume, EM2/EM3 deep sleep (ruled out --
 * still drops with EM1 forced), or blocking-vs-non-blocking RTT mode
 * (ruled out -- IOSTREAM_RTT_UP_MODE is already SEGGER_RTT_MODE_NO_BLOCK_TRIM,
 * so target execution can't stall on it either way). A live RTT session is
 * therefore not a reliable way to capture a full test run. This module
 * mirrors every dbg_printf() call into a fixed-size RAM ring buffer that
 * survives regardless of whether any debugger is attached, so a full log
 * only ever depends on one short, one-shot SWD memory read
 * (`commander readmem`) after the run -- not a connection that has to
 * survive the whole thing.
 */
#ifndef DBG_LOG_H
#define DBG_LOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DBG_LOG_BUF_SIZE (16U * 1024U)

/* Keeps the log from before a warm reset (or starts it empty after a
 * power-on reset), records the reset cause and writes a boot marker line.
 * Call once, early in app_init(), before anything else can call
 * dbg_printf().
 */
void dbg_log_init(void);

/* Short text name of what caused the current boot ("watchdog", ...). */
const char *dbg_log_reset_cause_str(void);

/* EMU->RSTCAUSE as read at boot. */
uint32_t dbg_log_reset_cause_raw(void);

/* Verbose logging: full radio summaries and (serial-masked) packet dumps.
 * Off by default, so the log covers hours rather than minutes; switched
 * with the NUS "verbose on|off" command.
 */
bool dbg_log_verbose(void);
void dbg_log_set_verbose(bool on);

/* Boots since the log was last started empty (power-on). */
uint32_t dbg_log_boot_count(void);

/* Bytes ever written since the log was last started empty; the buffer keeps
 * the newest DBG_LOG_BUF_SIZE of them.
 */
uint32_t dbg_log_total_written(void);

/* Copies up to @p len bytes of log text ending @p back bytes before the
 * newest byte (back = 0: the newest text). Returns the number of bytes
 * copied, 0 once @p back reaches past the oldest byte kept.
 */
size_t dbg_log_copy(uint32_t back, char *dst, size_t len);

/* Formats into the ring buffer (wrapping on overflow) and also best-effort
 * mirrors to the existing printf()/RTT path -- fine if RTT is disconnected
 * or drops it, the ring buffer is the real record.
 */
void dbg_printf(const char *fmt, ...);

#endif
