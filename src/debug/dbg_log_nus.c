/*
 * Nordic UART Service front end for the debug log.
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * A terminal app (nRF Toolbox, Serial Bluetooth Terminal, Bluefruit Connect)
 * subscribes to TX and writes a command line to RX:
 *
 *   log           the whole log kept in RAM, oldest first
 *   tail          the newest 512 bytes
 *   status        the same summary as the Debug Log service's Status
 *   diag          lifetime counters, last crash, heap, stacks, temperature
 *   mark <text>   stamps "MARK: <text>" into the log
 *   clear         resets the rolling pump/BLE statistics
 *   verbose on|off  full radio detail in the log (fills it much faster)
 *   find [secs|stop]  find-my-device sound, 20 s by default
 *   help          this list
 *
 * Text goes back as TX notifications, each as large as the link's MTU
 * allows. Streaming runs in its own low-priority task: the BLE stack only
 * queues a few notifications at a time, so the task sends until the queue
 * is full, waits a few ms and carries on. A log stream covers the log as it
 * was when the command arrived; lines written meanwhile appear in the next
 * one. Only diagnostics are read here -- nothing reaches the radio.
 */
#include "dbg_log_nus.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "gatt_db.h"
#include "printf.h"
#include "os.h"
#include "sl_bluetooth.h"
#include "sl_core.h"

#include "debug/dbg_log.h"
#include "debug/dbg_log_ble.h"
#include "debug/diag.h"
#include "debug/pump_stats.h"
#include "drivers/indicator/indicator.h"

#define NUS_TASK_STACK_SIZE_ELEMS	320
/* Lowest of the app tasks: a stream must never delay pump traffic. */
#define NUS_TASK_PRIORITY		56
#define NUS_CHUNK_MAX			244U
#define NUS_QUEUE_FULL_WAIT_MS		10U
#define NUS_PUMP_BUSY_WAIT_MS		50U
#define NUS_TEXT_MAX			1024U
#define NUS_TAIL_BYTES			512U
#define NUS_ARG_MAX			64U

enum nus_cmd {
	NUS_CMD_NONE,
	NUS_CMD_LOG,
	NUS_CMD_TAIL,
	NUS_CMD_STATUS,
	NUS_CMD_HELP,
	NUS_CMD_DIAG,
	NUS_CMD_MARK,
	NUS_CMD_CLEAR,
	NUS_CMD_VERBOSE_ON,
	NUS_CMD_VERBOSE_OFF,
	NUS_CMD_FIND,
	NUS_CMD_UNKNOWN,
};

static CPU_STK s_nus_task_stack[NUS_TASK_STACK_SIZE_ELEMS];
static OS_TCB s_nus_task_tcb;

/* Written by the BLE event handler, read by the task. */
static volatile enum nus_cmd s_pending_cmd;
static volatile uint8_t s_pending_conn = SL_BT_INVALID_CONNECTION_HANDLE;
static volatile uint8_t s_subscribed_conn = SL_BT_INVALID_CONNECTION_HANDLE;
static volatile bool s_abort;

static uint8_t s_chunk[NUS_CHUNK_MAX];
static char s_text[NUS_TEXT_MAX];
/* Argument of the pending command (mark text), set with s_pending_cmd. */
static char s_pending_arg[NUS_ARG_MAX];
static volatile uint32_t s_pending_find_s;

static void delay_ms(uint32_t ms)
{
	RTOS_ERR err;

	err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	OSTimeDly((OS_TICK)(((uint64_t)ms * OSCfg_TickRate_Hz + 999U) / 1000U),
		  OS_OPT_TIME_DLY, &err);
}

static bool still_wanted(uint8_t conn)
{
	return !s_abort && s_subscribed_conn == conn;
}

static uint16_t chunk_size(uint8_t conn)
{
	uint16_t mtu = 23;

	(void)sl_bt_gatt_server_get_mtu(conn, &mtu);
	/* A notification carries MTU - 3 bytes of value. */
	mtu = (uint16_t)(mtu - 3U);
	return (mtu > NUS_CHUNK_MAX) ? (uint16_t)NUS_CHUNK_MAX : mtu;
}

