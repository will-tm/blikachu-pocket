/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "power_latch.h"

LOG_MODULE_REGISTER(power_latch, LOG_LEVEL_INF);

/* 74LVC1G80 power latch U6: its only output ~Q drives Q3, which pulls the
 * Q5 PMOS gate low, so ~Q high = battery power held. CP is GPIO33.
 * Two wirings exist:
 *  - R40 fitted (0R between D and ~Q): a toggle flip-flop. GPIO19 sits on
 *    ~Q's push-pull node, so it stays an input and reads the state; each
 *    rising CP edge inverts ~Q.
 *  - R40 not fitted: a D flip-flop. GPIO19 drives D; a rising CP edge
 *    latches ~Q = !D. ~Q cannot be read back.
 * The wiring is probed once with the pad's pulls: an undriven node
 * follows them (D flip-flop), ~Q holds it against both (toggle).
 */
static const struct gpio_dt_spec pwr_d =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), pwr_d_gpios);
static const struct gpio_dt_spec pwr_clk =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), pwr_clk_gpios);
static bool pwr_d_flip_flop;
/* Q4 switches the buzzer coil. As a MOSFET its gate floats until GPIO14 is
 * driven, which runs the coil at DC current and can sag 3V3 enough to drop
 * this latch: drive it low first, in MCUboot and the application. */
static const struct gpio_dt_spec buzzer =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), buzzer_gpios);

static void pwr_latch_probe(void)
{
	int up, down;

	gpio_pin_configure_dt(&pwr_clk, GPIO_OUTPUT_INACTIVE);
	gpio_pin_set_dt(&pwr_clk, 0);

	gpio_pin_configure_dt(&pwr_d, GPIO_INPUT | GPIO_PULL_UP);
	k_busy_wait(50);
	up = gpio_pin_get_dt(&pwr_d);
	gpio_pin_configure_dt(&pwr_d, GPIO_INPUT | GPIO_PULL_DOWN);
	k_busy_wait(50);
	down = gpio_pin_get_dt(&pwr_d);
	gpio_pin_configure_dt(&pwr_d, GPIO_INPUT);
	pwr_d_flip_flop = up == 1 && down == 0;
}

static void pwr_clock(void)
{
	gpio_pin_set_dt(&pwr_clk, 1);	/* rising edge latches */
	k_busy_wait(2);
	gpio_pin_set_dt(&pwr_clk, 0);
}

void power_latch_set(bool hold)
{
	gpio_pin_configure_dt(&pwr_clk, GPIO_OUTPUT_INACTIVE);
	gpio_pin_set_dt(&pwr_clk, 0);
	if (pwr_d_flip_flop) {
		/* ~Q = !D: hold power with D low. */
		gpio_pin_configure_dt(&pwr_d, hold ? GPIO_OUTPUT_INACTIVE : GPIO_OUTPUT_ACTIVE);
		/* Keep the BL61x driver's cached output word in sync with D. */
		gpio_pin_set_dt(&pwr_d, !hold);
		k_busy_wait(1);
		pwr_clock();
		return;
	}
	gpio_pin_configure_dt(&pwr_d, GPIO_INPUT);
	if (gpio_pin_get_dt(&pwr_d) == (hold ? 1 : 0)) {
		return;
	}
	pwr_clock();	/* toggles ~Q */
}

/* Both GPIO ports and the machine timer are ready before this hook, but
 * PSRAM setup, display initialization and MCUboot validation are not.
 */
static int power_latch_init(void)
{
	gpio_pin_configure_dt(&buzzer, GPIO_OUTPUT_INACTIVE);
	pwr_latch_probe();
	power_latch_set(true);
	if (pwr_d_flip_flop) {
		LOG_INF("power latch: D flip-flop, held (D=GPIO19 low, CP=GPIO33)");
	} else {
		LOG_INF("power latch: toggle, %s (~Q=GPIO19 readback)",
			gpio_pin_get_dt(&pwr_d) == 1 ? "engaged" : "NOT engaged");
	}
	return 0;
}
SYS_INIT(power_latch_init, PRE_KERNEL_2, UTIL_INC(CONFIG_SYSTEM_CLOCK_INIT_PRIORITY));
