/*
 * MAX17048 fuel gauge (U1) on the SL-OL board.
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * The gauge sits on PA06 (SCL) / PA07 (SDA) with 4.7 kOhm pull-ups (R11/R12).
 * This project has no I2C peripheral driver compiled in, and the gauge is
 * read only occasionally, so the bus is bit-banged with open-drain
 * (wired-AND) GPIOs at roughly 100 kHz. Preemption only stretches the clock,
 * which I2C tolerates; SCL is still checked for clock stretching after
 * every release.
 *
 * Interrupt-driven: the gauge's ALRT# output (open drain, active low) is on
 * PA10, an EM2 wake-capable pin. The gauge asserts it on every 1 % change of
 * state of charge (CONFIG.ALSC), when the charge reaches the empty-alert
 * threshold (CONFIG.ATHD), when the cell voltage drops below VALRT.MIN, and
 * after its own reset (STATUS.RI). The task sleeps until then, reads the
 * gauge, clears the alert, and goes back to sleep. A slow backstop read
 * covers a missed edge and keeps the voltage reading current.
 *
 * The result is written to gattdb_battery_level (Battery Service 0x180F /
 * Battery Level 0x2A19), which AndroidAPS's RileyLink driver reads with
 * RFSpy.retrieveBatteryLevel().
 */
#include "fuel_gauge.h"

#include <stdbool.h>

#include "os.h"
#include "gatt_db.h"
#include "sl_bt_api.h"
#include "sl_gpio.h"
#include "sl_udelay.h"

#include "debug/dbg_log.h"
#include "debug/diag.h"

#define MAX17048_ADDR		0x36
#define MAX17048_REG_VCELL	0x02
#define MAX17048_REG_SOC	0x04
#define MAX17048_REG_VERSION	0x08
#define MAX17048_REG_CONFIG	0x0C
#define MAX17048_REG_VALRT	0x14
#define MAX17048_REG_STATUS	0x1A

/* CONFIG low byte: ALSC (alert on 1 % SOC change), ALRT (alert status,
 * write 0 to clear), ATHD (empty alert at 32 - ATHD percent).
 */
#define MAX17048_CONFIG_ALSC	0x0040U
#define MAX17048_CONFIG_ALRT	0x0020U
#define MAX17048_CONFIG_ATHD_MASK 0x001FU
#define FUEL_GAUGE_EMPTY_PCT	10U
/* STATUS high byte flags (write 0 to clear); EnVR (bit 14) is a setting. */
#define MAX17048_STATUS_RI	0x0100U	/* gauge reset: reconfigure */
#define MAX17048_STATUS_VH	0x0200U
#define MAX17048_STATUS_VL	0x0400U
#define MAX17048_STATUS_VR	0x0800U
#define MAX17048_STATUS_HD	0x1000U	/* SOC reached the empty threshold */
#define MAX17048_STATUS_SC	0x2000U	/* SOC changed by 1 % */
#define MAX17048_STATUS_FLAGS	0x3F00U
/* VALRT: MIN in the high byte, MAX in the low byte, 20 mV per step. Alert
 * below 3.40 V; MAX at 5.10 V, effectively off.
 */
#define FUEL_GAUGE_VALRT	((uint16_t)((170U << 8) | 255U))

#define I2C_HALF_PERIOD_US	5
#define I2C_STRETCH_TIMEOUT_US	1000

/* Backstop read when no alert arrives (the diag supervisor's fuel gauge
 * heartbeat limit must stay above this).
 */
#define FUEL_GAUGE_BACKSTOP_MS	(15U * 60U * 1000U)
/* Retry soon while the Battery Service can't be updated yet (BLE stack not
 * booted) or the gauge didn't answer.
 */
#define FUEL_GAUGE_RETRY_MS	5000U
#define FUEL_GAUGE_TASK_STACK_SIZE_ELEMS 256
/* Below the aps task (53): a battery refresh must never delay pump traffic. */
#define FUEL_GAUGE_TASK_PRIORITY 54

