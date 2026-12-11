/*
 * BL61x system reset.
 *
 * Zephyr's RISC-V sys_arch_reboot() is a weak no-op and the bl61x SoC
 * doesn't provide one, so sys_reboot() silently returns. This follows
 * the vendor GLB_SW_POR_Reset sequence: put the root clock back on
 * RC32M, then pulse the power-on reset. HBN_RSV0..3 are rewritten first:
 * they sit in the always-on domain and survive software resets, and the
 * BootROM family uses them as a fast-boot handoff (BL70xL: see
 * soc/bflb/bl70xl/soc.c) — a stale value must not redirect the boot.
 *
 * RAM-resident and self-contained (inline register access only): the
 * DFU install calls it after rewriting the XIP flash.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/linker/sections.h>
#include <zephyr/sys/util.h>
#include <bouffalolab/bl61x/bflb_soc.h>
#include <bouffalolab/bl61x/glb_reg.h>
#include <bouffalolab/bl61x/hbn_reg.h>
#include <zephyr/drivers/clock_control/clock_control_bflb_common.h>

/* BL616 BootROM user boot selection, also used by OpenOCD's BL616 target. */
#define HBN_ISP_REQUEST 0x44000000u

static __ramfunc FUNC_NORETURN void bl618_reset(bool isp, uint32_t rsv0, uint32_t rsv1)
{
	uint32_t v;

	(void)irq_lock();
	sys_write32(rsv0, HBN_BASE + HBN_RSV0_OFFSET);
	sys_write32(rsv1, HBN_BASE + HBN_RSV1_OFFSET);
	sys_write32(isp ? HBN_ISP_REQUEST : 0, HBN_BASE + HBN_RSV2_OFFSET);
	sys_write32(0, HBN_BASE + HBN_RSV3_OFFSET);
	clock_bflb_set_root_clock(BFLB_MAIN_CLOCK_RC32M);
	if (isp) {
		v = sys_read32(GLB_BASE + GLB_SYS_CFG0_OFFSET);
		v &= ~(GLB_REG_BCLK_DIV_MSK | GLB_REG_HCLK_DIV_MSK);
		sys_write32(v, GLB_BASE + GLB_SYS_CFG0_OFFSET);
		v = sys_read32(GLB_BASE + GLB_SYS_CFG1_OFFSET);
		sys_write32(v | GLB_REG_BCLK_DIV_ACT_PULSE_MSK, GLB_BASE + GLB_SYS_CFG1_OFFSET);
		for (unsigned int i = 0; i < 100000; i++) {
			if (sys_read32(GLB_BASE + GLB_SYS_CFG1_OFFSET) & GLB_STS_BCLK_PROT_DONE_MSK) {
				break;
			}
		}
		/* LDO11 SoC sits in the always-on domain: hand the BootROM its 1.10 V default. */
		v = sys_read32(HBN_BASE + HBN_GLB_OFFSET);
		v &= HBN_SW_LDO11SOC_VOUT_SEL_AON_UMSK;
		v |= 0xAu << HBN_SW_LDO11SOC_VOUT_SEL_AON_POS;
		sys_write32(v, HBN_BASE + HBN_GLB_OFFSET);
		for (unsigned int i = 0; i < 100000; i++) {
			__asm__ volatile ("nop");
		}
	}

	v = sys_read32(GLB_BASE + GLB_SWRST_CFG2_OFFSET);
	v &= ~(GLB_REG_CTRL_PWRON_RST_MSK | GLB_REG_CTRL_CPU_RESET_MSK |
	       GLB_REG_CTRL_SYS_RESET_MSK);
	sys_write32(v, GLB_BASE + GLB_SWRST_CFG2_OFFSET);
	v |= GLB_REG_CTRL_PWRON_RST_MSK;
	sys_write32(v, GLB_BASE + GLB_SWRST_CFG2_OFFSET);

	for (;;) {
	}
}

__ramfunc void sys_arch_reboot(int type)
{
	ARG_UNUSED(type);
	bl618_reset(false, 0, 0);
}

__ramfunc FUNC_NORETURN void bl618_enter_isp(void)
{
	bl618_reset(true, 0, 0);
}

__ramfunc FUNC_NORETURN void bl618_reset_handoff(uint32_t rsv0, uint32_t rsv1)
{
	bl618_reset(false, rsv0, rsv1);
}
