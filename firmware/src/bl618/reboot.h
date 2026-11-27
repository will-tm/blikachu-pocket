#ifndef BLIKACHU_BL618_REBOOT_H
#define BLIKACHU_BL618_REBOOT_H

#include <stdint.h>
#include <zephyr/toolchain.h>

/* Reset into BootROM ISP without altering flash contents. */
FUNC_NORETURN void bl618_enter_isp(void);

/* Reset, leaving two words in HBN_RSV0/1 for the next boot. */
FUNC_NORETURN void bl618_reset_handoff(uint32_t rsv0, uint32_t rsv1);

#endif
