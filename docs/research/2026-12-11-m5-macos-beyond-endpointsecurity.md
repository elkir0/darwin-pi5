---
title: M5 — beyond EndpointSecurity, the HFS+ of macOS, and what WindowServer asks
date: 2026-12-11
kind: research
sources: this repository; the macOS 13.5 (22G74) root and collection read locally (never committed); QEMU 11.1.0 `virt,gic-version=2 -cpu cortex-a76`; the bench of this mission, `tools/qemuboot` and `~/dev/darwintv-apple/m5/`
confidence: every claim is tagged [VERIFIED: source], [CLAIM: who, where] or [SPECULATION: reasoning]
---

# M5: what the mission asked, what the bench said

## Resume

*The single state of the mission. Read this first after an interruption; update it after every batch.*

- **Started** 2026-12-11 13:53 AST. **Limit** 8 h: 21:53 AST. **Stabilisation** (docs, `make check`,
  commits, neutral bench) from 20:53 AST.
- **Last tier passed:** palier 0, palier 2 (the gate and the closure measure), palier 1 (to the wall of the
  event streams) and palier 3 as far as QEMU and the cache go; palier 4 (the board) **not run**, by the
  author's word of 2026-12-11 (the Pi 5 and the KVM serve elsewhere); palier 5 (this documentation) in
  its last hour.
- **Proofs:** the gate `~/dev/darwintv-apple/m5/work/m5-gate3b.log`; the 30-minute multi-user boot
  `m5-mu-long.log`; the four-CPU boot `m5-mu-smp4.log`; the closure panic `m5-es-closure3.log`; the
  walls' logs in the table of palier 1.
- **Walls, exact:** (5) `launchd` refuses every event stream, `rootless_check_trusted` is `ENOSYS`
  (Q109); (6) the kernel FIPS self-test of corecrypto's kext, `-2074` (Q110). Both need the author.
- **Next command**, if the author lifts the walls: boot `root-mac-v14.img` (or `scripts/mkroot-macos.sh
  --extra configs/macos-root --neutralise-endpointsecurity …`) with `python -m tools.qemuboot card … --multiuser
  --line-append "dtvcrash=1 dtvsample=WindowServer" --fb 1920x1080`, then `tools.qemufb read`.

## Palier 0 — the QEMU boot in the repository, and the baseline

