/*
 * Debug Log GATT service: the dbg_printf() RAM log and a status summary as
 * plain text, so Simplicity Connect can read them without SWD.
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Status, Log Tail and Log Page are "user" characteristics: every read
 * arrives here as a user read request. A value is at most 512 bytes (the
 * ATT limit), longer than one ATT packet, so the phone reads it in several
 * requests at increasing offsets. The text is built once, at offset 0, and
 * later offsets are served from that copy, so the pieces always belong to
 * the same snapshot even while new log lines keep arriving.
 *
 * Log pages count back from the end of the log as it was when page 0 was
 * last selected: page 0 is the newest 512 bytes at that moment, page 1 the
 * 512 before that, and so on. Log Tail always shows the newest text.
 */
#include "dbg_log_ble.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "gatt_db.h"
#include "printf.h"
#include "sl_bluetooth.h"
#include "sl_sleeptimer.h"

#include "app_bluetooth.h"
#include "debug/dbg_log.h"
#include "debug/pump_stats.h"
#include "debug/diag.h"
#include "debug/version.h"
#include "drivers/fuel_gauge/fuel_gauge.h"

#define DBG_BLE_VALUE_MAX	512U
/* Per-board HFXO CTUNE in the user data page (see sl-ol bring-up notes). */
#define MFG_CTUNE_ADDR		0x0FE00100UL

static char s_value[DBG_BLE_VALUE_MAX];
static size_t s_value_len;
static uint16_t s_value_char;

static void append(char *buf, size_t size, size_t *pos, const char *fmt, ...)
{
	va_list va;
	int n;

	if (*pos + 1U >= size) {
		return;
	}
	va_start(va, fmt);
	n = vsnprintf(&buf[*pos], size - *pos, fmt, va);
	va_end(va);
	if (n > 0) {
		*pos += (size_t)n;
		if (*pos > size - 1U) {
			*pos = size - 1U;
		}
	}
}

size_t dbg_log_ble_status_text(char *buf, size_t size)
{
	size_t pos = 0;
	uint64_t ticks = sl_sleeptimer_get_tick_count64();
	uint32_t hz = sl_sleeptimer_get_timer_frequency();
	uint32_t up_s = (uint32_t)(ticks / (hz ? hz : 1U));
	uint8_t soc = fuel_gauge_last_soc();
	uint16_t mv = fuel_gauge_last_mv();
	uint16_t ctune = *(const volatile uint16_t *)MFG_CTUNE_ADDR;
	uint32_t total = dbg_log_total_written();
	uint32_t kept = (total < DBG_LOG_BUF_SIZE) ? total : DBG_LOG_BUF_SIZE;

	/* Kept compact: Simplicity Connect reads this as one value of at most
	 * 512 bytes. The NUS "diag" command has the longer report.
	 */
	append(buf, size, &pos, "fw %s (%s %s)\n", SLOL_FW_VERSION, __DATE__, __TIME__);
	append(buf, size, &pos, "unit %06lX %s, CTUNE ", (unsigned long)diag_unit_id(),
	       diag_board_rev());
	if (ctune == 0xFFFFU) {
		append(buf, size, &pos, "default\n");
	} else {
		append(buf, size, &pos, "%u\n", ctune);
	}
	append(buf, size, &pos, "boot %lu (%s), up %lud %02lu:%02lu:%02lu\n",
	       (unsigned long)dbg_log_boot_count(), dbg_log_reset_cause_str(),
	       (unsigned long)(up_s / 86400U), (unsigned long)(up_s / 3600U % 24U),
	       (unsigned long)(up_s / 60U % 60U), (unsigned long)(up_s % 60U));
	if (soc <= 100U) {
		append(buf, size, &pos, "battery %u%%, %u mV, BLE %s\n", soc, mv,
		       app_bluetooth_is_connected() ? "connected" : "idle");
	} else {
		append(buf, size, &pos, "battery not read yet, BLE %s\n",
		       app_bluetooth_is_connected() ? "connected" : "idle");
	}
	pump_stats_append(buf, size, &pos);
	diag_status_append(buf, size, &pos);
	append(buf, size, &pos, "log %lu B kept, pages 0-%lu\n", (unsigned long)kept,
	       (unsigned long)(kept ? (kept - 1U) / DBG_BLE_VALUE_MAX : 0U));
	(void)total;
	return pos;
}

/* Log end pinned by the last write of page 0 (see dbg_log_ble.h). */
static uint32_t s_page_anchor;
static bool s_have_anchor;

void dbg_log_ble_on_page_select(uint8_t page)
{
	uint32_t total = dbg_log_total_written();

	/* Re-pin on page 0, and also when the pin is missing, ahead of the log
	 * (the log restarted after a power-on) or so old the buffer has since
	 * wrapped past it.
	 */
	if (page == 0U || !s_have_anchor || s_page_anchor > total
	    || total - s_page_anchor >= DBG_LOG_BUF_SIZE) {
		s_page_anchor = total;
		s_have_anchor = true;
	}
}

static size_t build_page(uint8_t page)
{
	uint32_t total = dbg_log_total_written();
	uint32_t back = (uint32_t)page * DBG_BLE_VALUE_MAX;

	if (s_have_anchor && s_page_anchor <= total) {
		back += total - s_page_anchor;
	}
	return dbg_log_copy(back, s_value, sizeof(s_value));
}

static uint8_t selected_page(void)
{
	uint8_t page = 0;
	size_t len = 0;

	(void)sl_bt_gatt_server_read_attribute_value(gattdb_debug_log_page_select, 0,
						     sizeof(page), &len, &page);
	return page;
}

bool dbg_log_ble_on_read(const sl_bt_evt_gatt_server_user_read_request_t *r)
{
	uint16_t sent = 0;

	if (r->characteristic != gattdb_debug_status
	    && r->characteristic != gattdb_debug_log_tail
	    && r->characteristic != gattdb_debug_log_page) {
		return false;
	}

	if (r->offset == 0U || r->characteristic != s_value_char) {
		if (r->characteristic == gattdb_debug_status) {
			s_value_len = dbg_log_ble_status_text(s_value, sizeof(s_value));
		} else if (r->characteristic == gattdb_debug_log_tail) {
			s_value_len = dbg_log_copy(0, s_value, sizeof(s_value));
		} else {
			s_value_len = build_page(selected_page());
			if (s_value_len == 0U) {
				const char *msg = "(no log text this far back)";

				s_value_len = strlen(msg);
				memcpy(s_value, msg, s_value_len);
			}
		}
		s_value_char = r->characteristic;
	}

	if (r->offset > s_value_len) {
		(void)sl_bt_gatt_server_send_user_read_response(r->connection, r->characteristic,
								 (uint8_t)SL_STATUS_BT_ATT_INVALID_OFFSET,
								 0, NULL, &sent);
		return true;
	}

	/* The stack sends as much as fits in one ATT response (MTU - 1) and
	 * reports it in `sent`; the phone asks again from the next offset.
	 */
	(void)sl_bt_gatt_server_send_user_read_response(r->connection, r->characteristic, 0,
							 s_value_len - r->offset,
							 (const uint8_t *)&s_value[r->offset],
							 &sent);
	return true;
}
