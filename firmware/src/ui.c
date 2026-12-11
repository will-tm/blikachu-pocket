/* SPDX-License-Identifier: Apache-2.0 */
#include <stdio.h>
#include <string.h>
#include <zephyr/sys/util.h>

#include "ui.h"

#define TEXT_Y ((UI_LINE_HEIGHT - 8) / 2)

void ui_frame(const char *title, const char *hint)
{
	int y = LCD_HEIGHT - UI_FOOTER_HEIGHT;

	gfx_clear(UI_BG);
	gfx_fill_rect(0, 0, LCD_WIDTH, UI_HEADER_HEIGHT, UI_BAR);
	gfx_draw_title(8, 8, LCD_WIDTH - 16, title, UI_ACCENT, UI_BAR);
	gfx_fill_rect(0, y, LCD_WIDTH, UI_FOOTER_HEIGHT, UI_BAR);
	gfx_draw_text(8, y + 6, hint, UI_DIM, UI_BAR);
}

void ui_row(int line, const char *label, const char *value, bool selected)
{
	int y = UI_HEADER_HEIGHT + line * UI_LINE_HEIGHT;
	uint16_t fg = selected ? UI_ON_ACCENT : UI_FG;
	uint16_t bg = selected ? UI_ACCENT : UI_ROW;
	int vx = LCD_WIDTH - 10 - 8 * (int)strlen(value);

	char text[32];
	int fit = CLAMP((vx - 18) / 8, 1, (int)sizeof(text) - 1);

	/* Labels that would run into the value end in '~'. */
	snprintf(text, sizeof(text), "%.*s", fit, label);
	if ((int)strlen(label) > fit) {
		text[fit - 1] = '~';
	}
	gfx_fill_rect(4, y + 1, LCD_WIDTH - 8, UI_LINE_HEIGHT - 2, bg);
	gfx_draw_text(10, y + TEXT_Y, text, fg, bg);
	gfx_draw_text(vx, y + TEXT_Y, value, selected ? UI_ON_ACCENT : UI_DIM, bg);
}

void ui_clear_rows(void)
{
	gfx_fill_rect(0, UI_HEADER_HEIGHT, LCD_WIDTH,
		      LCD_HEIGHT - UI_HEADER_HEIGHT - UI_FOOTER_HEIGHT, UI_BG);
}

void ui_text(const char *const *lines, int count)
{
	ui_clear_rows();
	for (int i = 0; i < count; i++) {
		gfx_draw_text(10, UI_HEADER_HEIGHT + 16 + 14 * i, lines[i], UI_FG, UI_BG);
	}
}

int ui_scroll(int top, int selected, int count)
{
	if (selected < top) {
		top = selected;
	} else if (selected >= top + UI_VISIBLE_LINES) {
		top = selected - UI_VISIBLE_LINES + 1;
	}
	return CLAMP(top, 0, MAX(count - UI_VISIBLE_LINES, 0));
}
