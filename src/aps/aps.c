/*
 * RileyLink APS command handler ("subg_rfspy 2.2") -- Minimed 868 (WW) and 916 (NA) MHz.
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Port of orangelink-ncs:feather-nrf52832 src/aps/aps.c onto the xG28 RAIL
 * driver. See docs/aps-protocol-spec.md in that repo for the wire format --
 * it is reproduced here exactly; the companion app depends on it and none of
 * this port changes it.
 *
 * WHAT ACTUALLY CHANGED FROM THE SOURCE, vs. what is a straight port:
 *
 * 1. Radio calls: rf69_send_pkt-family calls -> sl_subg_* (src/drivers/rail/
 *    sl_subg_radio.h). subg_get_rx_count()/subg_get_tx_count() -> the counters
 *    now live in the RAIL driver itself (sl_subg_get_rx_count/tx_count),
 *    since this project has no separate subg.c -- sl_subg_radio.c already
 *    plays that role; see its header banner for why it isn't shaped like the
 *    RFM69 driver.
 * 2. rf69_set_freq()/rf69_get_freq() -> sl_subg_set_freq()/sl_subg_get_freq(),
 *    which install a one-channel RAIL map at the requested Hz and report its
 *    channel metadata. The observed RF carrier tracks requested frequency
 *    steps, though absolute carrier offset still needs a calibrated reference.
 *    rf69_config_916() ->
 *    sl_subg_reset_radio_cfg(), which resets channel selection only, since
 *    RAIL's PHY config is fixed at build time by the Radio Configurator, not
 *    reloaded at runtime.
 * 3. ips_send_response() -> aps_transport_send() (aps_transport.h). This
 *    project has no BLE/DMP layer yet; the transport is a narrow interface so
 *    this file compiles and its command parsing is testable before BLE
 *    exists, matching the driver's own "compile-clean, not hardware-run yet"
 *    status (see README.md).
 * 4. DISPATCH MODEL: the source runs a dedicated Zephyr thread
 *    (K_THREAD_STACK_DEFINE/k_thread_create) reading a depth-4 k_msgq,
 *    specifically so a blocking CMD_SEND_AND_LISTEN or CMD_GET_PKT (up to a
 *    client-supplied timeout, seconds) does not stall whatever runs the BLE
 *    stack. Ported here as a Micrium OS task + OS_Q of the same depth -- the
 *    RTOS for this project, corrected from an earlier FreeRTOS assumption
 *    after generating a real rail_bt_dmp_soc_range_test project for BRD2705A
 *    and reading its .slcp (device_series_2 -> micriumos_kernel; see the RTOS
 *    note in sl_subg_radio.c for the full trail). Micrium OS's OSQPost()
 *    posts a POINTER, not a value copy (unlike FreeRTOS's xQueueSend(), which
 *    the previous version relied on to copy struct aps_req by value) -- so
 *    aps_put_cmd() below copies into one of APS_QUEUE_DEPTH static pool slots
 *    and posts a pointer to that slot, sized to exactly match the queue depth
 *    so a slot is never reused while still queued. aps_put_cmd() still
 *    enqueues non-blocking and returns immediately (OSQPost() never blocks
 *    the poster in Micrium OS, matching the source's K_NO_WAIT and the
 *    property this whole design exists to preserve: the BLE GATT write
 *    callback, once that layer exists, is not blocked for the duration of a
 *    long listen). CMD_UPDATE_REG still runs inline rather than through the
 *    queue, exactly as in the source -- it never went through the queue
 *    there either.
 * 5. Byte-order and logging helpers (sys_get_be16/32, sys_put_be16/32, LOG_*)
 *    are Zephyr (zephyr/sys/byteorder.h, zephyr/logging/log.h) and are
 *    replaced with small local equivalents below rather than pulled in from
 *    anywhere, since this is not a Zephyr build.
 *
 * Everything else -- command parsing, the overflow bounds check, the
 * deferred-frequency-write reasoning, the send-and-listen retry loop, the
 * "legacy has no response for CMD_RESET" behaviour -- is carried over
 * unchanged, including the comments explaining why, since none of that
 * reasoning is RFM69-specific.
 */

#include <stdio.h>
#include <string.h>

#include "aps.h"
#include "aps_transport.h"
#include "debug/dbg_log.h"
#include "debug/pump_stats.h"
#include "debug/diag.h"
#include "drivers/rail/sl_subg_radio.h"
#include "4b6b.h"
#include "manchester.h"

#include "os.h"
#include "rtos_err.h"
#include "sl_core.h"

/* ------------------------------------------------------------------------- *
 * Byte order and logging -- local replacements for Zephyr's
 * zephyr/sys/byteorder.h and zephyr/logging/log.h. See item 5 above.
 * ------------------------------------------------------------------------- */

static inline uint16_t aps_get_be16(const uint8_t *p)
{
	return (uint16_t)((p[0] << 8) | p[1]);
}

static inline uint32_t aps_get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | p[3];
}

static inline void aps_put_be16(uint16_t v, uint8_t *p)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static inline void aps_put_be32(uint32_t v, uint8_t *p)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

/* Wired to dbg_printf() (see src/debug/dbg_log.h) rather than bare printf():
 * this session's `commander rtt connect` kept dropping mid-test regardless
 * of fix attempted, so every APS_LOG_* call also lands in dbg_log's RAM
 * ring buffer, fetchable after a run with a single one-shot memory read
 * instead of needing a live debug connection to survive the whole thing.
 * See src/drivers/rail/sl_subg_radio.c and src/app.c's git history for how
 * the original printf() backend got added and why: it's what caught the
 * sl_rail_util_init() double-init bug on first hardware bring-up.
 * ##__VA_ARGS__ is a GNU extension (drops the trailing comma when no
 * varargs are given) -- fine here, this project only ever builds with the
 * GCC toolchain (tools/build.sh, cmake_gcc/). Every call site below already
 * carries a real, useful message (frequency tuning results, command parse
 * failures, send-and-listen outcomes) -- these were written the first time
 * as if a backend existed, so wiring one up needed no changes at the call
 * sites.
 */