static const sl_gpio_t s_scl = { .port = SL_GPIO_PORT_A, .pin = 6 };
static const sl_gpio_t s_sda = { .port = SL_GPIO_PORT_A, .pin = 7 };
static const sl_gpio_t s_alrt = { .port = SL_GPIO_PORT_A, .pin = 10 };

static CPU_STK s_fg_task_stack[FUEL_GAUGE_TASK_STACK_SIZE_ELEMS];
static OS_TCB s_fg_task_tcb;
/* 0xFF until the first successful read. */
static volatile uint8_t s_last_soc = 0xFF;
/* 0 until the first successful read. */
static volatile uint16_t s_last_mv;

static void line_release(const sl_gpio_t *g)
{
	(void)sl_gpio_set_pin(g);
}

static void line_low(const sl_gpio_t *g)
{
	(void)sl_gpio_clear_pin(g);
}

static bool line_read(const sl_gpio_t *g)
{
	bool v = true;

	(void)sl_gpio_get_pin_input(g, &v);
	return v;
}

static void half(void)
{
	sl_udelay_wait(I2C_HALF_PERIOD_US);
}

/* Releases SCL and waits for the slave to stop stretching it. */
static bool scl_high(void)
{
	unsigned waited = 0;

	line_release(&s_scl);
	while (!line_read(&s_scl)) {
		if (waited >= I2C_STRETCH_TIMEOUT_US) {
			return false;
		}
		sl_udelay_wait(10);
		waited += 10;
	}
	return true;
}

static void i2c_start(void)
{
	line_release(&s_sda);
	(void)scl_high();
	half();
	line_low(&s_sda);
	half();
	line_low(&s_scl);
}

static void i2c_stop(void)
{
	line_low(&s_sda);
	half();
	(void)scl_high();
	half();
	line_release(&s_sda);
	half();
}

/* Returns true if the byte was ACKed. */
static bool i2c_write_byte(uint8_t b)
{
	bool ack;

	for (int i = 7; i >= 0; i--) {
		if (b & (1U << i)) {
			line_release(&s_sda);
		} else {
			line_low(&s_sda);
		}
		half();
		(void)scl_high();
		half();
		line_low(&s_scl);
	}
	line_release(&s_sda);
	half();
	(void)scl_high();
	ack = !line_read(&s_sda);
	half();
	line_low(&s_scl);
	return ack;
}

static uint8_t i2c_read_byte(bool ack)
{
	uint8_t b = 0;

	line_release(&s_sda);
	for (int i = 7; i >= 0; i--) {
		half();
		(void)scl_high();
		if (line_read(&s_sda)) {
			b |= (uint8_t)(1U << i);
		}
		half();
		line_low(&s_scl);
	}
	if (ack) {
		line_low(&s_sda);
	}
	half();
	(void)scl_high();
	half();
	line_low(&s_scl);
	line_release(&s_sda);
	return b;
}

/* MAX17048 registers are 16-bit, MSB first. */
static int max17048_read_reg(uint8_t reg, uint16_t *val)
{
	uint8_t msb, lsb;

	i2c_start();
	if (!i2c_write_byte((uint8_t)(MAX17048_ADDR << 1)) || !i2c_write_byte(reg)) {
		i2c_stop();
		return -1;
	}
	i2c_start();
	if (!i2c_write_byte((uint8_t)((MAX17048_ADDR << 1) | 1U))) {
		i2c_stop();
		return -1;
	}
	msb = i2c_read_byte(true);
	lsb = i2c_read_byte(false);
	i2c_stop();
	*val = (uint16_t)((msb << 8) | lsb);
	return 0;
}

static int max17048_write_reg(uint8_t reg, uint16_t val)
{
	bool ok;

	i2c_start();
	ok = i2c_write_byte((uint8_t)(MAX17048_ADDR << 1)) && i2c_write_byte(reg)
	     && i2c_write_byte((uint8_t)(val >> 8)) && i2c_write_byte((uint8_t)val);
	i2c_stop();
	return ok ? 0 : -1;
}

/* Alerts on: 1 % SOC change, FUEL_GAUGE_EMPTY_PCT, and VALRT.MIN. Keeps
 * the RCOMP (high byte) the gauge already has.
 */
