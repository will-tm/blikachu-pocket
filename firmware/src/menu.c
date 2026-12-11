/*
 * Boot menu: scans /NAND: for supported ROMs, draws a paged list on the
 * ST7789V, and dispatches user input. UP/DOWN navigate, START launches
 * the highlighted ROM, SELECT triggers a re-scan, START opens the settings
 * screen (settings_ui.c), which then takes the keys. While a ROM is
 * running, all keys go to the emulator (which detects SELECT+START to
 * quit back here).
 */

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/fs/fs.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>

#include "battery.h"
#include "charger.h"
#include "menu.h"
#include "emu.h"
#include "hud.h"
#include "input.h"
#include "theme.h"
#include "storage.h"
#include "psram_buf.h"
#include "settings_ui.h"

LOG_MODULE_REGISTER(menu, LOG_LEVEL_INF);

#define ROMS_DIR  STORAGE_MOUNT_POINT
#define SAVES_DIR STORAGE_MOUNT_POINT "/.saves"

#define MAX_ROMS      64
/* ROM_NAME_MAX is exposed in menu.h so the shell can reuse it. */
#define LINE_HEIGHT   21
#define HEADER_HEIGHT 28
#define FOOTER_HEIGHT 20
#define VISIBLE_LINES ((LCD_HEIGHT - HEADER_HEIGHT - FOOTER_HEIGHT) / LINE_HEIGHT)
#define NAME_X        24
#define NAME_W        (LCD_WIDTH - NAME_X - 8)
#define NAME_Y_OFFSET ((LINE_HEIGHT - GFX_FONT_H) / 2)
#define STATUS_MS     500
#define SCROLL_MS     50
/* START presses this soon after the list is refreshed (a game just quit
 * with SELECT+START) belong to the quit chord, not to settings. */
#define START_GUARD_MS 800
#define SCROLL_STEP   2
#define SCROLL_HOLD   800

struct rom_entry {
	char name[ROM_NAME_MAX];
	size_t size;
};

static BLIKACHU_BIGBUF struct rom_entry g_roms[MAX_ROMS];
static int g_rom_count;
static int g_selected;
static int g_top;
static char g_scroll_name[ROM_NAME_MAX];
static int g_scroll_selected;
static int g_scroll_y;
static unsigned g_scroll_overflow;
static unsigned g_scroll_offset;
static int64_t g_scroll_epoch;
static int64_t g_status_time;
static int g_status_pct;
static int g_status_wifi;
static uint16_t g_status_battery_ink;
static bool g_status_charging;

static struct k_thread g_thread;
static K_MUTEX_DEFINE(g_display_lock);
/* Settings run TLS (Update) and PBKDF2 (Wi-Fi) on this thread. */
static K_THREAD_STACK_DEFINE(g_stack, 6144);

/* Menu redraws are serialized through this queue. Shutdown takes exclusive
 * ownership of the display lock.
 */
enum menu_event_type {
	EV_KEY,      /* key press: code */
	EV_REFRESH,  /* rescan ROMs and redraw */
	EV_HUD,      /* overlay shown or expired */
};
struct menu_event {
	uint8_t type;
	uint16_t code;
};
K_MSGQ_DEFINE(g_events, sizeof(struct menu_event), 16, 4);

static bool g_emu_active;
static bool g_started;
static bool g_in_settings;
static int64_t g_refreshed_at;


extern void buzzer_blip(uint32_t freq, uint32_t ms); /* implemented below */

/* ---- ROM list ---- */

static bool has_rom_ext(const char *name)
{
	return emu_content_extension_supported(name);
}

