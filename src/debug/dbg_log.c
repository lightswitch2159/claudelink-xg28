/*
 * Local, fetch-after-the-fact diagnostic log -- see dbg_log.h for why this
 * exists instead of relying on a live RTT connection.
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include "dbg_log.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "em_device.h"
#include "printf.h"
#include "sl_core.h"
#include "sl_sleeptimer.h"

#define DBG_LOG_MAGIC 0x474F4C32U /* "2LOG" */

/* Read out of a live memory dump over SWD (commander readmem at these
 * symbols' addresses, from the .map file), or over BLE through
 * dbg_log_copy(). total_written is monotonic and never wraps -- a reader
 * uses (total_written - DBG_LOG_BUF_SIZE) as the true start offset once
 * total_written > DBG_LOG_BUF_SIZE, so wraparound is unambiguous.
 *
 * Everything lives in .noinit so a warm reset (watchdog, lockup, software
 * reset, reset pin) keeps the log from before it: that is exactly the
 * history worth reading after an unexpected reboot. The magic word, and a
 * check word that must equal its complement, decide whether RAM still
 * holds a valid log; after a power-on reset it holds random data and the
 * log starts empty. The bootloader runs between the two and uses some RAM
 * of its own, so a few bytes of the old text can come back garbled.
 */
__attribute__((used, section(".noinit"))) static volatile uint32_t s_dbg_log_magic;
__attribute__((used, section(".noinit"))) static volatile uint32_t s_dbg_log_check;
__attribute__((used, section(".noinit"))) static volatile uint32_t s_dbg_log_boot_count;
__attribute__((used, section(".noinit"))) static volatile uint32_t s_dbg_log_total_written;
__attribute__((used, section(".noinit"))) static char s_dbg_log_buf[DBG_LOG_BUF_SIZE];

static uint32_t s_reset_cause;
static bool s_verbose;
/* True when the next character starts a new line (gets a timestamp). */
static bool s_line_start = true;

static void raw_putc(char c)
{
	CORE_DECLARE_IRQ_STATE;

	CORE_ENTER_ATOMIC();
	s_dbg_log_buf[s_dbg_log_total_written % DBG_LOG_BUF_SIZE] = c;
	s_dbg_log_total_written++;
	CORE_EXIT_ATOMIC();
}

/* "[h:mm:ss] " uptime prefix; hours keep counting past 24. */
static void put_timestamp(void)
{
	uint64_t ticks = sl_sleeptimer_get_tick_count64();
	uint32_t hz = sl_sleeptimer_get_timer_frequency();
	uint32_t s = (uint32_t)(ticks / (hz ? hz : 1U));
	char tmp[24];
	int n = snprintf(tmp, sizeof(tmp), "[%lu:%02lu:%02lu] ", (unsigned long)(s / 3600U),
			 (unsigned long)(s / 60U % 60U), (unsigned long)(s % 60U));

	for (int i = 0; i < n && i < (int)sizeof(tmp); i++) {
		raw_putc(tmp[i]);
	}
}

static void dbg_log_putc(char character, void *arg)
{
	(void)arg;
	if (s_line_start && character != '\r' && character != '\n') {
		put_timestamp();
		s_line_start = false;
	}
	raw_putc(character);
	if (character == '\n') {
		s_line_start = true;
	}
}

uint32_t dbg_log_reset_cause_raw(void)
{
	return s_reset_cause;
}

bool dbg_log_verbose(void)
{
	return s_verbose;
}

void dbg_log_set_verbose(bool on)
{
	s_verbose = on;
}

void dbg_log_init(void)
{
	bool kept = (s_dbg_log_magic == DBG_LOG_MAGIC)
		    && (s_dbg_log_check == ~DBG_LOG_MAGIC);

	/* EMU->RSTCAUSE accumulates until cleared, so clear it once read:
	 * the next boot then sees only its own cause.
	 */
	s_reset_cause = EMU->RSTCAUSE;
	EMU->CMD = EMU_CMD_RSTCAUSECLR;

	if (!kept) {
		memset(s_dbg_log_buf, 0, sizeof(s_dbg_log_buf));
		s_dbg_log_total_written = 0;
		s_dbg_log_boot_count = 0;
		s_dbg_log_magic = DBG_LOG_MAGIC;
		s_dbg_log_check = ~DBG_LOG_MAGIC;
	}
	s_dbg_log_boot_count++;

	dbg_printf("\r\n=== boot %lu, reset: %s (0x%08lx)%s ===\r\n",
		   (unsigned long)s_dbg_log_boot_count, dbg_log_reset_cause_str(),
		   (unsigned long)s_reset_cause,
		   kept ? ", log kept" : "");
}

const char *dbg_log_reset_cause_str(void)
{
	/* Several bits can be set at once; report the most specific. */
	if (s_reset_cause & _EMU_RSTCAUSE_WDOG0_MASK) {
		return "watchdog";
	}
	if (s_reset_cause & _EMU_RSTCAUSE_LOCKUP_MASK) {
		return "lockup (fault)";
	}
	if (s_reset_cause & _EMU_RSTCAUSE_SYSREQ_MASK) {
		return "software";
	}
	if (s_reset_cause & (_EMU_RSTCAUSE_DVDDBOD_MASK | _EMU_RSTCAUSE_DVDDLEBOD_MASK
			     | _EMU_RSTCAUSE_DECBOD_MASK | _EMU_RSTCAUSE_AVDDBOD_MASK
			     | _EMU_RSTCAUSE_IOVDD0BOD_MASK)) {
		return "brownout";
	}
	if (s_reset_cause & _EMU_RSTCAUSE_PIN_MASK) {
		return "reset pin";
	}
	if (s_reset_cause & _EMU_RSTCAUSE_EM4_MASK) {
		return "EM4 wakeup";
	}
	if (s_reset_cause & _EMU_RSTCAUSE_POR_MASK) {
		return "power-on";
	}
	return "unknown";
}

uint32_t dbg_log_boot_count(void)
{
	return s_dbg_log_boot_count;
}

uint32_t dbg_log_total_written(void)
{
	return s_dbg_log_total_written;
}

size_t dbg_log_copy(uint32_t back, char *dst, size_t len)
{
	CORE_DECLARE_IRQ_STATE;
	uint32_t total;
	uint32_t oldest;
	uint32_t end;
	uint32_t start;
	size_t n;

	CORE_ENTER_ATOMIC();
	total = s_dbg_log_total_written;
	oldest = (total > DBG_LOG_BUF_SIZE) ? total - DBG_LOG_BUF_SIZE : 0U;
	if (back >= total - oldest) {
		CORE_EXIT_ATOMIC();
		return 0;
	}
	end = total - back;
	start = (end - oldest > len) ? end - (uint32_t)len : oldest;
	n = end - start;
	for (size_t i = 0; i < n; i++) {
		dst[i] = s_dbg_log_buf[(start + i) % DBG_LOG_BUF_SIZE];
	}
	CORE_EXIT_ATOMIC();
	return n;
}

void dbg_printf(const char *fmt, ...)
{
	va_list va;

	va_start(va, fmt);
	(void)vfctprintf(dbg_log_putc, NULL, fmt, va);
	va_end(va);

	/* Best-effort live mirror over the existing printf()/RTT path -- see
	 * this file's header comment on why this is not the source of truth.
	 */
	va_start(va, fmt);
	(void)vprintf(fmt, va);
	va_end(va);
}
