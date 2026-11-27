/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/device.h>
#include <zephyr/shell/shell.h>
#include <zephyr/fs/fs.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/display.h>
#include <zephyr/pm/device.h>


#ifdef CONFIG_BOOTLOADER_MCUBOOT
#include <zephyr/dfu/mcuboot.h>
#endif
#include "charger.h"
#include "emu.h"
#include <libretro.h>
#include "theme.h"
#include "hud.h"
#include "input.h"
#include "menu.h"
#include "settings.h"
#include "storage.h"
#include "usbd_setup.h"

LOG_MODULE_REGISTER(blikachu, LOG_LEVEL_INF);

#include "platform.h"
#include "power.h"
#include "bl618/reboot.h"

static int cmd_reboot(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "Rebooting...");
	storage_unmount();
	/* Let the CDC TX drain so the message actually reaches the host. */
	k_msleep(100);
	platform_reboot();
	return 0;
}
SHELL_CMD_REGISTER(reboot, NULL, "Soft-reboot back into the firmware (warm reset)", cmd_reboot);

static int cmd_isp(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "Entering BootROM ISP...");
	emu_quit();
	emu_wait();
	storage_unmount();
	k_msleep(100);
	bl618_enter_isp();
}
SHELL_CMD_REGISTER(isp, NULL, "Reset into BootROM ISP", cmd_isp);

/* Power-off: blank the display, unmount storage and drop the power latch. */
#include "sleep_icon.h"
#include "kitty_sleep_icon.h"

int power_deep_sleep(void)
{
	menu_display_pause();
	emu_buzzer_blip(440, 120);
	emu_quit();
	emu_wait();
	storage_unmount();

	/* Goodnight splash for 2 s before the panel goes dark (also
	 * covers CDC TX drain and emu wind-down).
	 */
	if (gfx_init() == 0) {
		gfx_clear(UI_SLEEP_BG);
		int w = theme_hello_kitty ? KITTY_SLEEP_ICON_W : SLEEP_ICON_W;
		int h = theme_hello_kitty ? KITTY_SLEEP_ICON_H : SLEEP_ICON_H;
		const uint16_t *art = theme_hello_kitty ? kitty_sleep_icon_rle : sleep_icon_rle;
		size_t len = theme_hello_kitty ? ARRAY_SIZE(kitty_sleep_icon_rle) : ARRAY_SIZE(sleep_icon_rle);
		(void)gfx_draw_image_rle((LCD_WIDTH - w) / 2, (LCD_HEIGHT - h) / 2,
					 w, h, art, len);
	}
	k_msleep(2000);

	/* LCD off: panel display-off + backlight (GPIO28) to zero. */
	const struct device *disp = DEVICE_DT_GET_OR_NULL(DT_CHOSEN(zephyr_display));
	int rc_blank = -1;
	int rc_pm = -1;

	if (disp && device_is_ready(disp)) {
		rc_blank = display_blanking_on(disp);
		/* SLPIN: stop the panel booster/oscillator (~mA -> µA).
		 * The 3V3 rail stays up in deep sleep, so panel idle draw
		 * is part of the sleep floor.
		 */
		rc_pm = pm_device_action_run(disp, PM_DEVICE_ACTION_SUSPEND);
	}
	gfx_backlight_off();
	LOG_INF("sleep: blank=%d pm=%d", rc_blank, rc_pm);
	k_msleep(150); /* drain the log over CDC before the link dies */

	/* Enter the platform's deepest state; only returns on refusal
	 * (e.g. externally powered) — re-light and carry on.
	 */
	int rc = platform_deep_sleep();

	(void)storage_mount();
	(void)gfx_backlight_set(gfx_backlight_get());
	if (disp && device_is_ready(disp)) {
		(void)pm_device_action_run(disp, PM_DEVICE_ACTION_RESUME);
		(void)display_blanking_off(disp);
	}
	menu_display_resume();
	return rc;
}

