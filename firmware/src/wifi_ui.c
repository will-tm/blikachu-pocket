/*
 * Wi-Fi setup screens under Settings: stored networks (A connects, SELECT
 * forgets), a scan list, and an on-screen keyboard for the passphrase.
 * Runs on the menu thread; the passphrase is only used to derive the PSK
 * (wifi_prov_add) and is cleared afterwards.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "emu.h"
#include "psram_buf.h"
#include "ui.h"
#include "wifi_prov.h"
#include "wifi_ui.h"

LOG_MODULE_REGISTER(wifi_ui, LOG_LEVEL_INF);

#define MAX_APS   16
#define PASS_MAX  63
#define KB_COLS   10
#define KB_ROWS   4
#define KB_PAGES  3
#define KB_CELL_W 22
#define KB_CELL_H 26
#define KB_X      ((LCD_WIDTH - KB_COLS * KB_CELL_W) / 2)
#define KB_Y      (UI_HEADER_HEIGHT + 36)

static const char keys[KB_PAGES][KB_ROWS][KB_COLS + 1] = {
	{"1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm._@"},
	{"1234567890", "QWERTYUIOP", "ASDFGHJKL-", "ZXCVBNM._@"},
	{"!\"#$%&'()*", "+,-./:;<=>", "?@[\\]^_`{|", "}~ "},
};

enum screen {
	SCREEN_SAVED,
	SCREEN_SCAN,
	SCREEN_KEYBOARD,
};

/* SRAM is full: all state lives in PSRAM. */
static BLIKACHU_BIGBUF struct {
	enum screen screen;
	int selected, top;
	/* SCREEN_SAVED rows: 0 = scan, then stored slots in order. */
	int slots[WIFI_PROV_SLOTS];
	int slot_count;
	struct wifi_prov_ap aps[MAX_APS];
	int ap_count;
	char ssid[WIFI_SSID_MAX_LEN + 1];
	char pass[PASS_MAX + 1];
	int page, row, col;
} s;

static void message(const char *title, const char *line)
{
	const char *lines[] = {line};

	ui_frame(title, "");
	ui_text(lines, 1);
}

/* ---- stored networks ---- */

static void saved_row(int i)
{
	char ssid[WIFI_SSID_MAX_LEN + 1];

	if (i == 0) {
		ui_row(i - s.top, "Scan for networks", ">", i == s.selected);
		return;
	}
	if (!wifi_prov_slot(s.slots[i - 1], ssid, sizeof(ssid))) {
		ssid[0] = '\0';
	}
	ui_row(i - s.top, ssid, "saved", i == s.selected);
}

static void saved_draw(void)
{
	s.slot_count = 0;
	for (int i = 0; i < WIFI_PROV_SLOTS; i++) {
		char ssid[WIFI_SSID_MAX_LEN + 1];

		if (wifi_prov_slot(i, ssid, sizeof(ssid))) {
			s.slots[s.slot_count++] = i;
		}
	}
	s.selected = MIN(s.selected, s.slot_count);
	s.top = ui_scroll(s.top, s.selected, s.slot_count + 1);
	ui_frame("Wi-Fi", "A Connect  SEL Forget  B Back");
	for (int i = s.top; i < MIN(s.slot_count + 1, s.top + UI_VISIBLE_LINES); i++) {
		saved_row(i);
	}
}

/* ---- scan results ---- */

static void scan_row(int i)
{
	char value[12];

	snprintf(value, sizeof(value), "%s%d", s.aps[i].secured ? "* " : "", s.aps[i].rssi);
	ui_row(i - s.top, s.aps[i].ssid, value, i == s.selected);
}

static void scan_draw(void)
{
	ui_frame("Networks", "A Choose  B Back   * = secured");
	if (!s.ap_count) {
		const char *none[] = {"No networks found."};

		ui_text(none, 1);
		return;
	}
	for (int i = s.top; i < MIN(s.ap_count, s.top + UI_VISIBLE_LINES); i++) {
		scan_row(i);
	}
}

