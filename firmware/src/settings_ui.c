/*
 * Settings screen, opened with START from the game list. Runs on the menu
 * thread: the menu forwards key presses here until B closes the screen.
 * UP/DOWN select, LEFT/RIGHT change a value, A runs an action. Values take
 * effect at once and are persisted when the screen closes.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>

#include <blikachu_version.h>

#include "bl618/reboot.h"
#include "emu.h"
#include "gfx.h"
#include "platform.h"
#include "power.h"
#include "settings.h"
#include "settings_ui.h"
#include "storage.h"
#include "gh_ota.h"
#include "ui.h"
#include "usb_drive.h"
#include "wifi_ui.h"

LOG_MODULE_REGISTER(settings_ui, LOG_LEVEL_INF);

enum item_id {
	ITEM_BRIGHT,
	ITEM_VOLUME,
	ITEM_SOUND,
	ITEM_FPS,
	ITEM_SLEEP,
	ITEM_WIFI,
	ITEM_VERSION,
	ITEM_UPDATE,
	ITEM_STORAGE,
	ITEM_USB,
	ITEM_DFU,
	ITEM_ISP,
	ITEM_FORMAT,
	ITEM_REBOOT,
	ITEM_COUNT,
};

static const char *const labels[ITEM_COUNT] = {
	[ITEM_BRIGHT] = "Brightness",
	[ITEM_VOLUME] = "Volume",
	[ITEM_SOUND] = "Sound",
	[ITEM_FPS] = "Show FPS",
	[ITEM_SLEEP] = "Auto sleep",
	[ITEM_WIFI] = "Wi-Fi",
	[ITEM_VERSION] = "Version",
	[ITEM_UPDATE] = "Update",
	[ITEM_STORAGE] = "ROM space",
	[ITEM_USB] = "USB drive",
	[ITEM_DFU] = "USB update",
	[ITEM_ISP] = "BootROM ISP",
	[ITEM_FORMAT] = "Format storage",
	[ITEM_REBOOT] = "Reboot",
};

static const int sleep_minutes[] = {0, 1, 3, 5, 10, 30};

enum modal {
	MODAL_NONE,
	MODAL_DFU,
	MODAL_ISP,
	MODAL_FORMAT,
	MODAL_WIFI,
	MODAL_UPDATE,
	MODAL_USB,
};

static int g_selected;
static int g_top;
static enum modal g_modal;
static bool g_show_fps;
static bool g_dirty;
/* Newest GitHub release once checked, empty otherwise. */
static char g_latest[32];
static int g_update_rc;
/* USB drive session: start error, then the import result once finished. */
static int g_usb_rc;
static struct usb_drive_result g_usb_result;
static bool g_usb_done;

static void wifi_text(char *out, size_t cap)
{
	struct net_if *iface = net_if_get_first_wifi();
	struct wifi_iface_status st = {0};
	struct net_in_addr *addr;
	char ip[NET_IPV4_ADDR_LEN];

	if (!iface || net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &st, sizeof(st)) ||
	    st.state < WIFI_STATE_COMPLETED) {
		snprintf(out, cap, "off");
		return;
	}
	addr = net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED);
	if (addr && net_addr_ntop(NET_AF_INET, addr, ip, sizeof(ip))) {
		snprintf(out, cap, "%s", ip);
	} else {
		snprintf(out, cap, "%.20s", st.ssid);
	}
}

