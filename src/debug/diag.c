/*
 * Remote-debugging support for beta units.
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Crash capture: the fault handlers and the watchdog's early-warning
 * interrupt save where the code was (PC, LR, fault registers, which task)
 * into a .noinit record, which survives the reset that follows. The next
 * boot reads it, logs it and copies it into the lifetime record in flash.
 * An assert in the SDK's app_assert() executes BKPT, which without a
 * debugger escalates to a HardFault with HFSR.DEBUGEVT set -- recorded as
 * "assert" at the assert's own address.
 *
 * Watchdog: WDOG0 runs from the 1 kHz ULFRCO, also in EM2, and resets the
 * chip after ~16 s without a feed; its warning interrupt fires at ~12 s so
 * the hang's location can be recorded first. A low-rate supervisor task
 * feeds it every 4 s, but only while every monitored task looks alive:
 * periodic tasks report heartbeats, and the APS task must not stay inside
 * one host command for more than 5 minutes. If one stalls, the supervisor
 * records which and stops feeding. The watchdog pauses while a debugger
 * has the core halted.
 *
 * Lifetime record: one NVM3 object, rewritten once per boot (well within
 * flash endurance), so counters and the last crash survive power loss.
 */
#include "diag.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "em_device.h"
#include "em_emu.h"
#include "nvm3_default.h"
#include "os.h"
#include "printf.h"
#include "sl_clock_manager.h"
#include "sl_core.h"
#include "sl_memory_manager.h"
#include "sl_sleeptimer.h"

#include "debug/dbg_log.h"
#include "debug/version.h"
#include "drivers/board/board.h"
#include "debug/pump_stats.h"

#define DIAG_CRASH_MAGIC	0x48535243U	/* "CRSH" */
#define DIAG_NVM3_KEY		0x0A100U
#define DIAG_LIFE_VERSION	1U


#define DIAG_FEED_PERIOD_MS	4000U
#define DIAG_SUPERVISOR_PRIO	52
#define DIAG_SUPERVISOR_STACK	256
#define DIAG_APS_BUSY_MAX_S	300U
#define DIAG_MAX_STACKS		8U

enum diag_crash_kind {
	DIAG_CRASH_NONE,
	DIAG_CRASH_FAULT,
	DIAG_CRASH_ASSERT,
	DIAG_CRASH_HANG,
	DIAG_CRASH_STALL,
};

struct diag_crash {
	uint8_t kind;
	uint8_t pad[3];
	uint32_t pc;
	uint32_t lr;
	uint32_t xpsr;
	uint32_t cfsr;
	uint32_t hfsr;
	uint32_t bfar;
	uint32_t uptime_s;
	uint32_t boot;
	char where[12];		/* task (or "isr") the code was running in */
	char what[16];		/* for a stall: which check failed */
};

struct diag_life {
	uint16_t version;
	uint16_t size;
	uint32_t boots;
	uint32_t power_on;
	uint32_t brownout;
	uint32_t watchdog;
	uint32_t lockup;
	uint32_t software;
	uint32_t pin;
	uint32_t other;
	uint32_t faults;
	uint32_t asserts;
	uint32_t hangs;
	uint32_t stalls;
	struct diag_crash last;
};

__attribute__((section(".noinit"))) static volatile uint32_t s_crash_magic;
__attribute__((section(".noinit"))) static struct diag_crash s_crash_ram;

static struct diag_life s_life;
static bool s_life_ok;
static bool s_crash_this_boot;
static struct diag_crash s_crash_seen;	/* what this boot found, for the log */

struct diag_stack {
	const char *name;
	const uint32_t *base;
	uint32_t elems;
};
static struct diag_stack s_stacks[DIAG_MAX_STACKS];
static uint32_t s_stack_count;

static volatile uint32_t s_hb_s[DIAG_HB_COUNT];
static const char *const s_hb_name[DIAG_HB_COUNT] = { "fuel gauge", "indicator" };
/* Fuel gauge: interrupt-driven with a 15 min backstop read, so allow 20 min.
 * Indicator: 30 s heartbeat flash.
 */
