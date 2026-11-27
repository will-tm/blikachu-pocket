/* Non-destructive hardware diagnostics using exclusively owned scratch memory. */
#include <errno.h>
#include <stdlib.h>
#include <zephyr/cache.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/sections.h>
#include <zephyr/shell/shell.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>

#include "libretro/workspace.h"

static __ramfunc uint32_t cpu_test(uint32_t x)
{
	for (unsigned i = 0; i < 1000000; i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
	}
	return x;
}

static uint32_t mem_pattern(unsigned pass, size_t i)
{
	switch (pass) {
	case 0: return 0;
	case 1: return UINT32_MAX;
	case 2: return (uint32_t)i * 0x9e3779b9U;
	default: return ~((uint32_t)i * 0x9e3779b9U);
	}
}

static int memory_test(const struct shell *sh, const char *name,
		       volatile uint32_t *mem, size_t bytes)
{
	size_t words = bytes / sizeof(*mem);
	for (unsigned pass = 0; pass < 4; pass++) {
		for (size_t i = 0; i < words; i++) {
			mem[i] = mem_pattern(pass, i);
		}
		int rc = sys_cache_data_flush_and_invd_range((void *)mem, bytes);
		if (rc) {
			shell_error(sh, "%s cache maintenance failed: %d", name, rc);
			return rc;
		}
		for (size_t i = 0; i < words; i++) {
			uint32_t expected = mem_pattern(pass, i);
			uint32_t actual = mem[i];
			if (actual != expected) {
				shell_error(sh, "%s FAIL pass=%u offset=0x%x expected=%08x read=%08x",
					    name, pass, (unsigned)(i * sizeof(*mem)), expected, actual);
				return -EIO;
			}
		}
	}
	shell_print(sh, "%s PASS (%u bytes, 4 patterns)", name, (unsigned)bytes);
	return 0;
}

#ifdef CONFIG_BOOTLOADER_MCUBOOT
static int flash_test(const struct shell *sh, uint8_t *buf, size_t buf_size,
		      size_t argc, char **argv)
{
	const struct flash_area *fa;
	int rc = flash_area_open(DT_PARTITION_ID(DT_NODELABEL(slot0_partition)), &fa);

	if (rc) {
		return rc;
	}
	rc = flash_area_read(fa, 0, buf, 32);
	if (rc || sys_get_le32(buf) != 0x96f3b83dU) {
		shell_error(sh, "FLASH header read failed or invalid: %d", rc);
		rc = -EIO;
		goto out;
	}
	uint64_t length = (uint64_t)sys_get_le16(buf + 8) + sys_get_le16(buf + 10) +
			  sys_get_le32(buf + 12);
	if (length < 32 || length > fa->fa_size) {
		shell_error(sh, "FLASH invalid image length");
		rc = -EIO;
		goto out;
	}
	uint32_t expected = argc > 1 ? strtoul(argv[1], NULL, 16) : 0;
	uint32_t first = 0;
	for (unsigned pass = 0; pass < 3; pass++) {
		uint32_t crc = 0;
		for (size_t off = 0; off < length; off += buf_size) {
			size_t n = MIN(buf_size, (size_t)length - off);
			rc = flash_area_read(fa, off, buf, n);
			if (rc) {
				shell_error(sh, "FLASH read failed at 0x%x: %d", (unsigned)off, rc);
				goto out;
			}
			crc = crc32_ieee_update(crc, buf, n);
		}
		shell_print(sh, "FLASH pass %u: %u bytes CRC32=%08x", pass + 1,
			    (unsigned)length, crc);
		if (pass == 0) {
			first = crc;
		}
		if (crc != first || (argc > 1 && crc != expected)) {
			shell_error(sh, "FLASH checksum mismatch");
			rc = -EIO;
			goto out;
		}
	}
	shell_print(sh, "FLASH PASS (%s)", argc > 1 ? "matches host" : "repeatable");
out:
	flash_area_close(fa);
	return rc;
}
#endif

static int cmd_hwdiag(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t scratch[256] __aligned(32);
	unsigned failures = 0;
	uint32_t actual = cpu_test(0x12345678U);

	if (actual == 0x33c657f5U && crc32_ieee((const uint8_t *)"123456789", 9) == 0xcbf43926U) {
		shell_print(sh, "CPU PASS (1000000 iterations, CRC32 known answer)");
	} else {
		shell_error(sh, "CPU FAIL: %08x expected 33c657f5", actual);
		failures++;
	}
	failures += memory_test(sh, "SRAM", scratch, sizeof(scratch)) != 0;

	void *workspace = lr_workspace_claim(LR_WORKSPACE_STAGING);
	if (workspace) {
		failures += memory_test(sh, "PSRAM", workspace, LR_WORKSPACE_BYTES) != 0;
		lr_workspace_release(LR_WORKSPACE_STAGING);
	} else {
		shell_warn(sh, "PSRAM SKIP: workspace occupied");
		failures++;
	}
#ifdef CONFIG_BOOTLOADER_MCUBOOT
	failures += flash_test(sh, (uint8_t *)scratch, sizeof(scratch), argc, argv) != 0;
#endif
	shell_print(sh, "Hardware diagnostic: %s (%u failures)", failures ? "FAIL" : "PASS", failures);
	return failures ? -EIO : 0;
}

SHELL_CMD_ARG_REGISTER(hwdiag, NULL, "CPU, SRAM, PSRAM and firmware flash tests [host_crc32_hex]",
		       cmd_hwdiag, 1, 1);
