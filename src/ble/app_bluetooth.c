/*
 * Core Bluetooth application logic -- APS/BLE bridge.
 *
 * The boot case of sl_bt_on_event() below (advertising set creation, timing,
 * start) is substantially unchanged from the generated skeleton of this file
 * from Silicon Labs' "Bluetooth RAIL DMP - SoC Empty Micrium OS" example, so
 * that file's own notice is kept rather than just cited:
 *
 *   Copyright 2020 Silicon Laboratories Inc. www.silabs.com
 *   SPDX-License-Identifier: Zlib
 *   This software is provided 'as-is', without any express or implied
 *   warranty. In no event will the authors be held liable for any damages
 *   arising from the use of this software. Permission is granted to anyone
 *   to use this software for any purpose, including commercial
 *   applications, and to alter it and redistribute it freely, subject to
 *   the following restrictions: (1) the origin of this software must not be
 *   misrepresented; you must not claim that you wrote the original
 *   software -- an acknowledgment in the product documentation would be
 *   appreciated but is not required; (2) altered source versions must be
 *   plainly marked as such, and must not be misrepresented as being the
 *   original software; (3) this notice may not be removed or altered from
 *   any source distribution.
 *
 * Everything from sl_bt_evt_gatt_server_attribute_value_id onward, and the
 * connection-lifecycle handling, is new -- SPDX-License-Identifier for that
 * part: GPL-2.0-only, consistent with the rest of this repository. The
 * connection_opened/connection_closed cases add real behaviour (tracking
 * active_connection, aps_set_active()) on top of the original's bare
 * advertising-restart logic.
 *
 * This file is the entire BLE side of the RileyLink emulation: it dispatches
 * GATT writes on the IPS Data characteristic into aps_put_cmd(), and provides
 * the strong override of aps_transport_send() (weak default in
 * aps_transport.c) that turns an APS response into the real
 * write-then-notify handshake AndroidAPS/Loop expect. See
 * config/btconf/gatt_configuration.btconf for the GATT layout this drives
 * (UUIDs, properties, lengths) -- reproduced exactly from the legacy
 * RileyLink firmware, gattdb_ips_* symbol names below come from the real
 * generated autogen/gatt_db.h for this project, not guessed.
 *
 * INTEGRATION STATUS: this file, and the rest of src/, are checked
 * standalone against this project's real toolchain/include/define set
 * (tools/check_compile.sh) but are NOT YET wired into
 * orangelink_xg28.slcp's own source list -- a real Simplicity Studio build
 * of that project does not yet compile the files under src/aps, under
 * src/drivers/rail, or this one. That's the concrete remaining step before
 * this becomes a flashable image; not done here because it means editing
 * generated project
 * metadata (the .slcp source/include lists) outside Studio's own tooling,
 * which this session has already been burned by once (see the Range Test
 * component-entanglement note in git history) -- safer to do through
 * Studio's Project Configurator directly, with someone watching for
 * validation errors, than to hand-edit it blind.
 */

#include <stdio.h>
#include <string.h>

#include "app_assert.h"
#include "sl_bluetooth.h"
#include "app_bluetooth.h"
#include "gatt_db.h"

#include "aps.h"
#include "debug/dbg_log.h"
#include "debug/dbg_log_ble.h"
#include "debug/dbg_log_nus.h"
#include "debug/pump_stats.h"
#include "debug/diag.h"
#include "aps_transport.h"

#include "os.h"
#include "rtos_err.h"
#include "sl_apploader_util.h"
#include "sl_sleeptimer.h"
#include "nvm3_default.h"

/* The advertising set handle allocated from the Bluetooth stack. */
static uint8_t advertising_set_handle = 0xff;

/*
 * Set when a client writes Silicon Labs OTA Control. The reboot into the
 * AppLoader waits for connection_closed so the write response reaches the
 * client first -- Simplicity Connect then reconnects to the AppLoader and
 * sends the .gbl.
 */
static bool ota_reboot_pending;

/* The OTA link close is deferred briefly (see the OTA Control handler), via
 * a sleeptimer whose callback raises this BLE external signal: BLE API
 * calls are not allowed from the timer's interrupt context.
 */
#define OTA_CLOSE_DELAY_MS	200U
#define EXT_SIGNAL_OTA_CLOSE	0x1U
static sl_sleeptimer_timer_handle_t s_ota_close_timer;
static uint8_t s_ota_connection = SL_BT_INVALID_CONNECTION_HANDLE;