static void value_text(int item, char *out, size_t cap)
{
	int minutes;

	switch (item) {
	case ITEM_BRIGHT:
		snprintf(out, cap, "< %d/%d >", gfx_backlight_get(), GFX_BRIGHT_MAX);
		break;
	case ITEM_VOLUME:
		snprintf(out, cap, "< %d/11 >", emu_buzzer_volume_get());
		break;
	case ITEM_SOUND:
		snprintf(out, cap, "< %s >", settings_get_int("mute", 0) ? "Off" : "On");
		break;
	case ITEM_FPS:
		snprintf(out, cap, "< %s >", g_show_fps ? "On" : "Off");
		break;
	case ITEM_SLEEP:
		minutes = power_idle_sleep_get();
		if (minutes) {
			snprintf(out, cap, "< %d min >", minutes);
		} else {
			snprintf(out, cap, "< Never >");
		}
		break;
	case ITEM_WIFI:
		wifi_text(out, cap);
		strncat(out, " >", cap - strlen(out) - 1);
		break;
	case ITEM_VERSION:
		snprintf(out, cap, "%.20s", BLIKACHU_VERSION);
		break;
	case ITEM_STORAGE:
		snprintf(out, cap, "%u/%u MB free", (unsigned)(storage_rom_free() >> 20),
			 (unsigned)(storage_rom_total() >> 20));
		break;
	default:
		snprintf(out, cap, ">");
		break;
	}
}

static void draw_row(int item)
{
	char value[32];

	value_text(item, value, sizeof(value));
	ui_row(item - g_top, labels[item], value, item == g_selected);
}

static void draw_list(void)
{
	ui_clear_rows();
	for (int i = g_top; i < MIN(ITEM_COUNT, g_top + UI_VISIBLE_LINES); i++) {
		draw_row(i);
	}
}

static void draw_modal(const char *title, const char *const *lines, size_t count,
		       const char *hint)
{
	ui_frame(title, hint);
	ui_text(lines, count);
}

static void draw_screen(void)
{
	static const char *const dfu[] = {
		"The USB DFU interface is",
		"always available while the",
		"firmware runs. On a computer:",
		"",
		"dfu-util -D firmware.bin",
	};
	static const char *const isp[] = {
		"Reset into the BootROM",
		"serial/USB ISP loader?",
		"",
		"Power-cycle to leave it.",
	};
	static const char *const format[] = {
		"Erase ALL ROMs, saves,",
		"settings and Wi-Fi networks?",
		"",
		"This cannot be undone.",
	};

	switch (g_modal) {
	case MODAL_USB: {
		static const char *const active[] = {
			"Your computer now sees a drive",
			"with the ROMs and SAVES/.",
			"",
			"Copy or delete files, then",
			"eject it on the computer to",
			"apply them. B finishes now.",
		};
		char lines[4][32];
		const char *done[] = {lines[0], lines[1], lines[2], lines[3]};

		if (g_usb_rc) {
			snprintf(lines[0], sizeof(lines[0]), "Could not start (%d).", g_usb_rc);
			draw_modal("USB drive", done, 1, "B Back");
		} else if (!g_usb_done) {
			draw_modal("USB drive", active, ARRAY_SIZE(active), "B Finish");
		} else {
			snprintf(lines[0], sizeof(lines[0]), "Imported: %d", g_usb_result.imported);
			snprintf(lines[1], sizeof(lines[1]), "Deleted:  %d", g_usb_result.deleted);
			snprintf(lines[2], sizeof(lines[2]), "Ignored:  %d", g_usb_result.skipped);
			snprintf(lines[3], sizeof(lines[3]), "Failed:   %d", g_usb_result.failed);
			draw_modal("USB drive", done, ARRAY_SIZE(done), "B Back");
		}
		return;
	}
	case MODAL_UPDATE: {
		char this[48], latest[48];
		const char *lines[] = {this, latest, "", ""};

		snprintf(this, sizeof(this), "This:   %.30s", BLIKACHU_VERSION);
		if (g_latest[0]) {
			snprintf(latest, sizeof(latest), "Latest: %.30s", g_latest);
		} else {
			snprintf(latest, sizeof(latest), "%s",
				 g_update_rc == -ENOENT ? "No release published." :
				 g_update_rc == -EBUSY  ? "Busy: try again later." :
							  "Could not reach GitHub.");
		}
		if (g_latest[0] && g_update_rc) {
			lines[3] = "Download or install failed.";
		}
		draw_modal("Update", lines, ARRAY_SIZE(lines),
			   g_latest[0] ? "A Install   B Back" : "B Back");
		return;
	}
	case MODAL_DFU:
		draw_modal("USB update", dfu, ARRAY_SIZE(dfu), "B Back");
		return;
	case MODAL_ISP:
		draw_modal("BootROM ISP", isp, ARRAY_SIZE(isp), "A Enter ISP   B Cancel");
		return;
	case MODAL_FORMAT:
		draw_modal("Format storage", format, ARRAY_SIZE(format), "START Erase   B Cancel");
		return;
	default:
		ui_frame("Settings", "A Select  </> Change  B Back");
		draw_list();
		return;
	}
}

