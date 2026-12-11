#include <limits.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/kernel.h>
#include <bootutil/mcuboot_status.h>
#include "theme.h"
#include "uf2_disk.h"
#include "external/font8x8_basic.h"
#include "rle565.h"
#include "dfu_icon.h"
#include "kitty_dfu_icon.h"

static const struct device *const lcd = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
static const struct pwm_dt_spec backlight = PWM_DT_SPEC_GET(DT_ALIAS(backlight));
static const struct gpio_dt_spec buzzer = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), buzzer_gpios);
static uint16_t pixels[LCD_WIDTH * GFX_LARGE_FONT_H];

static void rect(int x, int y, int w, int h, uint16_t color)
{
	for (int row = 0; row < h; row += GFX_LARGE_FONT_H) {
		int rows = MIN(h - row, GFX_LARGE_FONT_H);
		for (int i = 0; i < w * rows; i++) {
			pixels[i] = color;
		}
		struct display_buffer_descriptor desc = {
			.width = w, .pitch = w, .height = rows,
			.buf_size = w * rows * sizeof(uint16_t),
		};
		(void)display_write(lcd, x, y + row, &desc, pixels);
	}
}

static void text(int y, const char *s, uint16_t ink)
{
	int w = strlen(s) * GFX_LARGE_FONT_W;
	for (int row = 0; row < GFX_LARGE_FONT_H; row++) {
		for (int x = 0; x < w; x++) {
			uint8_t bits = font8x8_basic[(uint8_t)s[x / GFX_LARGE_FONT_W]][row * 8 / GFX_LARGE_FONT_H];
			unsigned bit = (x % GFX_LARGE_FONT_W) * 8 / GFX_LARGE_FONT_W;
			pixels[row * w + x] = bits & BIT(bit) ? ink : UI_BG;
		}
	}
	struct display_buffer_descriptor desc = {
		.width = w, .pitch = w, .height = GFX_LARGE_FONT_H,
		.buf_size = w * GFX_LARGE_FONT_H * sizeof(uint16_t),
	};
	(void)display_write(lcd, (LCD_WIDTH - w) / 2, y, &desc, pixels);
}

static void draw_icon(const uint16_t *words, size_t len, int width, int height)
{
	struct rle565 rle = { .next = words, .end = words + len };
	for (int row = 0; row < height; row += GFX_LARGE_FONT_H) {
		int rows = MIN(height - row, GFX_LARGE_FONT_H);
		int count = width * rows;
		if (!rle565_read(&rle, pixels, count)) {
			return;
		}
		for (int i = 0; i < count; i++) {
			if (pixels[i] == RGB565(255, 0, 255)) {
				pixels[i] = UI_BG;
			}
		}
		struct display_buffer_descriptor desc = {
			.width = width, .pitch = width, .height = rows,
			.buf_size = count * sizeof(uint16_t),
		};
		(void)display_write(lcd, (LCD_WIDTH - width) / 2, 33 + row, &desc, pixels);
	}
}

void dfu_screen_message(const char *title, const char *subtitle)
{
	if (!device_is_ready(lcd)) {
		return;
	}
	(void)gpio_pin_configure_dt(&buzzer, GPIO_OUTPUT_INACTIVE);
	(void)pwm_set_dt(&backlight, PWM_USEC(20), PWM_USEC(10));
	(void)display_blanking_off(lcd);
	rect(0, 0, LCD_PANEL_W, LCD_VIEW_Y, COLOR_BLACK);
	rect(0, LCD_VIEW_Y, LCD_WIDTH, LCD_HEIGHT, UI_BG);
	if (theme_hello_kitty) {
		draw_icon(kitty_dfu_icon_rle, ARRAY_SIZE(kitty_dfu_icon_rle), KITTY_DFU_ICON_W, KITTY_DFU_ICON_H);
	} else {
		draw_icon(dfu_icon_rle, ARRAY_SIZE(dfu_icon_rle), DFU_ICON_W, DFU_ICON_H);
	}
	text(145, title, UI_ACCENT);
	text(168, subtitle, UI_FG);
}

void dfu_screen_progress(unsigned percent)
{
	if (!device_is_ready(lcd)) {
		return;
	}
	int width = 200 * MIN(percent, 100u) / 100;
	rect(20, 192, 200, 8, COLOR_DGRAY);
	if (width) {
		rect(20, 192, width, 8, theme_hello_kitty ? RGB565(255, 160, 205) : UI_ACCENT);
	}
}

/* Called by swap_offset.c after each sector of an image swap. */
void blikachu_swap_progress(uint32_t done, uint32_t total)
{
	static unsigned shown = UINT_MAX;
	unsigned percent = (unsigned)((uint64_t)done * 100 / total);

	if (percent != shown) {
		shown = percent;
		dfu_screen_progress(percent);
	}
}

void mcuboot_status_change(mcuboot_status_type_t status)
{
	switch (status) {
	case MCUBOOT_STATUS_USB_DFU_ENTERED:
	case MCUBOOT_STATUS_NO_BOOTABLE_IMAGE_FOUND:
		dfu_screen_message("DFU MODE", "Copy firmware.uf2");
		break;
	case MCUBOOT_STATUS_UPGRADING:
		dfu_screen_message("UPDATING FIRMWARE", "Keep power connected");
		dfu_screen_progress(0);
		break;
	default:
		break;
	}
}
