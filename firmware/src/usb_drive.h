/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BLIKACHU_USB_DRIVE_H
#define BLIKACHU_USB_DRIVE_H

#include <stdbool.h>

struct usb_drive_result {
	int imported, deleted, skipped, failed;
};

/* Present ROMs and saves to the computer as a FAT drive. Takes the PSRAM
 * workspace (no game may run) until usb_drive_finish(). */
int usb_drive_start(void);
bool usb_drive_active(void);

/* True once the computer has ejected the drive. */
bool usb_drive_ejected(void);

/* Remove the drive and apply what the computer changed. */
int usb_drive_finish(struct usb_drive_result *res);

#endif
