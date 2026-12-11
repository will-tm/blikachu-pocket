/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BLIKACHU_GH_OTA_H
#define BLIKACHU_GH_OTA_H

#include <stddef.h>

typedef void (*gh_ota_progress_fn)(size_t done, size_t total);

/* Tag of the newest GitHub release (e.g. "v1.2.0"). Blocks on the network;
 * needs the update staging buffer. Returns 0 or a negative errno. */
int gh_ota_latest(char *tag, size_t cap);

/* Download that release's firmware.bin, check it and install it. Does not
 * return on success (the device resets); otherwise a negative errno. */
int gh_ota_install(const char *tag, gh_ota_progress_fn progress);

#endif
