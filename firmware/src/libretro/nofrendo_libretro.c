/*
 * libretro API over Retro-Go's nofrendo NES core, so it runs through the same
 * session, video, audio and input paths as the libretro cores. The ROM is used
 * in place (read-only XIP); frames are converted from nofrendo's 8-bit buffer
 * through an RGB565 palette, cropped by the NTSC overscan lines. Save states
 * use nofrendo's SNSS format through a memory stream.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <libretro.h>
#include <stdlib.h>
#include <string.h>

#include <nofrendo.h>
#include <nes/state.h>


#define SAMPLE_RATE 22050
#define OVERSCAN    8
#define OUT_W       NES_SCREEN_WIDTH
#define OUT_H       (NES_SCREEN_HEIGHT - 2 * OVERSCAN)

static retro_environment_t environ_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t input_poll_cb;
static retro_input_state_t input_state_cb;

static nes_t *nes;
static uint8_t *vidbuf;

static uint16_t *palette;
static uint16_t frame[OUT_W * OUT_H];
static int16_t stereo[2 * SAMPLE_RATE / 50 + 2];

void retro_set_environment(retro_environment_t cb) { environ_cb = cb; }
void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb) { (void)cb; }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }
void retro_set_controller_port_device(unsigned port, unsigned device)
{
	(void)port;
	(void)device;
}

unsigned retro_api_version(void) { return RETRO_API_VERSION; }

void retro_get_system_info(struct retro_system_info *info)
{
	memset(info, 0, sizeof(*info));
	info->library_name = "nofrendo";
	info->library_version = "retro-go";
	info->valid_extensions = "nes";
	info->need_fullpath = false;
}

void retro_get_system_av_info(struct retro_system_av_info *info)
{
	bool pal = nes && nes->system == SYS_NES_PAL;

	memset(info, 0, sizeof(*info));
	info->geometry.base_width = OUT_W;
	info->geometry.base_height = OUT_H;
	info->geometry.max_width = OUT_W;
	info->geometry.max_height = OUT_H;
	info->geometry.aspect_ratio = 4.0f / 3.0f;
	info->timing.fps = pal ? 50.0070 : 60.0988;
	info->timing.sample_rate = SAMPLE_RATE;
}

void retro_init(void)
{
	enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_RGB565;

	environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt);
}

void retro_deinit(void)
{
}

/* nofrendo calls this at the end of a drawn frame. */
static void blit(uint8_t *bmp)
{
	struct retro_framebuffer fb = {
		.width = OUT_W,
		.height = OUT_H,
		.access_flags = RETRO_MEMORY_ACCESS_WRITE,
	};
	uint16_t *out = frame;
	size_t stride = OUT_W;

	if (!bmp) {
		return;
	}
	if (environ_cb(RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER, &fb) && fb.data &&
	    fb.format == RETRO_PIXEL_FORMAT_RGB565) {
		out = fb.data;
		stride = fb.pitch / sizeof(uint16_t);
	}
	for (unsigned y = 0; y < OUT_H; y++) {
		const uint8_t *src = NES_SCREEN_GETPTR(bmp, 0, y + OVERSCAN);
		uint16_t *dst = out + y * stride;

		for (unsigned x = 0; x < OUT_W; x++) {
			dst[x] = palette[src[x]];
		}
	}
	video_cb(out, OUT_W, OUT_H, stride * sizeof(uint16_t));
}

bool retro_load_game(const struct retro_game_info *game)
{
	if (!game || !game->data) {
		return false;
	}
	nes = nes_init(SYS_DETECT, SAMPLE_RATE, false, NULL);
	if (!nes) {
		return false;
	}
	/* The ROM stays in place; nofrendo only reads it. */
	if (nes_insertcart(rom_loadmem((uint8_t *)game->data, game->size)) < 0) {
		nes_shutdown();
		nes = NULL;
		return false;
	}
	palette = nofrendo_buildpalette(NES_PALETTE_NOFRENDO, 16);
	vidbuf = malloc(NES_SCREEN_PITCH * NES_SCREEN_HEIGHT);
	if (!palette || !vidbuf) {
		retro_unload_game();
		return false;
	}
	nes->blit_func = blit;
	nes_setvidbuf(vidbuf);
	return true;
}

