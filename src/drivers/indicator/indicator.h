/*
 * RGB status LED (U5) and piezo buzzer (BUZ1) on the SL-OL Mk2 board.
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Mk1 has nothing on these pins, so the same firmware runs on both boards;
 * on Mk1 the outputs simply drive unconnected pads.
 */
#ifndef INDICATOR_H
#define INDICATOR_H

#include <stdbool.h>
#include <stdint.h>

enum indicator_color {
	INDICATOR_RED,
	INDICATOR_GREEN,
	INDICATOR_BLUE,
};

/* Configures the pins and TIMER1, runs the boot self-test (R, G, B, chime)
 * and starts the task that blinks the heartbeat and sounds the low-battery
 * alert. Call once from app_init(), after fuel_gauge_init().
 */
void indicator_init(void);

/* Lights one colour for @p ms. Blocks the calling task. */
void indicator_flash(enum indicator_color color, uint32_t ms);

/* Sounds one tone of @p hz for @p ms. Blocks the calling task. */
void indicator_tone(uint32_t hz, uint32_t ms);

/* Sounds a 4 kHz / 6 kHz pair, each tone @p ms long: low then high when
 * @p rising, high then low otherwise. Blocks the calling task.
 */
void indicator_two_tone(bool rising, uint32_t ms);

/* Find my device: sounds a loud pattern (LED cycling) for @p seconds,
 * capped at 120; 0 stops a pattern in progress. Returns at once; the
 * indicator task plays it.
 */
void indicator_find(uint32_t seconds);

#define INDICATOR_FIND_DEFAULT_S	20U

#endif
