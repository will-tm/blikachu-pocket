/* SPDX-License-Identifier: Apache-2.0 */
#include "libretro/video.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static uint16_t frame_pixels[LR_SOURCE_W * LR_SOURCE_H];
static uint16_t previous_pixels[LR_SOURCE_W * LR_SOURCE_H];
static struct lr_frame frame = { .pixels = frame_pixels,
				  .capacity = LR_SOURCE_W * LR_SOURCE_H };
static struct lr_frame previous;
static uint16_t output[LR_VIEW_W * LR_VIEW_H];
static uint16_t highres[512 * 478];

int main(void)
{
	/* Two source rows with odd-byte pitch and padding. */
	uint8_t source[10] = {0};
	const uint16_t colors[] = {0xf800, 0x07e0, 0x001f, 0xffff};
	memcpy(source, colors, 4);
	memcpy(source + 5, colors + 2, 4);
	assert(lr_video_store(&frame, source, 2, 2, 5, RETRO_PIXEL_FORMAT_RGB565, 1.0f) == 0);
	assert(frame.view_x == 12 && frame.view_y == 0 && frame.view_w == 216);
	lr_video_strip(&frame, 0, 108, output, false);
	lr_video_strip(&frame, 108, 108, output + 108 * LR_VIEW_W, false);
	assert(output[0] == 0 && output[12] == 0x00f8 && output[120] == 0xe007);
	assert(output[108 * LR_VIEW_W + 12] == 0x1f00);
	assert(output[108 * LR_VIEW_W + 120] == 0xffff);
	assert(output[LR_VIEW_W - 1] == 0);
	previous = frame;
	previous.pixels = previous_pixels;
	memcpy(previous_pixels, frame_pixels, sizeof(frame_pixels));
	assert(lr_video_strip_equal(&frame, &previous, 0, 108));
	frame.pixels[2] ^= 1;
	assert(lr_video_strip_equal(&frame, &previous, 0, 108));
	assert(!lr_video_strip_equal(&frame, &previous, 108, 108));
	frame = previous;
	frame.pixels = frame_pixels;
	memcpy(frame_pixels, previous_pixels, sizeof(frame_pixels));
	frame.view_x++;
	assert(!lr_video_strip_equal(&frame, &previous, 0, 108));
	frame = previous;
	frame.pixels = frame_pixels;
	memcpy(frame_pixels, previous_pixels, sizeof(frame_pixels));

	const uint16_t rgb555[] = {0x7c00, 0x03e0, 0x001f, 0x7fff};
	assert(lr_video_store(&frame, rgb555, 4, 1, 8, RETRO_PIXEL_FORMAT_0RGB1555, 4.0f) == 0);
	assert(frame.view_w == 240 && frame.view_h == 60 && frame.view_y == 78);
	lr_video_strip(&frame, 77, 2, output, false);
	assert(output[0] == 0 && output[LR_VIEW_W] == 0x00f8);
	assert(output[LR_VIEW_W + 60] == 0xe007 && output[LR_VIEW_W + 120] == 0x1f00);
	assert(output[LR_VIEW_W + 180] == 0xffff);

	for (unsigned y = 0; y < 478; ++y) {
		for (unsigned x = 0; x < 512; ++x) {
			highres[y * 512 + x] = (uint16_t)(x ^ y);
		}
	}
	assert(lr_video_store(&frame, highres, 512, 478, 1024, RETRO_PIXEL_FORMAT_RGB565, 4.0f / 3) == 0);
	assert(frame.width == 256 && frame.height == 240 && frame.view_h == 180 && frame.view_y == 18);
	assert(frame.pixels[100 * frame.width + 100] == (200 ^ (100 * 478 / 240)));
	/* A true equality result must always produce identical wire pixels,
	 * including scaling, letterboxing and the two supported formats. */
	previous = frame;
	previous.pixels = previous_pixels;
	memcpy(previous_pixels, frame_pixels, sizeof(frame_pixels));
	static uint16_t prior_strip[LR_VIEW_W * 32];
	for (unsigned i = 0; i < 64; ++i) {
		unsigned pixel = (i * 997) % (frame.width * frame.height);
		frame.pixels[pixel] ^= 0xffff;
		for (unsigned y = 0; y < LR_VIEW_H; y += 32) {
			unsigned rows = LR_VIEW_H - y < 32 ? LR_VIEW_H - y : 32;
			if (lr_video_strip_equal(&frame, &previous, y, rows)) {
				lr_video_strip(&frame, y, rows, output, false);
				lr_video_strip(&previous, y, rows, prior_strip, false);
				assert(!memcmp(output, prior_strip, rows * LR_VIEW_W * sizeof(uint16_t)));
			}
		}
		frame.pixels[pixel] ^= 0xffff;
	}
	assert(lr_video_strip_equal(&frame, &previous, 0, LR_VIEW_H));
	assert(lr_video_store(&frame, source, 2, 2, 3, RETRO_PIXEL_FORMAT_RGB565, 1) == -EINVAL);
	assert(lr_video_store(&frame, NULL, 2, 2, 4, RETRO_PIXEL_FORMAT_RGB565, 1) == -EINVAL);
	assert(lr_video_store(&frame, source, 2, 2, 4, RETRO_PIXEL_FORMAT_XRGB8888, 1) == -EINVAL);
	frame.capacity = 240 * 160;
	assert(lr_video_store(&frame, highres, 256, 240, 512,
			      RETRO_PIXEL_FORMAT_RGB565, 4.0f / 3) == -ENOMEM);
	/* Native GBA rows stream in panel byte order, including partial strips. */
	for (unsigned i = 0; i < 240 * 160; ++i) {
		frame.pixels[i] = (uint16_t)(i * 4051U);
	}
	assert(lr_video_store(&frame, frame.pixels, 240, 160, 480,
			      RETRO_PIXEL_FORMAT_RGB565, 1.5f) == 0);
	lr_video_strip(&frame, frame.view_y + 1, 32, output + 1, false);
	for (unsigned i = 0; i < 32 * 240; ++i) {
		assert(output[i + 1] == __builtin_bswap16(frame.pixels[240 + i]));
	}
	/* Little-endian panel order: native rows copy unchanged. */
	lr_video_strip(&frame, frame.view_y + 1, 32, output + 1, true);
	for (unsigned i = 0; i < 32 * 240; ++i) {
		assert(output[i + 1] == frame.pixels[240 + i]);
	}
	/* gpSP may touch one extra row; the visible image is still 240x160. */
	struct lr_frame gba = { .pixels = highres, .capacity = 240 * 161 };
	assert(lr_video_store(&gba, highres, 240, 160, 480,
			      RETRO_PIXEL_FORMAT_RGB565, 1.5f) == 0);
	assert(gba.width == 240 && gba.height == 160 && gba.pitch == 240);
	/* Gambatte writes 160 visible pixels into a 256-pixel padded row. */
	struct lr_frame gb = { .pixels = highres, .capacity = 256 * 144 };
	assert(lr_video_store(&gb, highres, 160, 144, 512,
			      RETRO_PIXEL_FORMAT_RGB565, 160.0f / 144) == 0);
	assert(gb.width == 160 && gb.height == 144 && gb.pitch == 256);
	lr_video_strip(&gb, 30, 1, output, false);
	assert(output[123] == __builtin_bswap16(highres[(30 * 144 / 216) * 256 + 123 * 160 / 240]));
	lr_video_strip(&gb, 30, 1, output, true);
	assert(output[123] == highres[(30 * 144 / 216) * 256 + 123 * 160 / 240]);

	/* The SNES renderer owns padded native rows; publication must not copy
	 * or fold them into the smaller frontend geometry. */
	struct lr_frame native = { .pixels = highres, .capacity = 512 * 478 };
	assert(lr_video_store(&native, highres, 256, 224, 1024,
			      RETRO_PIXEL_FORMAT_RGB565, 4.0f / 3) == 0);
	assert(native.width == 256 && native.height == 224 && native.pitch == 512);
	lr_video_strip(&native, native.view_y + 10, 1, output, false);
	assert(output[123] == __builtin_bswap16(highres[(10 * 224 / 180) * 512 + 123 * 256 / 240]));
	assert(lr_video_store(&native, highres, 512, 478, 1024,
			      RETRO_PIXEL_FORMAT_RGB565, 4.0f / 3) == 0);
	assert(native.width == 512 && native.height == 478 && native.pitch == 512);
	lr_video_strip(&native, native.view_y + 10, 1, output, false);
	assert(output[123] == __builtin_bswap16(highres[(10 * 478 / 180) * 512 + 123 * 512 / 240]));
	native.capacity--;
	assert(lr_video_store(&native, highres, 512, 478, 1024,
			      RETRO_PIXEL_FORMAT_RGB565, 4.0f / 3) == -ENOMEM);
	puts("libretro video: aspect fit, strip boundaries, pitch, RGB565/1555 and high-res sampling passed");
	return 0;
}
