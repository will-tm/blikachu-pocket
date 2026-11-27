/* SPDX-License-Identifier: Apache-2.0 */
/* Snes9x is bound by instruction fetches from XIP: its code starts on a
 * 32 KiB (I-cache size) boundary, so its cache mapping does not move when
 * code linked elsewhere changes. Placed after the entry code of rom_start.
 */
. = ALIGN(32768);
*liblr_snes9x2005.a:*(.text .text.*)
/* RAM relocation images follow this code in flash. */
. = ALIGN(4);