static int max17048_configure(void)
{
	uint16_t config;

	if (max17048_read_reg(MAX17048_REG_CONFIG, &config) != 0) {
		return -1;
	}
	config &= (uint16_t)~(MAX17048_CONFIG_ALRT | MAX17048_CONFIG_ATHD_MASK);
	config |= MAX17048_CONFIG_ALSC | (uint16_t)(32U - FUEL_GAUGE_EMPTY_PCT);
	if (max17048_write_reg(MAX17048_REG_CONFIG, config) != 0
	    || max17048_write_reg(MAX17048_REG_VALRT, FUEL_GAUGE_VALRT) != 0) {
		return -1;
	}
	return 0;
}

/* Reads and clears the alert: STATUS flags first, then CONFIG.ALRT, which
 * releases ALRT#. Returns the STATUS flags that were set, or 0 on a bus
 * error.
 */
static uint16_t max17048_take_alert(void)
{
	uint16_t status, config;

	if (max17048_read_reg(MAX17048_REG_STATUS, &status) != 0) {
		return 0;
	}
	if (status & MAX17048_STATUS_FLAGS) {
		(void)max17048_write_reg(MAX17048_REG_STATUS,
					 (uint16_t)(status & ~MAX17048_STATUS_FLAGS));
	}
	if (max17048_read_reg(MAX17048_REG_CONFIG, &config) == 0
	    && (config & MAX17048_CONFIG_ALRT)) {
		(void)max17048_write_reg(MAX17048_REG_CONFIG,
					 (uint16_t)(config & ~MAX17048_CONFIG_ALRT));
	}
	return (uint16_t)(status & MAX17048_STATUS_FLAGS);
}

/* ALRT# falling edge (GPIO interrupt, may wake from EM2). */
static void alrt_isr(uint8_t int_no, void *context)
{
	RTOS_ERR err;

	(void)int_no;
	(void)context;
	err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	(void)OSTaskSemPost(&s_fg_task_tcb, OS_OPT_POST_NONE, &err);
}

int fuel_gauge_read(uint16_t *mv, uint8_t *soc_pct)
{
	uint16_t vcell, soc;

	if (max17048_read_reg(MAX17048_REG_VCELL, &vcell) != 0
	    || max17048_read_reg(MAX17048_REG_SOC, &soc) != 0) {
		return -1;
	}
	/* VCELL LSB is 78.125 uV = 5/64 mV; SOC MSB is whole percent. */
	*mv = (uint16_t)(((uint32_t)vcell * 5U) / 64U);
	*soc_pct = (uint8_t)((soc >> 8) > 100U ? 100U : (soc >> 8));
	return 0;
}

