#!/usr/bin/env python3
"""Boot a flash image (read-only) and wait for an expected line on UART0.

Usage: test_boot.py FLASH.bin EXPECTED [TIMEOUT_S]
"""

import selectors
import subprocess
import sys
import time
from pathlib import Path

QEMU = Path(__file__).resolve().parents[1] / "qemu-src/build/qemu-system-riscv32"


def main():
    if len(sys.argv) not in (3, 4):
        sys.exit(__doc__)
    flash, expected = sys.argv[1], sys.argv[2].encode()
    deadline = time.monotonic() + (float(sys.argv[3]) if len(sys.argv) == 4 else 10)
    proc = subprocess.Popen([str(QEMU), "-M", "blikachu", "-nographic", "-drive",
                             f"if=mtd,format=raw,readonly=on,file={flash}"],
                            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE)
    out = b""
    try:
        sel = selectors.DefaultSelector()
        sel.register(proc.stdout, selectors.EVENT_READ)
        while expected not in out and time.monotonic() < deadline:
            if sel.select(timeout=0.2):
                chunk = proc.stdout.read1(4096)
                if not chunk:
                    break
                out += chunk
    finally:
        proc.kill()
        proc.wait()
    sys.stdout.write(out.decode(errors="replace"))
    if expected not in out:
        sys.exit(f"\nFAIL: {expected.decode()!r} not seen")
    print(f"\nPASS: {expected.decode()!r}")


if __name__ == "__main__":
    main()
