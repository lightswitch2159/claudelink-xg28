/*
 * MAX17048 fuel gauge (U1) on the SL-OL board, exposed to AndroidAPS through
 * the standard Battery Service.
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef FUEL_GAUGE_H
#define FUEL_GAUGE_H

#include <stdint.h>

/* Reads VCELL (mV) and state of charge (whole percent, clamped to 100).
 * Returns 0 on success, -1 if the gauge did not ACK.
 */
int fuel_gauge_read(uint16_t *mv, uint8_t *soc_pct);

/* State of charge from the most recent periodic read, in whole percent, or
 * 0xFF if the gauge has not been read successfully yet.
 */
uint8_t fuel_gauge_last_soc(void);

/* Cell voltage (mV) from the most recent periodic read, or 0 if the gauge
 * has not been read successfully yet.
 */
uint16_t fuel_gauge_last_mv(void);

/* Configures the I2C pins and the ALRT# interrupt (PA10), and starts the
 * task that refreshes gattdb_battery_level whenever the gauge alerts (1 %
 * change, low charge, low voltage), with a 15 min backstop read. Call
 * once from app_init().
 */
void fuel_gauge_init(void);

#endif
