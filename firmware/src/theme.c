#include <zephyr/init.h>
#include "theme.h"
#include "bl618/casing.h"

bool theme_hello_kitty;

static int theme_init(void)
{
#ifdef BLIKACHU_RECOVERY
	theme_hello_kitty = factory_casing() == CASING_HELLO_KITTY;
#elif defined(CONFIG_BOOTLOADER_MCUBOOT)
	theme_hello_kitty = sys_read32(CASING_HANDOFF_REG) == CASING_HELLO_KITTY;
#endif
	return 0;
}
SYS_INIT(theme_init, PRE_KERNEL_1, 0);