#define APS_LOG_INF(fmt, ...) dbg_printf("[aps] " fmt "\r\n", ##__VA_ARGS__)
#define APS_LOG_WRN(fmt, ...) dbg_printf("[aps] WARN: " fmt "\r\n", ##__VA_ARGS__)
#define APS_LOG_ERR(fmt, ...) dbg_printf("[aps] ERROR: " fmt "\r\n", ##__VA_ARGS__)
#define APS_LOG_DBG(fmt, ...) dbg_printf("[aps] " fmt "\r\n", ##__VA_ARGS__)
#define APS_LOG_HEXDUMP_INF(data, len, label) aps_log_hexdump(data, len, label)

#define MDT_PKT_TYPE_PUMP   0xA7U

/* Verbose mode only. The pump serial is the 3 bytes after the 0xa7 packet
 * type; the first two are masked so logs a tester sends don't carry it,
 * leaving the last two digits to tell pumps apart.
 */
static void aps_log_hexdump(const uint8_t *data, uint16_t len, const char *label)
{
	if (!dbg_log_verbose()) {
		return;
	}
	dbg_printf("[aps] %s (%u B):", label, len);
	for (uint16_t i = 0; i < len; i++) {
		if (len >= 4U && data[0] == MDT_PKT_TYPE_PUMP && (i == 1U || i == 2U)) {
			dbg_printf(" **");
		} else {
			dbg_printf(" %02x", data[i]);
		}
	}
	dbg_printf("\r\n");
}

/* Opcode of a Medtronic pump packet (type, 3-byte serial, opcode), or -1. */
static int mdt_opcode(const uint8_t *pkt, uint16_t len)
{
	return (len >= 5U && pkt[0] == MDT_PKT_TYPE_PUMP) ? pkt[4] : -1;
}

/* One compact log line per pump exchange -- the default log is meant to
 * cover hours, so detail (sizes, timings, packet dumps) is verbose-only.
 */
static void log_exchange(int op, bool ok, uint32_t timeout_ms, bool wake)
{
	char opbuf[8];

	if (op >= 0) {
		(void)snprintf(opbuf, sizeof(opbuf), "%02x", (unsigned)op);
	} else {
		(void)snprintf(opbuf, sizeof(opbuf), "--");
	}
	if (ok) {
		uint32_t ms = 0;
		unsigned rearm = 0;

		sl_subg_get_last_rx_timing(&ms, &rearm);
		/* Timing detail where it can explain misses: every wake-up, and
		 * any reply not caught in the first listen slot.
		 */
		if (wake) {
			dbg_printf("pump %s wake: ok %d dBm, burst %lu ms, reply +%lu ms, slot %u @ %+ld kHz\r\n",
				   opbuf, sl_subg_get_last_rssi(),
				   (unsigned long)sl_subg_get_last_tx_ms(), (unsigned long)ms, rearm,
				   (long)(sl_subg_get_last_rx_sweep_hz() / 1000));
		} else if (rearm > 1U) {
			dbg_printf("pump %s: ok %d dBm, reply +%lu ms, slot %u @ %+ld kHz\r\n", opbuf,
				   sl_subg_get_last_rssi(), (unsigned long)ms, rearm,
				   (long)(sl_subg_get_last_rx_sweep_hz() / 1000));
		} else {
			dbg_printf("pump %s: ok %d dBm\r\n", opbuf, sl_subg_get_last_rssi());
		}
	} else {
		if (wake) {
			dbg_printf("pump %s wake: NO REPLY (burst %lu ms, listen %lu ms)\r\n", opbuf,
				   (unsigned long)sl_subg_get_last_tx_ms(), (unsigned long)timeout_ms);
		} else {
			dbg_printf("pump %s: NO REPLY (%lu ms)\r\n", opbuf, (unsigned long)timeout_ms);
		}
	}
}

/* ------------------------------------------------------------------------- *
 * Protocol constants
 * ------------------------------------------------------------------------- */

#define APS_SW_VERSION "subg_rfspy 2.2"
#define APS_STATE_OK   "OK"

/* Minimed NA (916 MHz) and WW (868 MHz) bands, as the legacy firmware
 * accepted. Both are served by the same RAIL PHY and matching network; only
 * the frequency changes. 431-435 (Omnipod) stays out of scope. An out-of-band
 * frequency is logged and discarded, leaving the radio on its previous
 * setting -- legacy behaviour, preserved.
 */
#define APS_FREQ_916_MIN 914000000U
#define APS_FREQ_916_MAX 918000000U
#define APS_FREQ_868_MIN 866000000U
#define APS_FREQ_868_MAX 870000000U

/* RFM69/RAIL crystal used by the CC111x-compatible register encoding the host
 * sends. NOT the radio's own crystal -- carried over unchanged from the RFM69
 * port, since this is the host protocol's own frequency encoding, not
 * anything specific to the radio underneath.
 */
#define APS_RILEYLINK_FXOSC 24000000ULL

enum aps_cmd {
	CMD_GET_STATE       = 0x01,
	CMD_GET_VER         = 0x02,
	CMD_GET_PKT         = 0x03,
	CMD_SEND_PKT        = 0x04,
	CMD_SEND_AND_LISTEN = 0x05,
	CMD_UPDATE_REG      = 0x06,
	CMD_RESET           = 0x07,
	CMD_LED             = 0x08,
	CMD_READ_REG        = 0x09,
	CMD_SET_MODE_REG    = 0x0A,
	CMD_SET_SW_ENCODING = 0x0B,
	CMD_SET_PREAMBLE    = 0x0C,
	CMD_RESET_RADIO_CFG = 0x0D,
	CMD_GET_STATISTICS  = 0x0E,
};

