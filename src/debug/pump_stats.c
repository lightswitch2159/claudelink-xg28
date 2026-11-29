/*
 * Rolling pump link statistics for the status report.
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Every send-and-listen outcome is kept in a ring: when it happened
 * (seconds since boot) and the reply RSSI, or a marker for a miss. The
 * status report then summarises the last 5 min, 15 min and 1 h from it.
 * AndroidAPS polls every 5 min with a few dozen exchanges per sync, so 512
 * entries cover the hour with room to spare; when a window reaches back
 * past the oldest entry kept, its line is marked "partial".
 *
 * Writers are the APS task (outcomes) and the BLE task (disconnects);
 * readers build the status report. Entries are written whole inside a
 * short critical section; the reader scans without one, which at worst
 * miscounts an entry being overwritten during the scan -- harmless here,
 * and it keeps interrupts enabled while the radio is busy.
 */
#include "pump_stats.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#include "printf.h"
#include "sl_core.h"
#include "sl_sleeptimer.h"

#include "drivers/rail/sl_subg_radio.h"

#define PUMP_STATS_CAP		512U
#define PUMP_STATS_MISS		INT8_MIN

static uint32_t s_time_s[PUMP_STATS_CAP];
static int8_t s_rssi[PUMP_STATS_CAP];
/* Per reply: receive sweep offset (kHz) and RAIL AFC offset (synth ticks). */
static int8_t s_sweep_khz[PUMP_STATS_CAP];
static int16_t s_afc[PUMP_STATS_CAP];
static uint32_t s_count;	/* total ever recorded; newest is (s_count - 1) */

static bool s_have_reply;
static int16_t s_last_rssi;
static uint32_t s_last_reply_s;
static uint32_t s_misses_since_reply;

static uint32_t s_ble_drops;
static uint16_t s_ble_last_reason;
static uint32_t s_ble_last_drop_s;

static uint32_t now_s(void)
{
	uint64_t ticks = sl_sleeptimer_get_tick_count64();
	uint32_t hz = sl_sleeptimer_get_timer_frequency();

	return (uint32_t)(ticks / (hz ? hz : 1U));
}

static uint32_t s_wake_ok;
static uint32_t s_wake_fail;
static bool s_wake_last_ok;

static void record(int8_t rssi, int8_t sweep_khz, int16_t afc)
{
	CORE_DECLARE_IRQ_STATE;
	uint32_t t = now_s();

	CORE_ENTER_ATOMIC();
	s_time_s[s_count % PUMP_STATS_CAP] = t;
	s_rssi[s_count % PUMP_STATS_CAP] = rssi;
	s_sweep_khz[s_count % PUMP_STATS_CAP] = sweep_khz;
	s_afc[s_count % PUMP_STATS_CAP] = afc;
	s_count++;
	CORE_EXIT_ATOMIC();
}

void pump_stats_wakeup(bool ok)
{
	if (ok) {
		s_wake_ok++;
	} else {
		s_wake_fail++;
	}
	s_wake_last_ok = ok;
}

void pump_stats_clear(void)
{
	CORE_DECLARE_IRQ_STATE;

	CORE_ENTER_ATOMIC();
	s_count = 0;
	s_have_reply = false;
	s_misses_since_reply = 0;
	s_ble_drops = 0;
	s_wake_ok = 0;
	s_wake_fail = 0;
	CORE_EXIT_ATOMIC();
}

void pump_stats_reply(int16_t rssi_dbm)
{
	int8_t r = (rssi_dbm < -127) ? -127 : (rssi_dbm > 127) ? 127 : (int8_t)rssi_dbm;
	int32_t sweep = sl_subg_get_last_rx_sweep_hz() / 1000;

	record(r, (int8_t)((sweep < -127) ? -127 : (sweep > 127) ? 127 : sweep),
	       sl_subg_get_last_rx_afc());
	s_last_rssi = rssi_dbm;
	s_last_reply_s = now_s();
	s_have_reply = true;
	s_misses_since_reply = 0;
}

void pump_stats_miss(void)
{
	record(PUMP_STATS_MISS, 0, 0);
	s_misses_since_reply++;
}

