/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BLIKACHU_WIFI_PROV_H
#define BLIKACHU_WIFI_PROV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/net/wifi.h>

#define WIFI_PROV_SLOTS 8

struct wifi_prov_ap {
	char ssid[WIFI_SSID_MAX_LEN + 1];
	int8_t rssi;
	bool secured; /* WPA2/WPA3 personal: needs a passphrase */
};

/* Derive the WPA2 PSK from `passphrase` (8..63 chars) and store it for
 * `ssid`, reusing that SSID's slot or the first free one. Blocks ~1.5 s.
 * Returns the slot or a negative errno. */
int wifi_prov_add(const char *ssid, const char *passphrase);

/* Copy slot `slot`'s SSID into `ssid`; false if the slot is empty. */
bool wifi_prov_slot(int slot, char *ssid, size_t cap);

/* Forget a stored network. */
int wifi_prov_forget(int slot);

/* Drop the current link and connect to `slot`, then the following slots. */
void wifi_prov_connect_slot(int slot);

/* Blocking scan: fills up to `max` networks, strongest first, one entry per
 * SSID. Returns the count or a negative errno. */
int wifi_prov_scan(struct wifi_prov_ap *aps, int max);

#endif