static void ota_close_timer_cb(sl_sleeptimer_timer_handle_t *handle, void *data)
{
	(void)handle;
	(void)data;
	(void)sl_bt_external_signal(EXT_SIGNAL_OTA_CLOSE);
}

/*
 * The one connection this bridge talks to. RileyLink emulation is inherently
 * single-client (one phone at a time) -- the legacy protocol has no
 * multi-connection story, and aps_transport_send() below has no connection
 * parameter to disambiguate against, so there is nowhere to route a second
 * client's responses even if the stack allowed a second connection.
 * SL_BT_INVALID_CONNECTION_HANDLE (0xff, confirmed from the real sl_bt_api.h
 * this session) is both the "no connection" sentinel and coincidentally the
 * same reset value the generated skeleton already used for
 * advertising_set_handle.
 */
static uint8_t active_connection = SL_BT_INVALID_CONNECTION_HANDLE;

/* Link timing this board asks for: 15-30 ms interval (units of 1.25 ms),
 * peripheral latency 4, 6 s supervision timeout (units of 10 ms).
 */
#define BLE_CONN_INTERVAL_MIN	12U
#define BLE_CONN_INTERVAL_MAX	24U
#define BLE_CONN_LATENCY	4U
#define BLE_CONN_TIMEOUT	600U
/* Minimum spacing between our own timing requests. */
#define BLE_PARAMS_REASSERT_S	30U
static uint32_t s_params_requested_s;

bool app_bluetooth_is_connected(void)
{
	return active_connection != SL_BT_INVALID_CONNECTION_HANDLE;
}

/*
 * Response Count: uint8_t, incremented per successful response, wrapping
 * 0x00-0xFE (never taking the value 0xFF) -- legacy semantics, reproduced
 * exactly. See docs/gatt-service-spec.md section 3 in the RFM69 reference
 * repo for the full handshake description this implements.
 */
static uint8_t response_count;

/*
 * Timestamp (OS ticks) of the most recently sent response, kept so
 * aps_transport_send() can detect a second response following too closely
 * behind the first -- see that function's own comment for the bug this
 * guards against.
 */
static OS_TICK s_last_send_tick;
static bool s_have_last_send_tick;

/*
 * Explicit advertising/scan-response data, not
 * sl_bt_legacy_advertiser_generate_data()'s automatic packing.
 *
 * AndroidAPS's BLE device scan filters on the advertised Insulin Pump
 * Service UUID -- confirmed against this project's own RFM69 reference
 * firmware (main.c), which puts that same 128-bit UUID in the primary
 * advertising packet for exactly that reason ("AAPS matches on it").
 * config/btconf/gatt_configuration.btconf marks that service
 * advertise="false", and nothing in the generated autogen/gatt_db.c
 * represents that flag in a form reachable from here, so rather than guess
 * how the closed-source stack's automatic packer treats it, the packet is
 * built explicitly to match the known-working reference byte-for-byte:
 * Flags + complete 128-bit Service UUID list in the advertising packet
 * (21 B), Complete Local Name in the scan response -- a 128-bit UUID and a
 * name don't both fit in the legacy 31-byte advertising packet.
 */
#define DEVICE_NAME_DEFAULT	"ClaudeLinkSI"
/* NVM3 key of the user-set device name (see device_name_set()). */
#define NVM3_KEY_DEVICE_NAME	0x0A101U

/* Sets Device Name (the advertised name). @p len 0 restores the default.
 * With @p persist, the name is also saved to (or, for the default,
 * removed from) flash.
 */
static void device_name_set(const uint8_t *name, size_t len, bool persist)
{
	if (len == 0) {
		name = (const uint8_t *)DEVICE_NAME_DEFAULT;
		len = sizeof(DEVICE_NAME_DEFAULT) - 1U;
		if (persist) {
			(void)nvm3_deleteObject(nvm3_defaultHandle, NVM3_KEY_DEVICE_NAME);
		}
	} else if (persist) {
		(void)nvm3_writeData(nvm3_defaultHandle, NVM3_KEY_DEVICE_NAME, name, len);
	}
	(void)sl_bt_gatt_server_write_attribute_value(gattdb_device_name, 0, len, name);
	dbg_printf("ble: device name \"%.*s\"%s\r\n", (int)len, (const char *)name,
		   persist ? " (saved)" : "");
}