static int cmd_sleep(const struct shell *sh, size_t argc, char **argv)
{
	/* `sleep dry`: run the LCD-off sequence but stay awake — lets the
	 * screen state be inspected with the console alive (debug).
	 */
	if (argc > 1 && strcmp(argv[1], "dry") == 0) {
		const struct device *disp = DEVICE_DT_GET_OR_NULL(DT_CHOSEN(zephyr_display));
		int rc_blank = -1;
		int rc_pm = -1;

		if (disp && device_is_ready(disp)) {
			rc_blank = display_blanking_on(disp);
			rc_pm = pm_device_action_run(disp, PM_DEVICE_ACTION_SUSPEND);
		}
		gfx_backlight_off();
		shell_print(sh, "dry sleep: blank=%d pm=%d — restoring in 8 s", rc_blank, rc_pm);
		k_sleep(K_SECONDS(8));
		(void)gfx_backlight_set(gfx_backlight_get());
		if (disp && device_is_ready(disp)) {
			(void)pm_device_action_run(disp, PM_DEVICE_ACTION_RESUME);
			(void)display_blanking_off(disp);
		}
		shell_print(sh, "restored");
		return 0;
	}

	shell_print(sh, "Powering off: press START to power back on...");
	int rc = power_deep_sleep();

	shell_error(sh, "sleep failed: %d", rc);
	return rc;
}
SHELL_CMD_REGISTER(sleep, NULL, "Power off (no RAM retention), power on with START",
		   cmd_sleep);

/* ---- Global button hotkeys ----
 *
 * Observes raw input events independently of whoever owns the input
 * handler (menu or emulator); synthetic `emu btn` presses do NOT pass
 * through here (they poke the joypad word directly).
 *
 *  - START held >1.5 s      → deep sleep
 *  - SELECT + UP / DOWN     → volume up / down (0..11)
 *  - SELECT + LEFT / RIGHT  → backlight dimmer / brighter (1..10)
 *
 * Volume/brightness are persisted through the settings store, debounced
 * so button-mashing doesn't hammer the flash.
 */
#define LONGPRESS_MS 1500
#define LONGPRESS_TIMEOUT K_MSEC(LONGPRESS_MS)
static bool g_start_deferred;
static int64_t g_start_pressed_at;

static void sleep_longpress_work_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	/* Power-on grace: on v2 the power button doubles as a key and
	 * must be held until the latch engages — don't let that same
	 * press read as "START held, sleep" (which on BL618 releases
	 * the latch = instant power-off after boot).
	 */
	if (k_uptime_get() < 5000) {
		LOG_INF("START held during boot — ignoring (power-on press)");
		return;
	}
	LOG_INF("START held — entering deep sleep");
	(void)power_deep_sleep();
}
static K_WORK_DELAYABLE_DEFINE(g_sleep_longpress, sleep_longpress_work_fn);

/* Idle auto-sleep: `sleep_min` minutes (default 5, 0 = off) without a
 * button press while the MENU is showing AND running on battery. Rearmed
 * by every physical input event (the hotkey filter sees them all); a
 * running game or external power (charger PG) postpones sleep.
 */
static void idle_sleep_work_fn(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(g_idle_sleep, idle_sleep_work_fn);
static atomic_t g_idle_sleep_min = ATOMIC_INIT(5);

static void idle_sleep_rearm(void)
{
	int minutes = atomic_get(&g_idle_sleep_min);

	if (minutes > 0) {
		k_work_reschedule(&g_idle_sleep, K_MINUTES(minutes));
	} else {
		(void)k_work_cancel_delayable(&g_idle_sleep);
	}
}

void power_idle_sleep_set(int minutes)
{
	atomic_set(&g_idle_sleep_min, MAX(minutes, 0));
	idle_sleep_rearm();
}

int power_idle_sleep_get(void)
{
	return atomic_get(&g_idle_sleep_min);
}

static void idle_sleep_work_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	struct emu_stats s;

	emu_get_stats(&s);
	if (s.running || charger_input_present()) {
		idle_sleep_rearm();
		return;
	}
	LOG_INF("menu idle — entering deep sleep");
	(void)power_deep_sleep();
}

static void hotkey_persist_work_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	(void)settings_set_int("vol", emu_buzzer_volume_get());
	(void)settings_set_int("bright", gfx_backlight_get());
}
static K_WORK_DELAYABLE_DEFINE(g_hotkey_persist, hotkey_persist_work_fn);

/* SELECT chord state. SELECT's press is DEFERRED: swallowed on press,
 * and its meaning decided by what follows:
 *  - a direction  → hotkey chord; the handler never sees SELECT at all
 *  - release      → it was a tap; inject a clean synthetic tap
 *  - START/A/B    → combo (e.g. SELECT+START quit); flush the pending
 *                   SELECT press first, then let the other key through
 */
static bool g_select_held;     /* physical state */
static bool g_select_pending;  /* press not yet delivered to handler */
static bool g_select_was_chord;

static void select_flush(void)
{
	if (g_select_pending) {
		input_inject(INPUT_BTN_SELECT, true);
		g_select_pending = false;
		g_select_was_chord = false;
	}
}

