/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BLIKACHU_WIFI_UI_H
#define BLIKACHU_WIFI_UI_H

#include <stdbool.h>
#include <stdint.h>

/* Draw the Wi-Fi setup screen. Call on the menu thread. */
void wifi_ui_open(void);

/* Repaint the open Wi-Fi screen. */
void wifi_ui_redraw(void);

/* Handle one key press; false once the user leaves the Wi-Fi screens. */
bool wifi_ui_key(uint16_t code);

#endif