static void scan_start(void)
{
	message("Networks", "Scanning...");
	s.ap_count = MAX(wifi_prov_scan(s.aps, MAX_APS), 0);
	s.screen = SCREEN_SCAN;
	s.selected = 0;
	s.top = 0;
	scan_draw();
}

/* ---- keyboard ---- */

static void kb_cell(int row, int col)
{
	char c = keys[s.page][row][col];
	bool sel = row == s.row && col == s.col;
	int x = KB_X + col * KB_CELL_W;
	int y = KB_Y + row * KB_CELL_H;
	uint16_t bg = sel ? UI_ACCENT : UI_ROW;
	char text[3] = {c, '\0', '\0'};

	gfx_fill_rect(x + 1, y + 1, KB_CELL_W - 2, KB_CELL_H - 2, bg);
	if (c == ' ') {
		memcpy(text, "sp", 3);
	}
	if (c) {
		gfx_draw_text(x + (KB_CELL_W - 8 * (int)strlen(text)) / 2, y + (KB_CELL_H - 8) / 2,
			      text, sel ? UI_ON_ACCENT : UI_FG, bg);
	}
}

static void kb_field(void)
{
	char line[32];
	size_t n = strlen(s.pass);
	size_t shown = MIN(n, sizeof(line) - 3);

	/* The newest characters stay visible. */
	snprintf(line, sizeof(line), "%s_", s.pass + n - shown);
	gfx_fill_rect(4, UI_HEADER_HEIGHT + 18, LCD_WIDTH - 8, 14, UI_ROW);
	gfx_draw_text(8, UI_HEADER_HEIGHT + 21, line, UI_FG, UI_ROW);
}

static void kb_draw(void)
{
	char title[48];

	snprintf(title, sizeof(title), "Password %.30s", s.ssid);
	ui_frame(title, "A Key B Del SEL Aa START OK");
	gfx_draw_text(8, UI_HEADER_HEIGHT + 6, "Passphrase (8-63):", UI_DIM, UI_BG);
	kb_field();
	for (int r = 0; r < KB_ROWS; r++) {
		for (int c = 0; c < KB_COLS; c++) {
			kb_cell(r, c);
		}
	}
}

static void kb_open(const char *ssid)
{
	snprintf(s.ssid, sizeof(s.ssid), "%s", ssid);
	memset(s.pass, 0, sizeof(s.pass));
	s.page = s.row = s.col = 0;
	s.screen = SCREEN_KEYBOARD;
	kb_draw();
}

static void kb_move(int dr, int dc)
{
	int row = s.row, col = s.col;

	/* Wrap around; skip empty cells on the last symbol row. */
	do {
		s.row = (s.row + dr + KB_ROWS) % KB_ROWS;
		s.col = (s.col + dc + KB_COLS) % KB_COLS;
	} while (!keys[s.page][s.row][s.col]);
	kb_cell(row, col);
	kb_cell(s.row, s.col);
}

static void kb_save(void)
{
	int slot;

	if (strlen(s.pass) < 8) {
		message("Wi-Fi", "Passphrase needs 8+ chars.");
		k_msleep(1500);
		kb_draw();
		return;
	}
	message("Wi-Fi", "Saving...");
	slot = wifi_prov_add(s.ssid, s.pass);
	memset(s.pass, 0, sizeof(s.pass));
	if (slot < 0) {
		LOG_WRN("store %s: %d", s.ssid, slot);
		message("Wi-Fi", slot == -ENOSPC ? "All 8 slots in use." : "Could not save.");
		k_msleep(1500);
	} else {
		wifi_prov_connect_slot(slot);
		message("Wi-Fi", "Saved. Connecting...");
		k_msleep(1500);
	}
	s.screen = SCREEN_SAVED;
	s.selected = 0;
	saved_draw();
}

