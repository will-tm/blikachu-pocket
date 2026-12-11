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

/* Instruction fetch cost: 64 KiB of straight-line code (every line a
 * cache miss when cold) run from XIP flash and from a PSRAM copy. */
#define FETCH_WORDS 16384U
#define RV_ADDI_A0_1 0x00150513U
#define RV_RET 0x00008067U

__attribute__((noinline, aligned(64))) static uint32_t fetch_flash(uint32_t a)
{
	__asm__ volatile(".option push\n.option norvc\n"
			 ".rept 16384\naddi %0, %0, 1\n.endr\n.option pop" : "+r"(a));
	return a;
}

static uint32_t fetch_time(uint32_t (*fn)(uint32_t), bool cold)
{
	uint32_t c0, c1;

	if (cold) {
		sys_cache_instr_invd_all();
	}
	__asm__ volatile("csrr %0, mcycle" : "=r"(c0));
	(void)fn(0);
	__asm__ volatile("csrr %0, mcycle" : "=r"(c1));
	return c1 - c0;
}

static int cmd_fetchbench(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	uint32_t *code = lr_workspace_claim(LR_WORKSPACE_STAGING);

	if (!code) {
		shell_error(sh, "workspace occupied");
		return -EBUSY;
	}
	for (unsigned i = 0; i < FETCH_WORDS; i++) {
		code[i] = RV_ADDI_A0_1;
	}
	code[FETCH_WORDS] = RV_RET;
	sys_cache_data_flush_range(code, (FETCH_WORDS + 1) * 4);
	uint32_t (*psram)(uint32_t) = (uint32_t (*)(uint32_t))(void *)code;
	unsigned int key = irq_lock();
	uint32_t fc = fetch_time(fetch_flash, true), fw = fetch_time(fetch_flash, false);
	uint32_t pc = fetch_time(psram, true), pw = fetch_time(psram, false);
	irq_unlock(key);
	lr_workspace_release(LR_WORKSPACE_STAGING);
	shell_print(sh, "64 KiB straight-line code, cycles (cycles/32 B line):");
	shell_print(sh, "  flash  cold %u (%u)  warm %u", fc, fc / 2048, fw);
	shell_print(sh, "  PSRAM  cold %u (%u)  warm %u", pc, pc / 2048, pw);
	return 0;
}
SHELL_CMD_REGISTER(fetchbench, NULL, "Cold/warm instruction fetch from flash vs PSRAM", cmd_fetchbench);

/* T-Head hardware performance monitor: count L1 cache events for one
 * second while whatever is running (e.g. a core) keeps running.
 * mhpmevent3..6 select: 0x01 I-cache access, 0x02 I-cache miss,
 * 0x0c D-cache read access, 0x0d D-cache read miss. */
#define HPM_READ(n) ({ uint32_t v; __asm__ volatile("csrr %0, " #n : "=r"(v)); v; })

static int cmd_hpm(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	uint32_t c0[6], c1[6];

	__asm__ volatile("csrw mhpmevent3, %0" :: "r"(0x01));
	__asm__ volatile("csrw mhpmevent4, %0" :: "r"(0x02));
	__asm__ volatile("csrw mhpmevent5, %0" :: "r"(0x0c));
	__asm__ volatile("csrw mhpmevent6, %0" :: "r"(0x0d));
	/* Enable counting: clear mcountinhibit. */
	__asm__ volatile("csrw 0x320, zero");
	c0[0] = HPM_READ(mcycle); c0[1] = HPM_READ(minstret);
	c0[2] = HPM_READ(mhpmcounter3); c0[3] = HPM_READ(mhpmcounter4);
	c0[4] = HPM_READ(mhpmcounter5); c0[5] = HPM_READ(mhpmcounter6);
	k_msleep(1000);
	c1[0] = HPM_READ(mcycle); c1[1] = HPM_READ(minstret);
	c1[2] = HPM_READ(mhpmcounter3); c1[3] = HPM_READ(mhpmcounter4);
	c1[4] = HPM_READ(mhpmcounter5); c1[5] = HPM_READ(mhpmcounter6);
	shell_print(sh, "per second: cycles %u instret %u", c1[0] - c0[0], c1[1] - c0[1]);
	shell_print(sh, "  I-cache access %u miss %u", c1[2] - c0[2], c1[3] - c0[3]);
	shell_print(sh, "  D-cache read access %u miss %u", c1[4] - c0[4], c1[5] - c0[5]);
	return 0;
}
SHELL_CMD_REGISTER(hpm, NULL, "Count L1 I/D-cache accesses and misses for one second", cmd_hpm);

/* Runtime XIP read-mode experiments; nothing is written to flash, and a
 * reset restores the configured mode. */
void flash_bflb_xip_read_get(const struct device *dev, uint8_t *spi_mode, uint8_t *command,
			     uint8_t *dummy, uint8_t *contread);
int flash_bflb_xip_read_set(const struct device *dev, uint8_t spi_mode, uint8_t command,
			    uint8_t dummy, uint8_t contread);

static int cmd_xipmode(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *flash = DEVICE_DT_GET(DT_CHOSEN(zephyr_flash_controller));
	uint8_t mode, command, dummy, contread;

	if (argc == 5) {
		int rc = flash_bflb_xip_read_set(flash, strtoul(argv[1], NULL, 0),
						 strtoul(argv[2], NULL, 0),
						 strtoul(argv[3], NULL, 0),
						 strtoul(argv[4], NULL, 0));
		if (rc) {
			shell_error(sh, "xip_read_set: %d", rc);
		}
	} else if (argc != 1) {
		shell_error(sh, "usage: xipmode [spi_mode command dummy contread]");
		return -EINVAL;
	}
	flash_bflb_xip_read_get(flash, &mode, &command, &dummy, &contread);
	shell_print(sh, "XIP read: bus mode %u, command 0x%02x, dummy %u, contread 0x%02x",
		    mode, command, dummy, contread);
	return 0;
}
SHELL_CMD_ARG_REGISTER(xipmode, NULL,
		       "[spi_mode command dummy contread] - show or set the XIP read mode",
		       cmd_xipmode, 1, 4);
