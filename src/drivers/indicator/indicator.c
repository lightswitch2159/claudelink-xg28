/*
 * RGB status LED (U5) and piezo buzzer (BUZ1) on the SL-OL Mk2 board.
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * LED: U5 is common anode on VDD, cathodes through R4 (red, 1 k) and R2/R3
 * (green/blue, 100 R) to PC06/PC05/PC04, so a colour is lit by driving its
 * pin LOW. Port C keeps its output state in EM2, so the task can sleep with
 * an LED on.
 *
 * Buzzer: BUZ1 sits between PC00 and PC01. TIMER1 drives CC0 and an
 * inverted CC1 with the same compare value, so the two pins are always
 * complementary and the transducer sees the full 2 x 3.3 V swing. Volume
 * comes from the duty cycle: the fundamental scales with sin(pi * D), so
 * 50 % is loudest and 25 % is about 3 dB quieter. Tones alternate between
 * 4 kHz (the rated frequency) and 6 kHz, where the CPT-9019A's response
 * peaks, so the two-tone pattern is both louder and easier to notice than a
 * single beep. TIMER1 does not run in EM2, so an EM1 requirement is held for
 * the length of each tone.
 *
 * Heartbeat: one short flash every 30 s -- red when the battery is low,
 * green while AndroidAPS is connected over BLE, blue otherwise.
 * Low battery: three high-low two-tone pairs when the charge first drops to
 * the alert threshold, then again once an hour while it stays there.
 * Find my device (indicator_find(), NUS "find"): high-low pairs at full
 * drive with the LED cycling colours, 20 s by default.
 */
#include "indicator.h"

#include <stdbool.h>
#include <stddef.h>

#include "em_device.h"
#include "em_timer.h"
#include "os.h"
#include "sl_clock_manager.h"
#include "sl_gpio.h"
#include "sl_power_manager.h"

#include "app_bluetooth.h"
#include "debug/dbg_log.h"
#include "debug/diag.h"
#include "drivers/fuel_gauge/fuel_gauge.h"

#define INDICATOR_HEARTBEAT_PERIOD_MS	30000U
#define INDICATOR_HEARTBEAT_FLASH_MS	120U
#define INDICATOR_LED_LOW_SOC_PCT	15U

#define INDICATOR_TONE_LOW_HZ		4000U
#define INDICATOR_TONE_HIGH_HZ		6000U
/* 50 = loudest; lower is quieter (25 ~ -3 dB, 10 ~ -10 dB). */
#define INDICATOR_BUZZER_DUTY_PCT	50U
#define INDICATOR_ALERT_SOC_PCT		10U
#define INDICATOR_ALERT_REPEAT_MS	(60U * 60U * 1000U)
/* Find-my-device: maximum length of one request (default in indicator.h). */
#define INDICATOR_FIND_MAX_S		120U

#define INDICATOR_TASK_STACK_SIZE_ELEMS	256
/* Below the fuel gauge (54): indication must never delay anything real. */
#define INDICATOR_TASK_PRIORITY		55

static const sl_gpio_t s_led_red = { .port = SL_GPIO_PORT_C, .pin = 6 };
static const sl_gpio_t s_led_green = { .port = SL_GPIO_PORT_C, .pin = 5 };
static const sl_gpio_t s_led_blue = { .port = SL_GPIO_PORT_C, .pin = 4 };
static const sl_gpio_t s_buzz_a = { .port = SL_GPIO_PORT_C, .pin = 0 };
static const sl_gpio_t s_buzz_b = { .port = SL_GPIO_PORT_C, .pin = 1 };

static uint32_t s_timer_clk_hz;

static CPU_STK s_ind_task_stack[INDICATOR_TASK_STACK_SIZE_ELEMS];
static OS_TCB s_ind_task_tcb;

static void delay_ms(uint32_t ms)
{
	RTOS_ERR err;

	err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	OSTimeDly((OS_TICK)(((uint64_t)ms * OSCfg_TickRate_Hz + 999U) / 1000U),
		  OS_OPT_TIME_DLY, &err);
}

static const sl_gpio_t *led_pin(enum indicator_color color)
{
	switch (color) {
	case INDICATOR_RED:
		return &s_led_red;
	case INDICATOR_GREEN:
		return &s_led_green;
	default:
		return &s_led_blue;
	}
}

void indicator_flash(enum indicator_color color, uint32_t ms)
{
	const sl_gpio_t *pin = led_pin(color);

	(void)sl_gpio_clear_pin(pin);
	delay_ms(ms);
	(void)sl_gpio_set_pin(pin);
}