const char *pump_stats_ble_reason_str(uint16_t reason)
{
	switch (reason) {
	case 0x1013:	/* SL_STATUS_BT_CTRL_REMOTE_USER_TERMINATED */
		return "phone disconnected";
	case 0x1008:	/* SL_STATUS_BT_CTRL_CONNECTION_TIMEOUT */
		return "signal lost";
	case 0x1022:	/* SL_STATUS_BT_CTRL_LL_RESPONSE_TIMEOUT */
		return "phone stopped responding";
	case 0x1015:	/* SL_STATUS_BT_CTRL_REMOTE_POWERING_OFF */
		return "phone Bluetooth off";
	case 0x1014:	/* ..._TERMINATED_CONNECTION_DUE_TO_LOW_RESOURCES */
		return "phone out of resources";
	case 0x1016:	/* SL_STATUS_BT_CTRL_CONNECTION_TERMINATED_BY_LOCAL_HOST */
		return "board disconnected";
	case 0x103E:	/* SL_STATUS_BT_CTRL_CONNECTION_FAILED_TO_BE_ESTABLISHED */
		return "connect failed";
	case 0x103D:	/* ..._CONNECTION_TERMINATED_DUE_TO_MIC_FAILURE */
		return "encryption error";
	case 0x1005:	/* SL_STATUS_BT_CTRL_AUTHENTICATION_FAILURE */
	case 0x1006:	/* SL_STATUS_BT_CTRL_PIN_OR_KEY_MISSING */
		return "pairing failed";
	case 0x101A:	/* SL_STATUS_BT_CTRL_UNSUPPORTED_REMOTE_FEATURE */
		return "unsupported feature";
	case 0x1028:	/* SL_STATUS_BT_CTRL_INSTANT_PASSED */
		return "link timing error";
	default:
		return NULL;
	}
}

void pump_stats_ble_closed(uint16_t reason)
{
	s_ble_drops++;
	s_ble_last_reason = reason;
	s_ble_last_drop_s = now_s();
}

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

/* "45s", "12m", "3h", "2d" */
static void append_age(char *buf, size_t size, size_t *pos, uint32_t s)
{
	if (s < 120U) {
		append(buf, size, pos, "%lus", (unsigned long)s);
	} else if (s < 2U * 3600U) {
		append(buf, size, pos, "%lum", (unsigned long)(s / 60U));
	} else if (s < 2U * 86400U) {
		append(buf, size, pos, "%luh", (unsigned long)(s / 3600U));
	} else {
		append(buf, size, pos, "%lud", (unsigned long)(s / 86400U));
	}
}

static void append_window(char *buf, size_t size, size_t *pos, uint32_t now,
			  uint32_t span_s, const char *label)
{
	uint32_t count = s_count;
	uint32_t kept = (count < PUMP_STATS_CAP) ? count : PUMP_STATS_CAP;
	uint32_t replies = 0;
	uint32_t misses = 0;
	int32_t sum = 0;
	int8_t lo = 127;
	int8_t hi = -128;
	bool partial = false;
	uint32_t i;

	for (i = 0; i < kept; i++) {
		uint32_t idx = (count - 1U - i) % PUMP_STATS_CAP;
		int8_t r = s_rssi[idx];

		if (now - s_time_s[idx] > span_s) {
			break;
		}
		if (r == PUMP_STATS_MISS) {
			misses++;
		} else {
			replies++;
			sum += r;
			lo = (r < lo) ? r : lo;
			hi = (r > hi) ? r : hi;
		}
	}
	/* Every kept entry was inside the window and older ones were dropped:
	 * the window reaches past what the ring still holds.
	 */
	if (i == kept && count > PUMP_STATS_CAP) {
		partial = true;
	}

	append(buf, size, pos, "%s: ", label);
	if (replies) {
		/* Round the average to the nearest dBm (values are negative). */
		int32_t avg = (sum - (int32_t)replies / 2) / (int32_t)replies;

		append(buf, size, pos, "avg %ld (%d..%d), ", (long)avg, lo, hi);
	}
	append(buf, size, pos, "%lu ok, %lu miss%s\n", (unsigned long)replies,
	       (unsigned long)misses, partial ? ", partial" : "");
}