enum aps_encoding {
	ENCODING_NONE = 0,
	ENCODING_MANCHESTER = 1,
	ENCODING_4B6B = 2,
};

struct aps_req {
	uint8_t cmd;
	int8_t rssi;
	uint16_t len;
	uint8_t param[APS_MAX_PARAM_LEN];
};

/* ------------------------------------------------------------------------- *
 * State
 * ------------------------------------------------------------------------- */

static enum aps_encoding encoding = ENCODING_NONE;
static uint8_t freq_reg[3] = { 0x12, 0x14, 0x83 };  /* legacy default: 433.92 MHz */

/*
 * Set when the host changes a frequency register; applied to the radio just
 * before the next radio command. See the source's extensive note on why this
 * is deferred rather than applied inline (a burst scattered across three
 * frequencies as AndroidAPS writes three registers mid-transmit) -- unchanged
 * reasoning, carried over verbatim since it has nothing to do with which
 * radio is underneath.
 */
static bool freq_pending;
static uint8_t use_pkt_len;
static bool active;

static uint32_t loop_count;   /* drives the statistics updTime field */

/* ------------------------------------------------------------------------- *
 * Response helpers
 * ------------------------------------------------------------------------- */

/* Bare status byte, e.g. an error code. */
static void respond_code(uint8_t code)
{
	aps_transport_send(&code, 1);
}

/* Data-bearing response: [0xDD][payload...]. */
static void respond_data(const uint8_t *data, uint16_t len)
{
	uint8_t buf[APS_RESP_MAX_LEN];

	if (len > sizeof(buf) - 1) {
		APS_LOG_WRN("response %u B truncated to %u", len, (unsigned)sizeof(buf) - 1);
		len = sizeof(buf) - 1;
	}

	buf[0] = APS_RESP_SUCCESS;
	memcpy(&buf[1], data, len);
	aps_transport_send(buf, len + 1);
}

/* ------------------------------------------------------------------------- *
 * Encoding
 * ------------------------------------------------------------------------- */

static uint16_t encode(const uint8_t *src, uint8_t *dst, uint16_t len)
{
	switch (encoding) {
	case ENCODING_NONE:
		memcpy(dst, src, len);
		return len;
	case ENCODING_MANCHESTER:
		return encode_manchester(src, dst, len) ? len * 2 : 0;
	case ENCODING_4B6B:
		return encode_4b6b(src, dst, len);
	default:
		return 0;
	}
}

static uint16_t decode(const uint8_t *src, uint8_t *dst, uint16_t len)
{
	switch (encoding) {
	case ENCODING_NONE:
		memcpy(dst, src, len);
		return len;
	case ENCODING_MANCHESTER:
		return decode_manchester(src, dst, len);
	case ENCODING_4B6B:
		return decode_4b6b(src, dst, len);
	default:
		return 0;
	}
}

/* ------------------------------------------------------------------------- *
 * Frequency
 * ------------------------------------------------------------------------- */

static uint32_t freq_from_regs(void)
{
	uint32_t reg = ((uint32_t)freq_reg[0] << 16) |
		       ((uint32_t)freq_reg[1] << 8) | freq_reg[2];

	return (uint32_t)(((uint64_t)reg * APS_RILEYLINK_FXOSC) >> 16);
}

/* Called immediately before a radio command -- see the DISPATCH MODEL note at
 * the top of this file for why "before a radio command" and "from the
 * transport callback" are no longer different contexts here.
 */
static void apply_pending_freq(void)
{
	uint32_t hz;

	if (!freq_pending) {
		return;
	}
	freq_pending = false;

	hz = freq_from_regs();

	if ((hz < APS_FREQ_916_MIN || hz > APS_FREQ_916_MAX)
	    && (hz < APS_FREQ_868_MIN || hz > APS_FREQ_868_MAX)) {
		/* Legacy logged and discarded, leaving the radio unchanged. Kept --
		 * a host asking for 433 (Omnipod) gets ignored rather than retuned.
		 */
		APS_LOG_WRN("frequency %u Hz outside the 868/916 MHz bands, ignored", (unsigned)hz);
		return;
	}

	if (sl_subg_set_freq(hz) != 0) {
		APS_LOG_ERR("sl_subg_set_freq failed (outside channel map)");
		return;
	}

	/*
	 * Read the frequency back rather than trusting the write -- carried over
	 * from a real bug on the RFM69 port (a HackRF capture caught the radio
	 * transmitting on the config-table default while this function logged
	 * every frequency AndroidAPS asked for; the tune was computed and logged
	 * but never took effect). sl_subg_get_freq() reads back RAIL channel
	 * metadata; the HackRF sweep independently confirms that requested tuning
	 * changes take effect and preserve channel spacing. Metadata is not an
	 * independent measurement of absolute RF carrier frequency.
	 */
	{
		uint32_t actual = sl_subg_get_freq();
		int32_t err_hz = (int32_t)(actual - hz);

		if (err_hz > 5000 || err_hz < -5000) {
			APS_LOG_ERR("tune FAILED: asked %u Hz, radio reads %u Hz (%+d)",
				    (unsigned)hz, (unsigned)actual, (int)err_hz);
		} else {
			APS_LOG_INF("tuned to %u Hz (radio reads %u)", (unsigned)hz, (unsigned)actual);
		}
	}
}

/* ------------------------------------------------------------------------- *
 * Commands
 * ------------------------------------------------------------------------- */

static void cmd_get_state(void)
{
	respond_data((const uint8_t *)APS_STATE_OK, strlen(APS_STATE_OK));
}

static void cmd_get_version(void)
{
	respond_data((const uint8_t *)APS_SW_VERSION, strlen(APS_SW_VERSION));
}

