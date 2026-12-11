/* SPDX-License-Identifier: Apache-2.0 */
/* Game audio and UI tones on the BL618 buzzer (BZ1, switched by Q4).
 *
 * The buzzer sits behind a switching transistor, so the output is a 1-bit
 * stream: the GPIO FIFO ("wire out") clocks one bit per 6.25 us slot onto
 * GPIO14, fed by DMA from two ping-pong blocks. The bits are a second-order
 * sigma-delta modulation of the core's own PCM mix, as PC-speaker
 * "RealSound" did: the coil and membrane low-pass the 160 kHz stream back
 * into the waveform, every voice included, with the quantization noise
 * pushed above the buzzer's band.
 *
 * Before modulation the mix is high-passed at 300 Hz (the buzzer has no
 * bass, and bass would only eat headroom) and its level is ridden slowly:
 * an envelope with 50 ms attack and 2 s release sets a gain towards
 * TARGET, at most MAX_GAIN, so quiet games are lifted without pumping on
 * every beat; peaks above full scale clip at the modulator's limit. The
 * result goes through a ring at the source rate; the render interpolates it
 * at the slot rate, nudging the step to keep the ring half full. After half
 * a second of silence the DMA stops and the pin parks low, so the 50 %
 * bias draws no current while nothing plays. */
#include "../emu.h"
#include "psram_buf.h"
#include <bouffalolab/bl61x/bflb_soc.h>
#include <bouffalolab/bl61x/glb_reg.h>
#include <zephyr/device.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/sys_io.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* 250 ticks of the 40 MHz crystal per slot: a set bit is high for the
 * whole slot. */
#define SLOT_TICKS 250U
#define SLOT_HZ 160000U
#define BLOCK 2048U /* slots: 12.8 ms */
#define FIFO_DMA_THRESHOLD 32U
#define DMA_CHANNEL 3	/* channel 0 drives the display */
#define DMA_REQ_GPIO_TX 9
#define CFG142 (GLB_BASE + GLB_GPIO_CFG142_OFFSET)
#define CFG143 (GLB_BASE + GLB_GPIO_CFG143_OFFSET)
#define CFG144 (GLB_BASE + GLB_GPIO_CFG144_OFFSET)

/* PCM ring at the source rate: 4096 samples, 124 ms at 32 kHz. */
#define RING 4096U
#define HP_HZ 300.0f
#define ATTACK_S 0.05f
#define RELEASE_S 2.0f
#define TARGET 0.5f	 /* envelope after gain, of full scale */
#define MAX_GAIN 4.0f	 /* +12 dB */
#define SILENCE 0.004f	 /* peak below which input counts as silence */
#define QUIET_BLOCKS 40U /* 0.5 s of silence stops the output */
/* The modulator stays stable below this input (Q15). */
#define U_MAX 24000

/* Remote play stream contract (emu.h): 10 kHz unsigned 8-bit. */
#define TAP_RATE 10000U
#define TAP_CAPACITY 8192U

static const struct gpio_dt_spec buzzer_pin = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), buzzer_gpios);
static const struct device *const dma = DEVICE_DT_GET(DT_NODELABEL(dma0));
static uint16_t pin_bit;

static struct k_spinlock lock;
static uint32_t tone_hz, tone_slots, tone_phase;
static bool active, paused, muted, gated, streaming;
static int volume = 11;
/* Q15 gain per volume step: 0 dB at 11, -3 dB per step. */
static const uint16_t vol_gain[12] = {
	0, 1036, 1464, 2068, 2920, 4125, 5827, 8231, 11627, 16423, 23198, 32767,
};

static BLIKACHU_BIGBUF uint16_t block[2][BLOCK] __aligned(32);
static unsigned next_block;

/* Ring: written by the emu thread, read by the render (DMA interrupt). */
static BLIKACHU_BIGBUF int16_t ring[RING];
static atomic_t ring_write, ring_read;
static uint32_t ring_frac;	   /* position between ring_read and the next, Q16 */
static uint32_t step_base;	   /* source samples per slot, Q16 */
static int32_t sd1, sd2, sd_y;	   /* modulator state */
static unsigned quiet_blocks;
static bool loud;		   /* input above SILENCE since the last render */

static unsigned source_rate;
static float hp_a, hp_x, hp_y, env, attack, release;
static uint32_t samples, underruns, blocks, render_cycles;
static int16_t in_min, in_max;
static float gain_now = 1.0f;

struct resampler {
	unsigned phase;
	int32_t acc, n;
};
static struct resampler tap_rs;
static BLIKACHU_BIGBUF uint8_t tap[TAP_CAPACITY];
static atomic_t tap_read, tap_write, tap_enabled;