static void scan_roms(void)
{
	g_rom_count = 0;

	if (storage_mount() != 0) {
		return;
	}
	struct fs_dirent ent;
	if (fs_stat(SAVES_DIR, &ent) != 0) {
		(void)fs_mkdir(SAVES_DIR);
	}

	struct fs_dir_t dir;
	fs_dir_t_init(&dir);
	int rc = fs_opendir(&dir, ROMS_DIR);
	if (rc) {
		LOG_WRN("fs_opendir %s: %d", ROMS_DIR, rc);
		return;
	}

	for (;;) {
		struct fs_dirent ent;
		rc = fs_readdir(&dir, &ent);
		if (rc || ent.name[0] == '\0') {
			break;
		}
		if (ent.type != FS_DIR_ENTRY_FILE) {
			continue;
		}
		if (ent.name[0] == '.') {
			continue;
		}
		if (!has_rom_ext(ent.name)) {
			continue;
		}
		if (g_rom_count >= MAX_ROMS) {
			break;
		}
		char path[sizeof(ROMS_DIR) + sizeof(ent.name) + 1];
		size_t rom_size;

		snprintf(path, sizeof(path), ROMS_DIR "/%s", ent.name);
		if (storage_rom_info(path, &rom_size)) {
			continue;
		}
		(void)snprintf(g_roms[g_rom_count].name, ROM_NAME_MAX, "%.*s",
			       (int)(ROM_NAME_MAX - 1), ent.name);
		g_roms[g_rom_count].size = rom_size;
		g_rom_count++;
	}
	fs_closedir(&dir);

	if (g_selected >= g_rom_count) {
		g_selected = g_rom_count > 0 ? g_rom_count - 1 : 0;
	}
	g_top = MIN(g_top, g_selected);
}

/* ---- Drawing ---- */

/* Wi-Fi signal level: 0 = no STA link, 1..4 = dot plus 0..3 arcs. */
static int wifi_level(void)
{
	struct net_if *iface = net_if_get_first_wifi();
	struct wifi_iface_status st = {0};

	if (iface == NULL || !net_if_is_up(iface) ||
	    net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &st, sizeof(st)) != 0 ||
	    st.state < WIFI_STATE_COMPLETED || st.iface_mode != WIFI_MODE_INFRA) {
		return 0;
	}
	return st.rssi >= -60 ? 4 : st.rssi >= -70 ? 3 : st.rssi >= -80 ? 2 : 1;
}

static void draw_status(bool force)
{
	int pct = battery_cached_percent();
	bool charging = charger_input_present();
	int wifi = wifi_level();
	int64_t now = k_uptime_get();
	uint16_t battery_ink = pct < 0 ? COLOR_GRAY :
		pct < 20 ? ((now / STATUS_MS) & 1 ? COLOR_RED : UI_BAR) :
		pct < 35 ? RGB565(255, 140, 0) :
		pct <= 50 ? COLOR_YELLOW : COLOR_GREEN;

	g_status_time = now;
	if (force || wifi != g_status_wifi) {
		g_status_wifi = wifi;
		/* Wi-Fi: nested arcs and a dot; lit segments show signal strength,
		 * all gray when there is no station link.
		 */
		uint16_t on = UI_FG;
		uint16_t off = COLOR_GRAY;
		uint16_t ink = wifi >= 4 ? on : off;

		gfx_fill_rect(181, 7, 14, 2, ink);
		gfx_fill_rect(179, 9, 2, 2, ink);
		gfx_fill_rect(195, 9, 2, 2, ink);
		ink = wifi >= 3 ? on : off;
		gfx_fill_rect(183, 11, 10, 2, ink);
		gfx_fill_rect(181, 13, 2, 2, ink);
		gfx_fill_rect(193, 13, 2, 2, ink);
		gfx_fill_rect(186, 15, 4, 2, wifi >= 2 ? on : off);
		gfx_fill_rect(187, 19, 2, 2, wifi >= 1 ? on : off);
	}
	if (force || pct != g_status_pct || battery_ink != g_status_battery_ink ||
	    charging != g_status_charging) {
		g_status_pct = pct;
		g_status_battery_ink = battery_ink;
		g_status_charging = charging;
		/* The colored outline remains visible even at zero charge. */
		gfx_fill_rect(205, 7, 24, 14, battery_ink);
		gfx_fill_rect(229, 11, 2, 6, battery_ink);
		gfx_fill_rect(207, 9, 20, 10, UI_BAR);
		if (pct >= 0) {
			gfx_fill_rect(208, 10, 18 * pct / 100, 8, battery_ink);
		}
		if (charging) {
			/* Lightning bolt over the fill while input power is present. */
			static const uint8_t bolt[][2] = {
				{5, 2}, {4, 2}, {3, 2}, {2, 5}, {2, 5}, {4, 2}, {3, 2}, {2, 2}, {1, 2},
			};

			for (int i = 0; i < ARRAY_SIZE(bolt); i++) {
				gfx_fill_rect(213 + bolt[i][0], 9 + i, bolt[i][1], 1, UI_FG);
			}
		}
	}
}

