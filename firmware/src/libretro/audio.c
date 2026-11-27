/* SPDX-License-Identifier: Apache-2.0 */
/* PCM game audio and independent UI tones on the BL618 buzzer. */
#include "../emu.h"
#include "../platform.h"
#include "psram_buf.h"
#include <bouffalolab/common/pwm_v2_reg.h>
#include <zephyr/device.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <stdio.h>

#define OUTPUT_RATE 10000U
#define CAPACITY 2048U
#define TAP_CAPACITY 8192U
#define PWM_BASE DT_REG_ADDR(DT_PWMS_CTLR(DT_ALIAS(buzzer)))
static const struct pwm_dt_spec buzzer = PWM_DT_SPEC_GET(DT_ALIAS(buzzer));
/* A hardware timer clocks samples: a 10 kHz kernel timer costs a full
 * timeout announce per sample. */
static const struct device *const sample_timer = DEVICE_DT_GET(DT_NODELABEL(timer0));
static BLIKACHU_BIGBUF uint8_t pcm[CAPACITY], tap[TAP_CAPACITY];
static atomic_t pcm_read, pcm_write, tap_read, tap_write;
static atomic_t volume = ATOMIC_INIT(11), muted, active, output_enabled, paused, tap_enabled, gated;
static atomic_t tone_hz, tone_left;
static unsigned source_rate, phase, pwm_period, tone_phase;
static int pwm_rc;
static uint32_t samples, underruns, ticks, rearms, last_duty;
static int16_t in_min, in_max;
static uint8_t held = 128;
static int32_t acc, acc_n;

static void duty(unsigned value)
{
	last_duty = value;
	sys_write32(value << PWM_CH0_THREH_SHIFT,
		    PWM_BASE + PWM_MC0_CH0_THRE_OFFSET + buzzer.channel * 4);
}

static void audio_tick(const struct device *dev, void *user_data);

/* The BL61x timer has no counter clear: the driver moves the compare value
 * one period ahead in each interrupt, and a match it misses only recurs after
 * the 32-bit counter wraps (107 s). Restart the period when that happened. */
static void sample_timer_arm(const struct device *dev)
{
	const struct counter_top_cfg top = {
		.ticks = counter_get_frequency(dev) / OUTPUT_RATE,
		.callback = audio_tick,
	};
	uint32_t now;

	if (counter_get_value(dev, &now) == 0 && now >= top.ticks) {
		(void)counter_set_top_value(dev, &top);
		rearms++;
	}
}

static void audio_tick(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);
	ticks++;
	bool playing = atomic_get(&active);
	bool blip = atomic_get(&tone_left) > 0;
	if (blip) {
		atomic_dec(&tone_left);
	}
	if (!playing && !blip) {
		duty(0);
		atomic_set(&output_enabled, 0);
		(void)counter_stop(dev);
		return;
	}
	uint32_t rd = atomic_get(&pcm_read);
	bool available = playing && rd != (uint32_t)atomic_get(&pcm_write);
	if (available) {
		held = pcm[rd % CAPACITY];
		atomic_set(&pcm_read, rd + 1);
	} else if (playing) {
		/* A core slower than real time runs dry: hold the last level
		 * rather than jumping to 0 % duty, which cracks. */
		underruns++;
	}
	int sample = held;
	int vol = atomic_get(&volume);
	if (blip) {
		tone_phase += atomic_get(&tone_hz);
		if (tone_phase >= OUTPUT_RATE) tone_phase %= OUTPUT_RATE;
		sample = tone_phase < OUTPUT_RATE / 2 ? 255 : 0;
	}
	if (!vol || atomic_get(&muted) || atomic_get(&gated) ||
	    (!blip && (!playing || atomic_get(&paused)))) {
		duty(0);
	} else {
		/* A piezo sounds the pin's edges, not the 50 kHz carrier's
		 * average: at full volume the duty reaches 0 % and 100 %, so a
		 * tone becomes a full-swing square wave at its own frequency. */
		unsigned max_duty = pwm_period >> (11 - vol);
		duty((unsigned)sample * max_duty / 255);
	}
	sample_timer_arm(dev);
}