/* At boot: the saved name, if any. */
static void device_name_restore(void)
{
	uint8_t name[gattdb_device_name_len];
	uint32_t type = 0;
	size_t len = 0;

	if (nvm3_getObjectInfo(nvm3_defaultHandle, NVM3_KEY_DEVICE_NAME, &type, &len)
	    == ECODE_NVM3_OK
	    && len > 0 && len <= sizeof(name)
	    && nvm3_readData(nvm3_defaultHandle, NVM3_KEY_DEVICE_NAME, name, len)
	    == ECODE_NVM3_OK) {
		device_name_set(name, len, false);
	}
}

static void start_advertising(void)
{
	static const uint8_t adv_data[] = {
		0x02, 0x01, 0x06, /* Flags: LE General Discoverable, BR/EDR not supported */
		0x11, 0x07,       /* length 17, Complete List of 128-bit Service UUIDs */
		/* Insulin Pump Service 0235733b-99c5-4197-b856-69219c2a3845,
		 * little-endian on the wire -- matches gattdb_uuidtable_128_map's
		 * own encoding of the same UUID in autogen/gatt_db.c.
		 */
		0x45, 0x38, 0x2a, 0x9c, 0x21, 0x69, 0x56, 0xb8,
		0x97, 0x41, 0xc5, 0x99, 0x3b, 0x73, 0x35, 0x02,
	};
	uint8_t scan_rsp[2 + gattdb_device_name_len];
	uint8_t name[gattdb_device_name_len];
	size_t name_len = 0;
	sl_status_t sc;

	/* Read rather than hardcode: a Custom Name rename (see the
	 * gattdb_ips_custom_name case below) writes gattdb_device_name, and
	 * this function runs again on every reconnect (connection_closed_id),
	 * so the advertised name follows the rename from the next
	 * advertisement onward, matching this function's pre-existing
	 * contract.
	 */
	sc = sl_bt_gatt_server_read_attribute_value(gattdb_device_name, 0,
						    sizeof(name), &name_len, name);
	app_assert_status(sc);

	scan_rsp[0] = (uint8_t)(1 + name_len); /* AD type + name bytes */
	scan_rsp[1] = 0x09; /* Complete Local Name */
	memcpy(&scan_rsp[2], name, name_len);

	sc = sl_bt_legacy_advertiser_set_data(advertising_set_handle,
					      sl_bt_advertiser_advertising_data_packet,
					      sizeof(adv_data), adv_data);
	app_assert_status(sc);

	sc = sl_bt_legacy_advertiser_set_data(advertising_set_handle,
					      sl_bt_advertiser_scan_response_packet,
					      2 + name_len, scan_rsp);
	app_assert_status(sc);

	sc = sl_bt_legacy_advertiser_start(advertising_set_handle,
					   sl_bt_legacy_advertiser_connectable);
	app_assert_status(sc);
}

/* CMD_GET_STATE et al still return a real answer to the host even when the
 * radio side isn't up yet -- aps_put_cmd()/aps_set_active() don't depend on
 * sl_subg_radio_init() having succeeded, matching the source's own layering
 * (BLE, radio, and protocol dispatch are independently initialized). Both
 * are called from app_init(), not from here -- this file owns the BLE event
 * loop, not application bring-up order.
 */