static void draw_header(void)
{
	gfx_fill_rect(0, 0, LCD_WIDTH, HEADER_HEIGHT, UI_BAR);

	char counts[24];
	snprintf(counts, sizeof(counts), "%d game%s", g_rom_count, g_rom_count == 1 ? "" : "s");
	gfx_draw_title(8, 8, 160, counts, UI_DIM, UI_BAR);
	draw_status(true);
}

static void draw_footer(void)
{
	int y = LCD_HEIGHT - FOOTER_HEIGHT;
	gfx_fill_rect(0, y, LCD_WIDTH, FOOTER_HEIGHT, UI_BAR);
	gfx_draw_text(8, y + 6, "A Play", UI_ACCENT, UI_BAR);
	gfx_draw_text(64, y + 6, "START Settings", UI_DIM, UI_BAR);
	char count[8];
	snprintf(count, sizeof(count), "%u/%u", (unsigned)(uint8_t)(g_rom_count ? g_selected + 1 : 0),
		 (unsigned)(uint8_t)g_rom_count);
	gfx_draw_text(LCD_WIDTH - 8 - strlen(count) * 8, y + 6, count, UI_FG, UI_BAR);
}

static void draw_list(void)
{
	int y = HEADER_HEIGHT;
	g_scroll_overflow = 0;
	g_scroll_offset = 0;
	gfx_fill_rect(0, y, LCD_WIDTH, LCD_HEIGHT - y - FOOTER_HEIGHT, UI_BG);
	draw_footer();

	if (g_rom_count == 0) {
		gfx_draw_text_box(8, y + 24, 224, "No ROM files", 0, UI_FG, UI_BG);
		gfx_draw_text(8, y + 52, "Use Wi-Fi ROM manager", UI_DIM, UI_BG);
		return;
	}

	int last = g_top + VISIBLE_LINES;
	if (last > g_rom_count) {
		last = g_rom_count;
	}
	for (int i = g_top; i < last; i++) {
		int row_y = y + (i - g_top) * LINE_HEIGHT;
		bool sel = (i == g_selected);
		uint16_t fg = sel ? UI_ON_ACCENT : UI_FG;
		uint16_t bg = sel ? UI_ACCENT : UI_ROW;
		gfx_fill_rect(4, row_y + 1, LCD_WIDTH - 8, LINE_HEIGHT - 2, bg);
		const char *name = g_roms[i].name;
		char trim[NAME_W / GFX_FONT_W + 1];
		if (sel) {
			gfx_draw_char(8, row_y + NAME_Y_OFFSET, '>', fg, bg);
			memcpy(g_scroll_name, g_roms[i].name, sizeof(g_scroll_name));
			g_scroll_name[sizeof(g_scroll_name) - 1] = '\0';
			g_scroll_selected = i;
			g_scroll_y = row_y + NAME_Y_OFFSET;
			g_scroll_overflow = MAX(0, (int)strlen(g_scroll_name) * GFX_FONT_W - NAME_W);
			name = g_scroll_name;
		} else if (strlen(name) >= sizeof(trim)) {
			memcpy(trim, name, sizeof(trim) - 4);
			memcpy(trim + sizeof(trim) - 4, "...", 4);
			name = trim;
		}
		gfx_draw_text_box(NAME_X, row_y + NAME_Y_OFFSET, NAME_W, name, 0, fg, bg);
	}
	g_scroll_epoch = k_uptime_get();
}

