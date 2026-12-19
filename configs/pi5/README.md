# Raspberry Pi 5 boot configuration

## 1. Wire the debug UART

The Pi 5 primary debug UART is **UART10**, a PL011 at `0x107d001000`, on the
3-pin JST-SH connector between the microHDMI ports. It is **3.3 V only**.

| Debug connector pin | Signal | USB-UART adapter |
|---|---|---|
| 1 | RX (into the Pi) | adapter **TX** |
| 2 | GND | adapter **GND** |
| 3 | TX (out of the Pi) | adapter **RX** |

Do **not** connect VCC. Use 115200 8N1:

```sh
picocom -b 115200 /dev/ttyACM0
# or: minicom -b 115200 -D /dev/ttyACM0
```

## 2. Show the firmware log

Edit the EEPROM config:

```sh
sudo rpi-eeprom-config --edit
# add: BOOT_UART=1
sudo reboot
```

`config.txt` also sets `uart_2ndstage=1`.

## 3. The loader on the stock path of the firmware (measured on the bench)

Without an armstub, the EEPROM bootloader loads `kernel8.img` at `0x80000` and ignores
`kernel_address` (`HIL_JOURNAL.md`, the entry of 2026-12-05 23:20). The loader is built for that
address:

```sh
make -C bootloader BOARD=pi5 LOAD_ADDR=0x00080000 BUILD_NAME=sdcard \
    CROSS_COMPILE="$PWD/hil_tools/cross/bin/aarch64-linux-gnu-"
# -> bootloader/build/sdcard/loader8.img, copied to the boot volume as kernel8.img
```

`config-sdcard.txt` is the `config.txt` of that path. `config.txt` in this directory keeps
`kernel_address=0x200000` for the path with an armstub, where the loader runs where it is put.

The loader does not write to the SD card: it prints to the UART, then loads the payload
and hands control to it (`bootloader/README.md`).

## Expected output

Lines quoted from the first XNU boot on a Pi 5 (`HIL_JOURNAL.md`, 2026-12-06 04:46):

```text
DarwinTV loader
uart:    0x000000107d001000
cntfrq:  0x000000000337f980
ctr:     0x000000009444c004
mmfr1:   0x0000000010212122
isar0:   0x0000100010211120
pfr0:    0x1100000010111112
fdt:     model Raspberry Pi 5 Model B Rev 1.1
```

## 4. The card of the bench

The card prepared on 2026-12-06 holds a FAT32 boot volume with these files and an empty HFS+
volume for the root; `SD_CARD_README.txt` (in DarwinTV's archive) is the readme left on it, and
`HIL_JOURNAL.md` (08:10) the record of its preparation.

## If you see nothing

- Check the adapter is 3.3 V and TX/RX are crossed.
- Check the baud rate is 115200.
- Check `kernel=kernel8.img` in `config.txt`, and that the loader was built for `0x80000`.
- `DarwinTV: wrong load address; update EEPROM` means a loader built for another address than the
  one it runs at: rebuild it with the right `LOAD_ADDR`.
- With the network first in the EEPROM (`BOOT_ORDER=0xf12`), the SD card boots only once the
  network attempt has failed.
- Try `BOOT_UART=1` and `uart_2ndstage=1` to see whether the firmware itself is talking.
- The 40-pin header UART is on RP1 and is not the debug UART; do not use it for
  this loader.

## Updating without reflashing

The boot partition is FAT32. To update the loader, copy it as `kernel8.img` (section 3); to update
the kernel, copy `payload.bin`, which `config-sdcard.txt` loads as a ramdisk at `0x06000000`. For a
network boot, `hil_tools/hil-deploy` replaces the files of the bench's TFTP root instead
(`docs/network-boot.md`).
