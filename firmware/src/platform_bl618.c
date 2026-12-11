/*
 * blikachu-pocket platform backend — BL618 (v2.0 hardware).
 * Toggle power latch and fixed-carrier PWM backlight.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pwm.h>
#include <bouffalolab/common/pwm_v2_reg.h>
#include <zephyr/dt-bindings/clock/bflb_bl61x_clock.h>
#include <zephyr/sys/sys_io.h>
#include <bouffalolab/bl61x/bflb_soc.h>
#include <bouffalolab/bl61x/glb_reg.h>
#include <bouffalolab/bl61x/hbn_reg.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/reboot.h>

#include <stdlib.h>

#include "platform.h"
#include "bl618/power_latch.h"

LOG_MODULE_REGISTER(platform, LOG_LEVEL_INF);

static const struct gpio_dt_spec pwr_button =
	GPIO_DT_SPEC_GET(DT_NODELABEL(key_start), gpios);

/* Configure the backlight's 50 kHz carrier once; brightness changes
 * subsequently write only the threshold.
 */
#define PWM_CARRIER_HZ 50000U
#define PWM_BASE DT_REG_ADDR(DT_PWMS_CTLR(DT_ALIAS(backlight)))
static const struct pwm_dt_spec backlight = PWM_DT_SPEC_GET(DT_ALIAS(backlight));
static unsigned int g_pwm_period;

static void pwm_init_fixed(void)
{
	uint64_t clock;
	if (!device_is_ready(backlight.dev)) {
		return;
	}
	int rc = pwm_get_cycles_per_sec(backlight.dev, backlight.channel, &clock);
	unsigned int period = rc ? 0 : clock / PWM_CARRIER_HZ;
	if (!rc && period) {
		rc = pwm_set_cycles(backlight.dev, backlight.channel, period, 0, backlight.flags);
	}
	if (!rc && period) {
		g_pwm_period = period;
	} else {
		LOG_ERR("fixed PWM init failed: %d", rc);
	}
}

void platform_backlight_set_pct(int pct)
{
	if (!g_pwm_period) {
		return;
	}
	uint32_t pulse = g_pwm_period * CLAMP(pct, 0, 100) / 100U;

	sys_write32(pulse << PWM_CH0_THREH_SHIFT,
		    PWM_BASE + PWM_MC0_CH0_THRE_OFFSET + backlight.channel * 4);
}

int flash_bflb_xip_read_set(const struct device *dev, uint8_t spi_mode, uint8_t command,
			    uint8_t dummy, uint8_t contread);

void platform_init(void)
{
	/* Release the HBN hardware pull override so GPIO17 follows its GPIO pull-up. */
	const uintptr_t irq_mode = HBN_BASE + HBN_IRQ_MODE_OFFSET;

	sys_write32(sys_read32(irq_mode) & HBN_REG_EN_HW_PU_PD_UMSK, irq_mode);
	pwm_init_fixed();

	/* XIP: W25Q512JV quad I/O read (0xEB, 4-byte address, 4 dummy clocks)
	 * with continuous read (mode 0xA5): a cache line fill takes 565 CPU
	 * cycles instead of 770 with the boot-time quad-output read (0x6b).
	 * Selected only once clocks are final: configured at driver init, the
	 * application does not boot. The BootROM leaves continuous read on any
	 * reset.
	 */
	int rc = flash_bflb_xip_read_set(DEVICE_DT_GET(DT_CHOSEN(zephyr_flash_controller)),
					 4, 0xeb, 2, 0xa5);
	if (rc) {
		LOG_ERR("quad I/O XIP: %d", rc);
	}
}

void platform_reboot(void)
{
	sys_reboot(SYS_REBOOT_WARM);
}

int platform_deep_sleep(void)
{
	/* START also bypasses the latch through D8. Wait for its physical
	 * release before dropping power; key polling may be blocked while
	 * shutdown runs on the system workqueue.
	 */
	while (gpio_pin_get_dt(&pwr_button) > 0) {
		k_msleep(20);
	}
	power_latch_set(false);
	k_msleep(300);

	/* Still alive: the power rail did not collapse. */
	power_latch_set(true);
	LOG_WRN("deep sleep refused: power still up (latch re-engaged)");
	return -ENOTSUP;
}

