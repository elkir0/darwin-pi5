# Boot profiles

A netboot lot's boot line is versioned in the repository, in `configs/macos-27/profiles/`,
instead of being typed by hand into the lab scripts.
Three profiles exist:

- `strict.conf` — **what a lot boots by default since 2026-12-26** (the author's decision). It is `daily.conf` with Apple's own
  security in place of our stand-ins: `dtvapplesec=255` more, `ipc_control_port_options` and `dtvsbcheck` less, and System
  Integrity Protection on in the payload (`--lp-sip0 0`). See [the protected start](#the-protected-start) below.
- `daily.conf` — the line of the `m27-hw-111` lot, each duplicate given once, with these changes
  since: `dtvmetal_auto=31` instead of the five lists of program names, `dtvgpu_reserve=512` and
  `dtvgpu_mem=1536` (what WindowServer keeps of the GPU), the GPU's queue and who waits for it
  (`dtvgpu_queue=1`, `dtvgpu_quick=3`, `dtvmetal_fence=1`), its long compute jobs in slices (`dtvgpu_slice=8`), frames swapped once submitted (`dtvmetal_early=1`), the pictures written back by the GPU (`dtvgpu_import=1`,
  `dtvmetal_gpuout=1`), the pace of the frames (`dtvfbpace=1`) and the three buffers they
  are flipped between (`dtvfbring=2`), of which only what changed is copied (`dtvfbdamage=1`), the login window's device (`dtvmetal_wrapper=1`), `dtvquiet=1` (fewer debug lines),
  the levels the display takes (`dtvhdmirange=1`), the display's own name (`dtvfbident=1`), the instructions
  every Mac has and the Pi 5 has not (`dtvisa=3`) and the chip's HEVC decoder (`dtvhevc=1`).
  It was the default until 2026-12-26; it is now the start that installs a new driver or program of ours, and the base of `strict`.
- `minimal.conf` — the smallest line that still boots to the desktop, to debug a lot whose
  daily line fails: no sound by HDMI, no governor, no EDID, no async commits, no limit on the
  GPU's memory, and none of the options that only measure or log.
  Every line says in its comment what it gives and how it is turned off; a line kept by
  judgment rather than by proof says `kept:`.

One option of the GPU's queue is in neither, as it gains nothing measurable: `dtvgpu_overlap=1` (`--set dtvgpu_overlap=1`; it
needs `dtvgpu_queue=1`, and does nothing without it). The GPU bins a job, that is sorts its triangles into the screen's tiles,
while it renders the job before, as Linux does. Off, absent or 0, a job starts when the one before is over. On the Pi 5 under a
film in a window of Safari (`m27-hw-213`, against `m27-hw-214` without it): 67 to 85 % of the jobs are binned that way, no error, but
only 40 to 100 us of a job's 1.9 ms are saved, and the desktop draws the same 54 to 58 frames a second. What it gives is in the queue's line of the kernel log (`dtv gpu: queue: ... binned beside another, ... us under
its render, ... waited for memory`) and, with `dtvgpu_prof=1`, at the end of each program's line (`beside N under U us starved S`).

The format is one argument per line (`name=value` or a bare word), `#` comments after the
argument or on their own line, and at most one `include NAME` at the top, under which `without NAME` leaves out
one argument of the included profile.
Order is kept, and a duplicate name is an error: `PE_parse_boot_argn` keeps scanning the
line after a `name=value` match (`pexpert/gen/bootargs.c`), so a duplicate would silently
take the last value — the `m27-hw-111` line carried `dtvfbcost=2` and `dtvfbcost=10`, and
the boot ran with 10.

## The protected start

`strict` runs Apple's AMFI, Sandbox, Quarantine, EndpointSecurity and AppleSystemPolicy, with System Integrity Protection on. It
gives 56 of the 59 answers of a Mac to `tools/bench/secparity`, is as fast as `daily`, and alone runs Visual Studio Code
(`m27-hw-274`, `-280`, `-281`). What stays lifted there is in [the list](security-debt.md): it is no Mac yet, so no account of
Apple's and no password that is used elsewhere.

**A new driver or program of ours is not installed by this start**: System Integrity Protection refuses to write it
(`m27-hw-276`). For a new update:

1. start once a lot of the everyday profile that carries it (`PROFILE=daily set.sh …`); its log says `dtv update: N files installed, 0 refused or failed`;
2. shut down, then start the `strict` lot that carries the same update: it says `is installed already`. WindowServer takes a new
   Metal module at this second start.

Programs that a person puts in `/Applications` are not concerned.

A disk of the installer has no `daily`. Its second way to start, *open*, is the line of `strict` with System Integrity Protection
lifted (`--lp-sip0 2`), and what `strict` refuses to write is written there. Until 2026-12-28 it was `daily`, called *everyday*: macOS
kept the Wi-Fi off in it, and an account whose first session was there had folders that `strict` refused to their own
programs (`m27-ssd-14`, `-16`).

## Long compute jobs

- `dtvgpu_slice=N` (0 without it, 8 in `daily`; 1 to 100 ms, needs `dtvgpu_queue=1`): a compute job of more than
  1,024 batches of 16 threads runs in slices of about N ms, and the jobs of the other programs pass between
  them. The first slice is 1,024 batches; each next one is sized by the time the last took. The limit of 2 s on a
  job is then a slice's. On the board (`m27-hw-223` against `m27-hw-224` without it), a WebGL picture beside long
  jobs goes from 28 to 50 images a second and its longest wait from 2.1 to 0.1 s, and the jobs take no longer. The
  kernel log says `slices on` at the start, and the line of a job (`dtv gpu: csd job`) says in how many it ran.

## The copy to the screen

- `dtvfbdamage=0|1|2` (0 without it): with `dtvfbring=1|2`, only the part of a frame that its
  screen buffer does not hold yet is copied, not the 8 MB of it. The argument is read by the
  kernel (`DtvV3D` then asks the GPU's driver what each job writes in a surface), by the framebuffer
  and, through the kernel, by the Metal driver, whose copy to the surface (`dtvmetal_gpuout=1`)
  shrinks too. `daily` has `1`. `2` compares each buffer with its frame, by the processor, and logs a line that
  starts with `dtvfbdamage=2:` for a difference: slow, for one lot that proves it on the board.
  With `dtvfbcost`, the `cost over` line ends with the share of the frame that was copied, and a
  line `damage:` counts why the others were copied whole. `kexts/README.md` has the rest. On the board, `2` found no
  difference in 6,358 partial copies of 14 minutes of use (`m27-hw-209`).

## The shaders kept on disk

- `dtvmetal_aircache=0|1` (0 without it, 1 in `daily`): with `dtvmetal_cache=1`, a shader's translation from Apple's form to Mesa's is
  kept beside the machine code Mesa makes of it. The first start with a new Metal module fills it; from the next one on WindowServer
  makes 9 pipelines that take time, 1.4 s in all, instead of 78 and 24 s (`m27-hw-212`, `m27-hw-207`).

## The surfaces of a screen recording

- `dtvmetal_ycbcr=0|1` (0 without it, 1 in `daily`): one texture on both planes of a Y'CbCr surface is a
  render target that takes RGB, which SkyLight asks for when the screen is recorded
  (`tools/gpu/metal/README.md`, "How a screen recording is drawn"); checked on the board without a recording.

## Restart and Shut Down

- `dtvpower=0|1|2|3` (0 without it, 3 in `daily`): with 1 "Restart" restarts the board, with 2 "Shut Down" turns it off, 3 is both
  (kernel patch 0232). The firmware boots again 1.7 s after a restart; after a shutdown the board's button wakes it. Without it the
  volumes are unmounted, the picture stays, and the kernel panics 30 s later. After a panic the board starts again by itself (below).

- `dtvwatchdog=0|5..15` (0 without it, 15 in `daily` and `strict`): the board starts again by itself that many seconds after a
  panic or after a core stopped taking interrupts, and two minutes later still when no thread of the kernel runs any more
  (kernel patch 0261, `kexts/README.md`, `DtvHardwareReset`). To read a panic on the screen, start with `dtvwatchdog=0`.
- `dtvwdogtest=1|2|3`, for the bench only, never in a profile: the kernel stops on purpose 120 s after the start, by a panic, a core
  held in its interrupt, or no thread call of ours any more.

## Rendering a line

```sh
python3 -m tools.bootline render daily                 # the profile's line, on one line
python3 -m tools.bootline render daily --set dtvgl=0   # replace in place, or append if absent
python3 -m tools.bootline render daily --unset dtvfan  # remove (an absent name is an error)
python3 -m tools.bootline render minimal --append dtvmetal_stats=2
python3 -m tools.bootline check                        # render every profile, report lengths
python3 -m tools.bootline diff daily @build/netboot/NAME/manifest.txt   # line against profile
```

A lot takes a profile through the lab scripts: `set.sh NAME PRELINK UPDATE` renders `strict` and turns System Integrity
Protection on, `PROFILE=daily set.sh NAME PRELINK UPDATE` renders `daily` with it lifted, `PROFILE=minimal` renders `minimal`, a fourth argument
`"name=value -name2"` sets and unsets on top, and `PROFILE=none` keeps the old hand-typed line.
`mk-pi5-set.sh` takes a complete line in `FULL_LINE` and then adds nothing of its own.

To turn an option off, set it to its off value (`--set dtvgl=0`), unset it (`--unset dtvfan`),
or edit the profile; each line's comment names its off switch.

## The bound of the line

`BOOT_LINE_LENGTH` is 1024 bytes with its NUL (`pexpert/pexpert/arm64/boot.h`), so a line of
1023 bytes passes and 1024 fails: over the bound, `render` exits 2 with the length, the
excess and the five longest arguments. From 960 bytes up it warns on stderr.
The `m27-hw-111` line was 922 bytes, and `daily` grew to 1,021 before the line was cut in two (kernel patch 0238).

`render --split` prints two lines. The first is the boot line, with the bound above: 493 bytes for `daily`. The second
holds the arguments that only the kernel and its kexts read (`KERNEL_ONLY` in `tools/bootline.py`); `tools.payload pack
--kernel-args` puts it in the device tree, `/chosen/dtv-kernel-args`, where it has no bound. The kernel looks at the second
when the first has no such argument, so one added to the first by hand wins. `sysctl kern.bootargs` shows the first only:
an argument that a program reads stays there, and a test keeps the two apart. A kernel older than `w87` reads one line:
`SPLIT=0 set.sh …`.

## Optional arguments not in the profiles

| Argument | Needs | Status | Effect |
|---|---|---|---|
| `dtvfbmodes=1`, or `2` with the Underscan slider | `dtvfbmode=1` | In `daily` (`m27-hw-109`), with the slider since `m27-hw-230` | Six display resolutions scaled by the HVS on one HDMI signal |
| `dtvscreen2=1\|2` | kernel `w107` or later, for the first display to stay the main one | In no profile yet: run on the board with no monitor on the port (`m27-hw-291` to `293`), a real monitor is to be tried | A second screen on the other HDMI port, with its own signal, its own list of resolutions and its hot plug (`DtvScreen`, `kexts/README.md`). Absent or `0`, nothing of it exists. `1`: the port is lit when a monitor is there. `2`, for the bench: with no monitor it is lit all the same, 1920x1080 at 60 Hz, and macOS is told of a display. It takes 99 MB of memory for good |
| `dtvscreen2_cob=1` | `dtvscreen2=1\|2` | In no profile, off without it | When the first screen leaves no part of the HVS's line buffer free, the buffer is shared out anew while the first screen runs, whose picture may break up; without it the second screen then stays off, with one line in the log |
| `dtvbt=1` | the payload packed with `--bluetooth` and the blob `cyw43455-bt` (`--blob cyw43455-bt=BCM4345C0.hcd`) | In `daily` since 2026-12-24 (`m27-hw-237`: macOS's Bluetooth is on and finds devices) | The Bluetooth half of the CYW43455 as `/dev/cu.BLTH` for macOS's own `bluetoothd` (`docs/research/2026-12-24-bluetooth.md`); off and silent without it |
| `dtvhidserial=1` | kernel `w116` or later, the bench's PiKVM on the debug UART, and `hil hid` | **In no profile, and never in a kit** | A keyboard and an absolute pointer whose reports come over the serial line (patch 0255): whoever holds the wires types and clicks, without a password |
| the blob `launchd-list` (`--blob launchd-list=FILE`) | kernel `w108` or later; `python -m tools.launchdlist APPLES.plist FILE`, from the plist of the macOS that starts | In the bench's lots since 2026-12-26 (`m27-hw-297`) | The services of `tools/guest-update/services.tsv` can be put to rest with System Integrity Protection on; without it launchd starts them again at each start |
| `dtvusb=apple sbc=0x800` | a prelink with Apple's USB stack (`docs/hardware/usb-apple-stack.md`) | In no profile; the whole desktop ran on it (`m27-hw-251`) | The board's USB controllers are driven by Apple's own stack: hubs, disks, audio, serial, whatever macOS has a driver for, plugged at will. `sbc=0x800` keeps Apple's SCSI disk driver from trimming the disk, which is not proved here |
| `vm_compressor=32` | kernel `w97` or later | Not in the profiles: macOS's swap is on without the argument | Goes back to the embedded platform's rule, where nothing is swapped (kernel patch 0242): to compare only |
| `dtvpcie_high=0` | — | Not in the profiles: `1` without the argument | Leaves RP1 the firmware's window on the RAM, where it may not reach 2 to 3 GiB (`docs/facts.md`): to compare only |
| `dtvunderscan=1` | `dtvfbmodes=1` | In `daily` by `dtvfbmodes=2`, which is both; `dtvunderscan=0` turns it off (`m27-hw-216`, `-230`) | Marks `TimingElements` overscanned and the display external, with an identity, so System Settings > Displays shows the Underscan slider, and scales the desktop into its centred destination rectangle with the HVS. macOS does not save the value (`docs/facts.md`); `tools/guest-update/display-keep`, in the updates from `u86` on, does |
| `dtvwifi=1\|2` | the payload packed with the blobs `cyw43455-fw`, `-nvram` and `-clm` | `2` in `daily` since 2026-12-27 (a WPA2 network joined from macOS's menu, and again by itself after a restart: `m27-ssd-05`, `-06`), `1` in `minimal` | The Wi-Fi of the Pi 5. `1`: an Ethernet card to macOS, joined by hand with `dtv-wifi`. `2`: a Mac's own Wi-Fi card, driven by macOS's Wi-Fi menu (`DtvAirController` and `DtvAirStation`, `kexts/README.md`); `dtv-wifi` then only shows the state and scans. Off and silent without it |
| `dtvwifi_sae=0\|1\|2` | `dtvwifi=2`, and a firmware of the chip that does SAE (7.45.234 does, 7.45.265 does not) | Not in the profiles: `1` without the argument, run on the board (`m27-ssd-08`); `2` was not | WPA3. `1`: a network of WPA3 alone is joined by SAE, and one that takes WPA2 too as WPA2. `2`: both by SAE. `0`: no WPA3, and a network of WPA3 alone does not show (`kexts/README.md`) |
| `dtvnet_open=0\|1\|2` | `dtveth=1` or `dtvwifi=1\|2` | `2` in `daily` since 2026-12-24, `0` without the argument | Selects the network guard mode (`kexts/DtvGraphics/dtv_netguard.c`, read once by `DtvEthernet`, `DtvWiFiInterface` and `DtvAir`; any other value is `0`). `0` (`local`): local network only. `1` (`open`): guard off, every Ethernet frame passes. `2` (`web`): local network plus global unicast IPv4/IPv6 except Apple's networks (`17.0.0.0/8`, `2620:149::/32`, `2a01:b740::/32`, `2403:300::/32`); outgoing UDP/53 DNS queries for Apple's domains/TLDs or malformed/compressed queries are dropped, TCP/53 and port 853 (DoT/DoQ) are refused, QUIC (UDP 443) and mDNS pass, tunnels stay refused ([`docs/web-access.md`](web-access.md)) |
