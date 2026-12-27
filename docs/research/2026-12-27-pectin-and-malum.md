# Pectin and Project Malum on 26 December
<!-- SPDX-License-Identifier: MIT -->

Read in the night of 2026-12-26: [Pectin](https://github.com/Cosmo/pectin) from `8faf196` to `76cb1c7` (18 changes, most of them on the Wi-Fi, the Bluetooth port and the HDMI sound, several by Fynn Hicken), and
the open requests of both projects. [Project Malum](https://github.com/Cam396/ProjectMalum) has published nothing since `9e7ee669`.
Each fault was looked for in our code before anything was written.

## Taken

| What | From | Here |
| --- | --- | --- |
| A network that hides its name: found by its address, asked for by its name, joined again at the start | Pectin `7b9528a`, `250624d`, `76cb1c7` | `dtv_cyw43455.c`, `dtv_wcl.c` (`dtvwifi=2`) |
| A card whose firmware halts is started again; ours stopped the driver until the next start of the machine | Pectin `0a64020` | `dtv_cyw43455_restart()`, for both forms of the card; three times in a row at most, where Pectin has no bound |
| A frame of more than 512 bytes goes in one transfer and not in two; no rest of 1 ms while frames move; the level read every 5 to 15 s and not every second | Pectin `e46f20b` | the same file |
| The frames sent to a group are given to macOS: IPv6's router advertisements, Bonjour | Pectin, already at `8faf196` | `station_settings()` |
| A Bluetooth packet is kept whole when macOS closes or flushes the port, on both sides of the wire; a reader that gives room back wakes the driver | Pectin `9339450`, `122fbc9` | `dtv_bt.c`, `DtvBluetooth.cpp`; two faults of our own found on the way |
| The Ethernet PHY of a Compute Module 5, at MDIO address 0 | Malum, request 51 | `dtv_gem.c`: 1 first, then 0 |
| A disk whose firmware leaves the console's UART alone does not hang the loader | Pectin, issue 70 | `bootloader/src/pl011.c` |
| A slip of the hand in the installer costs a question and not the whole run | Pectin, issue 62 | `tools/installer/cli.py`, `drives.py`, `image.py` |

All of it passes on the host. On the board (`m27-hw-296`, `-297`) the three drivers come up as before and the Wi-Fi hears the networks. No hidden network, no halted card and no interrupted Bluetooth packet was met there.

## Theirs, not ours

- **The interrupt of the Wi-Fi card registered at each scan** (Pectin `821a4f3`): ours is registered once.
- **Nothing sent during a scan, several scans in one join, a wrong password tried again** (`83730c0`, `092d0c1`, `210d1ff`): our scan runs beside the traffic, a join starts none, and the handshake is not begun again.
- **The HDMI sound on a D0 chip** (`e10faa1`, `adf033b`): our numbers come from the revision that the display's registers give, not from the firmware's tree.
- **A panic when an emulated `ldapur` or `stlur` reaches a device** (Pectin 71, Malum 58): ours makes the access at the program's own address, after a look at the page's rights and memory type.
- **5 vertex buffers a draw** (Malum 55): ours takes 16. **16 GB seen as 7** (Malum 53): the loader reads the size from the firmware.

## To take next

| What | From | Why not now |
| --- | --- | --- |
| An NVMe disk behind a PCIe switch | Pectin, issue 69 | some 200 lines, and no such disk on our bench |
| A bound on the kernel's own wait for a UART that never empties | found while reading issue 70 | a kernel patch of a few lines; our disks set the UART up |
| The line of the console's interrupt on a Pi 5 of revision 1.0 | read in `bcm2712d0.dtbo` | our board is a D0: it cannot be tried |
