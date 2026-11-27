#!/usr/bin/env python3
"""Package bootloader, MCUboot application and UF2 without hashing mutable slots into BFNP."""
import hashlib
import re
import struct
import subprocess
import sys
import zlib
from pathlib import Path
from elftools.elf.elffile import ELFFile

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build"
SLOT0 = 0x80000
SLOT1 = 0x43F000
FW_END = 0x800000
FAMILY = 0xF3478D12
XIP = 0xA0000000


def rc32m_boot_header(blob):
    # BL616/BL618 PCFG: start on RC32M, flash at BCLK/2, PLLs off.
    data = bytearray(blob)
    if data[100:104] != b"PCFG" or struct.unpack_from("<I", data, 116)[0] != zlib.crc32(data[104:116]):
        raise ValueError("Invalid BootROM clock configuration")
    if struct.unpack_from("<I", data, 252)[0] != zlib.crc32(data[:252]):
        raise ValueError("Invalid BootROM header CRC")
    data[104:116] = bytes((6, 0, 0, 0, 0, 0, 0, 4, 1, 0, 0, 0))
    struct.pack_into("<I", data, 116, zlib.crc32(data[104:116]))
    struct.pack_into("<I", data, 252, zlib.crc32(data[:252]))
    return bytes(data)


def check_uf2(path, image):
    data = path.read_bytes()
    blocks = (len(image) + 255) // 256
    if len(data) != blocks * 512:
        raise ValueError("UF2 block count mismatch")
    for i in range(blocks):
        b = data[i * 512:(i + 1) * 512]
        expected = (0x0A324655, 0x9E5D5157, 0x2000,
                    XIP + SLOT0 + i * 256, 256, i, blocks, FAMILY)
        payload = image[i * 256:(i + 1) * 256]
        if (struct.unpack_from("<8I", b) != expected or
                struct.unpack_from("<I", b, 508)[0] != 0x0AB16F30 or
                b[32:32 + len(payload)] != payload):
            raise ValueError(f"Invalid UF2 block {i}")


def check_symbols(path, required):
    with path.open("rb") as stream:
        elf = ELFFile(stream)
        names = {symbol.name for symbol in elf.get_section_by_name(".symtab").iter_symbols()}
    if missing := required - names:
        raise ValueError(f"{path}: recovery symbols not linked: {sorted(missing)}")


def mapped_address(domain, label):
    header = (BUILD / domain / "zephyr/include/generated/zephyr/devicetree_generated.h").read_text()
    node = re.search(rf"#define DT_N_NODELABEL_{label}\s+(\S+)", header)[1]
    return int(re.search(rf"#define {node}_REG_IDX_0_VAL_ADDRESS\s+(\d+)", header)[1])


def main():
    boot = BUILD / "mcuboot/zephyr/zephyr.bin"
    app = BUILD / "firmware/zephyr/zephyr.signed.bin"
    bfnp = BUILD / "mcuboot/zephyr/bootloader.bfnp.bin"
    check_symbols(boot.with_suffix(".elf"), {
        "blikachu_uf2_init", "blikachu_uf2_complete", "blikachu_dfu_requested",
        "dfu_screen_message", "dfu_screen_progress", "sys_arch_reboot", "bl618_enter_isp",
        "__wrap_do_boot", "__wrap_z_prep_c",
    })
    check_symbols(app.with_name("zephyr.elf"), {"cmd_dfu", "cmd_isp", "bl618_enter_isp", "boot_write_img_confirmed"})
    for domain in ("mcuboot", "firmware"):
        if mapped_address(domain, "slot0_partition") != XIP + SLOT0:
            raise ValueError(f"{domain}: UF2 target disagrees with mapped primary partition")
    subprocess.run([sys.executable, str(ROOT / "tools/bflb_whole_img.py"), str(boot), str(bfnp)], cwd=BUILD, check=True)
    blob, image = rc32m_boot_header(bfnp.read_bytes()), app.read_bytes()
    bfnp.write_bytes(blob)
    casing_offset = mapped_address("mcuboot", "casing_partition") - XIP
    length = struct.unpack_from("<I", blob, 0x84)[0]
    if blob[:4] != b"BFNP" or length != len(blob) - 0x2000 or len(blob) > casing_offset:
        raise ValueError("Invalid BL618 bootloader bounds")
    if hashlib.sha256(blob[0x2000:]).digest() != blob[0x88:0xA8]:
        raise ValueError("BootROM image hash mismatch")
    if len(image) > min(SLOT1 - SLOT0 - 0x2000, 3584 * 1024):
        raise ValueError("MCUboot application does not fit update slots/staging buffer")
    subprocess.run([sys.executable, str(ROOT / "deps/bootloader/mcuboot/scripts/imgtool.py"),
                    "verify", str(app)], check=True)
    factory = bytearray(b"\xff" * FW_END)
    factory[:len(blob)] = blob
    factory[SLOT0:SLOT0 + len(image)] = image
    path = BUILD / "factory.bin"
    selected = sys.argv[1] if len(sys.argv) > 1 else "pikachu"
    if selected not in ("pikachu", "hello-kitty"):
        raise ValueError(f"Unknown casing: {selected}")
    for casing, marker in (("pikachu", b"PIKA"), ("hello-kitty", b"KTTY")):
        factory[casing_offset:casing_offset + 4] = marker
        (BUILD / f"factory-{casing}.bin").write_bytes(factory)
        if casing == selected:
            path.write_bytes(factory)
    uf2 = BUILD / "firmware.uf2"
    subprocess.run([sys.executable, str(ROOT / "deps/zephyr/scripts/build/uf2conv.py"), "--convert",
                    "-b", hex(XIP + SLOT0), "-f", hex(FAMILY), "-o", str(uf2), str(app)], check=True)
    check_uf2(uf2, image)
    isp = bytearray(512)
    struct.pack_into("<8I", isp, 0, 0x0A324655, 0x9E5D5157, 0x2001,
                     0, 256, 0, 1, FAMILY)
    isp[32:51] = b"BLIKACHU-ENTER-ISP\0"
    struct.pack_into("<I", isp, 508, 0x0AB16F30)
    (BUILD / "isp.uf2").write_bytes(isp)
    print(f"Factory: {path} ({len(factory)} bytes, ends at storage boundary)")
    print(f"Update: {uf2}")


if __name__ == "__main__":
    main()