static inline uint32_t cycles_now(void)
{
	uint32_t c;
	__asm__ volatile("csrr %0, mcycle" : "=r"(c));
	return c;
}

static bool game_on(void)
{
	return active && !paused && !muted && !gated && volume;
}

/* Called with the lock held: whether anything should sound. */
static bool wanted(void)
{
	return tone_slots || (game_on() && quiet_blocks < QUIET_BLOCKS);
}

/* The render runs from RAM: from flash, instruction misses (the cores keep
 * the cache busy) cost more than the render itself. Called with the lock
 * held. */
static __ramfunc void render(uint16_t *out)
{
	uint32_t t0 = cycles_now();
	uint32_t rd = atomic_get(&ring_read), wr = atomic_get(&ring_write);
	uint32_t fill = wr - rd, frac = ring_frac;
	int32_t gain = game_on() ? vol_gain[volume] : 0;
	/* Keep the ring half full: up to +-0.5 % on the step. */
	int32_t err = (int32_t)fill - (int32_t)(RING / 2);
	uint32_t step = step_base + (uint32_t)(((int64_t)step_base * CLAMP(err, -(int32_t)RING / 2,
		(int32_t)RING / 2)) / (int32_t)(RING * 100));
	uint32_t tone_inc = tone_slots ? (uint32_t)(((uint64_t)tone_hz << 32) / SLOT_HZ) : 0;
	int32_t i1 = sd1, i2 = sd2, y = sd_y;
	bool starved = false;

	for (uint32_t s = 0; s < BLOCK; s++) {
		int32_t u = 0;
		if (gain && step_base) {
			if (wr - rd >= 2) {
				int32_t a = ring[rd % RING], b = ring[(rd + 1) % RING];
				int32_t x = a + (((b - a) * (int32_t)(frac >> 1)) >> 15);
				u = (x * gain) >> 15;
				frac += step;
				rd += frac >> 16;
				frac &= 0xFFFF;
			} else {
				starved = true;
			}
		}
		if (tone_inc) {
			/* UI tone: a square at half scale. */
			u += (int32_t)(tone_phase & 0x80000000U ? -U_MAX / 2 : U_MAX / 2) *
			     vol_gain[volume] >> 15;
			tone_phase += tone_inc;
		}
		u = CLAMP(u, -U_MAX, U_MAX);
		i1 += u - y;
		i2 += i1 - y;
		y = i2 >= 0 ? 32767 : -32767;
		out[s] = y > 0 ? pin_bit : 0;
	}
	sd1 = i1;
	sd2 = i2;
	sd_y = y;
	ring_frac = frac;
	atomic_set(&ring_read, rd);
	underruns += starved;
	quiet_blocks = loud ? 0 : MIN(quiet_blocks + 1, QUIET_BLOCKS);
	loud = false;
	blocks++;
	render_cycles += cycles_now() - t0;
}

static void dma_done(const struct device *dev, void *user_data, uint32_t channel, int status);

static void queue_block(unsigned i)
{
	struct dma_block_config blk = {
		.source_address = (uintptr_t)block[i],
		.dest_address = CFG144,
		.block_size = sizeof(block[i]),
		.source_addr_adj = DMA_ADDR_ADJ_INCREMENT,
		.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE,
	};
	struct dma_config cfg = {
		.dma_slot = DMA_REQ_GPIO_TX,
		.channel_direction = MEMORY_TO_PERIPHERAL,
		.source_data_size = 2,
		.dest_data_size = 2,
		.source_burst_length = 8,
		.dest_burst_length = 8,
		.block_count = 1,
		.head_block = &blk,
		.dma_callback = dma_done,
	};
	if (dma_config(dma, DMA_CHANNEL, &cfg) || dma_start(dma, DMA_CHANNEL)) {
		streaming = false;
	}
}

/* The FIFO (128 slots, 0.8 ms) covers the restart of the next block,
 * which was rendered while this one played. */
static void dma_done(const struct device *dev, void *user_data, uint32_t channel, int status)
{
	ARG_UNUSED(dev); ARG_UNUSED(user_data); ARG_UNUSED(channel); ARG_UNUSED(status);
	k_spinlock_key_t key = k_spin_lock(&lock);
	if (wanted()) {
		queue_block(next_block);
		next_block ^= 1;
		tone_slots = tone_slots > BLOCK ? tone_slots - BLOCK : 0;
		render(block[next_block]);
	} else {
		/* The FIFO drains and the pin parks low. */
		streaming = false;
	}
	k_spin_unlock(&lock, key);
}

/* Called with the lock held after any change to what should sound. */
static void update_output(void)
{
	if (streaming || !wanted()) {
		return;
	}
	streaming = true;
	sd1 = sd2 = sd_y = 0;
	render(block[0]);
	queue_block(0);
	next_block = 1;
	render(block[1]);
}