void pump_stats_append(char *buf, size_t size, size_t *pos)
{
	uint32_t now = now_s();
	uint32_t hz = sl_subg_get_freq();

	append(buf, size, pos, "radio: %lu.%03lu MHz\n", (unsigned long)(hz / 1000000U),
	       (unsigned long)((hz / 1000U) % 1000U));

	if (s_have_reply) {
		append(buf, size, pos, "pump last: %d dBm, ", s_last_rssi);
		append_age(buf, size, pos, now - s_last_reply_s);
		append(buf, size, pos, " ago");
		if (s_misses_since_reply) {
			append(buf, size, pos, ", %lu miss since",
			       (unsigned long)s_misses_since_reply);
		}
		append(buf, size, pos, "\n");
	} else {
		append(buf, size, pos, "pump last: no reply yet (%lu miss)\n",
		       (unsigned long)s_misses_since_reply);
	}

	append_window(buf, size, pos, now, 5U * 60U, "pump 5m");
	append_window(buf, size, pos, now, 15U * 60U, "pump 15m");
	append_window(buf, size, pos, now, 60U * 60U, "pump 1h");

	append(buf, size, pos, "BLE drops: %lu", (unsigned long)s_ble_drops);
	if (s_ble_drops) {
		const char *why = pump_stats_ble_reason_str(s_ble_last_reason);

		if (why) {
			append(buf, size, pos, ", last: %s, ", why);
		} else {
			append(buf, size, pos, ", last: code 0x%04x, ", s_ble_last_reason);
		}
		append_age(buf, size, pos, now - s_ble_last_drop_s);
		append(buf, size, pos, " ago");
	}
	append(buf, size, pos, "\n");
}

void pump_stats_append_diag(char *buf, size_t size, size_t *pos)
{
	uint32_t count = s_count;
	uint32_t kept = (count < PUMP_STATS_CAP) ? count : PUMP_STATS_CAP;
	uint32_t now = now_s();
	uint32_t n = 0;
	uint32_t n_afc = 0;
	int32_t sweep_sum = 0;
	int32_t afc_sum = 0;
	uint32_t at_zero = 0;

	/* Last hour of replies: where the receive sweep caught them, and the
	 * AFC's own measured offset. On a well-tuned unit (right CTUNE) both
	 * sit near zero; a unit whose replies consistently land off to one
	 * side has its crystal (CTUNE) off.
	 */
	for (uint32_t i = 0; i < kept; i++) {
		uint32_t idx = (count - 1U - i) % PUMP_STATS_CAP;

		if (now - s_time_s[idx] > 3600U) {
			break;
		}
		if (s_rssi[idx] == PUMP_STATS_MISS) {
			continue;
		}
		n++;
		sweep_sum += s_sweep_khz[idx];
		if (s_sweep_khz[idx] == 0) {
			at_zero++;
		}
		if (s_afc[idx] != INT16_MIN) {
			n_afc++;
			afc_sum += s_afc[idx];
		}
	}
	if (n) {
		int32_t s10 = (sweep_sum * 10) / (int32_t)n;
		int32_t a = (s10 < 0) ? -s10 : s10;

		append(buf, size, pos, "freq 1h: %lu replies, sweep avg %s%ld.%ld kHz, "
		       "%lu%% at centre", (unsigned long)n, (s10 < 0) ? "-" : "",
		       (long)(a / 10), (long)(a % 10), (unsigned long)(at_zero * 100U / n));
		if (n_afc) {
			append(buf, size, pos, ", afc avg %ld", (long)(afc_sum / (int32_t)n_afc));
		}
		append(buf, size, pos, "\n");
	} else {
		append(buf, size, pos, "freq 1h: no replies\n");
	}
	append(buf, size, pos, "wake-ups: %lu ok, %lu failed", (unsigned long)s_wake_ok,
	       (unsigned long)s_wake_fail);
	if (s_wake_ok + s_wake_fail) {
		append(buf, size, pos, ", last %s", s_wake_last_ok ? "ok" : "FAILED");
	}
	append(buf, size, pos, "\n");
}
