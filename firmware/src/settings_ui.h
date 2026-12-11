/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BLIKACHU_SETTINGS_UI_H
#define BLIKACHU_SETTINGS_UI_H

#include <stdbool.h>
#include <stdint.h>

/* Draw the settings screen. Call on the menu thread. */
void settings_ui_open(void);

/* Handle one key press on the menu thread. Returns false once the screen
 * has closed and the caller should redraw its own. */
bool settings_ui_key(uint16_t code);

/* Repaint the open settings screen (menu thread). */
void settings_ui_redraw(void);

/* Periodic work while the screen is open (menu thread). */
void settings_ui_tick(void);

#endif