/* Sends one notification, waiting while the stack's queue is full.
 * Returns false once the stream should stop.
 *
 * Pump first: while a pump exchange is in progress, hold the stream. A
 * log is ~16 KB of notifications, enough to keep BLE on the shared radio
 * almost continuously, and a pump reply arriving meanwhile gets preempted
 * (live: wake-up timeouts clustered while the companion app read the
 * board). Exchanges last under a second, a wake-up up to ~30 s, so a
 * reply is delayed at most that long -- never the pump.
 */
static bool send_chunk(uint8_t conn, const uint8_t *data, uint16_t len)
{
	for (;;) {
		sl_status_t sc;

		if (!still_wanted(conn)) {
			return false;
		}
		if (diag_aps_is_busy()) {
			delay_ms(NUS_PUMP_BUSY_WAIT_MS);
			continue;
		}
		sc = sl_bt_gatt_server_send_notification(conn, gattdb_nus_tx, len, data);
		if (sc == SL_STATUS_OK) {
			return true;
		}
		if (sc != SL_STATUS_NO_MORE_RESOURCE) {
			return false;
		}
		delay_ms(NUS_QUEUE_FULL_WAIT_MS);
	}
}

static bool send_text(uint8_t conn, const char *text, size_t len)
{
	uint16_t max = chunk_size(conn);
	size_t pos = 0;

	while (pos < len) {
		uint16_t n = (len - pos > max) ? max : (uint16_t)(len - pos);

		if (!send_chunk(conn, (const uint8_t *)&text[pos], n)) {
			return false;
		}
		pos += n;
	}
	return true;
}

static bool send_str(uint8_t conn, const char *s)
{
	return send_text(conn, s, strlen(s));
}

/* Streams log bytes [start, end) by absolute position, oldest first. */
static void send_log_range(uint8_t conn, uint32_t start, uint32_t end)
{
	uint16_t max = chunk_size(conn);
	uint32_t pos = start;

	while (pos < end) {
		uint32_t want = end - pos;
		uint32_t total = dbg_log_total_written();
		size_t n;

		if (want > max) {
			want = max;
		}
		/* dbg_log_copy() counts back from the newest byte. If the
		 * buffer has wrapped past `pos` meanwhile, that text is gone:
		 * skip ahead to the oldest byte still kept.
		 */
		if (total - pos > DBG_LOG_BUF_SIZE) {
			pos = total - DBG_LOG_BUF_SIZE;
			continue;
		}
		n = dbg_log_copy(total - (pos + want), (char *)s_chunk, want);
		if (n == 0U) {
			return;
		}
		if (!send_chunk(conn, s_chunk, (uint16_t)n)) {
			return;
		}
		pos += (uint32_t)n;
	}
}