void settings_ui_open(void)
{
	g_selected = 0;
	g_top = 0;
	g_modal = MODAL_NONE;
	g_show_fps = settings_get_int("show_fps", 0) != 0;
	g_dirty = false;
	draw_screen();
}

static void persist(void)
{
	if (!g_dirty) {
		return;
	}
	(void)settings_set_int("bright", gfx_backlight_get());
	(void)settings_set_int("vol", emu_buzzer_volume_get());
	(void)settings_set_int("show_fps", g_show_fps);
	(void)settings_set_int("sleep_min", power_idle_sleep_get());
	g_dirty = false;
}

static void change(int item, int dir)
{
	int i, mute;

	switch (item) {
	case ITEM_BRIGHT:
		(void)gfx_backlight_set(CLAMP(gfx_backlight_get() + dir, 1, GFX_BRIGHT_MAX));
		break;
	case ITEM_VOLUME:
		emu_buzzer_volume(CLAMP(emu_buzzer_volume_get() + dir, 0, 11));
		emu_buzzer_blip(880, 40);
		break;
	case ITEM_SOUND:
		mute = !settings_get_int("mute", 0);
		emu_buzzer_mute(mute);
		(void)settings_set_int("mute", mute);
		break;
	case ITEM_FPS:
		g_show_fps = !g_show_fps;
		break;
	case ITEM_SLEEP:
		for (i = 0; i < ARRAY_SIZE(sleep_minutes) - 1; i++) {
			if (sleep_minutes[i] >= power_idle_sleep_get()) {
				break;
			}
		}
		i = CLAMP(i + dir, 0, (int)ARRAY_SIZE(sleep_minutes) - 1);
		power_idle_sleep_set(sleep_minutes[i]);
		break;
	default:
		return;
	}
	g_dirty = true;
	draw_row(item);
}

static void activate(int item)
{
	switch (item) {
	case ITEM_DFU:
		g_modal = MODAL_DFU;
		break;
	case ITEM_ISP:
		g_modal = MODAL_ISP;
		break;
	case ITEM_FORMAT:
		g_modal = MODAL_FORMAT;
		break;
	case ITEM_WIFI:
		g_modal = MODAL_WIFI;
		wifi_ui_open();
		return;
	case ITEM_USB:
		g_modal = MODAL_USB;
		g_usb_done = false;
		g_usb_rc = usb_drive_start();
		break;
	case ITEM_UPDATE: {
		static const char *const checking[] = {"Checking GitHub releases..."};

		g_modal = MODAL_UPDATE;
		draw_modal("Update", checking, 1, "");
		g_latest[0] = '\0';
		g_update_rc = gh_ota_latest(g_latest, sizeof(g_latest));
		if (g_update_rc) {
			g_latest[0] = '\0';
		}
		break;
	}
	case ITEM_REBOOT:
		persist();
		storage_unmount();
		k_msleep(100);
		platform_reboot();
		return;
	case ITEM_SOUND:
	case ITEM_FPS:
		change(item, 1);
		return;
	default:
		return;
	}
	draw_screen();
}

static void usb_finish(void)
{
	static const char *const busy[] = {"Applying changes..."};

	draw_modal("USB drive", busy, 1, "");
	(void)usb_drive_finish(&g_usb_result);
	g_usb_done = true;
	draw_screen();
}

