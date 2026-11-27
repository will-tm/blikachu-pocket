/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BLIKACHU_POWER_H
#define BLIKACHU_POWER_H

/* Idle auto-sleep after `minutes` without a button press in the menu on
 * battery; 0 disables it. Not persisted here. */
void power_idle_sleep_set(int minutes);
int power_idle_sleep_get(void);

/* Blank the panel and enter deep sleep; returns only if refused. */
int power_deep_sleep(void);

#endif