static void run_cmd(enum nus_cmd cmd, uint8_t conn)
{
	switch (cmd) {
	case NUS_CMD_LOG: {
		uint32_t end = dbg_log_total_written();
		uint32_t start = (end > DBG_LOG_BUF_SIZE) ? end - DBG_LOG_BUF_SIZE : 0U;

		uint32_t up = diag_uptime_s();
		size_t hl = (size_t)snprintf(s_text, sizeof(s_text),
					     "--- log start, now [%lu:%02lu:%02lu] ---\r\n",
					     (unsigned long)(up / 3600U),
					     (unsigned long)(up / 60U % 60U),
					     (unsigned long)(up % 60U));

		/* The terminal app stamps this line with the phone's clock,
		 * which anchors every [uptime] timestamp below to real time.
		 */
		if (!send_text(conn, s_text, hl)) {
			return;
		}
		send_log_range(conn, start, end);
		(void)send_str(conn, "\r\n--- log end ---\r\n");
		break;
	}
	case NUS_CMD_TAIL: {
		uint32_t end = dbg_log_total_written();
		uint32_t start = (end > NUS_TAIL_BYTES) ? end - NUS_TAIL_BYTES : 0U;

		send_log_range(conn, start, end);
		(void)send_str(conn, "\r\n");
		break;
	}
	case NUS_CMD_STATUS: {
		size_t len = dbg_log_ble_status_text(s_text, sizeof(s_text));

		(void)send_text(conn, s_text, len);
		break;
	}
	case NUS_CMD_DIAG: {
		size_t len = diag_text(s_text, sizeof(s_text));

		(void)send_text(conn, s_text, len);
		break;
	}
	case NUS_CMD_MARK:
		dbg_printf("MARK: %s\r\n", s_pending_arg);
		(void)send_str(conn, "marked\r\n");
		break;
	case NUS_CMD_CLEAR:
		pump_stats_clear();
		dbg_printf("stats cleared by user\r\n");
		(void)send_str(conn, "pump/BLE stats cleared\r\n");
		break;
	case NUS_CMD_VERBOSE_ON:
		dbg_log_set_verbose(true);
		(void)send_str(conn, "verbose logging on (until reboot)\r\n");
		break;
	case NUS_CMD_VERBOSE_OFF:
		dbg_log_set_verbose(false);
		(void)send_str(conn, "verbose logging off\r\n");
		break;
	case NUS_CMD_FIND:
		indicator_find(s_pending_find_s);
		if (s_pending_find_s) {
			dbg_printf("find-my-device requested (%lu s)\r\n", (unsigned long)s_pending_find_s);
			(void)send_str(conn, "playing find sound\r\n");
		} else {
			(void)send_str(conn, "find sound stopped\r\n");
		}
		break;
	case NUS_CMD_HELP:
		(void)send_str(conn, "commands: log, tail, status, diag, mark <text>, clear, "
			       "verbose on|off, find [secs|stop], help\r\n");
		break;
	case NUS_CMD_UNKNOWN:
		(void)send_str(conn, "unknown command; type help\r\n");
		break;
	default:
		break;
	}
}

static void nus_task_fn(void *arg)
{
	(void)arg;

	for (;;) {
		RTOS_ERR err;
		enum nus_cmd cmd;
		uint8_t conn;
		CORE_DECLARE_IRQ_STATE;

		err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
		(void)OSTaskSemPend(0, OS_OPT_PEND_BLOCKING, NULL, &err);

		CORE_ENTER_ATOMIC();
		cmd = s_pending_cmd;
		conn = s_pending_conn;
		s_pending_cmd = NUS_CMD_NONE;
		s_abort = false;
		CORE_EXIT_ATOMIC();

		if (cmd != NUS_CMD_NONE && s_subscribed_conn == conn) {
			run_cmd(cmd, conn);
		}
	}
}

static bool word_is(const char *w, size_t wlen, const char *name)
{
	size_t n = strlen(name);

	if (wlen != n) {
		return false;
	}
	for (size_t i = 0; i < n; i++) {
		char c = w[i];

		if (c >= 'A' && c <= 'Z') {
			c = (char)(c - 'A' + 'a');
		}
		if (c != name[i]) {
			return false;
		}
	}
	return true;
}