static void cmd_set_sw_encoding(const uint8_t *p, uint16_t len)
{
	if (len < 1) {
		return;   /* legacy: no response on a short frame */
	}

	switch (p[0]) {
	case ENCODING_NONE:
	case ENCODING_MANCHESTER:
	case ENCODING_4B6B:
		encoding = (enum aps_encoding)p[0];
		APS_LOG_INF("encoding set to %u", p[0]);
		respond_code(APS_RESP_SUCCESS);
		break;
	default:
		respond_code(APS_RESP_PARAM_ERROR);
		break;
	}
}

static void cmd_update_reg(const uint8_t *p, uint16_t len)
{
	uint8_t addr, value;

	/* AndroidAPS sends 2 bytes, Loop sends 10; only the first two are read.
	 * Legacy returned WITHOUT any response on a short frame -- preserved, so
	 * the client times out exactly as before.
	 */
	if (len < 2) {
		APS_LOG_WRN("CMD_UPDATE_REG len %u < 2, no response", len);
		return;
	}

	addr = p[0];
	value = p[1];

	switch (addr) {
	case 0x02:
		use_pkt_len = 1;
		APS_LOG_INF("fixed RX payload length = %u", value);
		break;
	case 0x09:
	case 0x0A:
	case 0x0B:
		/* Record only. Applied just before the next radio command, so a
		 * change can never land mid-burst.
		 */
		freq_reg[addr - 0x09] = value;
		freq_pending = true;
		break;
	case 0x0C:
		/* Legacy switched to MINIMED_WWL (868 MHz) on 0x59. One PHY serves
		 * both bands here, so this only re-applies the frequency registers
		 * (868 or 916, whichever the host wrote) -- deferred, for the same
		 * reason as the frequency registers.
		 */
		if (value == 0x59) {
			APS_LOG_INF("host requested Minimed mode; will reapply frequency");
			freq_pending = true;
		}
		break;
	default:
		if (dbg_log_verbose()) {
			APS_LOG_DBG("CMD_UPDATE_REG addr 0x%02x ignored", addr);
		}
		break;
	}

	respond_code(APS_RESP_SUCCESS);
}

static void cmd_read_reg(const uint8_t *p, uint16_t len)
{
	uint8_t value;

	if (len < 1) {
		APS_LOG_WRN("CMD_READ_REG len 0, no response");
		return;
	}

	switch (p[0]) {
	case 0x09:
	case 0x0A:
	case 0x0B:
		value = freq_reg[p[0] - 0x09];
		break;
	default:
		/* Legacy stub: every other address returns 0x5A. Not a real read. */
		value = 0x5A;
		break;
	}

	respond_data(&value, 1);
}

static void cmd_set_preamble(const uint8_t *p, uint16_t len)
{
	if (len < 2) {
		return;
	}
	/* Big-endian on the wire. Not otherwise acted on -- matches legacy, which
	 * also only logged it. APS_LOG_INF is a no-op until a real logging
	 * backend exists (see item 5 in the file banner), so p would otherwise be
	 * an unused parameter; aps_get_be16() is still called for its own sake so
	 * this keeps parsing the field even while nothing consumes the value.
	 */
	(void)aps_get_be16(p);
	APS_LOG_INF("preamble = %u", aps_get_be16(p));
	respond_code(APS_RESP_SUCCESS);
}

static void cmd_reset_radio_cfg(void)
{
	sl_subg_reset_radio_cfg();
	encoding = ENCODING_NONE;
	respond_code(APS_RESP_SUCCESS);
}

static void cmd_get_statistics(void)
{
	/* 20 bytes, all multi-byte fields big-endian. Field order is part of the
	 * wire format -- see docs/aps-protocol-spec.md section 3 in the source repo.
	 */
	uint8_t buf[20] = { 0 };

	aps_put_be32(loop_count * 10, &buf[0]);   /* updTime, ms */
	aps_put_be16(0, &buf[4]);                 /* rxOverflowCnt      (always 0) */
	aps_put_be16(0, &buf[6]);                 /* rxFifoOverflowCnt  (always 0) */
	aps_put_be16(sl_subg_get_rx_count(), &buf[8]);
	aps_put_be16(sl_subg_get_tx_count(), &buf[10]);
	aps_put_be16(0, &buf[12]);                /* crcFailCnt         (always 0) */
	aps_put_be16(0, &buf[14]);                /* spiSyncFailCnt     (always 0) */
	aps_put_be16(0, &buf[16]);                /* placeholder0 */
	aps_put_be16(0, &buf[18]);                /* placeholder1 */

	respond_data(buf, sizeof(buf));
}

/* ------------------------------------------------------------------------- *
 * Radio commands
 *
 * Parameters are parsed with aps_get_be16/32 rather than by overlaying a
 * packed struct and byte-swapping in place -- the legacy code took the
 * address of unaligned packed members and cast them, which is undefined
 * behaviour. See docs/aps-protocol-spec.md section 6.3 in the source repo.
 * ------------------------------------------------------------------------- */

/* RileyLink clients expect CC111x-style RSSI. Legacy formula, truncation included. */
static uint8_t rssi_to_cc111x(int16_t dbm)
{
	return (uint8_t)((dbm + 73) * 2);
}

/* Emit [0xDD][rssi][pktCnt][payload...] for a received packet. */
static void respond_rx_packet(const uint8_t *pkt, uint16_t len)
{
	uint8_t buf[2 + SL_SUBG_MAX_PKT_LEN];

	if (len > SL_SUBG_MAX_PKT_LEN) {
		len = SL_SUBG_MAX_PKT_LEN;
	}

	buf[0] = rssi_to_cc111x(sl_subg_get_last_rssi());
	buf[1] = (uint8_t)(sl_subg_get_rx_count() & 0xFF);
	memcpy(&buf[2], pkt, len);

	respond_data(buf, len + 2);
}