static void buzzer_init(void)
{
	TIMER_Init_TypeDef init = TIMER_INIT_DEFAULT;
	TIMER_InitCC_TypeDef cc = TIMER_INITCC_DEFAULT;

	(void)sl_clock_manager_enable_bus_clock(SL_BUS_CLOCK_TIMER1);
	(void)sl_clock_manager_get_clock_branch_frequency(SL_CLOCK_BRANCH_EM01GRPACLK,
							  &s_timer_clk_hz);

	init.enable = false;
	TIMER_Init(TIMER1, &init);

	cc.mode = timerCCModePWM;
	TIMER_InitCC(TIMER1, 0, &cc);
	cc.outInvert = true;
	TIMER_InitCC(TIMER1, 1, &cc);

	GPIO->TIMERROUTE[1].CC0ROUTE = ((uint32_t)s_buzz_a.port << _GPIO_TIMER_CC0ROUTE_PORT_SHIFT)
				       | ((uint32_t)s_buzz_a.pin << _GPIO_TIMER_CC0ROUTE_PIN_SHIFT);
	GPIO->TIMERROUTE[1].CC1ROUTE = ((uint32_t)s_buzz_b.port << _GPIO_TIMER_CC1ROUTE_PORT_SHIFT)
				       | ((uint32_t)s_buzz_b.pin << _GPIO_TIMER_CC1ROUTE_PIN_SHIFT);
}

static void buzzer_on(uint32_t hz)
{
	uint32_t top = s_timer_clk_hz / hz - 1U;
	uint32_t cmp = ((top + 1U) * INDICATOR_BUZZER_DUTY_PCT) / 100U;

	sl_power_manager_add_em_requirement(SL_POWER_MANAGER_EM1);
	TIMER_TopSet(TIMER1, top);
	TIMER_CompareSet(TIMER1, 0, cmp);
	TIMER_CompareSet(TIMER1, 1, cmp);
	GPIO->TIMERROUTE[1].ROUTEEN = GPIO_TIMER_ROUTEEN_CC0PEN | GPIO_TIMER_ROUTEEN_CC1PEN;
	TIMER_CounterSet(TIMER1, 0);
	TIMER_Enable(TIMER1, true);
}

static void buzzer_off(void)
{
	TIMER_Enable(TIMER1, false);
	GPIO->TIMERROUTE[1].ROUTEEN = 0;
	/* Both sides low: no DC across the piezo between beeps. */
	(void)sl_gpio_clear_pin(&s_buzz_a);
	(void)sl_gpio_clear_pin(&s_buzz_b);
	sl_power_manager_remove_em_requirement(SL_POWER_MANAGER_EM1);
}

void indicator_tone(uint32_t hz, uint32_t ms)
{
	buzzer_on(hz);
	delay_ms(ms);
	buzzer_off();
}

/* Boot chime, "ba-da-ding": two short notes, then a held high one, rising
 * through an A-major chord (A7, C#8, E8). All three sit in the 3.5-5.3 kHz
 * band where the CPT-9019A is loudest, and all play at full drive.
 */
static void boot_chime(void)
{
	static const struct {
		uint16_t hz;
		uint16_t ms;
	} notes[] = {
		{ 3520U, 90U },
		{ 4435U, 90U },
		{ 5274U, 450U },
	};

	for (size_t i = 0; i < sizeof(notes) / sizeof(notes[0]); i++) {
		indicator_tone(notes[i].hz, notes[i].ms);
		if (i + 1U < sizeof(notes) / sizeof(notes[0])) {
			delay_ms(30U);
		}
	}
}

void indicator_two_tone(bool rising, uint32_t ms)
{
	indicator_tone(rising ? INDICATOR_TONE_LOW_HZ : INDICATOR_TONE_HIGH_HZ, ms);
	indicator_tone(rising ? INDICATOR_TONE_HIGH_HZ : INDICATOR_TONE_LOW_HZ, ms);
}

/* Find-my-device: end time (uptime s) of the current find request, or 0. */
static volatile uint32_t s_find_until_s;

void indicator_find(uint32_t seconds)
{
	RTOS_ERR err;

	if (seconds > INDICATOR_FIND_MAX_S) {
		seconds = INDICATOR_FIND_MAX_S;
	}
	s_find_until_s = seconds ? diag_uptime_s() + seconds : 0U;
	/* Wake the task now instead of at its next heartbeat. */
	err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	(void)OSTaskSemPost(&s_ind_task_tcb, OS_OPT_POST_NONE, &err);
}