static const uint32_t s_hb_limit_s[DIAG_HB_COUNT] = { 1200U, 100U };
static volatile uint32_t s_aps_busy_since_s;
static volatile bool s_aps_busy;
static volatile bool s_stalled;

static CPU_STK s_sup_stack[DIAG_SUPERVISOR_STACK];
static OS_TCB s_sup_tcb;

uint32_t diag_uptime_s(void)
{
	uint64_t ticks = sl_sleeptimer_get_tick_count64();
	uint32_t hz = sl_sleeptimer_get_timer_frequency();

	return (uint32_t)(ticks / (hz ? hz : 1U));
}

uint32_t diag_unit_id(void)
{
	return DEVINFO->EUI64L & 0xFFFFFFU;
}

const char *diag_board_rev(void)
{
	return board_name();
}

int32_t diag_temp_c10(void)
{
	float t = EMU_TemperatureGet();

	return (int32_t)(t * 10.0f + ((t < 0.0f) ? -0.5f : 0.5f));
}

void diag_register_stack(const char *name, const void *stack, uint32_t elems)
{
	if (s_stack_count < DIAG_MAX_STACKS) {
		s_stacks[s_stack_count].name = name;
		s_stacks[s_stack_count].base = (const uint32_t *)stack;
		s_stacks[s_stack_count].elems = elems;
		s_stack_count++;
	}
}

void diag_heartbeat(enum diag_heartbeat which)
{
	if (which < DIAG_HB_COUNT) {
		s_hb_s[which] = diag_uptime_s();
	}
}

bool diag_aps_is_busy(void)
{
	return s_aps_busy;
}

void diag_aps_busy(bool busy)
{
	if (busy) {
		s_aps_busy_since_s = diag_uptime_s();
	}
	s_aps_busy = busy;
}

/* ------------------------------------------------------------------------- *
 * Crash capture (exception context: no RTOS calls, no flash, no logging)
 * ------------------------------------------------------------------------- */

static void copy_name(char *dst, size_t size, const char *src)
{
	size_t i = 0;

	for (; src && src[i] && i + 1U < size; i++) {
		dst[i] = src[i];
	}
	dst[i] = '\0';
}

/* Which registered task stack holds @p addr, else "isr" (main stack). */
static const char *stack_owner(uint32_t addr)
{
	for (uint32_t i = 0; i < s_stack_count; i++) {
		uint32_t lo = (uint32_t)s_stacks[i].base;
		uint32_t hi = lo + s_stacks[i].elems * 4U;

		if (addr >= lo && addr < hi) {
			return s_stacks[i].name;
		}
	}
	return "isr/other";
}

static bool frame_ok(const uint32_t *frame)
{
	uint32_t a = (uint32_t)frame;

	return (a >= SRAM_BASE) && (a + 32U <= SRAM_BASE + SRAM_SIZE) && ((a & 3U) == 0U);
}

static void record_crash(const uint32_t *frame, enum diag_crash_kind kind)
{
	if (s_crash_magic == DIAG_CRASH_MAGIC) {
		return;	/* keep the first record (e.g. a stall before its hang) */
	}
	memset(&s_crash_ram, 0, sizeof(s_crash_ram));
	s_crash_ram.kind = (uint8_t)kind;
	if (frame_ok(frame)) {
		s_crash_ram.lr = frame[5];
		s_crash_ram.pc = frame[6];
		s_crash_ram.xpsr = frame[7];
	}
	s_crash_ram.cfsr = SCB->CFSR;
	s_crash_ram.hfsr = SCB->HFSR;
	s_crash_ram.bfar = SCB->BFAR;
	s_crash_ram.uptime_s = diag_uptime_s();
	s_crash_ram.boot = s_life.boots;
	copy_name(s_crash_ram.where, sizeof(s_crash_ram.where), stack_owner((uint32_t)frame));
	s_crash_magic = DIAG_CRASH_MAGIC;
}

