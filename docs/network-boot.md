# Network boot over Ethernet

Both the Pi 5 and the build host are wired, so the fastest hardware loop is **TFTP network boot**:
no SD card removal, no USB cable to a phone, no flashing. Change `payload.bin` on the host,
power-cycle the Pi, and the EEPROM bootloader fetches the files over Ethernet.

On the Pi 4 and Pi 5, network boot is implemented in the **second-stage bootloader in the EEPROM**
(not in the ROM). Update the EEPROM first:

```sh
sudo rpi-eeprom-update
sudo rpi-eeprom-config --edit
```

## 1. EEPROM settings

For a network-first boot with an SD fallback:

```ini
BOOT_ORDER=0xf12
BOOT_UART=1
TFTP_IP=192.0.2.103
TFTP_PREFIX=1
TFTP_PREFIX_STR=darwintv/
```

`BOOT_ORDER` is read right to left: `2` = NETWORK, `1` = SD, `f` = RESTART. So this tries network,
then SD, then loops.

- `TFTP_IP` is the **build host's** address. It overrides the DHCP server address, so you can keep
  your router as DHCP and run `tftpd-hpa` on the PC.
- `TFTP_PREFIX=1` + `TFTP_PREFIX_STR=darwintv/` keeps the files in a fixed directory.
- `TFTP_PREFIX=0` is the default and prefixes the request with the **board serial number**, not
  the TFTP root. `2` uses the MAC address. If the prefixed file is not found, the firmware may
  clear the prefix and retry the root (verify on your firmware revision).
- `BOOT_UART=1` prints the bootloader log on the debug UART.

Apply and reboot:

```sh
sudo rpi-eeprom-config --edit    # edit and apply; then reboot
# or: sudo rpi-eeprom-config --apply boot.conf
sudo reboot
```

Verify with `sudo rpi-eeprom-config`.

On the HIL bench (`hil_tools/`) these values are not applied as a whole: `--apply` replaces the
whole configuration, and `TFTP_IP` must be a host that answers. The PiKVM's dnsmasq answers DHCP
with its own address and serves the TFTP root, so only `BOOT_ORDER` changes, and the tool checks
that the bootloader is up to date and that nothing else differs before it writes:

```sh
hil_tools/hil eeprom check          # read-only
hil_tools/hil eeprom apply --yes
```

### Without an operating system on the board

