#ifndef BLIKACHU_CASING_H
#define BLIKACHU_CASING_H

#include <stdint.h>
#include <zephyr/devicetree.h>
#include <zephyr/arch/cpu.h>
#include <bouffalolab/bl61x/bflb_soc.h>
#include <bouffalolab/bl61x/hbn_reg.h>

/* "KTTY" in the factory sector and the one-shot application handoff. */
#define CASING_HELLO_KITTY 0x5954544bu
#define CASING_HANDOFF_REG (HBN_BASE + HBN_RSV1_OFFSET)

#ifdef BLIKACHU_RECOVERY
static inline uint32_t factory_casing(void)
{
	return sys_read32(DT_REG_ADDR(DT_NODELABEL(casing_partition)));
}
#endif

#endif
