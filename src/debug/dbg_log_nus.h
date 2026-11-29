/*
 * Nordic UART Service front end for the debug log: terminal apps send a
 * command, the board streams text back.
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef DBG_LOG_NUS_H
#define DBG_LOG_NUS_H

#include <stdint.h>

/* Creates the streaming task. Call once from app_init(). */
void dbg_log_nus_init(void);

/* A client wrote @p len bytes to NUS RX on @p connection. */
void dbg_log_nus_on_rx(uint8_t connection, const uint8_t *data, uint8_t len);

/* A client changed its NUS TX subscription (client configuration flags). */
void dbg_log_nus_on_tx_config(uint8_t connection, uint16_t flags);

/* @p connection closed: stop any stream to it. */
void dbg_log_nus_on_closed(uint8_t connection);

#endif