- [VERIFIED: `tools/qemuboot/`, `tests/test_qemuboot.py` (20 tests, no Apple byte, no QEMU)] The four
  throw-away runners of M1 to M4 (`~/dev/scratch/m4/{run,cardboot,gateboot,mockboot}.py`) are one package:
  `python -m tools.qemuboot card|root|mock NAME …`. Paths are the repository's or arguments, the
  machine is always `-nic none`, and every log opens with a `# ` provenance header written before the
  first guest byte: the kernel's, the image's and the loader's size and SHA-256, the phys base, the
  command line, the QEMU argv, and every `--tag KEY=VALUE` (the experiments tag
  `endpointsecurity=NEUTRALISED` or `required`). One difference from the runners it replaces, found
  at the first boot: QEMU 11.1.0's own device tree has no `reserved-memory` node, so the
  `ramdisk@90000000` node the old `make_dtb` inserted was silently never inserted; the tool says so in
  a comment and does the same (the payload's ADT tells the kernel where the RAM disk is).
- [VERIFIED: `~/dev/darwintv-apple/m5/work/m5-base-multiuser.log`, `.meta.txt`] **The multi-user
  baseline dies where M3's did.** Kernel `m3-hfs5` (`2cf629c6…`, the tvOS HFS+ prelinked), card
  `card-macos-5g-m7.img` (`835db319…`), the card's line without `-s` plus `launchd_log_serial=1`,
  EndpointSecurity **required**: the boot tasks `data-protection` … `auearlyboot`, `EndpointSecurity`
  in the order of `m3-mu1.log` (`cmp` of the two task lists: identical), `endpointsecurityd: Timed out
  waiting for EndpointSecurityDriver to appear (30.000000 seconds)`, `Boot task failed: EndpointSecurity
  - exited due to exit(242)`, `userspace panic: boot task failure` at launchd's 34.5 s.
- [VERIFIED: `m5-base-gate.log`] **The gate wall of M4 is the same wall.** The committed prelinker,
  `--anchor 0xfffffff007b00000` (the placement M4's gate payload shows: `__PRELINK_TEXT` at
  0xfffffff007b00000, size 0x2dc000; the default anchor, the empty placeholder at 0xfffffff004004000,
  is refused by `tools.payload`), the padded kernel of M4: `Kext
  com.apple.AppleFSCompression.AppleFSCompressionTypeZlib - page 0xfffffff00c198000 is not backed by
  physical memory`, then the same for the encodings and `hfs`, and `Couldn't alloc class
  "com_apple_filesystems_hfs"`: M4's `m4-gate-hfs3.log`, line for line.

## Palier 2 — the gate: macOS's HFS+ on a kernel at macOS's kext ABI

The gate fell in five steps, each one named by the boot before it. Every step is in the repository
with its test; the kernel changes are patches 0098 and 0099.

1. **Quota** (patch 0098). [VERIFIED: `nm` of `kernel.padded-quota`] `quota` enters `FILESYS_BASE` of
   `config/MASTER.arm64.bcm2712` under `DTV_KEXT_ABI_MACOSX`, through `SETUP/config/doconf` (unifdef
   must be told `-D` or `-U`: it leaves a conditional alone on an unknown symbol). The variant exports
   6,276 names, the 6,261 it had and the fifteen `_dq*`/`_qf_*`; the HFS+ closure now reports **0
   unresolved**. Default build: 5,815 exported names, `diff` against the M4 baseline empty, after 0098,
   after 0099 and after 0100.
2. **`__PLK_LINKEDIT`**. [VERIFIED: `~/dev/darwintv-apple/m5/prelink/hfs3-quota.json`] The 19 MB slice
   every kext shares is placed once, at 0xfffffff00c198000 (the page of the M4 wall), 0x1224000 bytes,
   `shared by 3 module(s)`.
3. **PAC.** [VERIFIED: the disassembly of the first kext function, `retab`/`pacibsp`/`pacda`] The macOS
   collection's kexts are arm64e; `--rewrite-pac` runs `tools.pacstrip` over the closure's modules on
   a copy of the collection (765 words in the three HFS+ modules).
4. **Direct branches** (the one the tool did not know). [VERIFIED: the panic `Kernel instruction fetch
   abort at pc 0xfffffff00919e85c, lr 0xfffffff009be9080`, and `/tmp/m5-branches.py` over the
   collection] The kexts of this collection call the kernel with `B`/`BL`, not through a fixup: **5,156
   direct branches** out of the HFS+ closure, onto **435 addresses that are all symbol starts of
   `com.apple.kernel`**, on 396 names that all exist in our kernel. The rigid move leaves them
   pointing between two segments; the prelinker now retargets each to our kernel's address of the same
   name (range ±128 MiB checked). 170 `ADRP` words that the tool lists as leaving the closure are
   pages that start before a module's unaligned segment: not a target outside.
5. **The gate.** [VERIFIED: `m5-gate3b.log` and `.meta.txt`; kernel `hfs3-quota-pac-br.macho`,
   48,742,400 bytes, `6494ec30…`, built from `xnu-8796.141.3-66-g5edee77`; card `card-macos-5g-m7.img`;
   line `debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress dtvdisk=ramdisk rd=disk0s2 dtv_cow=1
   dtv_root_rw=1 allow_static_exec -s`; EndpointSecurity not applicable (single-user)] 

   ```text
   hfs: mounted DTVROOT on device b(2, 512)
   dtv root: the disk of DarwinTV over what is written kept in memory, mounted read-write (dtv_cow=1, dtv_root_rw=1)
   -sh-3.2# uname -a
   Darwin localhost 22.6.0 Darwin Kernel Version 22.6.0: Fri Dec 11 14:55:59 AST 2026; builder:xnu-8796.141.3-66-g5edee77/BUILD/obj/RELEASE_ARM64_BCM2712 QEMU virt machine
   -sh-3.2# sysctl hw.pagesize
   hw.pagesize: 16384
   -sh-3.2# vm_stat
   Mach Virtual Memory Statistics: (page size of 16384 bytes)
   Pages free:                              574142.
   -sh-3.2# ls /
   System	bin	dev	etc	private	sbin	tmp	usr	var
   ```

   **Apple's HFS+, Apple's decompressor, no tvOS kext in the kernel.** The root is read through the
   macOS collection's own `com.apple.filesystems.hfs.kext`.

## Palier 1 — beyond `EndpointSecurity`, under QEMU (ADR 0015)

**The mechanism** (the order of the mission's §3). 1. *A setting Apple provides.* [VERIFIED:
`otool -tV` of `/sbin/launchd` 22G74, arm64e] The boot-task table is the plist in `__TEXT,__config`.
At a task's completion `launchd` reads `RequireSuccess` with `xpc_dictionary_get_bool` and a failed task
ends the boot only when it is true (`eor w9, w22, #1; tbz w9, #0` at `0x100044bf4`, the panic path at
`0x10004461c`); `xpcroleaccountd` and `init_featureflags` have no such key and a failure of theirs is only
logged. `EndpointSecurity` has `RequireSuccess` true. That is the setting, and no other mechanism is needed.
2. Nothing was removed and nothing stands in: `tools/rootimage/neutralise.py` turns `<true/>` into
`<false/>` in the entry (one tab less on the line: the section is fixed-size), in both slices, and signs
ad hoc. The task still runs, still waits thirty seconds, still fails.

**What the image says about itself.** [VERIFIED] `python -m tools.rootimage.fingerprint` prints `launchd
EndpointSecurity: required` for `root-mac-m4.img` and `neutralised` for every image of this note; the
file `/private/etc/dtv-endpointsecurity-neutralised` is in them; every log of this note carries the tag
`endpointsecurity=NEUTRALISED` in its header. The switch is `--neutralise-endpointsecurity`; without it
the recipe leaves Apple's table as shipped, and the baseline of palier 0 is that.

**The walls, in the order they fell.** Each one has its three steps (§3 of the mission): (1) the notes
and the disk searched, (2) the last boot that worked compared, (3) the cheapest workaround tried.

| # | Wall | Cause, with its proof | Step 1 / 2 / 3 | Result |
|---|---|---|---|---|
| 1 | `fips` exit 230 (when the cache is rewritten whole) | `cc_fips_test` hashes corecrypto's code; a rewritten library has another MAC (`m5-v2-mu1.log`: exit 230; `m5-v2-mu2.log`: `PASSED: (11 ms) - fipspost_post_integrity`) | M2r's F3/F4 found it; the root of M4 had the six sections pristine; the recipe of this mission rewrote the cache and lost them | `tools/rootimage/corecrypto.py` puts the six sections back, fingerprint equal to M3's |
| 2 | `tzinit` SIGILL | `ldraa x9, [x8, #32]!` (0xf8204d09, libc++abi): the pre-indexed form, which neither the static rewrite nor the kernel's EL0 fallback matched (`osfmk/arm64/sleh.c`), `m5-v2-mu2.log`; and `tools/pacstrip` had copied the scaled offset as bytes since M2 (`ldraa x8, [x8, #-0x18]` became `ldur x8, [x8, #-3]` in the rewritten `tzinit`, seen against Apple's at `0x1000037a4`) | the M2 note's S0.1 decoder section is where the bug sat; no boot had reached `tzinit`; the fix is two patches of code and tests against the host assembler | `tools/pacstrip` fixed (tests with the assembler's own words), patch 0099 |
| 3 | `tzinit` exit 2, ENOENT | `/usr/share/zoneinfo.default` (the OS volume) and `/private/var/db/timezone` (a data volume's) are not in the root (`m5-v4-mu1.log`: `create_symlink: from /var/db/timezone/zoneinfo to /usr/share/zoneinfo.default: No such file or directory`) | tvOS had the same task failing for a read-only root (`docs/facts.md`, 2026-12-07); here the file is absent | `overlay` copies the data, `--mkdir` makes the directory: `tzinit` passes |
| 4 | every service started by `xpcproxy` dies | `xpcproxy` asserts on `setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_DARWIN_BG, IOPOL_THROTTLE)` (`cbnz` at `0x100004dc0`, the `os_crash` at `+0x5244`): 46 `dtv crash: xpcproxy … sub 0x…5244` in `m5-v5.log`. The kernel answers `ENOTSUP` without `XNU_TARGET_OS_OSX` (`bsd/kern/kern_resource.c:1759`) | not in the notes; the tvOS boot never ran macOS's `xpcproxy` | patch 0100: the variant built for macOS answers it; the 46 crashes are gone (`m5-mu-var1.log`, `m5-mu-v13.log`: 0 `xpcproxy`) |
| 5 | **`launchd` refuses the event streams of every service: `notifyd` crashes, and with it the rest** | see below | see below | **written and left: a decision of the author** |

**Wall 5 in detail.** [VERIFIED: `m5-mu-v13.log`, `m5-mu-v14b.log`; the code of `launchd` and of `notifyd`]
- `launchd`: `(system/com.apple.notifyd) <Error>: Non-system service tried to claim event stream
  com.apple.notifyd.matching`, and the same line for sixteen services in all (21 lines: `gamecontrollerd`, `biomed`,
  `bluetoothd`, `coreduetd`, `dasd`, `lsd`…). The string is at `0x10003c79c`; the test before it reads a
  bit of the service (`ldrb w8, [x0, #0x56e]; ubfx w0, w8, #4, #1` at `0x10001f944`), and the plist loader
  of `launchd` stores the answer of `rootless_check_trusted_fd` among the bits of a service
  (`0x1000142a0`).
- `notifyd`: `xpc_event_publisher_create("com.apple.notifyd.matching")`, then its error handler:
  `BUG IN LIBNOTIFY: Event publisher error` and a `brk #1` at `+0x856c`: `dtv crash: notifyd … sig 5`,
  **180 times in ten minutes** (`launchd` respawns it every ten seconds).
- The cause of the answer, measured on the guest: **`rootless_check_trusted` returns 1 with `errno 78`
  (`ENOSYS`) on every path, restricted or not** (`m5-rootless.log`: the probe `dtv-rootless-check`, built
  with the host's clang for arm64e, rewritten and signed by the recipe; the same answer for
  `/System/Library/LaunchDaemons/com.apple.notifyd.plist` before and after `chflags restricted` made the
  flag show in `ls -lO`). `ENOSYS` is a MAC-framework syscall that no policy answers: the answer belongs to
  the `Sandbox` policy, a kext of the `EndpointSecurity` closure that our kernel does not load.
- What it costs: **a process that reaches `libsystem_notify` blocks for good.** `dtvsample` on `WindowServer`
  and on `launchctl` (`m5-mu-v14b.log`, sixteen samples, always the same frames): `WindowServer` is in
  `mach_msg` ← `libsystem_notify` (+30344, +23816, +4788) ← `libsystem_info` (+11048, `getpwuid`, the first
  thing its `main` does after `seteuid(88)`); `launchctl` is in `mach_msg` under `libdispatch` and
  `libsystem_trace`. A shell started as a daemon wrote nothing in eleven minutes, `/bin/echo` as a daemon
  exited 1, while `dtv-sysctl` and `vm_stat` (which do not take that path) printed: that is why the report of
  this boot is `vm_stat` on a `StartInterval`, not a script.
- Compared with the last boot that ran many services: the tvOS boot of 2026-12-08 (`logs/uart_20261208-223921.log`,
  160 services running) has **no** such line (`grep -c` gives 0): its `launchd` is tvOS's, which has no
  event-stream claim of a system service to check against macOS's rootless.
- Step 3, the cheapest workaround: answering `rootless_check_trusted` ourselves, in the kernel or in a
  library, is a stand-in for the Sandbox/SIP subsystem; setting a SIP configuration that makes the files
  trusted is turning that subsystem down; loading the real `Sandbox` is the road (a′), which stops at the
  next wall (palier 2.5). None of them is allowed to me. **The decision it asks of the author is at the end.**

**Where the boot stands.** [VERIFIED: `m5-mu-v13.log`, kernel `hfs-0100.macho`, root `root-mac-v13.img`,
EndpointSecurity neutralised, 640 s; and `m5-mu-long.log`, below]
- *Furthest point:* `launchd` runs every boot task and loads the daemons of macOS: **57 distinct services
  reach `service state: running`**, among them `logd`, `opendirectoryd`, `configd`, `securityd`, `diskarbitrationd`,
  `fseventsd`, `launchservicesd`, `coreduetd`, `bluetoothd`, `mds`, `dasd`, `powerd`, `usermanagerd`,
  `keybagd`, `MobileFileIntegrity` (the daemon, not the kext), `sandboxd`, `endpointsecurityd` (the service, which
  has nothing to talk to), and `com.apple.WindowServer`, which our own plist started.
- *Boot tasks after the twentieth* (`EndpointSecurity`): `rc.server` (absent), `tzinit`, `dirhelper`,
  `rootless-init`, `finish-demo-restore` (absent), `systemstats`, `prng_seedctl`, `cache-tag`; then the
  daemons.
- *Crashes:* `notifyd` (wall 5) and `IOMFB_bics_daemon` (SIGSEGV, `far 0`, in CoreFoundation: it reads the
  property of a display service that does not exist, `m5-mu-v13.log`, three times).
- *Is `WindowServer` launched, and if not what prevents it:* the real plist is on demand (`MachServices`,
  no `RunAtLoad`): nothing asked, so `launchd` did not start it. With a plist of ours that starts it
  (`com.darwintv.windowserver`) it runs and blocks at `getpwuid`, in the wall above. The single-user
  shell cannot replace it: there `WindowServer -daemon` exits 1 before any display call
  (`m5-ws-s1.log` to `-s4.log`: no `HOME` and no `dirhelper`, `m5-ws-s4.log` with `HOME=/tmp` too).
- *Thirty minutes* [VERIFIED: `m5-mu-long.log`, root `root-mac-v14.img`, `dtvsample=WindowServer`, 1,800 s of
  wall clock, 29 min 40 s of guest time]: **no panic**; 61 distinct services reach `running`; `vm_stat` every
  minute: free pages 554,472 at the start and about 554,100 at the end (of 16 KiB), wired 11,302 growing to
  11,647, no pageout; `notifyd` died 321 times, `IOMFB_bics_daemon` 3 times, nothing else crashed. The
  mission's "ten minutes without a panic" is met three times over, with the wall of the event streams in
  place the whole time.
- *`vm_stat`* (the 16 KiB pages of the 10 GiB guest; `m5-mu-v13.log`, printed by `com.darwintv.vmstat` every
  60 s): free 557,444 at the first sample, 554,479 at the second, **554,298 at the tenth**; wired 11,208 at the first
  sample and 11,294 at the last; pageins 16,892 at the first; no pageout, no compression. **No panic in 640 s of wall clock (11.9
  minutes of guest time).**

## Palier 2, step 5 — the `EndpointSecurity` closure prelinked, as a measure

[VERIFIED: `m5-es-closure3.log`, `m5-cc-only.log`; `hfs-es-0100.json`, `hfs-cc.json`] The mission asks what
`endpointsecurityd` says and what AMFI refuses. **Neither is reachable: the kernel panics first, and the
panic does not come from `EndpointSecurity`.**

- The closure of `com.apple.iokit.EndpointSecurity` and the HFS+ kexts is 14 modules, 20,773 pointer sites,
  **18,495 direct branches relocated**, 0 unresolved, 14,944 PAC words rewritten, a 76 MB payload.
  Two practical facts: the loader refuses a payload over 64 MiB (`bootloader/include/payload.h:10`,
  `no valid payload at 0x0000000048000000`, `m5-es-closure.log`), and the loaders are built on a machine this
  Mac is not (no `aarch64-linux-gnu-gcc`); the QEMU loader was patched **in a copy**, one `movz` at `0x1580`
  of `loader8.img` (`mov w1, #0x4000000` of the `payload_validate` call becomes `#0x8000000`, the copy is
  `~/dev/darwintv-apple/m5/loader8-qemu-virt-dtb-payload128M.img`, and the tag `loader=payload-cap-128MiB…`
  is in the logs that used it). The board's loader is untouched.
- Boot: `panic(cpu 0 caller 0xfffffff00b951004): "FIPS Kernel POST Failed (-2074)!" @corecrypto_kext.c:343`,
  before the first daemon, before AMFI, in the early bootstrap (line 91 of the log).
- **The same panic with `com.apple.kec.corecrypto` alone beside the HFS+ kexts** (`m5-cc-only.log`, 4 modules,
  6,430 branches): it is corecrypto's own power-on self-test, not AMFI's and not Sandbox's. Every
  closure of a security kext contains it: Sandbox 9 modules, AMFI 6, `EndpointSecurity` 11 (the lists of
  `tools.prelink`).
- Why (the part that is not measured): in the userland the FIPS integrity test hashes the code of the
  library and a rewritten library has another MAC (M2r, and wall 1 above); the kext carries the same test
  (`FIPSPOST_KEXT … In variable:` strings in the collection), and **no prelink into a kernel whose layout is
  not Apple's can leave its bytes alone**: the 1,274 direct branches of that one kext are retargeted
  at our kernel's addresses. The kext prints none of its `FIPSPOST_KEXT` lines before the panic, so which of
  its tests fails is [SPECULATION, but a strong one: **-2074 is -74 less 2000**, and -74 (`EBADMSG`) is exactly the
  code the userland's `fipspost_post_integrity` returned when corecrypto was rewritten (M2: `FAILED:
  fipspost_post_integrity: -74`), so the kernel's wrapper most likely reports the same integrity test]. In the userland, the answer was to keep Apple's
  bytes and emulate the PAC at EL0; at EL1 there is no such emulator, and keeping the bytes is not
  possible with relocated branches.
- So: the road (a′) of ADR 0015, "Apple's kext closure prelinked", reaches **one wall before the code-signing
  question**, a kernel FIPS self-test. Taking it past needs something the mission rules out (turn a
  self-test of a security module off, or recompute a sealed value), or a different kernel layout (Apple's
  own, which this port is not). The setting that would make AMFI permissive is therefore not even in
  question yet, and I did not set anything.

## Palier 3 — what `WindowServer` asks, under QEMU

**Read first** (the 13.5 cache, `m5/cache-io-names.txt` and the `__TEXT` ranges of `dyld_shared_cache_arm64e.map`).
[VERIFIED: strings; the use of each is B]

1. *Identity and home.* `WindowServer` (205 KB, a stub) does `setegid(88); seteuid(88)`, reads `HOME`, else
   `getuid` and `getpwuid` (libinfo → `opendirectoryd` and `libsystem_notify`), `realpath`,
   `_set_user_dir_suffix("WindowServer")`, `confstr(_CS_DARWIN_USER_DIR)` and `mkdir` (the `dirhelper` boot
   task and daemon), then `SLXServer` of SkyLight. Cheapest answer: all of this is `launchd` and Apple's
   daemons, **provided notifyd runs (wall 5)**.
2. *Mach services.* The plist declares `com.apple.windowserver`, `com.apple.CARenderServer`,
   `com.apple.CoreDisplay.master`, `com.apple.iohideventsystem`… and no `RunAtLoad`: something has to ask
   (`loginwindow`, another daemon, a lookup). Answer: `launchd`; nothing to write.
3. *The display.* SkyLight carries `IOMobileFramebuffer` (service found with `IOServiceFirstMatch`; the
   framework reads `IODeviceTree:/arm-io` and the children `display-subsystem`, `ext-display-subsystem`,
   `display-presentation`), `IOSurfaceRoot` and `IOSurfaceAccelerator`, `IOAccelSurface`, `AppleDisplayTCONControl`.
   Our kernel gives tvOS's `backboardd` a framebuffer service from the loader's frame (patch 0052, ADR 0013); whether
   macOS's `IOMobileFramebuffer` finds the same service is **not measured** (`IOMFB_bics_daemon` dies
   reading the property of a display that is not there, `far 0`; that boot had no frame handed over).
   **Measured in the guest's registry** (`ioreg -l`, single-user, macOS HFS+ kexts, `m5-ioreg2.log` without a
   frame, `m5-ioreg3.log` with `--fb`): 17 classes, among them `DtvFramebuffer` (only with a frame: an
   `IOMobileFramebuffer` subclass on `/arm-io/disp0`, `device_type = display-subsystem`, user client
   `DtvFramebufferUserClient`; the framework matches by the base class's name, patch 0052), `DtvSurfaceRoot`
   (registered as `IOCoreSurfaceRoot`, tvOS's name; macOS asks for `IOSurfaceRoot`), `IOAcceleratorES`,
   `AppleM2ScalerCSCDriver`, `AppleKeyStore`, `IOWatchdog`, and **no** `IOHIDSystem`, **no**
   `IOAccelerator`. Cheapest answer: the same display service, plus a class that answers to the name
   `IOSurfaceRoot`.
4. *The accelerator.* **`Metal.framework` of 13.5 matches `IOAccelerator`** (`MTLIOAccelService`,
   `IOAccelerator.framework`, `IOAccelDevice`…), **not `IOAcceleratorES`**, which the tvOS Metal takes and our kernel
   registers (patch 0071; the only `IOAcceleratorES` string in the macOS cache is in SceneKit's
   iOSSupport copy). Cheapest answer: a service whose class inherits from `IOAccelerator` (the class
   matching of `IOServiceMatching` covers subclasses), with the `MetalPluginName`/`MetalPluginClassName`
   properties of patch 0071 and a macOS-side `DtvMetal` bundle; the device itself is ADR 0013's (Mesa's
   `v3d`, `libdtv-air`), which needs the card, not QEMU.
5. *HID.* `IOHIDSystem` and the event system: the keyboard and mouse of the card (USB), not measured.

**Observed** [VERIFIED]
- The frame the loader hands over works under QEMU: `--fb 1920x1080` adds a `simple-framebuffer` node at the
  top of the guest's RAM (a first version wrote the address as `0x00 0x2bf000000`, which `dtc` cut to
  `0xbf000000`, and the loader answered `refused … memory the kernel would allocate`; two cells now);
  `fb:      0x00000002bf000000 1920x1080x32, stride 7680, from the tree's simple-framebuffer` and
  `dtv fb: 1920x1080 stride 7680 at 0x2bf000000, default surface 1` (`m5-mu-v14b.log`).
- `tools.qemufb read … --stats` of that RAM file, then looked at as a PNG (`m5-mu-v14b.png`): **it shows
  the kernel's own text console** (the first lines of the boot, in white on black) and nothing else. **No
  image of `WindowServer` exists: it never drew.**
- What can be proved under QEMU and what waits for the card: the service discovery, the frame handed over and
  the processor's path (`WindowServer` blocks long before any GPU call) are QEMU's; the V3D, the
  scaler on the board and the Metal device's output are the card's, and the card is not used in this
  mission (the author keeps the board and the KVM for other work).
- Licences: nothing of Mesa, of the Linux driver, of HakiOS or of `metal2vulkan` was copied or added.

## Other measures of this mission

- **Four CPUs** [VERIFIED: `m5-mu-smp4.log`, line `cpus=4` in place of `cpus=1`, 600 s]: `DtvCPU: 4 CPUs to start`,
  cpus 0 to 3 started, the multi-user boot of root v14 holds ten minutes with no panic, `vm_stat` free pages
  553,484 at the end; `notifyd` died 168 times, `IOMFB_bics_daemon` 3 times, as with one CPU.
- **The default build still boots** [VERIFIED: `m5-default-mock.log`; kernel `xnu-8796.141.3-66-g5edee77` of the
  default tree with patches 0098 and 0099, `mach.release.bcm2712`, no prelinked kext, `rd=md0` on
  `tools/init/rootfs.img`]: `launchd: process 1, pid 1; 4 programs`, `launchd: 0 of 4 programs failed`.
  At HEAD of `third_party/xnu` (`09f94df`, patch 0100) the default tree was rebuilt and its exported set is
  again the 5,815 names of the M4 baseline, `diff` empty, 10,461,056 bytes. **No tvOS boot was run**
  (it needs the tvOS root and the kit's prelink, outside this mission).

## What was checked, what was copied, what was not checked

- **Checked by me, this session** (a boot, a command, a disassembly, a test): everything tagged [VERIFIED]
  above; the 32+ tests of `tools/qemuboot`, the overlay, neutralise and corecrypto tests and the prelinker's
  new ones, run by `make check` (the last run is green); the default build's exported set after each patch
  (5,815 names, `diff` against the M4 baseline empty); the series 0001 to 0100 applied with `git am` on a
  clean `xnu-8796.141.3` checkout gives tree `83c464ab…`, the tree of `third_party/xnu` at `09f94df`; the neutralised `launchd` (valid ad hoc signature,
  `codesign -v`).
- **Written by workers and reviewed by me** (the fleet's `vibe-large`, nine dispatches, Mistral Large 4):
  `tools/qemuboot`, `tools/rootimage/{neutralise,overlay}.py`, the prelinker's `__LINKEDIT`, PAC and
  branch steps, `tools/qemuboot/report.py`, the `--fb` option. For each I read the diff, ran the acceptance
  commands and ran the tool on the real data before trusting it; five were corrected by me
  (`make_dtb`, the copy flags, the read-only programs, the `--size` path, the framebuffer's cells). What
  `tools.prelink` does on the 14-module closure is checked by the guest booting on it, not by a second
  implementation.
- **Copied from the earlier notes, not re-checked:** the board's 05:52 and 06:13 boots (M3), the tvOS boot
  of 2026-12-08 (160 services), the M2r finding that a rewritten corecrypto fails the userland FIPS test
  (re-observed here as exit 230, but its cause is the note's).
- **Not verified:** that the kernel FIPS panic is the integrity test (Q110); that `Sandbox` is the policy
  that would answer `rootless_check_trusted` (Q109); that macOS's `IOMobileFramebuffer` opens our display
  service; anything on the board (not run: the author keeps the board and the KVM for other work); the
  tvOS route's boot with the three patches (their exported-set diff is empty, no tvOS boot was run); the
  residual 46 `ldraa` forms left to the EL0 fallback in the cache (106 in all, offset beyond an LDUR) are
  emulated by patch 0099, none was seen to run; the `.map`-less `adrp` check of the prelinker (170 pages
  listed, all begin before an unaligned segment: read, not executed).
- **Residuals of the recipe**: `/sbin/mount.real` and `/sbin/fsck.apple` of the base root are Apple's programs
  rewritten with the old `pacstrip` (the `ldraa` bug); the shim never runs them in this boot; two or three
  bundle executables of `DiagnosticExtensions.framework` could not be signed (`codesign` refuses a
  subcomponent: `failed` line of the overlay).

## Decisions that are the author's

1. **Q109, event streams.** Allow, or not, one of: an answer of ours to `rootless_check_trusted` /
   `rootless_check_trusted_fd`; a SIP configuration that makes the plists trusted; an `fsctl` answer that
   makes the HFS+ root "the system volume" (`APFSIOC_GET_DEV_BY_ROLE` fails with 2 in every log); or a
   faithful variant of the first (true only for a file that carries `SF_RESTRICTED`; `chflags restricted`
   works in the guest, `m5-rootless.log`, and not from this Mac without `sudo`). Each is
   a local, reversible step of the recipe or of the kernel, said in every log, like ADR 0015; each turns
   the subsystem down or stands in for it, which AGENTS.md forbids today. Without one of them
   `notifyd` does not run, and `WindowServer` cannot pass `getpwuid`.
2. **Q110, kernel FIPS.** Whether to look for which POST fails (an instrumented boot of a prelinked
   corecrypto kext, no bypass), and if it is the integrity test, whether the road (a′) stays (it cannot
   pass it with relocated bytes) or is replaced by a kernel of Apple's own layout (a different project).
3. **Which road after those two**: (b) stop the macOS route here, (c) extend ADR 0015, or (a′) with a decision
   on Q110.
4. **The loader's 64 MiB payload cap** matters only for the closures of Q110; raising it is a change of the
   board's loader (built on a Linux machine), not made here.

## The author's gestures

None are needed for what was done: no card, no cable, no plug, no TFTP, no EEPROM. If the board's half of M5
is wanted later (the padded kernel and macOS's HFS+ over TFTP with the card's line and `-s`, then the
multi-user boot with a card rewritten from `root-mac-v14.img`), it needs «banc libre», the card in the
Mac's reader and the device named, as `NEXT_TASK.md` §5 says. The state of the bench is as M4 left it:
neutral, card in the Pi 5, plug off, TFTP root empty, DHCP and TFTP service uninstalled (nothing of it was
touched).
