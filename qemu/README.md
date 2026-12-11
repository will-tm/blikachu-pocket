# BLikachu Pocket QEMU

QEMU machine (`-M blikachu`) that boots the BLikachu Pocket's flash image
unmodified: the BL618's XuanTie E907 core, its CLIC, and the board around it.
The QEMU changes live in `patches/`, applied onto QEMU v11.0.0.

## Build

```sh
./setup.sh      # clones QEMU into qemu-src/, applies patches/, builds
```

After pulling new patches: `rm -rf qemu-src && ./setup.sh`.

## Run

```sh
./run.sh ../firmware/build/factory.bin        # UART0 on the terminal, Ctrl-A X quits
./run.sh --ui ../firmware/build/factory.bin   # browser page at http://127.0.0.1:8077
./run.sh --ui                                 # later runs: same working flash
```

The machine runs from `.state/flash.bin`, a 64 MiB working copy of the flash
that keeps the firmware's writes (LittleFS, saves, updates). The first run
seeds it from the given image; `FLASH_FRESH=1` re-seeds it. The given image is
only read. Seeding formats the erased 8 MiB storage partition as the
firmware's LittleFS and saves the Wi-Fi network below in slot 0
(`--no-provision` skips this).

## Wi-Fi

The machine's Wi-Fi MAC talks to an emulated access point: SSID `QEMU`,
WPA2-PSK, passphrase `blikachu`, channel 6. The firmware scans, associates,
runs the WPA2 handshake and gets `10.0.2.15` by DHCP from QEMU user
networking. Its web server (ROM manager, firmware update) is forwarded to
http://127.0.0.1:8078 (`HTTP_PORT` to change); the UI links to it. Passing
your own `-nic` replaces this, for example to forward more ports:

```sh
./run.sh --ui -- -nic user,hostfwd=tcp:127.0.0.1:8078-:80,hostfwd=tcp:127.0.0.1:8023-:23
```

The page shows the LCD in the device, takes the buttons by click or keyboard
(arrows, X = A, Z = B, Enter = START, Shift = SELECT; each drives its GPIO
low), lists board lines and streams UART0. "add ROMs" (or dropping files on
the device) uploads any number of ROMs, one after another, through the
device's own web server once it is on Wi-Fi.

## Boot

The machine boots the chip's own BootROM, `bootrom.bin`: openbouffalo.org's
dump of a BL618M65 (`bl618_m61_2350.bin`, datecode 2350, SHA-256
`c9ad1dc5...9092c`), passed as `-M blikachu,bootrom=FILE`. It reads the boot
configuration from eFuse, checks the boot header, hashes the image with the
security engine and starts it, or enters ISP. MCUboot starts the application through a chip reset
(`GLB_SWRST_CFG2`), with the entry point kept in the always-on HBN registers.

## Hardware model

| Block | Address | State |
| --- | --- | --- |
| E907: RV32IMAFC, XThead*, CLIC mode, packed-SIMD subset (XTheadP) | | modelled |
| ECLIC | `0xe0800000` | modelled |
| CLINT timer (1 MHz) and software interrupt | `0xe0000000` | modelled |
| OCRAM + WRAM, non-cacheable and pre-remap aliases | `0x62fc0000`, `0x22fc0000`, `0x60fc0000`, `0x20fc0000` | RAM |
| Retention RAM, HBN registers | `0x20010000`, `0x2000f000` | kept across resets |
| PSRAM, 4 MiB, controller | `0xa8000000` (and `0x88000000`), `0x20052000` | RAM, HyperRAM configuration |
| W25Q512JV via SF_CTRL: XIP, commands, SFDP, program/erase | `0xa0000000` (and `0x80000000`), `0x2000b000` | modelled |
| Security engine: SHA-256/224 | `0x20004000` | modelled (other engines: registers only) |
| Core ID word (E907) | `0xf0000000` | ROM |
| GPIO (GLB), buttons, power latch, chip reset | `0x20000000` | modelled |
| SPI0 + ST7789V 240x240 (D/C 26, reset 27, TE 20, RAMCTRL byte order) | `0x2000a200` | modelled |
| DMA0 | `0x2000c000` | memory/peripheral writes; GPIO FIFO writes complete in real time |
| UART0 / UART1 | `0x2000a000`, `0x2000a100` | modelled |
| eFuse controller | `0x20056000` | power-on autoload and read cycle; boot config (log off), MAC, PSRAM info and trim, RC32K and GPADC trims, or `-M blikachu,efuse=FILE` |
| PWM0: backlight (ch 0) | `0x2000a400` | modelled |
| GPIO FIFO (wire out): buzzer on GPIO14, sound in the UI | `0x20000afc` | modelled |
| GPADC: battery on GPIO10 (`battery-mv`) | `0x2000f90c`, `0x20002000` | modelled |
| Charger pins (`usb-power`), power latch (GPIO19/33) | | modelled |
| RF calibration (LO counter, estimators) | `0x20001000` | modelled for calibration |
| Wi-Fi MAC (RivieraWaves NX), interrupt controller | `0x24b00000`, `0x24910000` | modelled, with the emulated access point |
| USB device | `0x20072000` | soft reset only |
| I2C, others | | registers read back writes |

`-d unimp` logs the first access to each register of the unmodelled blocks.

## Tests

Hello world (Zephyr `samples/hello_world` for the board, packed with the
project's BFNP tool):

```sh
cd ../firmware && source .venv/bin/activate
export ZEPHYR_BASE=$PWD/deps/zephyr
west build -b blikachu_pocket/bl618m05q2i -d ../qemu/.work/hello \
    deps/zephyr/samples/hello_world --no-sysbuild -p -- -DBOARD_ROOT=$PWD
python3 tools/bflb_whole_img.py ../qemu/.work/hello/zephyr/zephyr.bin \
    ../qemu/.work/hello-whole.bin
cd ../qemu
tests/test_boot.py .work/hello-whole.bin "Hello World! blikachu_pocket"
```

The product firmware to the menu (read-only, no working copy):

```sh
tests/test_boot.py ../firmware/build/factory.bin "menu ready" 40
```