The bootloader also updates itself from the TFTP root (done on the bench on 2026-12-27, `uart_20261227-073617`). Take the image of the release that
the board has (its `BUILD_TIMESTAMP` is on the UART) and Raspberry Pi's two tools from
[rpi-eeprom](https://github.com/raspberrypi/rpi-eeprom), change the configuration that the board has, and nothing else in it:

```sh
rpi-eeprom-config --config boot.conf --out pieeprom.upd pieeprom-2026-05-26.bin
rpi-eeprom-digest -c 2712 -i pieeprom.upd -o pieeprom.sig
```

Serve the two files with a `config.txt`, start the board by the network, wait for `EEPROMs updated. Rebooting`, and **take them away at once**. Do not cut
the power meanwhile: a board whose EEPROM is half written needs `recovery.bin` on an SD card.

The bench has `BOOT_ORDER=0xf2461` since then: card, NVMe, USB, network. A disk of the installer starts by itself; the lab's disk, which has no
partition that the firmware reads, still starts by the network, 25 s later than before.

## 2. Build the TFTP tree

```sh
make loader BOARD=pi5
make fetch-dtb
make netboot
# -> build/netboot/darwintv/{config.txt,kernel8.img,payload.bin,bcm2712-rpi-5-b.dtb?}
```

`configs/pi5/config-netboot.txt` is used as `config.txt` when a payload exists; the first M1 boot uses `configs/pi5/config-netboot-nopayload.txt` (no `ramfsfile`), so the firmware does not look for a missing payload. The firmware normally loads `bcm2712-rpi-5-b.dtb`; `make fetch-dtb` downloads `bcm2712-rpi-5-b.dtb` from the Raspberry Pi firmware repository and verifies its git blob SHA; `make netboot` includes it. This is unverified on Pi 5 firmware.

```ini
kernel=kernel8.img
kernel_address=0x200000
ramfsfile=payload.bin
ramfsaddr=0x08000000
uart_2ndstage=1
framebuffer_width=1920
framebuffer_height=1080
framebuffer_depth=32
```

The M1 loader does not read `payload.bin` yet; the network boot still proves the firmware → loader
→ UART path. M2 adds the payload handoff.

## 3. Serve it

### The HIL bench

The PiKVM serves the tree: `hil_tools/hil setup` installs its static `eth0` and a dnsmasq that
answers DHCP and TFTP on that link only (root `/srv/tftp` by default), and `hil-deploy` publishes
into it over SSH, checksums verified:

```sh
hil_tools/hil setup                              # once; idempotent
hil_tools/hil-deploy build/netboot/darwintv      # the whole tree
hil_tools/hil-deploy status --log 20             # TFTP root, service state, dnsmasq lines
```

`hil-deploy` publishes at the root of the TFTP tree, which is where `configs/pi5/config-netboot.txt`
expects to be served (no `TFTP_PREFIX` in the EEPROM). `hil_tools/README.md` is the reference.

### Option A: `tftpd-hpa` (keep your router as DHCP)

```sh
sudo apt-get install tftpd-hpa
sudo mkdir -p /srv/darwintv-tftp/darwintv
sudo cp -r build/netboot/darwintv/. /srv/darwintv-tftp/darwintv/
```

On Debian/Ubuntu, `/etc/default/tftpd-hpa`:

```ini
TFTP_USERNAME="tftp"
TFTP_DIRECTORY="/srv/darwintv-tftp"
TFTP_ADDRESS=":69"
TFTP_OPTIONS="--secure --create"
```

```sh
sudo systemctl restart tftpd-hpa
tftp localhost -c get darwintv/config.txt   # smoke test
```

### Option B: `dnsmasq` (DHCP + TFTP on the PC)

Use this only if the PC can be the DHCP server for the Pi's segment:

```ini
interface=eth0
dhcp-range=192.168.50.100,192.168.50.200,12h
enable-tftp
tftp-root=/srv/darwintv-tftp
```

Run it, point the Pi at the PC's address, and use `BOOT_ORDER=0xf12`.

## 4. The loop

On the HIL bench:

```sh
make loader BOARD=pi5 CROSS_COMPILE="$PWD/hil_tools/cross/bin/aarch64-linux-gnu-"
make fetch-dtb
make netboot
hil_tools/hil-deploy build/netboot/darwintv
hil_tools/hil run --timeout 90     # UART capture, power cycle, HDMI snapshot
```

`hil run` exits 0 when its `--expect` text (default `DarwinTV loader`) appears in the UART
capture; `hil-power` and `hil-uart` do the power cycle and the capture one at a time.

TFTP is a stop-and-wait protocol, so the transfer is **not** line-rate. The 15 MB payload time
has not been measured on this Pi/firmware; treat any "about one second" claim as unverified and
record the measured time in `docs/facts.md` after the first boot. The SD card is only a fallback.

## 5. Troubleshooting

```sh
sudo tcpdump -i eth0 -nn port 67 or port 69
```

- See DHCP but no TFTP: `TFTP_IP` missing/wrong, or the firewall blocks UDP/69.
- TFTP `file not found`: check `TFTP_PREFIX` and the directory name; files must be readable by the
  `tftp` user.
- TFTP works but the loader does not start: check `kernel=kernel8.img` and `kernel_address`.
- Nothing on UART: `BOOT_UART=1`, adapter 3.3 V, TX/RX crossed, 115200.
- Network boot fails every time: `BOOT_ORDER=0xf12` falls back to SD; keep a known-good SD.

## 6. Why this beats a card reader

- no card removal or wear,
- the host is the source of truth; one `rsync` updates the tree,
- the same loop can run from a self-hosted CI runner,
- the SD slot stays free for the persistent root (M4b).

## 7. HTTP boot

The Pi 5 EEPROM also supports HTTP boot (`BOOT_ORDER` mode `0x7`), which downloads `boot.img` and
`boot.sig`. That is aimed at signed firmware images, not a custom XNU payload; use TFTP for
DarwinTV.