static int cmd_poweroff(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "releasing power latch...");
	k_sleep(K_MSEC(50));
	return platform_deep_sleep();
}
SHELL_CMD_REGISTER(poweroff, NULL, "Release the 74LVC1G80 power latch", cmd_poweroff);

/* Compare CPU cycles against the independently clocked machine timer. */
static uint32_t read_cpu_cycle(void)
{
	uint32_t cycle;
	__asm__ volatile("csrr %0, mcycle" : "=r"(cycle));
	return cycle;
}

static int cmd_perfclock(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	const struct device *clk = DEVICE_DT_GET_ANY(bflb_clock_controller);
	uint32_t hclk = 0, bclk = 0, mux = 0;

	clock_control_get_rate(clk, (void *)BL61X_CLKID_CLK_ROOT, &hclk);
	clock_control_get_rate(clk, (void *)BL61X_CLKID_CLK_BCLK, &bclk);
	clock_control_get_rate(clk, (void *)BL61X_CLKID_CLK_160M, &mux);
	uint32_t t0 = k_cycle_get_32();
	uint32_t c0 = read_cpu_cycle();
	k_busy_wait(2000);
	uint32_t cycles = read_cpu_cycle() - c0;
	uint32_t elapsed = k_cycle_get_32() - t0;
	uint32_t measured = (uint64_t)cycles * sys_clock_hw_cycles_per_sec() / MAX(elapsed, 1U);
	shell_print(sh, "cpu=%u measured=%u bclk=%u peripheral=%u", hclk, measured, bclk, mux);
	shell_print(sh, "sys=%08x mux=%08x flash=%08x spi=%08x psram=%08x",
		    sys_read32(GLB_BASE + GLB_SYS_CFG0_OFFSET),
		    sys_read32(GLB_BASE + GLB_DIG_CLK_CFG1_OFFSET),
		    sys_read32(GLB_BASE + GLB_SF_CFG0_OFFSET),
		    sys_read32(GLB_BASE + GLB_SPI_CFG0_OFFSET),
		    sys_read32(GLB_BASE + GLB_PSRAM_CFG0_OFFSET));
	uint32_t mhcr, mhint;

	__asm__ volatile("csrr %0, 0x7c1" : "=r"(mhcr));
	__asm__ volatile("csrr %0, 0x7c5" : "=r"(mhint));
	shell_print(sh, "mhcr=%08x mhint=%08x", mhcr, mhint);
	return 0;
}
SHELL_CMD_REGISTER(perfclock, NULL, "Report measured CPU and peripheral clock configuration", cmd_perfclock);

/* T-Head MHINT (0x7C5): bit 2 D-cache prefetch, bits 3-4 write-miss
 * allocation, bit 8 I-cache prefetch, bits 13-14 D-prefetch distance. */
static int cmd_cachehint(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t v;

	if (argc > 1) {
		v = strtoul(argv[1], NULL, 0);
		__asm__ volatile("fence\n\tfence.i\n\tcsrw 0x7c5, %0\n\tfence\n\tfence.i" :: "r"(v));
	}
	__asm__ volatile("csrr %0, 0x7c5" : "=r"(v));
	shell_print(sh, "mhint=%08x", v);
	return 0;
}
SHELL_CMD_ARG_REGISTER(cachehint, NULL, "[value] - read/write the T-Head MHINT cache hints",
		       cmd_cachehint, 1, 1);

/* The E907 boots with D-cache and I-cache prefetch off (MHINT DPLD bit 2,
 * IPLD bit 8); the emulator cores stream through PSRAM and execute from XIP,
 * where every miss costs the full memory latency. AMR (bit 3) stops
 * allocating lines for long runs of consecutive stores.
 */
static int cpu_prefetch_init(void)
{
	__asm__ volatile("csrs 0x7c5, %0" : : "r"(BIT(2) | BIT(3) | BIT(8)));
	return 0;
}
SYS_INIT(cpu_prefetch_init, EARLY, 0);
