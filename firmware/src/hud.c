/*
 * Transient level overlay (volume / brightness). The image is rendered
 * into a static RGB565 buffer; presentation depends on who owns the
 * screen:
 *  - menu: drawn once directly, wiped by menu_refresh() on expiry.
 *  - emulator: the render thread composites the buffer over each
 *    display block (hud_overlay), so the HUD rides on top of the game
 *    until it expires and simply stops being composited.
 */

#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>

#include "emu.h"
#include "theme.h"
#include "hud.h"
#include "menu.h"
#include "psram_buf.h"

#define HUD_W 180
#define HUD_H 24
#define HUD_X ((LCD_WIDTH - HUD_W) / 2)
/* Sits near the bottom of the visible viewport. */
#define HUD_VIEW_Y  (LCD_HEIGHT - HUD_H - 8)
#define HUD_PANEL_Y (HUD_VIEW_Y + LCD_VIEW_Y)

#define HUD_BG     UI_HUD_BG
#define HUD_BORDER UI_ACCENT
#define HUD_TEXT   UI_FG
#define HUD_FILL   UI_ACCENT

#define HUD_SHOW_MS 1500

static BLIKACHU_BIGBUF uint16_t g_hud_buf[HUD_H][HUD_W];
static atomic_t g_hud_active;

/* Frame-rate readout in the top-left corner of the panel. */
#define FPS_W       92
#define FPS_H       12
#define FPS_X       4
#define FPS_PANEL_Y (LCD_VIEW_Y + 4)

static BLIKACHU_BIGBUF uint16_t g_fps_buf[FPS_H][FPS_W];
static atomic_t g_fps_active;

/* Outside a game only the menu thread draws: it shows the box and, when it
 * expires, repaints whatever screen is open. */
static void hud_expire_work_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	atomic_set(&g_hud_active, 0);
	menu_hud_changed();
}
static K_WORK_DELAYABLE_DEFINE(g_hud_expire, hud_expire_work_fn);

static void hud_putc(int x, int y, char c)
{
	gfx_draw_char_buf(&g_hud_buf[0][0], HUD_W, HUD_H, x, y, c, HUD_TEXT);
}

static void hud_paint_box(const char *text, int text_y)
{
	/* Background + 1px border. */
	for (int y = 0; y < HUD_H; y++) {
		for (int x = 0; x < HUD_W; x++) {
			bool edge = (y == 0 || y == HUD_H - 1 || x == 0 || x == HUD_W - 1);

			g_hud_buf[y][x] = edge ? HUD_BORDER : HUD_BG;
		}
	}

	int tx = 6;

	for (const char *p = text; *p && tx + 8 < HUD_W; p++, tx += 8) {
		hud_putc(tx, text_y, *p);
	}
}

static void hud_present(void)
{
	atomic_set(&g_hud_active, 1);
	k_work_reschedule(&g_hud_expire, K_MSEC(HUD_SHOW_MS));
	menu_hud_changed();
}

bool hud_draw(void)
{
	if (!atomic_get(&g_hud_active)) {
		return false;
	}
	gfx_draw_image(HUD_X, HUD_VIEW_Y, HUD_W, HUD_H, &g_hud_buf[0][0]);
	return true;
}

void hud_show_text(const char *text)
{
	hud_paint_box(text, (HUD_H - 8) / 2);
	hud_present();
}

void hud_show_level(const char *label, int val, int max)
{
	char text[24];

	snprintf(text, sizeof(text), "%s %d/%d", label, val, max);

	hud_paint_box(text, 3);

	/* Progress bar under the text: 4..HUD_W-4, rows 14..19. */
	int bar_x0 = 6, bar_x1 = HUD_W - 6;
	int fill = bar_x0;

	if (max > 0) {
		fill = bar_x0 + (bar_x1 - bar_x0) * val / max;
	}
	for (int y = 14; y < 20; y++) {
		for (int x = bar_x0; x < bar_x1; x++) {
			g_hud_buf[y][x] = (x < fill) ? HUD_FILL : COLOR_GRAY;
		}
	}

	hud_present();
}

void hud_set_fps(int emu_fps, int lcd_fps)
{
	char text[12];

	if (emu_fps < 0) {
		atomic_set(&g_fps_active, 0);
		return;
	}
	snprintf(text, sizeof(text), "EMU%2d LCD%2d", CLAMP(emu_fps, 0, 99), CLAMP(lcd_fps, 0, 99));
	for (int y = 0; y < FPS_H; y++) {
		for (int x = 0; x < FPS_W; x++) {
			g_fps_buf[y][x] = HUD_BG;
		}
	}
	for (int i = 0; text[i]; i++) {
		gfx_draw_char_buf(&g_fps_buf[0][0], FPS_W, FPS_H, 2 + 8 * i, 2, text[i], HUD_TEXT);
	}
	atomic_set(&g_fps_active, 1);
}

static bool fps_overlaps(int panel_y, int rows)
{
	return atomic_get(&g_fps_active) && panel_y < FPS_PANEL_Y + FPS_H &&
	       panel_y + rows > FPS_PANEL_Y;
}

bool hud_overlaps(int panel_y, int rows)
{
	return fps_overlaps(panel_y, rows) ||
	       (atomic_get(&g_hud_active) && panel_y < HUD_PANEL_Y + HUD_H &&
		panel_y + rows > HUD_PANEL_Y);
}

/* HUD buffers hold big-endian panel pixels. */
static void hud_copy(uint16_t *dst, const uint16_t *src, int n, bool little_endian)
{
	if (!little_endian) {
		memcpy(dst, src, n * sizeof(uint16_t));
		return;
	}
	for (int i = 0; i < n; i++) {
		dst[i] = __builtin_bswap16(src[i]);
	}
}

bool hud_overlay(int panel_y, int rows, uint16_t *buf, int stride, bool little_endian)
{
	bool drawn = false;

	if (fps_overlaps(panel_y, rows)) {
		int y0 = MAX(panel_y, FPS_PANEL_Y);
		int y1 = MIN(panel_y + rows, FPS_PANEL_Y + FPS_H);

		for (int y = y0; y < y1; y++) {
			hud_copy(buf + (y - panel_y) * stride + FPS_X, g_fps_buf[y - FPS_PANEL_Y],
				 FPS_W, little_endian);
		}
		drawn = true;
	}
	if (!atomic_get(&g_hud_active)) {
		return drawn;
	}

	int y0 = MAX(panel_y, HUD_PANEL_Y);
	int y1 = MIN(panel_y + rows, HUD_PANEL_Y + HUD_H);

	if (y0 >= y1) {
		return drawn;
	}
	for (int y = y0; y < y1; y++) {
		hud_copy(buf + (y - panel_y) * stride + HUD_X, g_hud_buf[y - HUD_PANEL_Y],
			 HUD_W, little_endian);
	}
	return true;
}