static bool kb_key(uint16_t code)
{
	size_t n = strlen(s.pass);

	switch (code) {
	case INPUT_KEY_UP:
		kb_move(-1, 0);
		break;
	case INPUT_KEY_DOWN:
		kb_move(1, 0);
		break;
	case INPUT_KEY_LEFT:
		kb_move(0, -1);
		break;
	case INPUT_KEY_RIGHT:
		kb_move(0, 1);
		break;
	case INPUT_BTN_A:
		if (n < PASS_MAX) {
			s.pass[n] = keys[s.page][s.row][s.col];
			kb_field();
		}
		break;
	case INPUT_BTN_B:
		if (!n) {
			s.screen = SCREEN_SCAN;
			scan_draw();
			break;
		}
		s.pass[n - 1] = '\0';
		kb_field();
		break;
	case INPUT_BTN_SELECT:
		s.page = (s.page + 1) % KB_PAGES;
		if (!keys[s.page][s.row][s.col]) {
			s.row = s.col = 0;
		}
		kb_draw();
		break;
	case INPUT_BTN_START:
		kb_save();
		break;
	default:
		break;
	}
	return true;
}

/* ---- list navigation shared by the saved and scan screens ---- */

static void list_move(int dir, int count, void (*row)(int), void (*draw)(void))
{
	int prev = s.selected;

	s.selected = CLAMP(s.selected + dir, 0, count - 1);
	if (s.selected == prev) {
		return;
	}
	emu_buzzer_blip(880, 20);
	if (s.selected < s.top || s.selected >= s.top + UI_VISIBLE_LINES) {
		s.top = ui_scroll(s.top, s.selected, count);
		draw();
	} else {
		row(prev);
		row(s.selected);
	}
}

void wifi_ui_redraw(void)
{
	switch (s.screen) {
	case SCREEN_SCAN:
		scan_draw();
		break;
	case SCREEN_KEYBOARD:
		kb_draw();
		break;
	default:
		saved_draw();
		break;
	}
}

void wifi_ui_open(void)
{
	s.screen = SCREEN_SAVED;
	s.selected = 0;
	s.top = 0;
	saved_draw();
}

bool wifi_ui_key(uint16_t code)
{
	if (s.screen == SCREEN_KEYBOARD) {
		return kb_key(code);
	}
	if (code == INPUT_KEY_UP || code == INPUT_KEY_DOWN) {
		int dir = code == INPUT_KEY_UP ? -1 : 1;

		if (s.screen == SCREEN_SAVED) {
			list_move(dir, s.slot_count + 1, saved_row, saved_draw);
		} else if (s.ap_count) {
			list_move(dir, s.ap_count, scan_row, scan_draw);
		}
		return true;
	}
	if (s.screen == SCREEN_SCAN) {
		if (code == INPUT_BTN_B) {
			s.screen = SCREEN_SAVED;
			s.selected = 0;
			s.top = 0;
			saved_draw();
		} else if (code == INPUT_BTN_A && s.ap_count) {
			if (s.aps[s.selected].secured) {
				kb_open(s.aps[s.selected].ssid);
			} else {
				message("Wi-Fi", "Open networks unsupported.");
				k_msleep(1500);
				scan_draw();
			}
		}
		return true;
	}
	/* SCREEN_SAVED */
	switch (code) {
	case INPUT_BTN_B:
		return false;
	case INPUT_BTN_A:
		if (s.selected == 0) {
			scan_start();
		} else {
			wifi_prov_connect_slot(s.slots[s.selected - 1]);
			message("Wi-Fi", "Connecting...");
			k_msleep(1000);
			saved_draw();
		}
		return true;
	case INPUT_BTN_SELECT:
		if (s.selected > 0) {
			wifi_prov_forget(s.slots[s.selected - 1]);
			saved_draw();
		}
		return true;
	default:
		return true;
	}
}