void sl_bt_on_event(sl_bt_msg_t *evt)
{
	sl_status_t sc;

	switch (SL_BT_MSG_ID(evt->header)) {
	/* This event indicates the device has started and the radio is
	 * ready. Do not call any stack command before receiving this boot
	 * event!
	 */
	case sl_bt_evt_system_boot_id: {
		/* Device Information: hardware revision from the user data page
		 * (diag_board_rev()); firmware and model come from
		 * sl_gatt_service_device_information_override.c.
		 */
		const char *rev = diag_board_rev();

		(void)sl_bt_gatt_server_write_attribute_value(gattdb_hardware_revision_string, 0,
							      strlen(rev), (const uint8_t *)rev);
		device_name_restore();

		sc = sl_bt_advertiser_create_set(&advertising_set_handle);
		app_assert_status(sc);

		/* 100 ms advertising interval -- unchanged from the generated
		 * skeleton; not a RileyLink-protocol requirement, just a
		 * reasonable discoverability/power tradeoff, revisit if
		 * connection time on the bench turns out to matter.
		 */
		sc = sl_bt_advertiser_set_timing(advertising_set_handle,
						 160, 160, 0, 0);
		app_assert_status(sc);

		start_advertising();
		break;
	}

	/* A client connected. Track the connection handle for
	 * aps_transport_send()'s notifications, and let the protocol layer
	 * start accepting commands.
	 */
	case sl_bt_evt_connection_opened_id:
		/* The first connection is the pump client (AndroidAPS). A
		 * second one -- another phone or a PC opening the log services
		 * while AndroidAPS stays connected -- must not take over pump
		 * traffic, or end it when it disconnects. It still gets every
		 * GATT service; only the APS routing below ignores it. (Apps on
		 * the same phone as AndroidAPS share its link and never show up
		 * here as a second connection.) In practice a second device
		 * can't connect at all: advertising stops while connected, and
		 * deliberately stays stopped so nobody else can reach the
		 * unencrypted pump service while AndroidAPS is using it.
		 */
		if (active_connection != SL_BT_INVALID_CONNECTION_HANDLE) {
			dbg_printf("ble: extra connection opened (handle %u), pump link stays on %u\r\n",
				   evt->data.evt_connection_opened.connection, active_connection);
			break;
		}
		active_connection = evt->data.evt_connection_opened.connection;
		response_count = 0;
		aps_set_active(true);
		/* Permanent checkpoint, same reasoning as app.c's radio_rc
		 * print: the BLE connection lifecycle had zero visibility
		 * until now, and "AAPS shows problem connecting" needs this
		 * to tell apart a BLE-level failure from a failure further
		 * down (radio reaching the actual pump).
		 */
		dbg_printf("ble: connection opened (handle %u)\r\n", active_connection);

		/*
		 * DEBUG AID -- request a much longer connection interval than
		 * whatever AndroidAPS's phone negotiates by default. Live
		 * evidence (dbg_log capture of a full AAPS scan cycle, all 8
		 * frequencies): sl_subg_get_pkt()'s own RX call summary showed
		 * error events 0x0000000000040000 -- the DMP protocol-switch
		 * signature -- on very nearly every single re-arm, at every
		 * frequency, with captured bytes always small (0-14 B, never
		 * approaching one 71 B frame). That rules out occasional bad
		 * luck: something is preempting RX on a near-constant cadence.
		 * The RX/TX scheduler-priority fix (see sl_subg_get_pkt()'s own
		 * comment) made RX match TX's already-safe priority=100, but a
		 * live BLE connection event is not just another app-priority
		 * task -- Silicon Labs' DMP scheduler treats honoring the
		 * connection interval as close to a hard constraint (missing
		 * one risks the supervision timeout disconnecting AndroidAPS
		 * outright), so it can very plausibly preempt sub-GHz RX
		 * regardless of scheduler_info.priority. This project never
		 * calls sl_bt_connection_set_parameters() at all, so whatever
		 * interval the phone's default GATT client requests (commonly
		 * short, tens of ms, for UI responsiveness) is accepted as-is
		 * -- meaning connection events, and DMP's chance to interrupt
		 * an in-progress reception, happen far more often than this
		 * bridge's own actual traffic pattern needs. Requesting 200 ms
		 * here (160 x 1.25 ms) cuts that event rate roughly 5-10x
		 * relative to a typical ~20-40 ms default, well within
		 * AndroidAPS's own multi-second command timeouts either way.
		 * sl_bt_evt_connection_parameters_id below logs what was
		 * actually negotiated -- the peer can still reject/renegotiate.
		 */
		/*
		 * SUPERSEDED: the 200 ms request above is no longer needed and
		 * made every host exchange slow -- each ATT operation waits for a
		 * connection event, and a CMD_SEND_AND_LISTEN is a 3-op long write
		 * plus a ~6-op long read of the reply at the default 23 B MTU, so
		 * ~2.8 s per history frame. In-progress sub-GHz frames are now
		 * protected from BLE preemption directly (SYNC_0_DETECT priority
		 * boost in sl_subg_radio.c), so request a normal 15-30 ms interval.
		 *
		 * Peripheral latency 4: while idle between AAPS commands the
		 * board may skip up to 4 connection events (sleeping through
		 * them), which matters for battery life now that EM2 is allowed.
		 * The first write of a command can wait up to ~120 ms for the
		 * next listened event; the rest of the exchange runs every event.
		 */
		(void)sl_bt_connection_set_parameters(active_connection,
						       BLE_CONN_INTERVAL_MIN, BLE_CONN_INTERVAL_MAX,
						       BLE_CONN_LATENCY, BLE_CONN_TIMEOUT, 0, 0xffff);
		s_params_requested_s = diag_uptime_s();
		break;

	/* Logs what sl_bt_connection_set_parameters() above actually got --
	 * the peer (AndroidAPS's phone) can reject or counter-propose, so
	 * this is the only way to know the real negotiated interval instead
	 * of assuming the request above was honored.
	 */
	case sl_bt_evt_connection_parameters_id: {
		const sl_bt_evt_connection_parameters_t *cp = &evt->data.evt_connection_parameters;

		dbg_printf("ble: connection params: interval %u (%lu ms), latency %u, "
			   "timeout %u (%lu ms)\r\n",
			   cp->interval, (unsigned long)cp->interval * 5U / 4U, cp->latency,
			   cp->timeout, (unsigned long)cp->timeout * 10U);
		/* Any app on the phone sharing this link (nRF Toolbox asks for
		 * "high priority", 15 ms with no latency) can retune it. That
		 * costs battery and gives BLE the radio ~4x more often, which
		 * competes with pump replies. Ask for our own timing back --
		 * at most once per BLE_PARAMS_REASSERT_S, so a phone or app that
		 * insists simply wins instead of starting a tug-of-war.
		 */
		if (cp->connection == active_connection
		    && (cp->interval < BLE_CONN_INTERVAL_MIN || cp->interval > BLE_CONN_INTERVAL_MAX
			|| cp->latency < BLE_CONN_LATENCY)
		    && diag_uptime_s() - s_params_requested_s >= BLE_PARAMS_REASSERT_S) {
			dbg_printf("ble: phone changed link timing, asking for ours again\r\n");
			(void)sl_bt_connection_set_parameters(cp->connection, BLE_CONN_INTERVAL_MIN,
							       BLE_CONN_INTERVAL_MAX, BLE_CONN_LATENCY,
							       BLE_CONN_TIMEOUT, 0, 0xffff);
			s_params_requested_s = diag_uptime_s();
		}
		break;
	}

	/* The client disconnected. aps_set_active(false) aborts any
	 * in-flight receive (mirrors the legacy firmware's behaviour on a
	 * drop to advertising, per aps.c's own comment on this call) --
	 * matters because a CMD_SEND_AND_LISTEN can be mid-flight for up to
	 * the client's own timeout, and there is no longer anyone to answer.
	 */
	case sl_bt_evt_connection_closed_id:
		{
			const char *why = pump_stats_ble_reason_str(evt->data.evt_connection_closed.reason);

			dbg_printf("ble: connection closed (handle %u, %s, 0x%04x)\r\n",
				   evt->data.evt_connection_closed.connection,
				   why ? why : "reason",
				   evt->data.evt_connection_closed.reason);
		}
		dbg_log_nus_on_closed(evt->data.evt_connection_closed.connection);
		pump_stats_ble_closed(evt->data.evt_connection_closed.reason);
		if (evt->data.evt_connection_closed.connection == active_connection) {
			aps_set_active(false);
			active_connection = SL_BT_INVALID_CONNECTION_HANDLE;
		}
		if (ota_reboot_pending) {
			dbg_printf("ble: rebooting into AppLoader for OTA\r\n");
			sl_apploader_util_reset_to_ota_dfu();
		}
		start_advertising();
		break;

	/* Silicon Labs OTA Control (user type): acknowledge, then drop the
	 * link; connection_closed above performs the reboot into the
	 * AppLoader. No other attribute in this database is user type.
	 */
	case sl_bt_evt_gatt_server_user_write_request_id: {
		const sl_bt_evt_gatt_server_user_write_request_t *w =
			&evt->data.evt_gatt_server_user_write_request;

		if (w->characteristic == gattdb_ota_control) {
			(void)sl_bt_gatt_server_send_user_write_response(w->connection,
									 w->characteristic,
									 SL_STATUS_OK);
			ota_reboot_pending = true;
			/* Closing immediately could cut the link before the write
			 * response went out, so Simplicity Connect showed
			 * "Error 0x01" (then carried on). Give the response a
			 * few connection events to be delivered first.
			 */
			s_ota_connection = w->connection;
			if (sl_sleeptimer_start_timer_ms(&s_ota_close_timer, OTA_CLOSE_DELAY_MS,
							 ota_close_timer_cb, NULL, 0, 0) != SL_STATUS_OK) {
				(void)sl_bt_connection_close(w->connection);
			}
		} else {
			(void)sl_bt_gatt_server_send_user_write_response(w->connection,
									 w->characteristic,
									 (uint8_t)SL_STATUS_BT_ATT_REQUEST_NOT_SUPPORTED);
		}
		break;
	}

	/* Deferred OTA link close (see the OTA Control handler). */
	case sl_bt_evt_system_external_signal_id:
		if ((evt->data.evt_system_external_signal.extsignals & EXT_SIGNAL_OTA_CLOSE)
		    && s_ota_connection != SL_BT_INVALID_CONNECTION_HANDLE) {
			(void)sl_bt_connection_close(s_ota_connection);
			s_ota_connection = SL_BT_INVALID_CONNECTION_HANDLE;
		}
		break;

	/* A client subscribed to or unsubscribed from NUS TX. */
	case sl_bt_evt_gatt_server_characteristic_status_id: {
		const sl_bt_evt_gatt_server_characteristic_status_t *c =
			&evt->data.evt_gatt_server_characteristic_status;

		if (c->characteristic == gattdb_nus_tx
		    && (c->status_flags & sl_bt_gatt_server_client_config)) {
			dbg_log_nus_on_tx_config(c->connection, c->client_config_flags);
		}
		break;
	}

	/* Debug Log service reads (Status, Log Tail, Log Page) -- the only
	 * readable user-type characteristics in this database.
	 */
	case sl_bt_evt_gatt_server_user_read_request_id: {
		const sl_bt_evt_gatt_server_user_read_request_t *r =
			&evt->data.evt_gatt_server_user_read_request;
		uint16_t sent;

		if (!dbg_log_ble_on_read(r)) {
			(void)sl_bt_gatt_server_send_user_read_response(r->connection,
									 r->characteristic,
									 (uint8_t)SL_STATUS_BT_ATT_READ_NOT_PERMITTED,
									 0, NULL, &sent);
		}
		break;
	}

	/* A remote GATT client wrote a local attribute. The IPS Data
	 * characteristic carries APS command frames; Custom Name renames the
	 * device. LED Mode is accepted by the GATT server automatically
	 * (Write property, no application handler required to ack it) and
	 * deliberately does nothing -- matches the legacy firmware's own
	 * empty LED Mode handler.
	 */
	case sl_bt_evt_gatt_server_attribute_value_id: {
		const sl_bt_evt_gatt_server_attribute_value_t *v =
			&evt->data.evt_gatt_server_attribute_value;

		if (v->attribute == gattdb_debug_log_page_select) {
			dbg_log_ble_on_page_select(v->value.len ? v->value.data[0] : 0U);
		} else if (v->attribute == gattdb_nus_rx) {
			dbg_log_nus_on_rx(v->connection, v->value.data, v->value.len);
		} else if (v->attribute == gattdb_ips_data) {
			/*
			 * Confirmed against a real AndroidAPS log (RFSpy.
			 * writeToDataRaw, a CMD_SEND_AND_LISTEN frame: 14 05 00
			 * 00 00 00 00 00 00 04 E2 00 00 00 A7 56 07 93 8D 00 93,
			 * 21 B), cross-checked against RTT output from this
			 * firmware at the same moment: the Android BLE stack's
			 * writeCharacteristic() completed in one app-level call
			 * (21 B > the 20 B a single ATT write fits at the
			 * default 23 B MTU), but split it into a GATT long write
			 * -- a Prepare Write of the first 18 B followed by an
			 * Execute Write carrying the last 3 -- and delivered
			 * each to this handler as its own attribute_value_id
			 * event. The code this replaces ignored att_opcode and
			 * offset and dispatched v->value on every event, so
			 * aps_put_cmd() saw two independent, truncated
			 * fragments, both failed aps.c's self-consistency check
			 * ("malformed frame"), and AndroidAPS got no response to
			 * a real pump command -- "no response from RileyLink" in
			 * its own log, after 3 retries.
			 *
			 * gattdb_ips_data is automatic (non-"user") storage (see
			 * config/btconf/gatt_configuration.btconf), so the stack
			 * already reassembles queued Prepare Write chunks into
			 * the attribute's own backing buffer -- there is nothing
			 * to buffer here, only a dispatch to defer until the
			 * write is actually complete.
			 */
			int8_t rssi = 0;
			const uint8_t *cmd_data = v->value.data;
			uint16_t cmd_len = v->value.len;
			uint8_t full[gattdb_ips_data_len];

			if (v->att_opcode == sl_bt_gatt_prepare_write_request) {
				/* One chunk of a queued write, already stored
				 * by the stack at v->offset -- nothing is
				 * complete yet, wait for execute_write_request.
				 */
				break;
			}

			if (v->att_opcode == sl_bt_gatt_execute_write_request) {
				/* The queued write just committed. Read the
				 * attribute back rather than trust this event's
				 * own value/offset, which describe the commit
				 * operation, not the reassembled data.
				 */
				size_t full_len = 0;

				sc = sl_bt_gatt_server_read_attribute_value(
					gattdb_ips_data, 0, sizeof(full),
					&full_len, full);
				app_assert_status(sc);

				/* On execute the stack emits one event PER queued
				 * chunk, every one flagged execute_write_request.
				 * Dispatching on each enqueued the same command
				 * once per chunk -- a 21 B CMD_SEND_AND_LISTEN ran
				 * twice, the duplicate's response answered the
				 * host's NEXT command, and the backlog filled the
				 * APS queue. Only the chunk that ends the write
				 * completes it.
				 */
				if ((size_t)v->offset + v->value.len < full_len) {
					break;
				}
				cmd_data = full;
				cmd_len = (uint16_t)full_len;
			}

			/* Best-effort -- aps_put_cmd()'s rssi parameter is
			 * recorded on the frame but not otherwise consumed
			 * by aps.c today (see its struct aps_req comment),
			 * so a failed RSSI read here degrades to 0 rather
			 * than blocking the command.
			 */
			(void)sl_bt_connection_get_median_rssi(v->connection, &rssi);

			aps_put_cmd(cmd_data, cmd_len, rssi);
		} else if (v->attribute == gattdb_ips_custom_name) {
			/*
			 * Rename (legacy RileyLink/OrangeLink behaviour: store the
			 * name, then disconnect so the client sees it re-advertise).
			 * The name goes into Device Name (0x2A00), which the scan
			 * response is built from, and into flash so it survives
			 * reboots and OTA. Device Name is variable length, up to
			 * gattdb_device_name_len (29: the most a legacy scan
			 * response can carry). An empty name restores the default.
			 *
			 * A name longer than one ATT packet arrives as a long write:
			 * wait for the execute, then read the reassembled value
			 * back from the attribute itself rather than using this
			 * event's chunk.
			 */
			uint8_t name[gattdb_ips_custom_name_len];
			size_t name_len = 0;

			if (v->att_opcode == sl_bt_gatt_prepare_write_request) {
				break;
			}
			if (sl_bt_gatt_server_read_attribute_value(gattdb_ips_custom_name, 0,
								   sizeof(name), &name_len,
								   name) != SL_STATUS_OK) {
				break;
			}
			if (name_len > gattdb_device_name_len) {
				name_len = gattdb_device_name_len;
			}
			/* Drop trailing NULs and spaces some apps append. */
			while (name_len > 0 && (name[name_len - 1] == 0 || name[name_len - 1] == ' ')) {
				name_len--;
			}
			device_name_set(name, name_len, true);
			if (v->connection != SL_BT_INVALID_CONNECTION_HANDLE) {
				(void)sl_bt_connection_close(v->connection);
			}
		}
		break;
	}

	default:
		break;
	}
}