static void tick_menu(void)
{
	int64_t now = k_uptime_get();
	if (now - g_status_time >= STATUS_MS) {
		draw_status(false);
	}
	if (!g_scroll_overflow || g_selected != g_scroll_selected ||
	    hud_overlaps(g_scroll_y + LCD_VIEW_Y, GFX_FONT_H)) {
		return;
	}
	unsigned travel = DIV_ROUND_UP(g_scroll_overflow, SCROLL_STEP) * SCROLL_MS;
	unsigned phase = (now - g_scroll_epoch) % (2 * (SCROLL_HOLD + travel));
	unsigned offset;
	if (phase < SCROLL_HOLD) {
		offset = 0;
	} else if (phase < SCROLL_HOLD + travel) {
		offset = MIN(g_scroll_overflow, (phase - SCROLL_HOLD) / SCROLL_MS * SCROLL_STEP);
	} else if (phase < 2 * SCROLL_HOLD + travel) {
		offset = g_scroll_overflow;
	} else {
		offset = g_scroll_overflow - MIN(g_scroll_overflow,
			(phase - 2 * SCROLL_HOLD - travel) / SCROLL_MS * SCROLL_STEP);
	}
	if (offset != g_scroll_offset) {
		g_scroll_offset = offset;
		gfx_draw_text_box(NAME_X, g_scroll_y, NAME_W, g_scroll_name, offset,
				  UI_ON_ACCENT, UI_ACCENT);
	}
}

static void redraw_all(void)
{
	gfx_clear(UI_BG);
	draw_header();
	draw_list();
}

/* ---- Navigation ---- */

static void ensure_selected_visible(void)
{
	if (g_selected < g_top) {
		g_top = g_selected;
	} else if (g_selected >= g_top + VISIBLE_LINES) {
		g_top = g_selected - VISIBLE_LINES + 1;
	}
}

/* ---- Input handler (only active when menu is the screen owner) ---- */

static void post(uint8_t type, uint16_t code)
{
	struct menu_event ev = {.type = type, .code = code};

	(void)k_msgq_put(&g_events, &ev, K_NO_WAIT);
}

static void menu_input_cb(struct input_event *evt)
{
	if (evt->type == INPUT_EV_KEY && evt->value) {
		post(EV_KEY, evt->code);
	}
}

static int menu_launch(const char *path);

/* Key press on the game list (menu thread). */
static void list_key(uint16_t code)
{
	switch (code) {
	case INPUT_KEY_UP:
	case INPUT_KEY_DOWN: {
		int next = g_selected + (code == INPUT_KEY_UP ? -1 : 1);

		if (next < 0 || next >= g_rom_count) {
			return;
		}
		g_selected = next;
		buzzer_blip(880, 20);
		ensure_selected_visible();
		draw_list();
		return;
	}
	case INPUT_BTN_A: {
		char path[ROM_NAME_MAX + 16];

		if (g_rom_count == 0) {
			return;
		}
		snprintf(path, sizeof(path), STORAGE_MOUNT_POINT "/%s", g_roms[g_selected].name);
		emu_buzzer_blip(1175, 50);
		input_set_handler(NULL); /* emu_run will install its own */
		(void)menu_launch(path);
		return;
	}
	case INPUT_BTN_SELECT:
		buzzer_blip(660, 20);
		scan_roms();
		redraw_all();
		return;
	case INPUT_BTN_START:
		if (k_uptime_get() - g_refreshed_at < START_GUARD_MS) {
			return;
		}
		buzzer_blip(1320, 40);
		g_in_settings = true;
		settings_ui_open();
		return;
	default:
		return;
	}
}

/* ---- Buzzer ---- */

/* Delegates to emu.c, which owns the buzzer and applies the persisted
 * volume + mute settings (the old local PWM path blasted 50% duty
 * regardless of `emu vol`).
 */
void buzzer_blip(uint32_t freq, uint32_t ms)
{
	emu_buzzer_blip(freq, ms);
}

/* ---- Launch ---- */

static int menu_launch(const char *path)
{
	g_emu_active = true;
	g_in_settings = false;
	int rc = emu_run(path, 0);
	if (rc == 0) {
		k_mutex_unlock(&g_display_lock);
		emu_wait();
		k_mutex_lock(&g_display_lock, K_FOREVER);
	} else {
		hud_show_text("LAUNCH FAILED");
		LOG_ERR("launch %s: %d", path, rc);
	}
	g_emu_active = false;

	/* Hand input back to us and redraw. */
	struct emu_stats stats;
	emu_get_stats(&stats);
	if (!stats.running) {
		input_set_handler(menu_input_cb);
		redraw_all();
	}
	return rc;
}

