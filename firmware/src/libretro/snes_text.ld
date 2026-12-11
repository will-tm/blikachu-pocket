/* SPDX-License-Identifier: Apache-2.0 */
/* The cores are bound by instruction fetches from XIP flash, so their cache
 * mapping matters. Each core's flash-resident code starts on a 32 KiB
 * (I-cache size) boundary, and the block ends on one: moving code between a
 * core's flash and PSRAM parts then moves neither the other cores nor the
 * firmware code that runs every frame. Placed after the entry code of
 * rom_start.
 */
. = ALIGN(32768);
*liblr_snes9x2005.a:*(.text .text.*)
/* gpSP: JIT runtime objects first. */
. = ALIGN(32768);
*liblr_gpsp.a:rv32_*(.text .text.*)
*liblr_gpsp.a:cpu_threaded.c.obj(.text .text.*)
*liblr_gpsp.a:*(.text .text.*)
. = ALIGN(32768);
*liblr_gambatte.a:*(.text .text.*)
. = ALIGN(32768);
*liblr_nofrendo.a:*(.text .text.*)
. = ALIGN(32768);
/* RAM relocation images follow this code in flash. */
. = ALIGN(4);