static OS_TICK ms_to_ticks(uint32_t ms)
{
	RTOS_ERR err;
	OS_RATE_HZ rate_hz;

	if (ms == 0) {
		return 0;
	}

	err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	rate_hz = OSTimeTickRateHzGet(&err);
	if (RTOS_ERR_CODE_GET(err) != RTOS_ERR_NONE || rate_hz == 0) {
		return (OS_TICK)ms;   /* best-effort fallback, not a verified rate */
	}

	return (OS_TICK)(((uint64_t)ms * rate_hz) / 1000U);
}

/*
 * Minimum spacing enforced between two consecutive responses -- see the
 * comment block on aps_transport_send() below for the bug this guards
 * against. Chosen as comfortably larger than the notify-to-read round trip
 * seen in live AndroidAPS logs (tens of ms), without adding meaningful
 * latency to a command sequence that isn't racing anything.
 */
#define APS_MIN_RESPONSE_SPACING_MS   40U

/*
 * aps_transport_send() -- strong override of the weak no-op default in
 * aps_transport.c (src/aps/). Implements the legacy handshake exactly, per
 * docs/gatt-service-spec.md section 3 in the RFM69 reference repo:
 *
 *   1. store @p data as the Data characteristic's value
 *   2. increment Response Count and notify it
 *
 * Ordering is mandatory, not stylistic: the client only reads Data after
 * seeing the Response Count notification, so the value has to be in place
 * first. The counter is only advanced when step 1 actually succeeds --
 * mirrors the legacy firmware's own
 * `if (ble_ips_data_send(...) == NRF_SUCCESS) { ble_ips_response_cnt_notify(...); }`
 * gate, reproduced here as the sl_status_t check below.
 *
 * REAL BUG FOUND ON LIVE HARDWARE: gattdb_ips_data is a single-slot mailbox
 * -- this function has no visibility into whether AndroidAPS has actually
 * read the PREVIOUS value before a second call overwrites it with a new
 * one. Confirmed via AndroidAPS's own log: a real multi-byte
 * CMD_SEND_AND_LISTEN reply (Response Count N) was immediately followed by
 * CMD_UPDATE_REG's bare one-byte ack (APS_RESP_SUCCESS, 0xDD -- see aps.c
 * respond_code()/cmd_update_reg(), and note CMD_UPDATE_REG runs inline, not
 * through the normal command queue, specifically so a retune isn't delayed
 * behind other work). AndroidAPS's RFSpyReader.coalesceOverwritten() even
 * detected the skip ("Response Count went N -> N+1... only the newest is
 * still available") and read the newest value anyway -- which is why the
 * BLE characteristic read came back as the single byte 0xDD instead of the
 * real pump reply: the ack had already clobbered it. This is a distinct
 * failure mode from anything RF-side (RX_TIMING_LOST etc.) -- a real,
 * successfully-received pump reply thrown away purely by transport timing.
 *
 * A real fix (queuing unread responses) needs a way to know when the
 * client has actually consumed the previous value, which this transport
 * doesn't have (gattdb_ips_data is a plain read, not a user-read-request
 * the stack notifies this code about). Short of that, enforce a minimum
 * spacing between consecutive sends -- delaying this response until enough
 * time has passed since the last one gives AndroidAPS's poll loop a real
 * chance to read the prior value first. Safe to block here: aps_transport_
 * send() runs on the dedicated APS task (aps_task_fn, via aps_put_cmd()'s
 * queue -- see aps.c), never inline in the Bluetooth stack's own event
 * task, so this does not stall BLE event processing the way it would if
 * called from sl_bt_on_event() directly.
 */
