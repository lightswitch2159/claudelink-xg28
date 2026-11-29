/*
 * Debug Log GATT service: status and RAM log as text for Simplicity Connect.
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef DBG_LOG_BLE_H
#define DBG_LOG_BLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sl_bt_api.h"

/* Answers a user read request for one of the Debug Log characteristics.
 * Returns false, without answering, for any other characteristic.
 */
bool dbg_log_ble_on_read(const sl_bt_evt_gatt_server_user_read_request_t *r);

/* Called when a client writes Log Page Select. Page 0 pins the log's
 * current end, and pages count back from that pin until page 0 is written
 * again, so a client reading every page in turn gets one consistent
 * snapshot even while new lines arrive.
 */
void dbg_log_ble_on_page_select(uint8_t page);

/* Writes the status summary (firmware, boot, uptime, battery, ...) as text
 * into @p buf, NUL-terminated. Returns its length.
 */
size_t dbg_log_ble_status_text(char *buf, size_t size);

#endif
