/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BLIKACHU_UI_H
#define BLIKACHU_UI_H

#include <stdbool.h>

#include "theme.h"

/* Shared look of the menu screens: header bar with a title, rows of
 * label + value, footer bar with key hints. */
#define UI_LINE_HEIGHT   21
#define UI_HEADER_HEIGHT 28
#define UI_FOOTER_HEIGHT 20
#define UI_VISIBLE_LINES ((LCD_HEIGHT - UI_HEADER_HEIGHT - UI_FOOTER_HEIGHT) / UI_LINE_HEIGHT)

/* Clear the screen and draw the header and footer. */
void ui_frame(const char *title, const char *hint);

/* Draw row `line` (0 = first visible) with a right-aligned value. */
void ui_row(int line, const char *label, const char *value, bool selected);

/* Clear the rows area. */
void ui_clear_rows(void);

/* Lines of plain text under the header. */
void ui_text(const char *const *lines, int count);

/* Scroll `top` so `selected` is visible among `count` rows. */
int ui_scroll(int top, int selected, int count);

#endif