static bool hotkey_level_adjust(uint16_t code)
{
	switch (code) {
	case INPUT_KEY_UP:
		emu_buzzer_volume(emu_buzzer_volume_get() + 1);
		hud_show_level("VOL", emu_buzzer_volume_get(), 11);
		emu_buzzer_blip(880, 40); /* audible at the NEW volume */
		break;
	case INPUT_KEY_DOWN:
		emu_buzzer_volume(emu_buzzer_volume_get() - 1);
		hud_show_level("VOL", emu_buzzer_volume_get(), 11);
		emu_buzzer_blip(880, 40);
		break;
	case INPUT_KEY_RIGHT:
		(void)gfx_backlight_set(gfx_backlight_get() + 1);
		hud_show_level("LCD", gfx_backlight_get(), GFX_BRIGHT_MAX);
		emu_buzzer_blip(1320, 20);
		break;
	case INPUT_KEY_LEFT:
		(void)gfx_backlight_set(gfx_backlight_get() - 1);
		hud_show_level("LCD", gfx_backlight_get(), GFX_BRIGHT_MAX);
		emu_buzzer_blip(1320, 20);
		break;
	default:
		return false;
	}
	k_work_reschedule(&g_hotkey_persist, K_MSEC(1500));
	return true;
}

/* Panic chord: A+B+START+SELECT all held 2 s → clean reboot. The input
 * path runs independently of the shell, so this recovers a wedged
 * console without the power button (GBA-style soft reset; games with
 * their own A+B+START+SELECT reset fire on press — only a deliberate
 * hold reboots the device).
 */
static void panic_reboot_work_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	LOG_INF("panic chord held — rebooting");
	storage_unmount();
	platform_reboot();
}
static K_WORK_DELAYABLE_DEFINE(g_panic_reboot, panic_reboot_work_fn);
static uint8_t g_panic_mask;

static void panic_chord_track(uint16_t code, bool pressed)
{
	uint8_t bit;

	switch (code) {
	case INPUT_BTN_A:
		bit = BIT(0);
		break;
	case INPUT_BTN_B:
		bit = BIT(1);
		break;
	case INPUT_BTN_START:
		bit = BIT(2);
		break;
	case INPUT_BTN_SELECT:
		bit = BIT(3);
		break;
	default:
		return;
	}
	g_panic_mask = pressed ? (g_panic_mask | bit) : (g_panic_mask & ~bit);
	if (g_panic_mask == 0x0f) {
		k_work_reschedule(&g_panic_reboot, K_SECONDS(2));
	} else {
		(void)k_work_cancel_delayable(&g_panic_reboot);
	}
}

static bool system_hotkeys_filter(struct input_event *evt)
{
	if (evt->type != INPUT_EV_KEY) {
		return false;
	}

	/* Any physical button counts as activity for idle auto-sleep. */
	idle_sleep_rearm();

	panic_chord_track(evt->code, evt->value);

	/* SNES modifier buttons consume both edges, even if SELECT is released
	 * before the other key. The existing quit and volume chords stay active. */
	static uint16_t snes_chords;
	unsigned snes_id = 16;
	switch (evt->code) {
	case INPUT_BTN_A: snes_id = RETRO_DEVICE_ID_JOYPAD_A; break;
	case INPUT_BTN_B: snes_id = RETRO_DEVICE_ID_JOYPAD_X; break;
	case INPUT_KEY_LEFT: snes_id = RETRO_DEVICE_ID_JOYPAD_L; break;
	case INPUT_KEY_RIGHT: snes_id = RETRO_DEVICE_ID_JOYPAD_R; break;
	default: break;
	}
	if (snes_id < 16) {
		if (!evt->value && (snes_chords & BIT(snes_id))) {
			snes_chords &= ~BIT(snes_id);
			emu_retro_button(snes_id, false);
			return true;
		}
		if (evt->value && g_select_held && emu_current_system() == EMU_SYSTEM_SNES) {
			g_select_was_chord = true;
			g_select_pending = false;
			snes_chords |= BIT(snes_id);
			emu_retro_button(snes_id, true);
			return true;
		}
	}

	switch (evt->code) {
	case INPUT_BTN_START:
		if (evt->value) {
			struct emu_stats st;

			emu_get_stats(&st);
			g_start_deferred = !st.running;
			g_start_pressed_at = k_uptime_get();
			k_work_reschedule(&g_sleep_longpress, LONGPRESS_TIMEOUT);
			select_flush(); /* keep SELECT+START quit combo alive */
			return g_start_deferred;
		} else {
			(void)k_work_cancel_delayable(&g_sleep_longpress);
			/* Menu START is a tap, not the start of a shutdown hold. */
			if (g_start_deferred) {
				g_start_deferred = false;
				if (k_uptime_get() - g_start_pressed_at < LONGPRESS_MS) {
					input_inject(INPUT_BTN_START, true);
					input_inject(INPUT_BTN_START, false);
				}
				return true;
			}
		}
		return false;

	case INPUT_BTN_SELECT:
		if (evt->value) {
			g_select_held = true;
			g_select_pending = true;
			g_select_was_chord = false;
			return true; /* defer */
		}
		g_select_held = false;
		if (g_select_pending && !g_select_was_chord) {
			/* Plain tap: deliver it now, cleanly. */
			g_select_pending = false;
			input_inject(INPUT_BTN_SELECT, true);
			input_inject(INPUT_BTN_SELECT, false);
			return true;
		}
		if (g_select_was_chord) {
			/* Chord consumed the press — swallow the release. */
			g_select_pending = false;
			g_select_was_chord = false;
			return true;
		}
		return false; /* press was flushed earlier — forward release */

	case INPUT_KEY_UP:
	case INPUT_KEY_DOWN:
	case INPUT_KEY_LEFT:
	case INPUT_KEY_RIGHT:
		if (g_select_held && evt->value) {
			g_select_was_chord = true;
			g_select_pending = false;
			(void)hotkey_level_adjust(evt->code);
			return true;
		}
		return false;

	case INPUT_BTN_A:
	case INPUT_BTN_B:
		/* SELECT+B = save state, SELECT+A = restore state
		 * (in-game only; the game never sees the chord).
		 */
		if (g_select_held && evt->value) {
			struct emu_stats st;

			emu_get_stats(&st);
			if (st.running) {
				g_select_was_chord = true;
				g_select_pending = false;
				bool save = (evt->code == INPUT_BTN_B);
				int rc = save ? emu_state_save(NULL) : emu_state_restore(NULL);

				hud_show_text(rc     ? "STATE ERROR"
					      : save ? "SAVING..."
						     : "LOADING...");
				return true;
			}
		}
		if (evt->value) {
			select_flush();
		}
		return false;

	default:
		if (evt->value) {
			select_flush();
		}
		return false;
	}
}



