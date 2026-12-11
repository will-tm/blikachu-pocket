#!/bin/sh
#
# Boot the BLikachu Pocket in QEMU.
#
# Usage: ./run.sh [--ui] [--no-provision] [FLASH.bin] [-- extra QEMU arguments]
#
# The machine runs from a 64 MiB working copy of the flash in
# .state/flash.bin, which keeps the firmware's writes across runs. The
# first run (or FLASH_FRESH=1) seeds it from FLASH.bin, a whole-flash image
# starting with the BFNP boot header such as firmware/build/factory.bin;
# FLASH.bin itself is only read. Seeding formats an erased storage
# partition and saves the emulated Wi-Fi network "QEMU" unless
# --no-provision (setup.sh installs the LittleFS tool into .venv).
#   default  UART0 on this terminal; quit with Ctrl-A X
#   --ui     browser page at http://127.0.0.1:8077 (UI_PORT to change)
#
# Wi-Fi: the emulated access point "QEMU" bridges to QEMU user networking;
# the device's web server (port 80) is at http://127.0.0.1:8078 (HTTP_PORT
# to change). Pass your own -nic to replace this.

set -e

here="$(cd "$(dirname "$0")" && pwd)"
qemu="$here/qemu-src/build/qemu-system-riscv32"
flash="$here/.state/flash.bin"

ui=
provision=
while :; do
    case "$1" in
        --ui) ui=1; shift ;;
        --no-provision) provision=--no-provision; shift ;;
        *) break ;;
    esac
done
py=python3
[ -x "$here/.venv/bin/python" ] && py="$here/.venv/bin/python"
if [ $# -gt 0 ] && [ "$1" != "--" ]; then
    "$py" "$here/seed_flash.py" $provision "$1" "$flash"
    shift
fi
[ "$1" = "--" ] && shift
if [ ! -f "$flash" ]; then
    sed -n '3,17p' "$0" | cut -c3-
    exit 2
fi
if [ ! -x "$qemu" ]; then
    echo "$qemu missing: run ./setup.sh first" >&2
    exit 1
fi

nic="-nic user,hostfwd=tcp:127.0.0.1:${HTTP_PORT:-8078}-:80"
case " $* " in *" -nic "*|*" -netdev "*|*" -net "*) nic= ;; esac

if [ -n "$ui" ]; then
    exec python3 "$here/ui/server.py" --flash "$flash" -- $nic "$@"
fi
exec "$qemu" -M "blikachu,bootrom=$here/bootrom.bin" -nographic \
    -drive "if=mtd,format=raw,file=$flash" $nic "$@"