static int audio_init(void)
{
	pin_bit = BIT(buzzer_pin.pin % 16);
	(void)gpio_pin_configure_dt(&buzzer_pin, GPIO_OUTPUT_INACTIVE);
	/* Hand the pin to the GPIO FIFO. Q4's 220 ohm base resistor needs the
	 * strongest drive to saturate it: the default sags to ~2.4 V. */
	uintptr_t pin_reg = GLB_BASE + GLB_GPIO_CFG0_OFFSET + buzzer_pin.pin * 4;
	uint32_t v = sys_read32(pin_reg);
	v &= ~(GLB_REG_GPIO_0_MODE_MSK | GLB_REG_GPIO_0_DRV_MSK);
	sys_write32(v | (2U << GLB_REG_GPIO_0_MODE_POS) | (3U << GLB_REG_GPIO_0_DRV_POS), pin_reg);

	sys_write32(sys_read32(CFG142) & ~GLB_CR_GPIO_TX_EN_MSK, CFG142);
	v = sys_read32(CFG142);
	v &= ~(GLB_CR_CODE_TOTAL_TIME_MSK | GLB_CR_CODE0_HIGH_TIME_MSK | GLB_CR_CODE1_HIGH_TIME_MSK |
	       GLB_CR_INVERT_CODE0_HIGH_MSK | GLB_CR_INVERT_CODE1_HIGH_MSK);
	v |= (SLOT_TICKS << GLB_CR_CODE_TOTAL_TIME_POS) | (SLOT_TICKS << GLB_CR_CODE1_HIGH_TIME_POS);
	sys_write32(v, CFG142);

	/* DMA requests while more than the threshold are free; no interrupts. */
	v = sys_read32(CFG143);
	v &= ~(GLB_CR_GPIO_DMA_OUT_SEL_LATCH_MSK | GLB_CR_GPIO_DMA_PARK_VALUE_MSK |
	       GLB_CR_GPIO_TX_FIFO_TH_MSK | GLB_CR_GPIO_TX_END_EN_MSK |
	       GLB_CR_GPIO_TX_FIFO_EN_MSK | GLB_CR_GPIO_TX_FER_EN_MSK);
	v |= (FIFO_DMA_THRESHOLD << GLB_CR_GPIO_TX_FIFO_TH_POS) | GLB_CR_GPIO_DMA_TX_EN_MSK |
	     GLB_CR_GPIO_TX_FIFO_MASK_MSK | GLB_CR_GPIO_TX_END_MASK_MSK | GLB_CR_GPIO_TX_FER_MASK_MSK |
	     GLB_GPIO_TX_FIFO_CLR_MSK | GLB_GPIO_TX_END_CLR_MSK;
	sys_write32(v, CFG143);
	sys_write32(sys_read32(CFG142) | GLB_CR_GPIO_TX_EN_MSK, CFG142);
	return device_is_ready(dma) ? 0 : -ENODEV;
}
SYS_INIT(audio_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

static void set_state(bool *field, bool value)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	*field = value;
	update_output();
	k_spin_unlock(&lock, key);
}

void lr_audio_start(unsigned rate)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	source_rate = rate;
	samples = underruns = 0;
	tap_rs = (struct resampler){0};
	hp_a = rate ? expf(-2.0f * 3.14159265f * HP_HZ / rate) : 0;
	attack = rate ? expf(-1.0f / (ATTACK_S * rate)) : 0;
	release = rate ? expf(-1.0f / (RELEASE_S * rate)) : 0;
	hp_x = hp_y = env = 0;
	gain_now = 1.0f;
	step_base = (uint32_t)(((uint64_t)rate << 16) / SLOT_HZ);
	atomic_set(&ring_read, 0);
	atomic_set(&ring_write, 0);
	ring_frac = 0;
	quiet_blocks = QUIET_BLOCKS;
	paused = false;
	active = true;
	update_output();
	k_spin_unlock(&lock, key);
}
void lr_audio_stop(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	active = false;
	source_rate = 0;
	step_base = 0;
	k_spin_unlock(&lock, key);
}
void lr_audio_pause(bool pause) { set_state(&paused, pause); }

/* Average the source samples of each output period (box filter) instead
 * of dropping them, which aliases. */
static bool resample(struct resampler *rs, int32_t in, unsigned out_rate, int32_t *out)
{
	rs->acc += in;
	rs->n++;
	rs->phase += out_rate;
	if (rs->phase < source_rate) return false;
	rs->phase -= source_rate;
	*out = rs->acc / rs->n;
	rs->acc = rs->n = 0;
	return true;
}

