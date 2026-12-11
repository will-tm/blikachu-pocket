# QEMU machine: remaining work

## Not modelled

- USB device controller (`0x20072000`): CDC ACM shell, UF2 mass storage,
  DFU. Only the core soft reset completes. Needed for the shell
  (`wifi_cred`, `mkfs`, `ota`, `emu`) and USB updates; export to the host
  over USB/IP, as unfr0zen does for the diamond3.
- I2C0/I2C1 and the LSM6DSV16X IMU at 0x6a.
- Watchdog and timers at `0x2000a500`: registers only, a watchdog expiry
  never resets the chip.
- RTC and HBN timers, deep-sleep wake sources.
- Security engine beyond SHA-256/224 (AES, PKA, TRNG): registers only.
- Timing: flash, PSRAM, SPI and DMA complete instantly.

## Wi-Fi

- RSSI reads +20 dBm in the firmware: the RX vector layout (`+0x3c` to
  `+0x50` of an RX entry) is not known; the words at `+0x3c` and `+0x40`
  must stay as they are for data frames to be delivered.
- Station power save: the access point sends at once instead of buffering
  for a dozing station and setting its TIM bit.
- Block ack and A-MPDU, QoS/WMM, more than one station, other access
  points in scan results, channel selection (frames are accepted on any
  channel).
- Remote play (WebSocket) and OTA over Wi-Fi are untested in QEMU.

## Values to confirm on hardware

- MAC register reset values at `0x24b00000`-`0x24b00200` (`0x0e4`, `0x0d8`
  and the hardware-feature bits in `0x004` are chosen to satisfy the MAC
  software's checks).
- RX status bits (`+0x54`: 13 received, 25 key hit with the index in 24:15,
  decryption type in 6:2).
- The 512-byte eFuse array (`-M blikachu,efuse=FILE`): chip info, trims,
  MAC address.
- W25Q512JV SFDP table (from the datasheet) and the HyperRAM ID/CR0 values.
- XTheadP: `MAXW` (funct7 `0x79`, funct3 0) is decoded by its place in the
  RVP 0.9.x encoding map, not from the specification text.

## Tooling

- An MCP server for agents (screenshots, buttons, console, QMP), as in
  unfr0zen's `ui/mcp_server.py`.
- Host-side ROM upload while the firmware is not running (the UI uploads
  through the device's web server, so it needs the firmware on Wi-Fi).
