/*
 * MAX17048 fuel gauge (U1) on the SL-OL board.
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * The gauge sits on PA06 (SCL) / PA07 (SDA) with 4.7 kOhm pull-ups (R11/R12).
 * This project has no I2C peripheral driver compiled in, and the gauge is
 * read once a minute, so the bus is bit-banged with open-drain (wired-AND)
 * GPIOs at roughly 100 kHz. Preemption only stretches the clock, which I2C
 * tolerates; SCL is still checked for clock stretching after every release.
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

#define I2C_HALF_PERIOD_US	5
#define I2C_STRETCH_TIMEOUT_US	1000

#define FUEL_GAUGE_PERIOD_MS	60000U
#define FUEL_GAUGE_TASK_STACK_SIZE_ELEMS 256
/* Below the aps task (53): a battery refresh must never delay pump traffic. */
#define FUEL_GAUGE_TASK_PRIORITY 54

static const sl_gpio_t s_scl = { .port = SL_GPIO_PORT_A, .pin = 6 };
static const sl_gpio_t s_sda = { .port = SL_GPIO_PORT_A, .pin = 7 };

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
	RTOS_ERR err;
	uint16_t version;

	(void)arg;
	if (max17048_read_reg(MAX17048_REG_VERSION, &version) == 0) {
		dbg_printf("fuel gauge: MAX17048 version 0x%04x\r\n", version);
	} else {
		dbg_printf("fuel gauge: no ACK at 0x%02x\r\n", MAX17048_ADDR);
	}

	/* Logged when the percentage changes, else every 15 min: once a
	 * minute would crowd the pump history out of the log.
	 */
	uint8_t logged_soc = 0xFF;
	uint32_t since_log_ms = 0;

	for (;;) {
		uint16_t mv;
		uint8_t soc;

		if (fuel_gauge_read(&mv, &soc) == 0) {
			s_last_soc = soc;
			s_last_mv = mv;
			/* Fails harmlessly with SL_STATUS_INVALID_STATE until the
			 * stack has booted; the next period retries.
			 */
			(void)sl_bt_gatt_server_write_attribute_value(gattdb_battery_level,
								     0, 1, &soc);
			if (soc != logged_soc || since_log_ms >= 15U * 60U * 1000U) {
				dbg_printf("fuel gauge: %u mV, %u%%\r\n", mv, soc);
				logged_soc = soc;
				since_log_ms = 0;
			}
		} else {
			dbg_printf("fuel gauge: read failed\r\n");
		}
		since_log_ms += FUEL_GAUGE_PERIOD_MS;
		diag_heartbeat(DIAG_HB_FUEL_GAUGE);

		err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
		OSTimeDly((OS_TICK)(((uint64_t)FUEL_GAUGE_PERIOD_MS * OSCfg_TickRate_Hz) / 1000U),
			  OS_OPT_TIME_DLY, &err);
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

	err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	OSTaskCreate(&s_fg_task_tcb, "fuel gauge", fuel_gauge_task_fn, NULL,
		     FUEL_GAUGE_TASK_PRIORITY, s_fg_task_stack,
		     FUEL_GAUGE_TASK_STACK_SIZE_ELEMS / 10,
		     FUEL_GAUGE_TASK_STACK_SIZE_ELEMS, 0, 0, NULL,
		     OS_OPT_TASK_STK_CHK | OS_OPT_TASK_STK_CLR, &err);
	diag_register_stack("fuel gauge", s_fg_task_stack, FUEL_GAUGE_TASK_STACK_SIZE_ELEMS);
}