__attribute__((used)) void diag_fault_entry(const uint32_t *frame)
{
	/* HFSR.DEBUGEVT: a BKPT with no debugger -- app_assert() failing. */
	bool assert = (SCB->HFSR & SCB_HFSR_DEBUGEVT_Msk) != 0U;

	record_crash(frame, assert ? DIAG_CRASH_ASSERT : DIAG_CRASH_FAULT);
	NVIC_SystemReset();
}

#define DIAG_FAULT_HANDLER(name)					\
	__attribute__((naked)) void name(void)				\
	{								\
		__asm volatile("tst lr, #4\n"				\
			       "ite eq\n"				\
			       "mrseq r0, msp\n"			\
			       "mrsne r0, psp\n"			\
			       "b diag_fault_entry\n");			\
	}

DIAG_FAULT_HANDLER(HardFault_Handler)
DIAG_FAULT_HANDLER(BusFault_Handler)
DIAG_FAULT_HANDLER(UsageFault_Handler)

/* MemManage_Handler belongs to the SDK's MPU service, which calls this weak
 * hook from C, so the exception's own LR is gone. Task code runs on the
 * process stack, so take the frame from PSP: right for any fault in a task,
 * which is where the MPU (execute-never RAM) would catch one.
 */
void mpu_fault_handler(void)
{
	diag_fault_entry((const uint32_t *)__get_PSP());
}

__attribute__((used)) void diag_wdog_warn_entry(const uint32_t *frame)
{
	WDOG0->IF_CLR = WDOG_IF_WARN;
	/* Record where the code is stuck; the watchdog resets ~4 s later. */
	record_crash(frame, DIAG_CRASH_HANG);
}

__attribute__((naked)) void WDOG0_IRQHandler(void)
{
	__asm volatile("tst lr, #4\n"
		       "ite eq\n"
		       "mrseq r0, msp\n"
		       "mrsne r0, psp\n"
		       "b diag_wdog_warn_entry\n");
}

/* ------------------------------------------------------------------------- *
 * Boot: crash record and lifetime counters
 * ------------------------------------------------------------------------- */

static const char *crash_kind_str(uint8_t kind)
{
	switch (kind) {
	case DIAG_CRASH_FAULT:
		return "fault";
	case DIAG_CRASH_ASSERT:
		return "assert";
	case DIAG_CRASH_HANG:
		return "hang";
	case DIAG_CRASH_STALL:
		return "stall";
	default:
		return "none";
	}
}