static bool find_active(void)
{
	uint32_t until = s_find_until_s;

	return until != 0U && diag_uptime_s() < until;
}

/* Loud, unmistakable pattern: high-low pairs at full drive while the LED
 * cycles red, green, blue. Re-checks for a stop between every step.
 */
static void run_find(void)
{
	static const enum indicator_color colors[] = {
		INDICATOR_RED, INDICATOR_GREEN, INDICATOR_BLUE,
	};
	unsigned step = 0;

	dbg_printf("indicator: find-my-device sound\r\n");
	while (find_active()) {
		const sl_gpio_t *pin = led_pin(colors[step % 3U]);

		(void)sl_gpio_clear_pin(pin);
		indicator_tone(INDICATOR_TONE_HIGH_HZ, 150);
		indicator_tone(INDICATOR_TONE_LOW_HZ, 150);
		(void)sl_gpio_set_pin(pin);
		delay_ms(120);
		diag_heartbeat(DIAG_HB_INDICATOR);
		step++;
	}
	s_find_until_s = 0;
}

static void indicator_task_fn(void *arg)
{
	bool alerted = false;
	uint32_t last_alert_s = 0;

	(void)arg;

	/* Boot self-test: each colour, then the boot chime. */
	indicator_flash(INDICATOR_RED, 150);
	indicator_flash(INDICATOR_GREEN, 150);
	indicator_flash(INDICATOR_BLUE, 150);
	boot_chime();

	for (;;) {
		RTOS_ERR err;
		uint8_t soc = fuel_gauge_last_soc();
		bool soc_known = (soc <= 100U);
		enum indicator_color color;

		if (find_active()) {
			run_find();
		}

		if (soc_known && soc <= INDICATOR_LED_LOW_SOC_PCT) {
			color = INDICATOR_RED;
		} else if (app_bluetooth_is_connected()) {
			color = INDICATOR_GREEN;
		} else {
			color = INDICATOR_BLUE;
		}
		indicator_flash(color, INDICATOR_HEARTBEAT_FLASH_MS);

		if (soc_known && soc <= INDICATOR_ALERT_SOC_PCT) {
			uint32_t now = diag_uptime_s();

			if (!alerted || now - last_alert_s >= INDICATOR_ALERT_REPEAT_MS / 1000U) {
				dbg_printf("indicator: low battery alert (%u%%)\r\n", soc);
				for (int i = 0; i < 3; i++) {
					indicator_two_tone(false, 200);
					delay_ms(150);
				}
				alerted = true;
				last_alert_s = now;
			}
		} else if (soc_known) {
			/* Charged back above the threshold: re-arm the alert. */
			alerted = false;
		}

		diag_heartbeat(DIAG_HB_INDICATOR);
		/* Sleep until the next heartbeat, or until a find request. */
		err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
		(void)OSTaskSemPend((OS_TICK)(((uint64_t)INDICATOR_HEARTBEAT_PERIOD_MS
					       * OSCfg_TickRate_Hz) / 1000U),
				    OS_OPT_PEND_BLOCKING, NULL, &err);
	}
}

void indicator_init(void)
{
	RTOS_ERR err;

	/* LEDs are active low: start all off (high). */
	(void)sl_gpio_set_pin_mode(&s_led_red, SL_GPIO_MODE_PUSH_PULL, true);
	(void)sl_gpio_set_pin_mode(&s_led_green, SL_GPIO_MODE_PUSH_PULL, true);
	(void)sl_gpio_set_pin_mode(&s_led_blue, SL_GPIO_MODE_PUSH_PULL, true);
	(void)sl_gpio_set_pin_mode(&s_buzz_a, SL_GPIO_MODE_PUSH_PULL, false);
	(void)sl_gpio_set_pin_mode(&s_buzz_b, SL_GPIO_MODE_PUSH_PULL, false);

	buzzer_init();

	err = (RTOS_ERR)RTOS_ERR_INIT_CODE(RTOS_ERR_NONE);
	OSTaskCreate(&s_ind_task_tcb, "indicator", indicator_task_fn, NULL,
		     INDICATOR_TASK_PRIORITY, s_ind_task_stack,
		     INDICATOR_TASK_STACK_SIZE_ELEMS / 10,
		     INDICATOR_TASK_STACK_SIZE_ELEMS, 0, 0, NULL,
		     OS_OPT_TASK_STK_CHK | OS_OPT_TASK_STK_CLR, &err);
	diag_register_stack("indicator", s_ind_task_stack, INDICATOR_TASK_STACK_SIZE_ELEMS);
}
