#!/usr/bin/env python3
"""Seed the emulator's 64 MiB working flash image from a flash image.

Usage: seed_flash.py [--no-provision] SOURCE WORKING

WORKING is created from SOURCE (padded with erased 0xFF bytes) when it
does not exist or FLASH_FRESH=1. With FLASH_UPDATE=1 an existing WORKING
takes SOURCE's first 8 MiB (boot header, MCUboot, application slots) and
keeps its storage and ROM partitions. SOURCE is only read. The working copy
keeps the firmware's flash writes (LittleFS, saves, updates) across runs.

Provisioning (unless --no-provision): when the 8 MiB storage partition at
0x800000 is still erased, format it as the firmware's LittleFS and save
the emulated access point "QEMU" (passphrase "blikachu") in the settings
file as Wi-Fi slot 0, the same record `wifi_cred add` writes: the WPA2 PSK
(PBKDF2-HMAC-SHA1, 4096 iterations) in hex, then ";" and the SSID.
"""

import hashlib
import os
import sys

FLASH_SIZE = 64 * 1024 * 1024
STORAGE_OFFSET = 8 * 1024 * 1024
STORAGE_SIZE = 8 * 1024 * 1024
WIFI_SSID = "QEMU"
WIFI_PASSPHRASE = "blikachu"


def littlefs_image(files):
    """An 8 MiB LittleFS 2.1 image with the firmware's geometry."""
    import littlefs

    fs = littlefs.LittleFS(block_size=4096, block_count=STORAGE_SIZE // 4096,
                           read_size=16, prog_size=16, cache_size=256,
                           lookahead_size=64, block_cycles=512,
                           disk_version=0x00020001)
    for name, data in files.items():
        with fs.open(name, "wb") as f:
            f.write(data)
    return bytes(fs.context.buffer)


def provision(image):
    if image[STORAGE_OFFSET:STORAGE_OFFSET + STORAGE_SIZE].count(0xff) != STORAGE_SIZE:
        return image
    psk = hashlib.pbkdf2_hmac("sha1", WIFI_PASSPHRASE.encode(), WIFI_SSID.encode(), 4096, 32)
    cfg = f"wifi0={psk.hex()};{WIFI_SSID}\n".encode()
    fs = littlefs_image({"/.blikachu.cfg": cfg})
    print(f"provisioned LittleFS with Wi-Fi network {WIFI_SSID!r}", file=sys.stderr)
    return image[:STORAGE_OFFSET] + fs + image[STORAGE_OFFSET + STORAGE_SIZE:]


def main():
    args = sys.argv[1:]
    do_provision = "--no-provision" not in args
    args = [a for a in args if a != "--no-provision"]
    if len(args) != 2:
        sys.exit(__doc__)
    src, dst = args
    exists = os.path.exists(dst) and os.environ.get("FLASH_FRESH") != "1"
    if exists and os.environ.get("FLASH_UPDATE") != "1":
        return
    data = open(src, "rb").read()
    if data[:4] != b"BFNP":
        sys.exit(f"{src}: no BFNP boot header")
    if exists:
        firmware = data[:STORAGE_OFFSET]
        firmware += b"\xff" * (STORAGE_OFFSET - len(firmware))
        with open(dst, "r+b") as f:
            f.write(firmware)
        print(f"updated the firmware in {dst} from {src}", file=sys.stderr)
        return
    if len(data) > FLASH_SIZE:
        sys.exit(f"{src}: larger than the 64 MiB flash")
    image = data + b"\xff" * (FLASH_SIZE - len(data))
    if do_provision:
        image = provision(image)
    os.makedirs(os.path.dirname(os.path.abspath(dst)), exist_ok=True)
    with open(dst + ".tmp", "wb") as f:
        f.write(image)
    os.replace(dst + ".tmp", dst)
    print(f"seeded {dst} from {src}", file=sys.stderr)


if __name__ == "__main__":
    main()
