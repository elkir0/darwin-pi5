# Test rig inventory

The actual bench, measured on 2026-12-05 with `hil_tools/` (UART logs in
`logs/`, gitignored). The tools and their safety rails are described in
`hil_tools/README.md`; the running log of experiments are in `HIL_JOURNAL.md`
at the repository root (both outside the documentation site).

```text
Mac (build host) ── WiFi ──► PiKVM "pikvm" (Pi 4) ── USB ──► FT232R ──► Pi 5 debug UART (3.3 V, 115200 8N1)
      │                                │ └──────────── HDMI capture stick ◄────── Pi 5 HDMI1
      │                                └── eth0 192.168.77.1/24 ── direct cable ──► Pi 5 Ethernet
      │                                    (dnsmasq: DHCP + TFTP, root /srv/tftp)
      └── WiFi ──► Kasa HS100 (alias in hil.env) ──► Pi 5 USB-C power
```

## Board (DUT)

| Item | Value |
|---|---|
| Model | Raspberry Pi 5 Model B Rev 1.1, **4 GB** |
| Board revision | **`c04171`** (bootloader log: `boardrev c04171`; the 8 GB board is `d04171`) |
| Serial | eight hexadecimal digits in the bootloader log, unique to the board; kept out of the tree |
| RAM | 4 GB: `SDRAM_CONFIG: 15`, `Initialising SDRAM rank 2 total-size: 32Gbit`, `DDR 4267 Mbps dual-rank:1` |
| EEPROM / bootloader | `086b83e3`, 2026/05/26 16:01:25, `BUILD_TIMESTAMP=1779807685`, `EEPROM ID 0xef4015` |
| EEPROM config | `BOOT_UART=1`, `POWER_OFF_ON_HALT=0`, `BOOT_ORDER=0xf461` → **`0xf12`** for network boot |
| Power supply | Official USB-C, PD contract read by the bootloader: 5000 mV / 5000 mA |
| Cooling | Active fan |
| Storage | **No SD card during bring-up**: the NasPi card (Debian 13, NAS services) is removed to protect it. First boot from **TFTP**. |
| Ethernet | Direct cable to the PiKVM `eth0`, 1 Gbit/s |

## Serial

| Item | Value |
|---|---|
| Adapter | Waveshare FT232R (`0403:6001`), plugged on the PiKVM |
| Device | `/dev/ttyUSB0` on the PiKVM; stable name `/dev/serial/by-id/usb-FTDI_FT232R_USB_UART_<serial>-if00-port0` |
| Chip | FT232R (not a Debug Probe) |
| Baud | 115200 8N1 verified; 460800/576000 untested |
| Voltage | 3.3 V only, no VCC |
| Connector | 3-pin debug connector (UART10, PL011 at `0x107d001000`) |
| Reader | `hil_tools/hil-uart`: `pyserial` 3.5 on the PiKVM, lines timestamped on the Mac |

## HDMI

| Item | Value |
|---|---|
| Capture | MS2109/MS2130 stick (`345f:2130`) on the PiKVM, 1080p, hardware JPEG snapshots |
| Input | The connector the firmware calls HDMI1: `display: DISP0: HPD=0 EDID=none #0 DISP1: HDMI HPD=1 EDID=ok #2` |
| Snapshot | `hil_tools/hil-screen` (`GET /api/streamer/snapshot`, ustreamer socket as fallback) |
| No signal | The stick streams black with the Pi 5 off or halted: the verdict comes from the image, not the stream state |

## Power control

| Item | Value |
|---|---|
| Smart plug | TP-Link Kasa HS100, firmware 1.2.6; its alias (with a trailing space) and MAC are in `hil_tools/hil.env` |
| Command | `hil_tools/hil-power <on\|off\|cycle>` (`python-kasa`, local port 9999) |
| Identity check | Alias **and** MAC compared before every action; two other HS100 are on the LAN and must never be driven |
| Cycle time | 3 s minimum off (PMIC `DA9091` discharge); `--off-for` to wait longer |
| Measured | Power-on → first UART line (`RPi: BOOTSYS`): +3.14 s and +3.19 s; → `RPi: BOOTLOADER`: +6.27 s and +6.32 s |
| SD OS running | `cycle`/`off` first run `sudo -n poweroff` over SSH and wait for `reboot: Power down` on the UART |

## HIL controller

| Item | Value |
|---|---|
| System | Pi 4 under PiKVM, Arch Linux ARM aarch64, kernel `6.12.105-1-rpi`, `kvmd 4.213-1`, Python 3.14.7 |
| Address | a private address on `wlan0` (default route, metric 50), kept out of the tree; `vcgencmd get_throttled` = `0x0` |
| API | `https://<PiKVM address>/api/…`, Basic auth, self-signed certificate |
| SSH | `root`, dedicated key `~/.ssh/darwintv_hil_ed25519`, bench-private `~/.ssh/darwintv_hil_known_hosts`, multiplexed |
| Filesystem | `/` read-only; `rw` / `ro` to switch. The key, the network file and the service persist across `ro` and reboots |
| Direct link | `eth0` static `192.168.77.1/24`, no gateway, no DNS, configured even without carrier |

## Build host

| Item | Value |
|---|---|
| Mac | Apple M4 (10 cores), 16 GB, macOS 27.0.1, on WiFi (10–35 ms to the PiKVM) |
| Cross compiler | `hil_tools/cross/bin/aarch64-linux-gnu-*`: Android NDK clang 19 / lld 19, freestanding only |
| QEMU | 11.1.0: `make qemu` prints the loader banner on `raspi4b` |
| Python | project `.venv` (`./scripts/bootstrap.sh`, Python 3.15); bench venv `hil_tools/.venv` (3.12, `uv`) |

## Network boot

| Item | Value |
|---|---|
| Server | dnsmasq 2.93 on the PiKVM, unit `darwintv-netboot.service`, bound to `eth0` only |
| DHCP | `192.168.77.10`–`192.168.77.50`, no router, no DNS server option |
| TFTP root | `/srv/tftp` (read-only root filesystem; `hil-deploy` switches to `rw` for the copy) |
| Tree | `config.txt`, `kernel8.img` (the loader), `bcm2712-rpi-5-b.dtb`, later `payload.bin` |
| `BOOT_ORDER` | `0xf12`: network, SD, restart |
| `TFTP_PREFIX` | Not set (only `BOOT_ORDER` may be written): the firmware asks for `<serial>/…` first |
| Deploy | `hil_tools/hil-deploy build/netboot/darwintv` |

## Safety checklist

- [x] 3.3 V adapter, no VCC on the debug connector.
- [x] Thermal solution fitted.
- [x] No `dd`, no partitioning: nothing writes to the Pi 5 SD card.
- [x] The TFTP root never contains `pieeprom.bin`, `recovery.bin` or `boot.conf`.
- [ ] Known-good fallback: with the NasPi card removed there is none; with
  `BOOT_ORDER=0xf12` a failed network boot just restarts the bootloader loop.
  Inserting the NasPi card restores the SD fallback.
- [ ] EEPROM recovery (`rpiboot` / recovery image) not exercised on this bench.

See `docs/safety.md`.
