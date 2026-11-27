/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BLIKACHU_POWER_LATCH_H
#define BLIKACHU_POWER_LATCH_H

#include <stdbool.h>

/* The latch engages automatically during early boot, before main(). */
void power_latch_set(bool hold);

#endif
