/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <zephyr/storage/flash_map.h>

int blikachu_image_sha256(const struct flash_area *area, uint32_t offset,
			  uint32_t length, uint8_t *digest);