void diag_early_init(void)
{
	uint32_t cause = dbg_log_reset_cause_raw();

	if (nvm3_readData(nvm3_defaultHandle, DIAG_NVM3_KEY, &s_life, sizeof(s_life))
	    != ECODE_NVM3_OK
	    || s_life.version != DIAG_LIFE_VERSION || s_life.size != sizeof(s_life)) {
		memset(&s_life, 0, sizeof(s_life));
		s_life.version = DIAG_LIFE_VERSION;
		s_life.size = sizeof(s_life);
	}

	s_life.boots++;
	if (cause & _EMU_RSTCAUSE_WDOG0_MASK) {
		s_life.watchdog++;
	} else if (cause & _EMU_RSTCAUSE_LOCKUP_MASK) {
		s_life.lockup++;
	} else if (cause & _EMU_RSTCAUSE_SYSREQ_MASK) {
		s_life.software++;
	} else if (cause & (_EMU_RSTCAUSE_DVDDBOD_MASK | _EMU_RSTCAUSE_DVDDLEBOD_MASK
			    | _EMU_RSTCAUSE_DECBOD_MASK | _EMU_RSTCAUSE_AVDDBOD_MASK
			    | _EMU_RSTCAUSE_IOVDD0BOD_MASK)) {
		s_life.brownout++;
	} else if (cause & _EMU_RSTCAUSE_PIN_MASK) {
		s_life.pin++;
	} else if (cause & _EMU_RSTCAUSE_POR_MASK) {
		s_life.power_on++;
	} else {
		s_life.other++;
	}

	/* A power-on reset leaves random RAM, so trust the record only after a
	 * warm reset.
	 */
	if (s_crash_magic == DIAG_CRASH_MAGIC && !(cause & _EMU_RSTCAUSE_POR_MASK)) {
		s_crash_seen = s_crash_ram;
		s_crash_seen.where[sizeof(s_crash_seen.where) - 1U] = '\0';
		s_crash_seen.what[sizeof(s_crash_seen.what) - 1U] = '\0';
		s_crash_this_boot = true;
		s_life.last = s_crash_seen;
		switch (s_crash_seen.kind) {
		case DIAG_CRASH_FAULT:
			s_life.faults++;
			break;
		case DIAG_CRASH_ASSERT:
			s_life.asserts++;
			break;
		case DIAG_CRASH_HANG:
			s_life.hangs++;
			break;
		case DIAG_CRASH_STALL:
			s_life.stalls++;
			break;
		default:
			break;
		}
	}
	s_crash_magic = 0;

	s_life_ok = (nvm3_writeData(nvm3_defaultHandle, DIAG_NVM3_KEY, &s_life, sizeof(s_life))
		     == ECODE_NVM3_OK);

	dbg_printf("diag: %s unit %06lX %s, boot %lu lifetime%s\r\n", SLOL_FW_VERSION,
		   (unsigned long)diag_unit_id(), diag_board_rev(), (unsigned long)s_life.boots,
		   s_life_ok ? "" : " (flash write FAILED)");
	if (s_crash_this_boot) {
		dbg_printf("diag: LAST BOOT ENDED IN %s in %s%s%s: pc 0x%08lX lr 0x%08lX "
			   "cfsr 0x%08lX hfsr 0x%08lX, after %lus up\r\n",
			   crash_kind_str(s_crash_seen.kind), s_crash_seen.where,
			   s_crash_seen.what[0] ? ", " : "", s_crash_seen.what,
			   (unsigned long)s_crash_seen.pc, (unsigned long)s_crash_seen.lr,
			   (unsigned long)s_crash_seen.cfsr, (unsigned long)s_crash_seen.hfsr,
			   (unsigned long)s_crash_seen.uptime_s);
	}
}

/* ------------------------------------------------------------------------- *
 * Watchdog and supervisor
 * ------------------------------------------------------------------------- */

static void wdog_feed(void)
{
	while (WDOG0->SYNCBUSY & WDOG_SYNCBUSY_CMD) {
	}
	WDOG0->CMD = WDOG_CMD_CLEAR;
}

static void wdog_start(void)
{
	(void)sl_clock_manager_enable_bus_clock(SL_BUS_CLOCK_WDOG0);
	CMU->WDOG0CLKCTRL = CMU_WDOG0CLKCTRL_CLKSEL_ULFRCO;

	if (WDOG0->EN & WDOG_EN_EN) {
		WDOG0->EN = 0;
		while (WDOG0->EN & _WDOG_EN_DISABLING_MASK) {
		}
	}
	/* ~16 s timeout (2^14 + 1 cycles of 1 kHz), warning at 75 % (~12 s);
	 * keeps counting in EM2/EM3, pauses while the core is halted.
	 */
	WDOG0->CFG = WDOG_CFG_PERSEL_SEL11 | WDOG_CFG_WARNSEL_SEL3
		     | WDOG_CFG_EM2RUN | WDOG_CFG_EM3RUN;
	WDOG0->IF_CLR = WDOG_IF_WARN;
	WDOG0->IEN = WDOG_IEN_WARN;
	NVIC_ClearPendingIRQ(WDOG0_IRQn);
	NVIC_EnableIRQ(WDOG0_IRQn);
	WDOG0->EN = WDOG_EN_EN;
	wdog_feed();
}

