/*
 * Rolling pump link statistics for the status report: reply RSSI and
 * replies/misses over recent time windows.
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef PUMP_STATS_H
#define PUMP_STATS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A send-and-listen got a pump reply received at @p rssi_dbm. */
void pump_stats_reply(int16_t rssi_dbm);

/* A send-and-listen timed out with no pump reply. (An aborted listen, e.g.
 * because AndroidAPS disconnected, is not a miss and is not recorded.)
 */
void pump_stats_miss(void);

/* Plain-words name for a BLE connection-closed @p reason ("signal lost",
 * ...), or NULL for a code without one.
 */
const char *pump_stats_ble_reason_str(uint16_t reason);

/* A pump wake-up (long repeated burst) got a reply (@p ok) or not. */
void pump_stats_wakeup(bool ok);

/* Forgets all rolling statistics (NUS "clear"). */
void pump_stats_clear(void);

/* Appends the diag report's frequency-offset and wake-up lines. */
void pump_stats_append_diag(char *buf, size_t size, size_t *pos);

/* A BLE connection closed with HCI/stack @p reason. */
void pump_stats_ble_closed(uint16_t reason);

/* Appends the pump and BLE link lines of the status report to @p buf at
 * @p *pos (NUL-terminated, never past @p size), advancing @p *pos.
 */
void pump_stats_append(char *buf, size_t size, size_t *pos);

#endif