static void respond_rx_status(enum sl_subg_rx_status st, const uint8_t *pkt, uint8_t len)
{
	switch (st) {
	case SL_SUBG_RX_OK:
		respond_rx_packet(pkt, len);
		break;
	case SL_SUBG_RX_TIMEOUT:
		respond_code(APS_RESP_RX_TIMEOUT);
		break;
	case SL_SUBG_RX_INTERRUPTED:
		respond_code(APS_RESP_CMD_INTERRUPTED);
		break;
	}
}

/* CMD_GET_PKT: [listenChan][listenTimeout BE32] */
static void cmd_get_pkt(const uint8_t *p, uint16_t len)
{
	apply_pending_freq();
	uint8_t raw[SL_SUBG_MAX_PKT_LEN] = { 0 };
	uint8_t dec[SL_SUBG_MAX_PKT_LEN] = { 0 };
	uint8_t raw_len = 0;
	uint16_t dec_len;
	uint32_t timeout;
	enum sl_subg_rx_status st;

	if (len < 5) {
		respond_code(APS_RESP_PARAM_ERROR);
		return;
	}

	timeout = aps_get_be32(&p[1]);   /* p[0] is listenChan, accepted and unused */
	if (timeout == 0U) {
		/* "Listen until told otherwise" is legitimate: exempt it from
		 * the watchdog supervisor's stuck-command check.
		 */
		diag_aps_busy(false);
	}

	st = sl_subg_get_pkt(raw, &raw_len, timeout);
	if (st != SL_SUBG_RX_OK) {
		if (st == SL_SUBG_RX_TIMEOUT) {
			pump_stats_miss();
			log_exchange(-1, false, timeout, false);
		} else {
			APS_LOG_INF("listen: ended (status %d)", st);
		}
		respond_rx_status(st, NULL, 0);
		return;
	}

	sl_subg_accept_last_rx();
	pump_stats_reply(sl_subg_get_last_rssi());
	dec_len = decode(raw, dec, raw_len);
	log_exchange(mdt_opcode(dec, dec_len), true, timeout, false);
	APS_LOG_HEXDUMP_INF(dec, dec_len, "pump reply");
	respond_rx_packet(dec, dec_len);
}

/* Strip one trailing zero byte, as the legacy TX path did for Minimed. The radio
 * layer appends its own terminator, so a caller-supplied one is redundant.
 */
static uint16_t trim_trailing_zero(const uint8_t *pkt, uint16_t len)
{
	if (len > 0 && pkt[len - 1] == 0) {
		return len - 1;
	}
	return len;
}

/* CMD_SEND_PKT: [sendChan][repeatCnt][repeatIntvl BE16][preambleExtend BE16][payload...] */
static void cmd_send_pkt(const uint8_t *p, uint16_t len)
{
	apply_pending_freq();
	uint8_t enc[SL_SUBG_MAX_PKT_LEN] = { 0 };
	uint16_t payload_len, enc_len;
	uint8_t repeat_cnt;
	uint16_t repeat_intvl;

	if (len < 6) {
		respond_code(APS_RESP_PARAM_ERROR);
		return;
	}

	repeat_cnt = p[1];
	repeat_intvl = aps_get_be16(&p[2]);
	payload_len = trim_trailing_zero(&p[6], len - 6);

	enc_len = encode(&p[6], enc, payload_len);
	if (enc_len == 0 || enc_len > sizeof(enc)) {
		respond_code(APS_RESP_PARAM_ERROR);
		return;
	}

	sl_subg_send_pkt(enc, (uint8_t)enc_len, repeat_cnt, repeat_intvl);
	respond_code(APS_RESP_SUCCESS);
}

/* MDT_PKT_TYPE_PUMP (0xA7) is defined near the top, before the log helpers. */
#define MDT_ADDR_LEN        4U   /* packet type + 3-byte device serial */

static OS_TICK aps_ms_to_ticks(uint32_t ms)
{
	RTOS_ERR err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	OS_RATE_HZ hz = OSTimeTickRateHzGet(&err);

	if (hz == 0) {
		return (OS_TICK)ms;
	}
	return (OS_TICK)(((uint64_t)ms * hz) / 1000U);
}

static uint32_t aps_ticks_to_ms(OS_TICK ticks)
{
	RTOS_ERR err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	OS_RATE_HZ hz = OSTimeTickRateHzGet(&err);

	if (hz == 0) {
		return (uint32_t)ticks;
	}
	return (uint32_t)(((uint64_t)ticks * 1000U) / hz);
}

/*
 * Listen for a reply from the device @p addr (packet type + serial, taken
 * from the packet the host just asked us to send -- never configured here;
 * the serial is whatever pump the host is set up for). A well-formed
 * Medtronic frame from a DIFFERENT device -- another pump nearby, or another
 * controller talking to its own pump -- is dropped and listening continues
 * for the rest of @p timeout, instead of being handed to the host as if it
 * were the reply. Anything that doesn't decode as a Medtronic header at all
 * is passed through unchanged, so the host's own validation still sees it.
 * @p addr NULL disables filtering (payload isn't a Medtronic pump packet).
 */
