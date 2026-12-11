/*
 * Application start through a chip reset.
 *
 * The application requires the CPU and peripherals as the BootROM leaves
 * them; machine-timer interrupts are not delivered if it is entered from a
 * running MCUboot. do_boot() therefore records the image entry point and
 * resets, and the next boot jumps to it before MCUboot initializes anything.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <bouffalolab/bl61x/bflb_soc.h>
#include <bouffalolab/bl61x/hbn_reg.h>

#include "bootutil/bootutil.h"
#include "bootutil/image.h"
#include "bl618/reboot.h"
#include "bl618/casing.h"

/* HBN_RSV0 value that marks HBN_RSV1 as a validated entry point. */
#define CHAINLOAD_MAGIC 0x424c4b41u

FUNC_NORETURN void __real_z_prep_c(void);

void __wrap_do_boot(const struct boot_rsp *rsp)
{
	bl618_reset_handoff(CHAINLOAD_MAGIC, CONFIG_FLASH_BASE_ADDRESS + rsp->br_image_off +
						     rsp->br_hdr->ih_hdr_size);
}

/* Runs before .data and .bss are initialized. */
FUNC_NORETURN void __wrap_z_prep_c(void)
{
	if (sys_read32(HBN_BASE + HBN_RSV0_OFFSET) == CHAINLOAD_MAGIC) {
		uintptr_t entry = sys_read32(HBN_BASE + HBN_RSV1_OFFSET);

		/* One shot: an application reset goes through MCUboot again. */
		sys_write32(0, HBN_BASE + HBN_RSV0_OFFSET);
		sys_write32(factory_casing(), CASING_HANDOFF_REG);
		__asm__ volatile("fence" ::: "memory");
		((void (*)(void))entry)();
	}
	__real_z_prep_c();
}