void lr_audio_sample(int16_t left, int16_t right)
{
	if (!source_rate) return;
	in_min = MIN(in_min, MIN(left, right));
	in_max = MAX(in_max, MAX(left, right));
	samples++;
	int32_t in = ((int32_t)left + right) / 2, out;

	/* High-pass, then ride the level. */
	float x = in * (1.0f / 32768.0f);
	hp_y = hp_a * (hp_y + x - hp_x);
	hp_x = x;
	float mag = fabsf(hp_y);
	float k = mag > env ? attack : release;
	env = mag + k * (env - mag);
	gain_now = env > SILENCE ? CLAMP(TARGET / env, 1.0f, MAX_GAIN) : 1.0f;
	int32_t q = (int32_t)(hp_y * gain_now * 32767.0f);
	uint32_t wr = atomic_get(&ring_write);
	if (!streaming && wr - (uint32_t)atomic_get(&ring_read) > RING / 2) {
		/* Stopped: keep only the latest half ring, ready to start. */
		atomic_set(&ring_read, wr - RING / 2);
	}
	if (wr - (uint32_t)atomic_get(&ring_read) < RING) {
		ring[wr % RING] = (int16_t)CLAMP(q, -32767, 32767);
		atomic_set(&ring_write, wr + 1);
	}
	if (mag > SILENCE) {
		loud = true;
		if (!streaming && wr - (uint32_t)atomic_get(&ring_read) >= RING / 2) {
			k_spinlock_key_t key = k_spin_lock(&lock);
			quiet_blocks = 0;
			update_output();
			k_spin_unlock(&lock, key);
		}
	}

	if (atomic_get(&tap_enabled) && resample(&tap_rs, in, TAP_RATE, &out)) {
		uint32_t tw = atomic_get(&tap_write);
		if (tw - (uint32_t)atomic_get(&tap_read) < TAP_CAPACITY) {
			tap[tw % TAP_CAPACITY] = (uint8_t)(CLAMP(out >> 6, -128, 127) + 128);
			atomic_set(&tap_write, tw + 1);
		}
	}
}
size_t lr_audio_batch(const int16_t *data, size_t frames)
{
	for (size_t i = 0; i < frames; ++i) lr_audio_sample(data[i * 2], data[i * 2 + 1]);
	return frames;
}
void emu_audio_tap_enable(bool on)
{
	if (on) atomic_set(&tap_read, atomic_get(&tap_write));
	atomic_set(&tap_enabled, on);
}
size_t emu_audio_tap_read(uint8_t *dst, size_t max)
{
	uint32_t rd = atomic_get(&tap_read);
	size_t n = 0;
	while (n < max && rd != (uint32_t)atomic_get(&tap_write)) dst[n++] = tap[rd++ % TAP_CAPACITY];
	atomic_set(&tap_read, rd);
	return n;
}
void emu_buzzer_volume(int vol)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	volume = CLAMP(vol, 0, 11);
	update_output();
	k_spin_unlock(&lock, key);
}
int emu_buzzer_volume_get(void) { return volume; }
void emu_buzzer_mute(bool mute) { set_state(&muted, mute); }
void emu_buzzer_pcm_gate(bool on) { set_state(&gated, on); }
void emu_buzzer_blip(uint32_t hz, uint32_t ms)
{
	if (muted || !volume) return;
	k_spinlock_key_t key = k_spin_lock(&lock);
	tone_hz = MIN(hz, SLOT_HZ / 2);
	tone_slots = ms * (SLOT_HZ / 1000U);
	update_output();
	k_spin_unlock(&lock, key);
}
void emu_apu_dump(void (*out)(void *, const char *), void *ctx)
{
	char line[128];
	k_spinlock_key_t key = k_spin_lock(&lock);
	uint32_t fill = (uint32_t)atomic_get(&ring_write) - (uint32_t)atomic_get(&ring_read);
	bool on = streaming;
	k_spin_unlock(&lock, key);
	snprintf(line, sizeof(line), "PCM %u Hz, samples=%u in=[%d,%d]; sigma-delta %u Hz: blocks=%u underruns=%u",
		 source_rate, samples, in_min, in_max, SLOT_HZ, blocks, underruns);
	in_min = in_max = 0;
	out(ctx, line);
	snprintf(line, sizeof(line), "vol=%d muted=%d paused=%d active=%d out=%d ring=%u/%u gain=%d.%02d",
		 volume, muted, paused, active, on, fill, RING, (int)gain_now,
		 (int)(gain_now * 100) % 100);
	out(ctx, line);
	/* Two dumps give the renderer's CPU share: d(cycles) / d(t). */
	snprintf(line, sizeof(line), "render_cycles=%u at %lld ms", render_cycles, k_uptime_get());
	out(ctx, line);
}