int main(void)
{
	const struct device *console = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
	uint32_t dtr = 0;

	platform_init();
	input_set_filter(system_hotkeys_filter);
	idle_sleep_rearm();

	uint32_t reset_cause = 0;
	hwinfo_get_reset_cause(&reset_cause);
	LOG_INF("reset cause: 0x%02x%s%s%s%s%s", reset_cause,
		(reset_cause & RESET_POR) ? " POR" : "",
		(reset_cause & RESET_PIN) ? " PIN" : "",
		(reset_cause & RESET_BROWNOUT) ? " BROWNOUT" : "",
		(reset_cause & RESET_WATCHDOG) ? " WDT" : "",
		(reset_cause & RESET_DEBUG) ? " DBG" : "");

	/* The first mount after a tool/OTA reset fails intermittently
	 * (rc gets logged; root cause still open) — retry with backoff
	 * instead of silently booting without storage.
	 */
#ifdef CONFIG_BOOTLOADER_MCUBOOT
	bool mounted = false;
#endif
	for (int attempt = 1; attempt <= 4; attempt++) {
		int mrc = storage_mount();

		if (mrc == 0) {
#ifdef CONFIG_BOOTLOADER_MCUBOOT
			mounted = true;
#endif
			break;
		}
		LOG_WRN("boot mount attempt %d failed: %d", attempt, mrc);
		k_msleep(300 * attempt);
	}
	emu_buzzer_volume(settings_get_int("vol", emu_buzzer_volume_get()));
	emu_buzzer_mute(settings_get_int("mute", 0) != 0);
	power_idle_sleep_set(settings_get_int("sleep_min", 5));

	if (usbd_setup()) {
		LOG_ERR("USB setup failed");
		return 0;
	}

	/* Light the panel at the persisted brightness, then hand over to
	 * the menu.
	 */
	int display_rc = gfx_init();
	(void)display_rc;
	(void)gfx_backlight_set(settings_get_int("bright", GFX_BRIGHT_DEFAULT));
	menu_start();
#ifdef CONFIG_BOOTLOADER_MCUBOOT
	if (mounted && !display_rc && !boot_is_img_confirmed()) {
		int rc = boot_write_img_confirmed();
		if (rc) {
			LOG_ERR("MCUboot confirmation failed: %d", rc);
		}
	}
#endif

	while (!dtr) {
		uart_line_ctrl_get(console, UART_LINE_CTRL_DTR, &dtr);
		k_sleep(K_MSEC(100));
	}

	return 0;
}