void settings_ui_redraw(void)
{
	if (g_modal == MODAL_WIFI) {
		wifi_ui_redraw();
	} else {
		draw_screen();
	}
}

void settings_ui_tick(void)
{
	if (g_modal == MODAL_USB && usb_drive_active() && usb_drive_ejected()) {
		usb_finish();
	}
}

/* Progress bar under the download message, redrawn per whole percent. */
static void update_progress(size_t done, size_t total)
{
	static int shown = -1;
	int pct = total ? (int)((uint64_t)done * 100 / total) : 0;
	int y = UI_HEADER_HEIGHT + 70;
	char text[8];

	if (pct == shown) {
		return;
	}
	shown = pct;
	gfx_fill_rect(10, y, LCD_WIDTH - 20, 10, UI_ROW);
	gfx_fill_rect(10, y, (LCD_WIDTH - 20) * pct / 100, 10, UI_ACCENT);
	snprintf(text, sizeof(text), "%3d%%", pct);
	gfx_draw_text(LCD_WIDTH / 2 - 16, y + 16, text, UI_FG, UI_BG);
}

static bool modal_key(uint16_t code)
{
	int rc;

	if (g_modal == MODAL_WIFI) {
		if (!wifi_ui_key(code)) {
			g_modal = MODAL_NONE;
			draw_screen();
		}
		return true;
	}
	if (g_modal == MODAL_USB && code == INPUT_BTN_B && usb_drive_active()) {
		usb_finish();
		return true;
	}
	if (code == INPUT_BTN_B) {
		g_modal = MODAL_NONE;
		draw_screen();
		return true;
	}
	if (g_modal == MODAL_ISP && code == INPUT_BTN_A) {
		persist();
		emu_quit();
		emu_wait();
		storage_unmount();
		k_msleep(100);
		bl618_enter_isp();
	}
	if (g_modal == MODAL_UPDATE && code == INPUT_BTN_A && g_latest[0]) {
		static const char *const busy[] = {"Downloading firmware.bin", "",
						   "Keep the handheld on."};

		persist();
		draw_modal("Update", busy, ARRAY_SIZE(busy), "");
		/* Returns only on failure; success installs and resets. */
		g_update_rc = gh_ota_install(g_latest, update_progress);
		LOG_WRN("update %s: %d", g_latest, g_update_rc);
		draw_screen();
		return true;
	}
	if (g_modal == MODAL_FORMAT && code == INPUT_BTN_START) {
		static const char *const busy[] = {"Formatting..."};

		draw_modal("Format storage", busy, 1, "");
		rc = storage_mkfs();
		LOG_INF("format: %d", rc);
		g_modal = MODAL_NONE;
		/* The settings file is gone: return to the list with defaults. */
		return false;
	}
	return true;
}

bool settings_ui_key(uint16_t code)
{
	if (g_modal != MODAL_NONE) {
		return modal_key(code);
	}
	switch (code) {
	case INPUT_KEY_UP:
	case INPUT_KEY_DOWN: {
		int prev = g_selected;

		g_selected = CLAMP(g_selected + (code == INPUT_KEY_UP ? -1 : 1), 0, ITEM_COUNT - 1);
		if (g_selected == prev) {
			return true;
		}
		emu_buzzer_blip(880, 20);
		if (g_selected < g_top || g_selected >= g_top + UI_VISIBLE_LINES) {
			g_top = ui_scroll(g_top, g_selected, ITEM_COUNT);
			draw_list();
		} else {
			draw_row(prev);
			draw_row(g_selected);
		}
		return true;
	}
	case INPUT_KEY_LEFT:
	case INPUT_KEY_RIGHT:
		change(g_selected, code == INPUT_KEY_LEFT ? -1 : 1);
		return true;
	case INPUT_BTN_A:
		emu_buzzer_blip(1320, 40);
		activate(g_selected);
		return true;
	case INPUT_BTN_B:
		persist();
		return false;
	default:
		return true;
	}
}