static void fuel_gauge_task_fn(void *arg)
{
	uint16_t version;
	/* Logged when the percentage changes, else every 15 min. */
	uint8_t logged_soc = 0xFF;
	uint32_t logged_s = 0;
	uint32_t back_to_back = 0;
	bool stuck_logged = false;

	(void)arg;
	if (max17048_read_reg(MAX17048_REG_VERSION, &version) == 0) {
		dbg_printf("fuel gauge: MAX17048 version 0x%04x\r\n", version);
	} else {
		dbg_printf("fuel gauge: no ACK at 0x%02x\r\n", MAX17048_ADDR);
	}
	if (max17048_configure() != 0) {
		dbg_printf("fuel gauge: alert setup failed\r\n");
	}

	for (;;) {
		RTOS_ERR err;
		uint16_t mv;
		uint8_t soc;
		uint16_t flags = max17048_take_alert();
		uint32_t wait_ms = FUEL_GAUGE_BACKSTOP_MS;

		if (flags & MAX17048_STATUS_RI) {
			/* The gauge restarted (e.g. battery reconnected) and lost
			 * its configuration.
			 */
			dbg_printf("fuel gauge: gauge reset, reconfiguring\r\n");
			(void)max17048_configure();
		}
		if (flags & MAX17048_STATUS_HD) {
			dbg_printf("fuel gauge: ALERT charge at %u%% threshold\r\n",
				   FUEL_GAUGE_EMPTY_PCT);
		}
		if (flags & MAX17048_STATUS_VL) {
			dbg_printf("fuel gauge: ALERT cell voltage below 3.40 V\r\n");
		}

		if (fuel_gauge_read(&mv, &soc) == 0) {
			uint32_t now = diag_uptime_s();

			s_last_soc = soc;
			s_last_mv = mv;
			/* Fails with SL_STATUS_INVALID_STATE until the BLE stack
			 * has booted; retry soon in that case.
			 */
			if (sl_bt_gatt_server_write_attribute_value(gattdb_battery_level, 0, 1,
								    &soc) != SL_STATUS_OK) {
				wait_ms = FUEL_GAUGE_RETRY_MS;
			}
			if (soc != logged_soc || now - logged_s >= 15U * 60U) {
				dbg_printf("fuel gauge: %u mV, %u%%\r\n", mv, soc);
				logged_soc = soc;
				logged_s = now;
			}
		} else {
			dbg_printf("fuel gauge: read failed\r\n");
			wait_ms = FUEL_GAUGE_RETRY_MS;
		}
		diag_heartbeat(DIAG_HB_FUEL_GAUGE);

		/* ALRT# still low means a new alert arrived while this pass
		 * ran: its falling edge happened before the clear, so go
		 * round again now instead of waiting for an edge that won't
		 * come.
		 */
		{
			bool alrt_high = true;

			(void)sl_gpio_get_pin_input(&s_alrt, &alrt_high);
			if (!alrt_high) {
				/* Never spin: if ALRT# stays low (board fault, or
				 * a gauge that won't clear), fall back to timed
				 * reads so lower-priority tasks still run.
				 */
				if (++back_to_back < 3U) {
					continue;
				}
				if (!stuck_logged) {
					dbg_printf("fuel gauge: ALRT# stuck low, using timed reads\r\n");
					stuck_logged = true;
				}
				wait_ms = FUEL_GAUGE_RETRY_MS * 12U;	/* 1 min */
			} else {
				stuck_logged = false;
			}
			back_to_back = 0;
		}

		err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
		(void)OSTaskSemPend((OS_TICK)(((uint64_t)wait_ms * OSCfg_TickRate_Hz) / 1000U),
				    OS_OPT_PEND_BLOCKING, NULL, &err);
	}
}

uint8_t fuel_gauge_last_soc(void)
{
	return s_last_soc;
}

uint16_t fuel_gauge_last_mv(void)
{
	return s_last_mv;
}

void fuel_gauge_init(void)
{
	RTOS_ERR err;

	(void)sl_gpio_set_pin_mode(&s_scl, SL_GPIO_MODE_WIRED_AND, true);
	(void)sl_gpio_set_pin_mode(&s_sda, SL_GPIO_MODE_WIRED_AND, true);
	/* ALRT# is open drain: input with pull-up, interrupt on assertion. */
	(void)sl_gpio_set_pin_mode(&s_alrt, SL_GPIO_MODE_INPUT_PULL, true);

	err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	OSTaskCreate(&s_fg_task_tcb, "fuel gauge", fuel_gauge_task_fn, NULL,
		     FUEL_GAUGE_TASK_PRIORITY, s_fg_task_stack,
		     FUEL_GAUGE_TASK_STACK_SIZE_ELEMS / 10,
		     FUEL_GAUGE_TASK_STACK_SIZE_ELEMS, 0, 0, NULL,
		     OS_OPT_TASK_STK_CHK | OS_OPT_TASK_STK_CLR, &err);
	diag_register_stack("fuel gauge", s_fg_task_stack, FUEL_GAUGE_TASK_STACK_SIZE_ELEMS);

	/* After the task exists: the callback posts to its semaphore. */
	{
		int32_t int_no = SL_GPIO_INTERRUPT_UNAVAILABLE;

		if (sl_gpio_configure_external_interrupt(&s_alrt, &int_no,
							 SL_GPIO_INTERRUPT_FALLING_EDGE,
							 alrt_isr, NULL) != SL_STATUS_OK) {
			dbg_printf("fuel gauge: ALRT# interrupt setup failed, backstop reads only\r\n");
		}
	}
}