static enum sl_subg_rx_status listen_for_reply(const uint8_t *addr, uint32_t timeout,
					       uint8_t *raw, uint8_t *raw_len,
					       uint8_t *dec, uint16_t *dec_len)
{
	RTOS_ERR err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	const OS_TICK deadline = OSTimeGet(&err) + aps_ms_to_ticks(timeout);
	uint32_t remaining = timeout;
	enum sl_subg_rx_status st;

	for (;;) {
		st = sl_subg_get_pkt(raw, raw_len, remaining);
		if (st != SL_SUBG_RX_OK) {
			return st;
		}

		*dec_len = decode(raw, dec, *raw_len);

		if (addr == NULL || *dec_len < MDT_ADDR_LEN || dec[0] != MDT_PKT_TYPE_PUMP
		    || memcmp(dec, addr, MDT_ADDR_LEN) == 0) {
			sl_subg_accept_last_rx();
			return SL_SUBG_RX_OK;
		}

		APS_LOG_INF("ignored a frame from another pump (****%02x)", dec[3]);

		if (timeout != 0) {
			OS_TICK now;

			err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
			now = OSTimeGet(&err);
			if ((int32_t)(deadline - now) <= 0) {
				return SL_SUBG_RX_TIMEOUT;
			}
			remaining = aps_ticks_to_ms(deadline - now);
			if (remaining == 0) {
				return SL_SUBG_RX_TIMEOUT;
			}
		}
	}
}

/*
 * CMD_SEND_AND_LISTEN:
 * [sendChan][repeatCnt][repeatIntvl BE16][listenChan][listenTimeout BE32]
 * [retryCnt][preambleExtend BE16][payload...]
 */
static void cmd_send_and_listen(const uint8_t *p, uint16_t len)
{
	apply_pending_freq();
	uint8_t enc[SL_SUBG_MAX_PKT_LEN] = { 0 };
	uint8_t raw[SL_SUBG_MAX_PKT_LEN] = { 0 };
	uint8_t dec[SL_SUBG_MAX_PKT_LEN] = { 0 };
	uint8_t raw_len = 0;
	uint16_t payload_len, enc_len, dec_len;
	uint8_t repeat_cnt, retry_cnt;
	uint16_t repeat_intvl;
	uint32_t timeout;
	enum sl_subg_rx_status st;

	if (len < 12) {
		respond_code(APS_RESP_PARAM_ERROR);
		return;
	}

	repeat_cnt = p[1];
	repeat_intvl = aps_get_be16(&p[2]);
	timeout = aps_get_be32(&p[5]);
	retry_cnt = p[9];
	if (timeout == 0U) {
		diag_aps_busy(false);	/* indefinite listen: see cmd_get_pkt() */
	}
	payload_len = trim_trailing_zero(&p[12], len - 12);

	enc_len = encode(&p[12], enc, payload_len);
	if (enc_len == 0 || enc_len > sizeof(enc)) {
		respond_code(APS_RESP_PARAM_ERROR);
		return;
	}

	if (dbg_log_verbose()) {
		APS_LOG_INF("send+listen: %u B payload -> %u B encoded, listen %u ms, retries %u",
			    (unsigned)payload_len, (unsigned)enc_len, (unsigned)timeout,
			    (unsigned)retry_cnt);
	}
	/* A wake-up is the one exchange sent as a long burst of repeats. */
	const bool wake = (repeat_cnt > 0U);
	const int op = mdt_opcode(&p[12], payload_len);

	/* Address to expect the reply from: copied out of the host's own
	 * outgoing packet, so it's always the pump the host is configured for.
	 */
	const uint8_t *addr = (payload_len >= MDT_ADDR_LEN && p[12] == MDT_PKT_TYPE_PUMP)
			      ? &p[12] : NULL;

	sl_subg_send_pkt(enc, (uint8_t)enc_len, repeat_cnt, repeat_intvl);
	st = listen_for_reply(addr, timeout, raw, &raw_len, dec, &dec_len);

	/* Retry loop: resend with repeatCnt forced to 0, as in legacy. */
	while (st == SL_SUBG_RX_TIMEOUT && retry_cnt > 0) {
		APS_LOG_DBG("send-and-listen retry, %u left", retry_cnt);
		sl_subg_send_pkt(enc, (uint8_t)enc_len, 0, repeat_intvl);
		st = listen_for_reply(addr, timeout, raw, &raw_len, dec, &dec_len);
		retry_cnt--;
	}

	if (st != SL_SUBG_RX_OK) {
		if (st == SL_SUBG_RX_TIMEOUT) {
			pump_stats_miss();
			if (wake) {
				pump_stats_wakeup(false);
			}
			log_exchange(op, false, timeout, wake);
		} else {
			APS_LOG_INF("send+listen: ended (status %d)", st);
		}
		respond_rx_status(st, NULL, 0);
		return;
	}

	pump_stats_reply(sl_subg_get_last_rssi());
	if (wake) {
		pump_stats_wakeup(true);
	}
	log_exchange(op, true, timeout, wake);
	APS_LOG_HEXDUMP_INF(dec, dec_len, "pump reply");
	respond_rx_packet(dec, dec_len);
}

/* ------------------------------------------------------------------------- *
 * Dispatch
 * ------------------------------------------------------------------------- */

static void aps_dispatch(const struct aps_req *req)
{
	switch (req->cmd) {
	case CMD_GET_STATE:
		cmd_get_state();
		break;
	case CMD_GET_VER:
		cmd_get_version();
		break;
	case CMD_GET_PKT:
		cmd_get_pkt(req->param, req->len);
		break;
	case CMD_SEND_PKT:
		cmd_send_pkt(req->param, req->len);
		break;
	case CMD_SEND_AND_LISTEN:
		cmd_send_and_listen(req->param, req->len);
		break;
	case CMD_UPDATE_REG:
		cmd_update_reg(req->param, req->len);
		break;
	case CMD_LED:
		/* Accepted and ignored, as in the legacy firmware. */
		respond_code(APS_RESP_SUCCESS);
		break;
	case CMD_READ_REG:
		cmd_read_reg(req->param, req->len);
		break;
	case CMD_SET_MODE_REG:
		/* Accepted and ignored. */
		respond_code(APS_RESP_SUCCESS);
		break;
	case CMD_SET_SW_ENCODING:
		cmd_set_sw_encoding(req->param, req->len);
		break;
	case CMD_SET_PREAMBLE:
		cmd_set_preamble(req->param, req->len);
		break;
	case CMD_RESET_RADIO_CFG:
		cmd_reset_radio_cfg();
		break;
	case CMD_GET_STATISTICS:
		cmd_get_statistics();
		break;
	case CMD_RESET:
		/* Legacy has NO case for 0x07: it falls through to default, is logged
		 * as unknown, and produces no response at all. The client times out.
		 * Reproduced deliberately -- changing it is a protocol change.
		 */
	default:
		APS_LOG_WRN("unknown command 0x%02x (no response, as in legacy)", req->cmd);
		break;
	}
}

