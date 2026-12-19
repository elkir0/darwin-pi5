# The bench procedure of M3: the card of macOS, gesture by gesture

This is the procedure the mission asks for: what the author does, what the tools do, and what the
UART shows at each step. Every command is written to be pasted at the root of the repository on
the bench Mac, with the private `hil_tools/hil.env` in place.

The card of this procedure is **one card**: the 16 GB DarwinTV card of the bench, whose `TVOS` root
is the tvOS line's. Phase A uses it as it is; phase B overwrites it with the macOS image, so phase A
comes first, and the tvOS root has a file-level copy outside the repository
(`~/dev/darwintv-apple/backup/card-darwintv/{BOOT,TVOS}`) to put back.

## Phase A — the tvOS non-regression, on the real Pi 5 (30 minutes at most)

The card stays the one in the board; the loader and the kernel come over TFTP, as they did for every
boot of the driver and the display.

| # | Gesture | Command | What the UART shows |
|---|---|---|---|
| A1 | — | `hil_tools/hil setup` | nothing: it provisions the PiKVM's DHCP + TFTP and exits |
| A2 | — | `hil_tools/hil-deploy build/netboot/darwintv` | the file list, each checksum verified |
| A3 | — | `hil_tools/hil-uart --timeout 420 --no-stop` — **four seconds before** the plug is acted on | `@ready logs/uart_<ts>.log` |
| A4 | put the card in the Pi 5, say « carte en place, banc libre » | — | — |
| A5 | — | `hil_tools/hil-power cycle --wait-sd 0` | `RPi: BOOTSYS`, `Boot mode: NETWORK (02)`, the TFTP reads, `DarwinTV loader`, `Darwin Kernel Version 22.6.0` |
| A6 | — | — | `dtv_disk: disk0: master boot record: signature 0x55aa at byte 510`, `hfs: mounted TVOS`, `com.apple.xpc.launchd <Notice>: hello`, then the boot tasks |
| A7 | — | `hil_tools/hil-screen logs/screen_<ts>.jpg` | the image of the frame, if any |
| A8 | — | `hil_tools/hil-power off --wait-sd 0` | `reboot: Power down` or silence, then the plug is cut |

The non-regression is the diff of that capture against the last one of the card:
`LC_ALL=C diff <(sort logs/uart_20261207-075924.log) <(sort logs/uart_<ts>.log)` — the same 52
services reach `service state: running`.

## Phase B — the card of macOS

The image is written from the Mac, read back, and its two slices are checked by their SHA-256 before
the card leaves the reader.

| # | Gesture | Command | What you see |
|---|---|---|---|
| B1 | the card in the Mac's reader; `/dev/disk9` (or whatever `diskutil list` names it) | `diskutil list` | `disk9s1 BOOT`, `disk9s2 TVOS` |
| B2 | — | `diskutil unmountDisk /dev/disk9` | `Unmount of all volumes on disk9 was successful` |
| B3 | — | `sudo dd if=$HOME/dev/darwintv-apple/card/card-macos-5g-m7.img of=/dev/rdisk9 bs=8m` | about 5 GB written; `dd` is the one command of this procedure that needs `sudo` and a human at the keyboard |
| B4 | — | `sudo dd if=/dev/rdisk9 of=/tmp/card-readback.img bs=8m count=602` then `cmp -n 5047844864 /tmp/card-readback.img …/card-macos-5g-m7.img` | `identical`, and nothing said after it |
| B5 | — | `python3 -m tools.cardimage --verify /tmp/card-readback.img` | the table, and `a0dccdfb…` (p1) and `b455dfb1…` (p2), the two hashes the build printed |
| B6 | the card in the Pi 5, « carte en place, banc libre » | — | — |
| B7 | — | `hil_tools/hil setup` | nothing: the service is installed |
| B8 | — | `hil_tools/hil-deploy build/netboot/darwintv-macos` — the tree is built: the loader linked for 0x200000 with its `config.txt`, the firmware's tree, and `payload.bin` = `~/dev/darwintv-apple/card/payload-macos-pi5.bin` (37,246,112 bytes, the card's line) | the files published, each checksum verified |
| B9 | — | `hil_tools/hil-uart --timeout 400 --no-stop --send 'uname -a\r' --at 150 --send 'sysctl hw.pagesize\r' --at 170 --send 'vm_stat\r' --at 190 --send 'dtv-sysctl kern.dtv.disk.blocks_read\r' --at 215` — **four seconds before** the plug is acted on, and one capture only: `hil-uart` refuses to share the port with itself | `@ready` |
| B10 | — | `hil_tools/hil-power cycle --wait-sd 0` | `RPi: BOOTSYS` at +3 s, `Boot mode: NETWORK (02)` at +6 s, the TFTP reads at +15 s, `DarwinTV loader` at +40 s, `Darwin Kernel Version 22.6.0` at +41 s |
| B11 | — | — | `dtv_disk: disk0: master boot record: signature 0x55aa at byte 510`, the two entries it names, `dtv_disk: the root device is disk0s2: b(2, 512), 7759872 blocks`, `dtv root: … mounted read-write (dtv_cow=1, dtv_root_rw=1)`, `-sh-3.2#` |
| B12 | — | the capture of B9 types it | `>> sent` `uname -a`, its echo and its answer: `Darwin localhost 22.6.0 Darwin Kernel Version 22.6.0: … xnu-8796.141.3-…/BUILD/obj/RELEASE_ARM64_BCM2712` |
| B13 | — | the same capture | `hw.pagesize: 16384`, the `vm_stat` report, and `dtv-sysctl: kern.dtv.disk.blocks_read = …` |
| B14 | — | `hil_tools/hil-screen logs/screen_<ts>.jpg` | the console on HDMI, if the framebuffer is live |
| B15 | — | `hil_tools/hil-power off --wait-sd 0` | the plug cut |

Success is B12's two lines, B11's `the root device is disk0s2` and `hfs: mounted`/`dtv root: …
mounted read-write`, `dtv-sysctl` answering B13 (which needs `allow_static_exec` in the payload's
line: without it a static program of ours dies with `Killed: 9` and nothing else), the `dtv trap:
first …` lines if the fallback is taken, and B14's frame. Every wall is written down with its instruction,
its address and its cause, in `HIL_JOURNAL.md`.

## The neutral state each time

```sh
hil_tools/hil setup --uninstall
hil_tools/hil-deploy --empty
hil_tools/hil-power off --wait-sd 0
```

`hil setup --check` then reads `not-found`, the TFTP root is empty, and the plug is off: the state
`NEXT_TASK.md` calls neutral.