int menu_get_rom(int idx, char *out, size_t cap)
{
	scan_roms();
	if (g_rom_count == 0) {
		return -ENOENT;
	}
	if (idx < 0 || idx >= g_rom_count) {
		return -ERANGE;
	}
	strncpy(out, g_roms[idx].name, cap - 1);
	out[cap - 1] = '\0';
	return 0;
}

void menu_list(menu_print_fn cb, void *ctx)
{
	if (!cb) {
		return;
	}
	scan_roms();
	if (g_rom_count == 0) {
		cb(ctx, "(no ROMs)");
		return;
	}
	for (int i = 0; i < g_rom_count; i++) {
		char line[80];
		snprintf(line, sizeof(line), "%2d  %-40.40s  %u KB", i, g_roms[i].name,
			 (unsigned)(g_roms[i].size / 1024));
		cb(ctx, line);
	}
}

void menu_refresh(void)
{
	if (g_started) {
		post(EV_REFRESH, 0);
	}
}

void menu_display_pause(void)
{
	k_mutex_lock(&g_display_lock, K_FOREVER);
}

void menu_display_resume(void)
{
	k_mutex_unlock(&g_display_lock);
	menu_refresh();
}

void menu_hud_changed(void)
{
	if (g_started) {
		post(EV_HUD, 0);
	}
}

/* Repaint whichever screen is open. */
static void redraw_screen(void)
{
	if (g_in_settings) {
		settings_ui_redraw();
	} else {
		redraw_all();
	}
}

/* ---- Thread ---- */

static void menu_thread_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	k_mutex_lock(&g_display_lock, K_FOREVER);
	(void)gfx_init();

	scan_roms();
	redraw_all();
	input_set_handler(menu_input_cb);
	LOG_INF("menu ready: %d ROMs", g_rom_count);
	k_mutex_unlock(&g_display_lock);

	for (;;) {
		struct emu_stats stats;
		struct menu_event ev;

		emu_get_stats(&stats);
		int rc = k_msgq_get(&g_events, &ev,
				    K_MSEC(!stats.running && g_scroll_overflow ? SCROLL_MS : STATUS_MS));

		k_mutex_lock(&g_display_lock, K_FOREVER);
		emu_get_stats(&stats);
		if (stats.running) {
			k_mutex_unlock(&g_display_lock);
			continue; /* the game owns screen and input */
		}
		if (rc) {
			if (g_in_settings) {
				settings_ui_tick();
			} else {
				tick_menu();
			}
			k_mutex_unlock(&g_display_lock);
			continue;
		}
		switch (ev.type) {
		case EV_KEY:
			if (!g_in_settings) {
				list_key(ev.code);
			} else if (!settings_ui_key(ev.code)) {
				g_in_settings = false;
				scan_roms();
				redraw_all();
			}
			(void)hud_draw(); /* keep the overlay above redrawn rows */
			break;
		case EV_REFRESH:
			g_refreshed_at = k_uptime_get();
			scan_roms();
			input_set_handler(menu_input_cb);
			redraw_screen();
			(void)hud_draw();
			break;
		case EV_HUD:
			if (!hud_draw()) {
				redraw_screen();
			}
			break;
		default:
			break;
		}
		k_mutex_unlock(&g_display_lock);
	}
}

void menu_start(void)
{
	if (g_started) {
		return;
	}
	g_started = true;
	k_thread_create(&g_thread, g_stack, K_THREAD_STACK_SIZEOF(g_stack), menu_thread_fn, NULL,
			NULL, NULL, K_PRIO_PREEMPT(12), 0, K_NO_WAIT);
	k_thread_name_set(&g_thread, "menu");
}

static int cmd_menu_refresh(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	menu_refresh();
	shell_print(sh, "menu refresh requested");
	return 0;
}
SHELL_CMD_REGISTER(menu, NULL, "Refresh the game menu", cmd_menu_refresh);
