/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/cache.h>
#include <zephyr/sys/util.h>

void __real_arch_bss_zero(void);

void __wrap_arch_bss_zero(void)
{
	/* The BSS clear and data copy loops run from flash before Zephyr cache init.
	 * Enable XThead instructions for the E907 I-cache invalidate and enable.
	 */
	__asm__ volatile ("csrs 0x7c0, %0" :: "r"(BIT(22)) : "memory");
	sys_cache_instr_enable();
	__real_arch_bss_zero();
}