void aps_transport_send(const uint8_t *data, uint16_t len)
{
	sl_status_t sc;

	if (active_connection == SL_BT_INVALID_CONNECTION_HANDLE) {
		/* No client to answer -- e.g. a response computed after the
		 * link already dropped. Legacy IPS_EVT_UNDELIVERABLE case;
		 * this port just drops the response rather than tearing the
		 * (already gone) connection down again.
		 */
		return;
	}

	if (s_have_last_send_tick) {
		RTOS_ERR err;
		OS_TICK now, elapsed, min_ticks;

		err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
		now = OSTimeGet(&err);
		elapsed = now - s_last_send_tick;   /* wraps correctly: unsigned */
		min_ticks = ms_to_ticks(APS_MIN_RESPONSE_SPACING_MS);

		if (elapsed < min_ticks) {
			err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
			OSTimeDly(min_ticks - elapsed, OS_OPT_TIME_DLY, &err);
		}
	}

	sc = sl_bt_gatt_server_write_attribute_value(gattdb_ips_data, 0, len, data);
	if (sc != SL_STATUS_OK) {
		return;
	}

	/* Recorded now, right after the write that actually lands in the
	 * mailbox -- not at function entry -- so the spacing above measures
	 * from the moment a value became readable, including any delay this
	 * same call just spent waiting.
	 */
	{
		RTOS_ERR err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);

		s_last_send_tick = OSTimeGet(&err);
		s_have_last_send_tick = true;
	}

	/* Wrap 0x00-0xFE, never 0xFF -- legacy semantics (see the field
	 * comment above), checked BEFORE incrementing so the sequence really
	 * is 0x00, 0x01, ..., 0xFE, 0x00, ... rather than skipping 0x00 on
	 * the wrap.
	 */
	if (response_count >= 0xFE) {
		response_count = 0;
	} else {
		response_count++;
	}

	sc = sl_bt_gatt_server_write_attribute_value(gattdb_ips_response_count, 0,
						     sizeof(response_count),
						     &response_count);
	if (sc != SL_STATUS_OK) {
		return;
	}

	/* Notification, not indication -- matches the GATT properties
	 * declared for Response Count (Read, Notify only) in
	 * config/btconf/gatt_configuration.btconf. Silently drops if the
	 * client hasn't subscribed (CCCD not enabled) or the link can't
	 * accept it right now (e.g. an ATT transaction already in flight) --
	 * SL_STATUS_OK is not guaranteed here and this deliberately does not
	 * retry; a client that isn't listening for Response Count will just
	 * time out its own command, same externally-visible behaviour as the
	 * legacy firmware's un-checked notify call.
	 */
	(void)sl_bt_gatt_server_send_notification(active_connection,
						  gattdb_ips_response_count,
						  sizeof(response_count),
						  &response_count);
}