static void stall(const char *what)
{
	CORE_DECLARE_IRQ_STATE;

	if (s_stalled) {
		return;
	}
	s_stalled = true;
	dbg_printf("diag: %s stalled -- letting the watchdog reset\r\n", what);
	CORE_ENTER_ATOMIC();
	if (s_crash_magic != DIAG_CRASH_MAGIC) {
		memset(&s_crash_ram, 0, sizeof(s_crash_ram));
		s_crash_ram.kind = DIAG_CRASH_STALL;
		s_crash_ram.uptime_s = diag_uptime_s();
		s_crash_ram.boot = s_life.boots;
		copy_name(s_crash_ram.where, sizeof(s_crash_ram.where), "supervisor");
		copy_name(s_crash_ram.what, sizeof(s_crash_ram.what), what);
		s_crash_magic = DIAG_CRASH_MAGIC;
	}
	CORE_EXIT_ATOMIC();
}

static void supervisor_fn(void *arg)
{
	(void)arg;

	for (;;) {
		RTOS_ERR err;
		uint32_t now = diag_uptime_s();

		for (uint32_t i = 0; i < DIAG_HB_COUNT; i++) {
			if (now - s_hb_s[i] > s_hb_limit_s[i]) {
				stall(s_hb_name[i]);
			}
		}
		if (s_aps_busy && now - s_aps_busy_since_s > DIAG_APS_BUSY_MAX_S) {
			stall("aps command");
		}
		if (!s_stalled) {
			wdog_feed();
		}

		err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
		OSTimeDly((OS_TICK)(((uint64_t)DIAG_FEED_PERIOD_MS * OSCfg_TickRate_Hz) / 1000U),
			  OS_OPT_TIME_DLY, &err);
	}
}

void diag_start(void)
{
	RTOS_ERR err;
	uint32_t now = diag_uptime_s();

	for (uint32_t i = 0; i < DIAG_HB_COUNT; i++) {
		s_hb_s[i] = now;
	}
	diag_register_stack("diag", s_sup_stack, DIAG_SUPERVISOR_STACK);

	err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	OSTaskCreate(&s_sup_tcb, "diag", supervisor_fn, NULL, DIAG_SUPERVISOR_PRIO,
		     s_sup_stack, DIAG_SUPERVISOR_STACK / 10, DIAG_SUPERVISOR_STACK,
		     0, 0, NULL, OS_OPT_TASK_STK_CHK | OS_OPT_TASK_STK_CLR, &err);
	wdog_start();
}

/* ------------------------------------------------------------------------- *
 * Reports
 * ------------------------------------------------------------------------- */

static void append(char *buf, size_t size, size_t *pos, const char *fmt, ...)
{
	va_list va;
	int n;

	if (*pos + 1U >= size) {
		return;
	}
	va_start(va, fmt);
	n = vsnprintf(&buf[*pos], size - *pos, fmt, va);
	va_end(va);
	if (n > 0) {
		*pos += (size_t)n;
		if (*pos > size - 1U) {
			*pos = size - 1U;
		}
	}
}

static void append_temp(char *buf, size_t size, size_t *pos)
{
	int32_t t = diag_temp_c10();
	int32_t a = (t < 0) ? -t : t;

	append(buf, size, pos, "temp %s%ld.%ld C\n", (t < 0) ? "-" : "",
	       (long)(a / 10), (long)(a % 10));
}

static void append_crash(char *buf, size_t size, size_t *pos, const struct diag_crash *c,
			 bool full)
{
	append(buf, size, pos, "%s in %s%s%s, boot %lu", crash_kind_str(c->kind), c->where,
	       c->what[0] ? ", " : "", c->what, (unsigned long)c->boot);
	if (full) {
		append(buf, size, pos, ", %lus up\n  pc 0x%08lX lr 0x%08lX xpsr 0x%08lX\n"
		       "  cfsr 0x%08lX hfsr 0x%08lX bfar 0x%08lX\n",
		       (unsigned long)c->uptime_s, (unsigned long)c->pc, (unsigned long)c->lr,
		       (unsigned long)c->xpsr, (unsigned long)c->cfsr, (unsigned long)c->hfsr,
		       (unsigned long)c->bfar);
	} else {
		append(buf, size, pos, ", pc 0x%08lX\n", (unsigned long)c->pc);
	}
}