/* ------------------------------------------------------------------------- *
 * Dispatch task -- see item 4 in the file banner.
 * ------------------------------------------------------------------------- */

/* Depth 4, as in the source's K_MSGQ_DEFINE(aps_msgq, sizeof(struct aps_req),
 * 4, 4) -- absorbs a three-write frequency burst (CMD_UPDATE_REG, though,
 * never actually enters this queue; see below) without dropping a queued
 * command. Stack size in CPU_STK units (Micrium OS's native stack element
 * type, not bytes) -- not yet tuned against a real measured high-water mark,
 * carried over as a reasonable starting guess from the source's 2048-BYTE
 * Zephyr stack.
 */
#define APS_TASK_STACK_SIZE_ELEMS 512
/*
 * 53: numerically just below (i.e. lower-urgency than, per Micrium OS's
 * 0-is-highest convention) all three real Bluetooth stack task priorities in
 * this project's own config/sl_bt_rtos_config_s2.h --
 * SL_BT_RTOS_EVENT_HANDLER_TASK_PRIORITY (50), SL_BT_RTOS_HOST_STACK_TASK_PRIORITY
 * (51), SL_BT_RTOS_LINK_LAYER_TASK_PRIORITY (52) -- so this task never
 * preempts any of them, mirroring the source's "priority below the
 * Bluetooth RX thread" requirement (APS_THREAD_PRIORITY). OS_CFG_PRIO_MAX is
 * 64 in this project's config/os_cfg.h, so 53 is comfortably in range.
 */
#define APS_TASK_PRIORITY 53
#define APS_QUEUE_DEPTH 4

static CPU_STK s_aps_task_stack[APS_TASK_STACK_SIZE_ELEMS];
static OS_TCB s_aps_task_tcb;
static OS_Q s_aps_queue;

/* OSQPost() posts a POINTER, not a value copy (unlike FreeRTOS's
 * xQueueSend(), which the previous version of this file relied on) -- see
 * item 4 in the file banner. Sized to exactly APS_QUEUE_DEPTH so a pool slot
 * is never in use by more than one queued command at a time -- but matching
 * the queue's max_qty to the pool size only bounds how many posts the queue
 * itself will accept; it does NOT by itself stop a pool slot from being
 * overwritten while still queued, since the pool write and the post used to
 * happen in the wrong order relative to that limit. See
 * s_aps_req_outstanding for the actual guarantee and the real bug this
 * replaced.
 */
static struct aps_req s_aps_req_pool[APS_QUEUE_DEPTH];
static uint8_t s_aps_req_pool_next;
/*
 * REAL BUG, found while chasing why AndroidAPS's real mmtune traffic (many
 * rapid CMD_SEND_AND_LISTEN commands, one right after another, each
 * potentially blocking aps_task_fn() in aps_dispatch() for up to its own
 * listen timeout) kept failing against a live pump in ways this file's own
 * slower, one-command-at-a-time manual probe testing never reproduced --
 * see DEBUGGING_NOTES_2026-09-23.md. The comment above s_aps_req_pool
 * reasoned that bounding the queue to APS_QUEUE_DEPTH outstanding posts
 * keeps a pool slot from ever being reused while still queued, but that
 * reasoning has a gap: aps_put_cmd() used to write into
 * s_aps_req_pool[s_aps_req_pool_next] and only THEN attempt OSQPost() and
 * check whether it succeeded. If a 5th command arrived while 4 were still
 * genuinely outstanding (the consumer task blocked inside aps_dispatch()
 * on command #1), the write for #5 landed in the same physical slot as
 * still-queued #1 -- corrupting its cmd/rssi/len/param in place -- before
 * the OSQPost() call for #5 was ever reached, let alone found to be
 * refused. The "busy, command 0x%02x dropped" log this produces names the
 * NEW command, giving no indication that an OLDER, still-pending one was
 * just silently corrupted underneath it and will be dispatched with #5's
 * contents instead of its own. This counter, checked before the pool slot
 * is touched at all, is what the depth-matching comment above intended to
 * guarantee.
 */
static uint8_t s_aps_req_outstanding;

static void aps_task_fn(void *p_arg)
{
	RTOS_ERR err;

	(void)p_arg;

	while (true) {
		OS_MSG_SIZE msg_size;
		struct aps_req *req;

		err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
		req = (struct aps_req *)OSQPend(&s_aps_queue, 0, OS_OPT_PEND_BLOCKING,
						&msg_size, NULL, &err);
		if (RTOS_ERR_CODE_GET(err) != RTOS_ERR_NONE || req == NULL) {
			continue;
		}
		/* Source's Subg_ClrIntFlg(): clear any stale preemption request
		 * once, here, before the command runs -- must happen from this
		 * task, immediately before dispatch, not from aps_put_cmd()'s
		 * caller context, or an abort arriving between enqueue and
		 * dequeue would be cleared before the command it was meant to
		 * interrupt ever runs.
		 */
		sl_subg_clear_abort();
		loop_count++;
		diag_aps_busy(true);
		aps_dispatch(req);
		diag_aps_busy(false);

		/* Only now is req's pool slot truly free for reuse -- aps_dispatch()
		 * reads req's fields throughout, including inside the radio calls
		 * it makes, so decrementing any earlier (e.g. right after dequeue)
		 * would let a new command's aps_put_cmd() reuse this same slot
		 * while dispatch is still reading it, reintroducing the exact
		 * corruption this counter exists to prevent.
		 */
		{
			CORE_DECLARE_IRQ_STATE;

			CORE_ENTER_ATOMIC();
			s_aps_req_outstanding--;
			CORE_EXIT_ATOMIC();
		}
	}
}

