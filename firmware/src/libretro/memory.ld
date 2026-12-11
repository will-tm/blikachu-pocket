/* SPDX-License-Identifier: Apache-2.0 */
/* Core code runs from XIP flash, except each core's hot code (.lrhot), which
 * is part of its data image. Writable state shares a PSRAM region with update
 * staging and is initialized only after acquiring exclusive ownership.
 */
__lr_workspace_start = ORIGIN(CORE_RAM);
__lr_workspace_end = ORIGIN(CORE_RAM) + LENGTH(CORE_RAM);

/* Each active core owns the same on-chip wireless RAM for its hot state. */
OVERLAY ORIGIN(EMURAM) :
{
	.lr_gpsp_wram {
		__lr_gpsp_wram_start = .;
		*liblr_gpsp.a:*(.bss.gpsp_rv32_branch_cache .bss.block_data .bss.rv32_pending_link_buckets)
		*liblr_gpsp.a:*(.bss.io_registers .bss.reg .bss.reg_mode .bss.palette_ram* .bss.oam_ram)
		__lr_gpsp_wram_end = .;
	}
	.lr_snes_wram {
		__lr_snes_wram_start = .;
		*liblr_snes9x2005.a:*(.bss.CPU .bss.ICPU .bss.APU .bss.IAPU .bss.SoundData .bss.Settings)
		*liblr_snes9x2005.a:*(.bss.GFX .bss.BG .bss.IPPU .bss.lr_snes9x2005_PPU .bss.DMA)
		*liblr_snes9x2005.a:*(.bss.DirectColourMaps .bss.even_high .bss.even_low .bss.odd_high .bss.odd_low)
		__lr_snes_wram_end = .;
	}
} > EMURAM

.lr_common_data ORIGIN(CORE_RAM) :
{
	__lr_common_data_start = .;
	*liblr_common.a:*(.data .data.* .sdata .sdata.*)
	__lr_common_data_end = .;
	. = ALIGN(4);
} > CORE_RAM AT > ROM
__lr_common_data_load = LOADADDR(.lr_common_data);

.lr_common_bss (NOLOAD) :
{
	. = ALIGN(32);
	KEEP(*(.lr_scanout))
	__lr_common_bss_start = .;
	*liblr_common.a:*(.bss .bss.* .sbss .sbss.* COMMON)
	. = ALIGN(32);
	__lr_common_bss_end = .;
} > CORE_RAM

/* Keep overlay load images and the following startup copy sources word aligned. */
OVERLAY __lr_common_bss_end :
{
	.lr_gambatte_data {
		__lr_gambatte_data_start = .;
		*liblr_gambatte_hot.a:*(.lrhot.text .lrhot.text.* .lrhot.rodata .lrhot.rodata.*)
		*liblr_gambatte_hot.a:*(.lrhot.srodata .lrhot.srodata.*)
		*liblr_gambatte_hot.a:*(.lrhot.data .lrhot.data.* .lrhot.sdata .lrhot.sdata.*)
		*liblr_gambatte.a:*(.data .data.* .sdata .sdata.*)
		__lr_gambatte_data_end = .;
		. = ALIGN(4);
	}
	.lr_snes9x2005_data {
		__lr_snes9x2005_data_start = .;
		*liblr_snes9x2005_hot.a:*(.lrhot.text .lrhot.text.* .lrhot.rodata .lrhot.rodata.*)
		*liblr_snes9x2005_hot.a:*(.lrhot.srodata .lrhot.srodata.*)
		*liblr_snes9x2005_hot.a:*(.lrhot.data .lrhot.data.* .lrhot.sdata .lrhot.sdata.*)
		*liblr_snes9x2005.a:*(.data .data.* .sdata .sdata.*)
		__lr_snes9x2005_data_end = .;
		. = ALIGN(4);
	}
	.lr_nofrendo_data {
		__lr_nofrendo_data_start = .;
		*liblr_nofrendo.a:*(.data .data.* .sdata .sdata.*)
		__lr_nofrendo_data_end = .;
		. = ALIGN(4);
	}
	.lr_gpsp_data {
		__lr_gpsp_data_start = .;
		*liblr_gpsp_hot.a:*(.lrhot.text .lrhot.text.* .lrhot.rodata .lrhot.rodata.*)
		*liblr_gpsp.a:*(.lrhot.text.*)
		*liblr_gpsp_hot.a:*(.lrhot.srodata .lrhot.srodata.*)
		*liblr_gpsp_hot.a:*(.lrhot.data .lrhot.data.* .lrhot.sdata .lrhot.sdata.*)
		*liblr_gpsp.a:*(.data .data.* .sdata .sdata.*)
		__lr_gpsp_data_end = .;
		. = ALIGN(4);
	}
} > CORE_RAM AT > ROM
__lr_gambatte_data_load = LOADADDR(.lr_gambatte_data);
__lr_snes9x2005_data_load = LOADADDR(.lr_snes9x2005_data);
__lr_nofrendo_data_load = LOADADDR(.lr_nofrendo_data);
__lr_gpsp_data_load = LOADADDR(.lr_gpsp_data);

__lr_bss_start = ALIGN(__lr_common_bss_end +
	MAX(SIZEOF(.lr_gambatte_data),
	MAX(SIZEOF(.lr_snes9x2005_data),
	MAX(SIZEOF(.lr_nofrendo_data), SIZEOF(.lr_gpsp_data)))), 32);
OVERLAY __lr_bss_start :
{
	.lr_gambatte_bss {
		__lr_gambatte_bss_start = .;
		*liblr_gambatte.a:*(.bss .bss.* .sbss .sbss.* COMMON)
		*liblr_gambatte_hot.a:*(.lrhot.bss .lrhot.bss.* .lrhot.sbss .lrhot.sbss.* COMMON)
		. = ALIGN(32);
		__lr_gambatte_bss_end = .;
	}
	.lr_snes9x2005_bss {
		__lr_snes9x2005_bss_start = .;
		*liblr_snes9x2005.a:*(.bss .bss.* .sbss .sbss.* COMMON)
		*liblr_snes9x2005_hot.a:*(.lrhot.bss .lrhot.bss.* .lrhot.sbss .lrhot.sbss.* COMMON)
		. = ALIGN(32);
		__lr_snes9x2005_bss_end = .;
	}
	.lr_nofrendo_bss {
		__lr_nofrendo_bss_start = .;
		*liblr_nofrendo.a:*(.bss .bss.* .sbss .sbss.* COMMON)
		. = ALIGN(32);
		__lr_nofrendo_bss_end = .;
	}
	.lr_gpsp_bss {
		__lr_gpsp_bss_start = .;
		*liblr_gpsp.a:*(.bss .bss.* .sbss .sbss.* COMMON)
		*liblr_gpsp_hot.a:*(.lrhot.bss .lrhot.bss.* .lrhot.sbss .lrhot.sbss.* COMMON)
		. = ALIGN(32);
		__lr_gpsp_bss_end = .;
	}
} > CORE_RAM

ASSERT(LENGTH(CORE_RAM) == 3936 * 1024, "libretro workspace size mismatch")
ASSERT(__lr_gambatte_bss_end < __lr_workspace_end, "Gambatte leaves no heap")
ASSERT(__lr_snes9x2005_bss_end < __lr_workspace_end, "Snes9x leaves no heap")
ASSERT(__lr_nofrendo_bss_end < __lr_workspace_end, "nofrendo leaves no heap")
ASSERT(__lr_gpsp_bss_end < __lr_workspace_end, "gpSP leaves no heap")
