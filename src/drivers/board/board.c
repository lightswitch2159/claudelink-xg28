/*
 * Board revision identity and per-revision defaults.
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * User data page (written at provisioning, kept across OTA):
 *   0x0FE00100  uint16  per-board CTUNE override (MFG_CTUNE; 0xFFFF = none)
 *   0x0FE00200  uint16  board revision code (0xFFFF = not provisioned)
 *
 * CTUNE precedence: the per-board override (applied by the SDK's clock
 * manager at startup), else the revision's default from the table below.
 * SL_CLOCK_MANAGER_HFXO_CTUNE in config/ equals the current default
 * revision's value, so an unprovisioned current board needs no retune.
 *
 * Adding a revision: append a row with a new code. Never reuse or renumber
 * a code -- boards in the field are provisioned with it.
 */
#include "board.h"

#include <stddef.h>
#include <stdint.h>

#include "sl_clock_manager.h"
#include "sl_clock_manager_oscillator_config.h"

#include "debug/dbg_log.h"

#define BOARD_REV_ADDR		0x0FE00200UL
#define BOARD_CTUNE_ADDR	0x0FE00100UL
#define BOARD_UNSET		0xFFFFU

struct board_rev {
	uint16_t code;
	const char *name;
	uint16_t ctune;		/* default for this revision's crystal */
};

static const struct board_rev s_revs[] = {
	/* Code 1 was Mk1 (retired; not supported). */
	{ 2, "Mk2", 56 },	/* ECS-390-CDX-1932 crystal */
};

/* Assumed when the revision is not provisioned: the current production
 * board. Its CTUNE must match SL_CLOCK_MANAGER_HFXO_CTUNE.
 */
#define BOARD_DEFAULT_INDEX	0U

static const struct board_rev *s_rev = &s_revs[BOARD_DEFAULT_INDEX];
static bool s_provisioned;
static bool s_ctune_per_board;

void board_init(void)
{
	uint16_t code = *(const volatile uint16_t *)BOARD_REV_ADDR;
	uint16_t override = *(const volatile uint16_t *)BOARD_CTUNE_ADDR;

	if (code != BOARD_UNSET) {
		for (size_t i = 0; i < sizeof(s_revs) / sizeof(s_revs[0]); i++) {
			if (s_revs[i].code == code) {
				s_rev = &s_revs[i];
				s_provisioned = true;
				break;
			}
		}
		if (!s_provisioned) {
			dbg_printf("board: unknown revision code %u, assuming %s\r\n", code,
				   s_rev->name);
		}
	}

	/* The clock manager already applied a per-board override at startup
	 * (it accepts values within the CTUNE register range, 0-255).
	 */
	s_ctune_per_board = (override <= 255U);
	if (!s_ctune_per_board && s_rev->ctune != SL_CLOCK_MANAGER_HFXO_CTUNE) {
		/* Revision default differs from the compiled-in fallback. The
		 * radio is not running yet, so a retune now is harmless.
		 */
		(void)slx_clock_manager_hfxo_set_ctune(s_rev->ctune);
	}
}

const char *board_name(void)
{
	return s_rev->name;
}

bool board_rev_provisioned(void)
{
	return s_provisioned;
}

uint32_t board_ctune(bool *per_board)
{
	uint32_t ctune = s_rev->ctune;

	(void)slx_clock_manager_hfxo_get_ctune(&ctune);
	if (per_board) {
		*per_board = s_ctune_per_board;
	}
	return ctune;
}