/* ------------------------------------------------------------------------- *
 * Public API
 * ------------------------------------------------------------------------- */

void aps_put_cmd(const uint8_t *buf, uint16_t len, int8_t rssi)
{
	uint16_t param_len;

	if (buf == NULL || len == 0) {
		return;
	}

	/* Legacy self-consistency check: byte 0 counts everything after itself. */
	if (len == 1 || buf[0] != len - 1) {
		APS_LOG_DBG("malformed frame (len %u, byte0 0x%02x), dropped", len, buf[0]);
		return;
	}

	param_len = len - 2;

	/*
	 * BOUNDS CHECK -- carried over from the source's fix for a real overflow
	 * (docs/aps-protocol-spec.md section 7 there). Legacy Aps_PutCmd() did:
	 *     req.pktLen = len - 2;
	 *     memcpy(req.pkt, pBuf + 2, req.pktLen);
	 * with req.pkt only 123 bytes and len up to 150 from the Data
	 * characteristic -- a 25-byte stack overflow reachable over an
	 * unauthenticated BLE link.
	 */
	if (param_len > APS_MAX_PARAM_LEN) {
		APS_LOG_WRN("frame params %u B exceed %u, rejected",
			    param_len, APS_MAX_PARAM_LEN);
		respond_code(APS_RESP_PARAM_ERROR);
		return;
	}

	if (!active) {
		APS_LOG_DBG("APS inactive, frame dropped");
		return;
	}

	/* CMD_UPDATE_REG runs inline in the source too (never queued), so this
	 * needs no adjustment for the synchronous dispatch model here.
	 */
	if (buf[1] == CMD_UPDATE_REG) {
		cmd_update_reg(&buf[2], param_len);
		return;
	}

	{
		struct aps_req *slot;
		RTOS_ERR err;
		bool reserved;

		/* Reserve a slot BEFORE touching it -- see s_aps_req_outstanding's
		 * own comment. Checking and incrementing atomically closes the
		 * window the old code left open between "decide a slot is free"
		 * and "write into it".
		 */
		{
			CORE_DECLARE_IRQ_STATE;

			CORE_ENTER_ATOMIC();
			reserved = s_aps_req_outstanding < APS_QUEUE_DEPTH;
			if (reserved) {
				s_aps_req_outstanding++;
			}
			CORE_EXIT_ATOMIC();
		}

		if (!reserved) {
			APS_LOG_DBG("busy, command 0x%02x dropped", buf[1]);
			return;
		}

		slot = &s_aps_req_pool[s_aps_req_pool_next];
		s_aps_req_pool_next = (uint8_t)((s_aps_req_pool_next + 1) % APS_QUEUE_DEPTH);

		slot->cmd = buf[1];
		slot->rssi = rssi;
		slot->len = param_len;
		memcpy(slot->param, &buf[2], param_len);

		/* Non-blocking, matching the source's k_msgq_put(..., K_NO_WAIT):
		 * OSQPost() never blocks the poster in Micrium OS (unlike
		 * OSQPend()) -- a full queue simply returns an error rather than
		 * blocking the caller (the BLE GATT write callback, once that
		 * layer exists). The s_aps_req_outstanding reservation above
		 * already guarantees this can't actually happen anymore (queue
		 * capacity exactly matches APS_QUEUE_DEPTH), but the check is kept
		 * as a genuine belt-and-suspenders rather than an assert, since a
		 * dropped-but-already-reserved slot would otherwise leak a count
		 * forever.
		 */
		err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
		OSQPost(&s_aps_queue, slot, sizeof(*slot), OS_OPT_POST_FIFO, &err);
		if (RTOS_ERR_CODE_GET(err) != RTOS_ERR_NONE) {
			CORE_DECLARE_IRQ_STATE;

			APS_LOG_DBG("busy, command 0x%02x dropped", slot->cmd);
			CORE_ENTER_ATOMIC();
			s_aps_req_outstanding--;
			CORE_EXIT_ATOMIC();
		}
	}
}

void aps_set_active(bool on)
{
	if (!on) {
		/* Legacy aborted an in-flight receive when BLE dropped to advertising,
		 * which is what produced RESPONSE_CODE_CMD_INTERRUPTED. Preserved.
		 */
		sl_subg_abort();
	}
	active = on;
	APS_LOG_INF("APS %s", on ? "active" : "inactive");
}

void aps_init(void)
{
	RTOS_ERR err;

	err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	OSQCreate(&s_aps_queue, "aps cmd queue", APS_QUEUE_DEPTH, &err);

	err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	OSTaskCreate(&s_aps_task_tcb, "aps", aps_task_fn, NULL, APS_TASK_PRIORITY,
		    s_aps_task_stack, APS_TASK_STACK_SIZE_ELEMS / 10,
		    APS_TASK_STACK_SIZE_ELEMS, 0, 0, NULL,
		    OS_OPT_TASK_STK_CHK | OS_OPT_TASK_STK_CLR, &err);
	diag_register_stack("aps", s_aps_task_stack, APS_TASK_STACK_SIZE_ELEMS);

	/* sl_subg_radio_init() is the caller's responsibility, same as the source
	 * (subg_init() is called separately from wherever board init happens),
	 * not duplicated here.
	 */
	APS_LOG_INF("APS ready (%s)", APS_SW_VERSION);
}