bool retro_load_game_special(unsigned type, const struct retro_game_info *info, size_t num)
{
	(void)type;
	(void)info;
	(void)num;
	return false;
}

void retro_unload_game(void)
{
	if (nes) {
		nes_shutdown();
		nes = NULL;
	}
	free(vidbuf);
	vidbuf = NULL;
	free(palette);
	palette = NULL;
}

void retro_reset(void)
{
	if (nes) {
		nes_reset(false);
	}
}

void retro_run(void)
{
	static const struct {
		unsigned id;
		int pad;
	} map[] = {
		{RETRO_DEVICE_ID_JOYPAD_A, NES_PAD_A},
		{RETRO_DEVICE_ID_JOYPAD_B, NES_PAD_B},
		{RETRO_DEVICE_ID_JOYPAD_SELECT, NES_PAD_SELECT},
		{RETRO_DEVICE_ID_JOYPAD_START, NES_PAD_START},
		{RETRO_DEVICE_ID_JOYPAD_UP, NES_PAD_UP},
		{RETRO_DEVICE_ID_JOYPAD_DOWN, NES_PAD_DOWN},
		{RETRO_DEVICE_ID_JOYPAD_LEFT, NES_PAD_LEFT},
		{RETRO_DEVICE_ID_JOYPAD_RIGHT, NES_PAD_RIGHT},
	};
	bool draw = true;
	int mask, pad = 0;

	input_poll_cb();
	mask = input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK);
	for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
		if (mask & (1 << map[i].id)) {
			pad |= map[i].pad;
		}
	}
	input_update(0, pad);

	if (environ_cb(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &mask)) {
		draw = (mask & 1) != 0;
	}
	nes_setvidbuf(vidbuf);
	nes_emulate(draw);

	int n = nes->apu->samples_per_frame;

	if (n > (int)(sizeof(stereo) / sizeof(stereo[0]) / 2)) {
		n = sizeof(stereo) / sizeof(stereo[0]) / 2;
	}
	/* nofrendo mixes near full scale; the frontend's gain is set for
	 * cores that peak around a quarter of that. */
	for (int i = 0; i < n; i++) {
		stereo[2 * i] = stereo[2 * i + 1] = nes->apu->buffer[i] / 4;
	}
	audio_batch_cb(stereo, n);
}

/* SNSS blocks: CPU/RAM/PPU/sound/mapper state fit in 16 KiB; cartridge
 * CHR and PRG RAM are added whole. */
size_t retro_serialize_size(void)
{
	if (!nes) {
		return 0;
	}
	return 0x4000 + 0x2000 * (nes->cart->chr_ram_banks + nes->cart->prg_ram_banks);
}

bool retro_serialize(void *data, size_t size)
{
	FILE *file;

	if (!nes) {
		return false;
	}
	memset(data, 0, size);
	file = fmemopen(data, size, "wb");
	return file && state_save_file(file) == 0;
}

bool retro_unserialize(const void *data, size_t size)
{
	FILE *file = nes ? fmemopen((void *)data, size, "rb") : NULL;

	return file && state_load_file(file) == 0;
}
void retro_cheat_reset(void)
{
}
void retro_cheat_set(unsigned index, bool enabled, const char *code)
{
	(void)index;
	(void)enabled;
	(void)code;
}

unsigned retro_get_region(void)
{
	return nes && nes->system == SYS_NES_PAL ? RETRO_REGION_PAL : RETRO_REGION_NTSC;
}

void *retro_get_memory_data(unsigned id)
{
	if (id == RETRO_MEMORY_SAVE_RAM && nes && nes->cart->battery) {
		return nes->cart->prg_ram;
	}
	return NULL;
}

size_t retro_get_memory_size(unsigned id)
{
	if (id == RETRO_MEMORY_SAVE_RAM && nes && nes->cart->battery) {
		return nes->cart->prg_ram_banks * ROM_PRG_BANK_SIZE;
	}
	return 0;
}