void diag_status_append(char *buf, size_t size, size_t *pos)
{
	uint32_t crashes = s_life.faults + s_life.asserts + s_life.hangs + s_life.stalls;

	int32_t t = diag_temp_c10();
	int32_t a = (t < 0) ? -t : t;

	append(buf, size, pos, "life: %lu boots, %lu crash, %lu brownout; %s%ld.%ld C\n",
	       (unsigned long)s_life.boots, (unsigned long)crashes,
	       (unsigned long)s_life.brownout, (t < 0) ? "-" : "", (long)(a / 10),
	       (long)(a % 10));
	if (s_life.last.kind != DIAG_CRASH_NONE) {
		append(buf, size, pos, "last crash: ");
		append_crash(buf, size, pos, &s_life.last, false);
	}
}

static uint32_t stack_free_bytes(const struct diag_stack *s)
{
	uint32_t i = 0;

	/* Stacks grow down from the top; OS_OPT_TASK_STK_CLR zeroed them, so
	 * the untouched words are the zero run at the bottom.
	 */
	while (i < s->elems && s->base[i] == 0U) {
		i++;
	}
	return i * 4U;
}

size_t diag_text(char *buf, size_t size)
{
	size_t pos = 0;
	sl_memory_heap_info_t heap;

	buf[0] = '\0';
	{
		bool per_board = false;
		uint32_t ctune = board_ctune(&per_board);

		append(buf, size, &pos, "fw %s, unit %06lX %s%s, CTUNE %lu (%s)\n",
		       SLOL_FW_VERSION, (unsigned long)diag_unit_id(), board_name(),
		       board_rev_provisioned() ? "" : " (rev not provisioned)",
		       (unsigned long)ctune, per_board ? "per-board" : "revision default");
	}
	append(buf, size, &pos, "lifetime%s: %lu boots = %lu power-on, %lu brownout, "
	       "%lu watchdog, %lu lockup, %lu software, %lu pin, %lu other\n",
	       s_life_ok ? "" : " (NOT SAVED)", (unsigned long)s_life.boots,
	       (unsigned long)s_life.power_on, (unsigned long)s_life.brownout,
	       (unsigned long)s_life.watchdog, (unsigned long)s_life.lockup,
	       (unsigned long)s_life.software, (unsigned long)s_life.pin,
	       (unsigned long)s_life.other);
	append(buf, size, &pos, "crashes: %lu fault, %lu assert, %lu hang, %lu stall\n",
	       (unsigned long)s_life.faults, (unsigned long)s_life.asserts,
	       (unsigned long)s_life.hangs, (unsigned long)s_life.stalls);
	if (s_life.last.kind != DIAG_CRASH_NONE) {
		append(buf, size, &pos, "last crash%s: ", s_crash_this_boot ? " (previous boot)" : "");
		append_crash(buf, size, &pos, &s_life.last, true);
	}
	append_temp(buf, size, &pos);
	pump_stats_append_diag(buf, size, &pos);
	if (sl_memory_get_heap_info(&heap) == SL_STATUS_OK) {
		append(buf, size, &pos, "heap: %lu B free of %lu, peak use %lu\n",
		       (unsigned long)heap.free_size, (unsigned long)heap.total_size,
		       (unsigned long)sl_memory_get_heap_high_watermark());
	}
	append(buf, size, &pos, "stack unused (B):");
	for (uint32_t i = 0; i < s_stack_count; i++) {
		append(buf, size, &pos, " %s %lu/%lu", s_stacks[i].name,
		       (unsigned long)stack_free_bytes(&s_stacks[i]),
		       (unsigned long)(s_stacks[i].elems * 4U));
	}
	append(buf, size, &pos, "\n");
	return pos;
}
