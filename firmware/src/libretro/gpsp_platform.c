/*
 * Frontend services for gpSP's RV32 recompiler. Translated code lives in the
 * core's PSRAM heap, which the instruction cache fetches from; publishing a
 * block writes it back from the D-cache and drops stale I-cache lines.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>

#include <gpsp_memory.h>
#include <gpsp_rv32_platform.h>

#include "core.h"
#include "memory.h"

LOG_MODULE_REGISTER(gpsp, LOG_LEVEL_INF);

/* Executable chunks share a contiguous allocation, keeping growing metadata
 * tables out of the native-code arena. */
#define CODE_CHUNK_BYTES (GPSP_RV32_CODE_CHUNK_KIB * 1024U)
#define CODE_CHUNKS ((GPSP_RV32_ROM_CACHE_KIB + GPSP_RV32_RAM_CACHE_KIB) / GPSP_RV32_CODE_CHUNK_KIB)
BUILD_ASSERT(CODE_CHUNKS <= 32);
static uint8_t *code_pool;
static uint32_t code_used;
static unsigned code_capacity;

static void *exec_alloc(size_t alignment, size_t size)
{
	if (size != CODE_CHUNK_BYTES || alignment > 64) {
		return NULL;
	}
	if (!code_pool) {
		/* The core can operate with a smaller arena if the complete pool
		 * does not fit. Keep ROM and RAM chunks in the same allocation. */
		for (code_capacity = CODE_CHUNKS; code_capacity >= 2; --code_capacity) {
			code_pool = lr_memalign(64, code_capacity * CODE_CHUNK_BYTES);
			if (code_pool) break;
		}
		if (!code_pool) return NULL;
	}
	for (unsigned i = 0; i < code_capacity; ++i) {
		if (!(code_used & BIT(i))) {
			code_used |= BIT(i);
			return code_pool + i * CODE_CHUNK_BYTES;
		}
	}
	return NULL;
}

static void exec_free(void *code)
{
	unsigned index = ((uint8_t *)code - code_pool) / CODE_CHUNK_BYTES;
	code_used &= ~BIT(index);
	if (!code_used) {
		lr_free(code_pool);
		code_pool = NULL;
		code_capacity = 0;
	}
}

static bool exec_publish(void *code, size_t size)
{
	/* Publish the entire range before fetching from it, including when a
	 * short branch patch straddles a cache line. */
	uintptr_t end = (uintptr_t)code + size;

	__asm__ volatile("fence" ::: "memory");
	for (uintptr_t p = ROUND_DOWN((uintptr_t)code, CONFIG_DCACHE_LINE_SIZE);
	     p < end; p += CONFIG_DCACHE_LINE_SIZE) {
		__asm__ volatile("th.dcache.cpa %0" :: "r"(p) : "memory");
	}
	__asm__ volatile("fence" ::: "memory");
	for (uintptr_t p = ROUND_DOWN((uintptr_t)code, CONFIG_ICACHE_LINE_SIZE);
	     p < end; p += CONFIG_ICACHE_LINE_SIZE) {
		__asm__ volatile("th.icache.ipa %0" :: "r"(p) : "memory");
	}
	__asm__ volatile("fence\nfence.i" ::: "memory");
	return true;
}

static void vlog(gpsp_rv32_log_level level, const char *tag, const char *format, va_list args)
{
	char line[128];

	vsnprintf(line, sizeof(line), format, args);
	/* Info lines include per-second JIT statistics. */
	if (level == GPSP_RV32_LOG_WARN) {
		LOG_WRN("%s: %s", tag, line);
	} else {
		LOG_DBG("%s: %s", tag, line);
	}
}

static const struct gpsp_rv32_platform_ops ops = {
	.exec_alloc = exec_alloc,
	.exec_free = exec_free,
	.exec_publish = exec_publish,
	.vlog = vlog,
};

void lr_gpsp_platform_init(void)
{
	code_pool = NULL;
	code_used = 0;
	code_capacity = 0;
	gpsp_rv32_set_platform(&ops);
	gpsp_set_rom_in_place(true);
}
