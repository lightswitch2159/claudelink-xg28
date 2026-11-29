/*
 * Application entry point.
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * app_init() previously called app_proprietary_init(), which created its
 * own Micrium OS task and defined its own (empty, stub) sl_rail_util_on_event()
 * -- both now redundant and, for the callback, actively conflicting:
 * sl_subg_radio.c defines the real sl_rail_util_on_event(), and aps.c
 * creates its own dedicated dispatch task via aps_init(). See the
 * INTEGRATION STATUS note in src/ble/app_bluetooth.c for what's still needed
 * before this actually builds through Simplicity Studio.
 */

#include <stdbool.h>
#include <stdio.h>

#include "em_device.h"
#include "sl_main_init.h"
#include "sl_power_manager.h"

#include "aps.h"
#include "debug/dbg_log.h"
#include "debug/dbg_log_nus.h"
#include "debug/diag.h"
#include "drivers/board/board.h"
#include "drivers/fuel_gauge/fuel_gauge.h"
#include "drivers/indicator/indicator.h"
#include "drivers/rail/sl_subg_radio.h"

/*
 * Deep sleep (EM2) is allowed by default: forcing EM1 everywhere kept the CPU
 * and HFXO running between radio events and was the largest battery drain
 * (~10%/day on a 103450). EM1 is still forced when a debugger has enabled
 * halting debug at boot (DHCSR.C_DEBUGEN), so bench SWD reads of the RAM log
 * keep working without affecting the battery-powered case.
 */
static bool debugger_attached(void)
{
	return (DCB->DHCSR & DCB_DHCSR_C_DEBUGEN_Msk) != 0U;
}

void app_init(void)
{
	int radio_rc;

	dbg_log_init();
	/* Revision defaults (crystal CTUNE) before anything uses the radio. */
	board_init();
	/* Right after the log: reports how the previous boot ended. */
	diag_early_init();

	if (debugger_attached()) {
		sl_power_manager_add_em_requirement(SL_POWER_MANAGER_EM1);
		dbg_printf("app_init: debugger attached, EM2 disabled\r\n");
	}

	/* Order matters only in that aps_init() does not itself call
	 * sl_subg_radio_init() -- see aps.c's own comment on that -- so it
	 * must happen here, once, before anything can reach the radio
	 * driver's other entry points. Neither function blocks or depends on
	 * BLE having booted yet; sl_bt_on_event()'s boot case runs
	 * independently.
	 */
	radio_rc = sl_subg_radio_init();
	/* dbg_printf(), not bare printf() -- see dbg_log.h. src/aps/aps.c's own
	 * APS_LOG_* macros are still no-ops (see item 5 in its file banner), so
	 * this is the only boot-path visibility that exists right now. Worth
	 * keeping permanently: a failed radio init here would otherwise be as
	 * silent as the real bug this same printf caught on first hardware
	 * bring-up (see git history) -- sl_subg_radio_init() returning nonzero
	 * deserves to be visible, not just checked and dropped.
	 */
	dbg_printf("app_init: sl_subg_radio_init() = %d\r\n", radio_rc);

	aps_init();
	fuel_gauge_init();
	indicator_init();
	dbg_log_nus_init();
	/* Last: the watchdog supervisor checks the tasks created above. */
	diag_start();
}
