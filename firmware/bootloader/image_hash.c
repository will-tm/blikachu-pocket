/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/crypto/crypto.h>
#include <zephyr/kernel.h>
#include <string.h>
#include <watchdog.h>

#include "image_hash.h"

/* SEC_ENG reads full blocks directly from internal SRAM. */
static uint8_t block[64 * 1024] __aligned(32);

int blikachu_image_sha256(const struct flash_area *area, uint32_t offset,
			  uint32_t length, uint8_t *digest)
{
	static const uint8_t empty_sha256[32] = {
		0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14,
		0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9, 0x24,
		0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c,
		0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55,
	};
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(sec_eng_sha));
	struct hash_ctx ctx = { .flags = CAP_SYNC_OPS | CAP_SEPARATE_IO_BUFS };
	uint8_t probe[32];
	struct hash_pkt pkt = { .out_buf = probe };

	if (!device_is_ready(dev)) {
		return -ENOTSUP;
	}
	int rc = hash_begin_session(dev, &ctx, CRYPTO_HASH_ALGO_SHA256);
	if (rc) {
		return rc;
	}

	/* An unimplemented SEC_ENG can read back zeros in the emulator. */
	rc = hash_compute(&ctx, &pkt);
	if (!rc && memcmp(probe, empty_sha256, sizeof(probe))) {
		rc = -ENOTSUP;
	}
	while (!rc && length) {
		size_t n = MIN(length, sizeof(block));

		rc = flash_area_read(area, offset, block, n);
		if (!rc) {
			pkt = (struct hash_pkt){ .in_buf = block, .in_len = n };
			rc = hash_update(&ctx, &pkt);
		}
		MCUBOOT_WATCHDOG_FEED();
		offset += n;
		length -= n;
	}
	if (!rc) {
		pkt = (struct hash_pkt){ .out_buf = digest };
		rc = hash_compute(&ctx, &pkt);
	}
	hash_free_session(dev, &ctx);
	return rc;
}