void dbg_log_nus_on_rx(uint8_t connection, const uint8_t *data, uint8_t len)
{
	const char *s = (const char *)data;
	size_t start = 0;
	size_t end = len;
	enum nus_cmd cmd;
	RTOS_ERR err;

	/* Terminals end lines with any mix of CR, LF and spaces. */
	while (start < end && (s[start] == ' ' || s[start] == '\r' || s[start] == '\n')) {
		start++;
	}
	while (end > start && (s[end - 1U] == ' ' || s[end - 1U] == '\r' || s[end - 1U] == '\n')) {
		end--;
	}
	if (start == end) {
		return;
	}

	size_t wend = start;
	size_t arg = 0;
	size_t arg_len = 0;

	while (wend < end && s[wend] != ' ') {
		wend++;
	}
	arg = wend;
	while (arg < end && s[arg] == ' ') {
		arg++;
	}
	arg_len = end - arg;

	if (word_is(&s[start], wend - start, "mark")) {
		cmd = NUS_CMD_MARK;
	} else if (word_is(&s[start], wend - start, "verbose")) {
		cmd = word_is(&s[arg], arg_len, "on") ? NUS_CMD_VERBOSE_ON
		      : word_is(&s[arg], arg_len, "off") ? NUS_CMD_VERBOSE_OFF : NUS_CMD_UNKNOWN;
	} else if (word_is(&s[start], wend - start, "find")) {
		cmd = NUS_CMD_FIND;
	} else if (word_is(&s[start], end - start, "diag")) {
		cmd = NUS_CMD_DIAG;
	} else if (word_is(&s[start], end - start, "clear")) {
		cmd = NUS_CMD_CLEAR;
	} else if (word_is(&s[start], end - start, "log")) {
		cmd = NUS_CMD_LOG;
	} else if (word_is(&s[start], end - start, "tail")) {
		cmd = NUS_CMD_TAIL;
	} else if (word_is(&s[start], end - start, "status")) {
		cmd = NUS_CMD_STATUS;
	} else if (word_is(&s[start], end - start, "help")) {
		cmd = NUS_CMD_HELP;
	} else {
		cmd = NUS_CMD_UNKNOWN;
	}

	if (cmd == NUS_CMD_FIND) {
		/* "find" = default, "find stop" = 0, "find N" = N seconds. */
		uint32_t secs = INDICATOR_FIND_DEFAULT_S;

		if (word_is(&s[arg], arg_len, "stop") || word_is(&s[arg], arg_len, "off")) {
			secs = 0;
		} else if (arg_len > 0U) {
			secs = 0;
			for (size_t i = 0; i < arg_len && s[arg + i] >= '0' && s[arg + i] <= '9'; i++) {
				secs = secs * 10U + (uint32_t)(s[arg + i] - '0');
				if (secs > 999U) {
					break;
				}
			}
		}
		s_pending_find_s = secs;
	}
	if (cmd == NUS_CMD_MARK) {
		/* Keep printable ASCII only: this lands in the log verbatim. */
		size_t n = 0;

		for (size_t i = 0; i < arg_len && n + 1U < sizeof(s_pending_arg); i++) {
			char c = s[arg + i];

			s_pending_arg[n++] = (c >= ' ' && c <= '~') ? c : '?';
		}
		s_pending_arg[n] = '\0';
	}

	/* A new command replaces one still streaming. */
	s_pending_conn = connection;
	s_pending_cmd = cmd;
	s_abort = true;
	err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	(void)OSTaskSemPost(&s_nus_task_tcb, OS_OPT_POST_NONE, &err);
}

void dbg_log_nus_on_tx_config(uint8_t connection, uint16_t flags)
{
	if (flags & sl_bt_gatt_server_notification) {
		s_subscribed_conn = connection;
	} else if (s_subscribed_conn == connection) {
		s_subscribed_conn = SL_BT_INVALID_CONNECTION_HANDLE;
	}
}

void dbg_log_nus_on_closed(uint8_t connection)
{
	if (s_subscribed_conn == connection) {
		s_subscribed_conn = SL_BT_INVALID_CONNECTION_HANDLE;
	}
}

void dbg_log_nus_init(void)
{
	RTOS_ERR err;

	err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	OSTaskCreate(&s_nus_task_tcb, "dbg nus", nus_task_fn, NULL,
		     NUS_TASK_PRIORITY, s_nus_task_stack,
		     NUS_TASK_STACK_SIZE_ELEMS / 10,
		     NUS_TASK_STACK_SIZE_ELEMS, 0, 0, NULL,
		     OS_OPT_TASK_STK_CHK | OS_OPT_TASK_STK_CLR, &err);
	diag_register_stack("nus", s_nus_task_stack, NUS_TASK_STACK_SIZE_ELEMS);
}