static void update_output(void)
{
	unsigned int key = irq_lock();
	bool blip = atomic_get(&tone_left) > 0;
	bool enable = (atomic_get(&active) || blip) && atomic_get(&volume) &&
		      !atomic_get(&muted) && !atomic_get(&gated);
	if (!enable) {
		if (atomic_cas(&output_enabled, 1, 0)) {
			(void)counter_stop(sample_timer);
			duty(0);
		}
		irq_unlock(key);
		return;
	}
	if (atomic_get(&output_enabled)) {
		irq_unlock(key);
		return;
	}
	pwm_period = platform_pwm_period();
	pwm_rc = pwm_period ? 0 : -ENODEV;
	if (!pwm_rc) {
		atomic_set(&pcm_read, atomic_get(&pcm_write));
		const struct counter_top_cfg top = {
			.ticks = counter_get_frequency(sample_timer) / OUTPUT_RATE,
			.callback = audio_tick,
		};
		atomic_set(&output_enabled, 1);
		if (counter_set_top_value(sample_timer, &top) != 0 ||
		    counter_start(sample_timer) != 0) {
			atomic_set(&output_enabled, 0);
			pwm_rc = -EIO;
		}
	}
	irq_unlock(key);
}
void lr_audio_start(unsigned rate)
{
	source_rate = rate;
	phase = tone_phase = samples = underruns = 0;
	acc = acc_n = 0;
	held = 128;
	atomic_set(&pcm_read, 0); atomic_set(&pcm_write, 0);
	atomic_set(&paused, 0); atomic_set(&tone_left, 0);
	atomic_set(&active, 1);
	update_output();
}
void lr_audio_stop(void)
{
	atomic_set(&active, 0);
	atomic_set(&tone_left, 0);
	update_output();
	source_rate = 0;
}
void lr_audio_pause(bool pause)
{
	atomic_set(&paused, pause);
	if (pause) atomic_set(&pcm_read, atomic_get(&pcm_write));
}
void lr_audio_sample(int16_t left, int16_t right)
{
	if (!source_rate) return;
	in_min = MIN(in_min, MIN(left, right));
	in_max = MAX(in_max, MAX(left, right));
	/* Average the source samples of each output period (box filter)
	 * instead of dropping them, which aliases. */
	acc += ((int32_t)left + right) / 2;
	acc_n++;
	phase += OUTPUT_RATE;
	if (phase < source_rate) return;
	phase -= source_rate;
	/* Cores mix well below full scale (about +-4000): gain x4, clipped,
	 * so game audio uses most of the duty range. */
	int32_t mono = (acc / acc_n) >> 6;
	acc = acc_n = 0;
	uint8_t sample = (uint8_t)(CLAMP(mono, -128, 127) + 128);
	samples++;
	uint32_t wr = atomic_get(&pcm_write);
	if (atomic_get(&output_enabled) && wr - (uint32_t)atomic_get(&pcm_read) < CAPACITY) {
		pcm[wr % CAPACITY] = sample;
		atomic_set(&pcm_write, wr + 1);
	}
	if (atomic_get(&tap_enabled)) {
		wr = atomic_get(&tap_write);
		if (wr - (uint32_t)atomic_get(&tap_read) < TAP_CAPACITY) {
			tap[wr % TAP_CAPACITY] = sample;
			atomic_set(&tap_write, wr + 1);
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
	atomic_set(&volume, CLAMP(vol, 0, 11));
	update_output();
}
int emu_buzzer_volume_get(void) { return atomic_get(&volume); }
void emu_buzzer_mute(bool mute)
{
	atomic_set(&muted, mute);
	update_output();
}
void emu_buzzer_pcm_gate(bool on) { atomic_set(&gated, on); update_output(); }
void emu_buzzer_blip(uint32_t hz, uint32_t ms)
{
	if (atomic_get(&muted) || !atomic_get(&volume)) return;
	atomic_set(&tone_hz, hz);
	atomic_set(&tone_left, ms * OUTPUT_RATE / 1000U);
	update_output();
}
void emu_apu_dump(void (*out)(void *, const char *), void *ctx)
{
	char line[112];
	snprintf(line, sizeof(line), "PCM %u Hz -> %u Hz, samples=%u underruns=%u ticks=%u rearms=%u PWM rc=%d",
		 source_rate, OUTPUT_RATE, samples, underruns, ticks, rearms, pwm_rc);
	out(ctx, line);
	snprintf(line, sizeof(line), "vol=%d muted=%d gated=%d paused=%d active=%d enabled=%d period=%u duty=%u in=[%d,%d]",
		 (int)atomic_get(&volume), (int)atomic_get(&muted), (int)atomic_get(&gated),
		 (int)atomic_get(&paused), (int)atomic_get(&active),
		 (int)atomic_get(&output_enabled), pwm_period, last_duty, in_min, in_max);
	in_min = in_max = 0;
	out(ctx, line);
}
