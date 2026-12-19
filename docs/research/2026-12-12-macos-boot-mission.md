# Mission WindowServer, second session: past the setup function, to the display (2026-12-12)

Under QEMU only, on the darwin-pi5 kernel, macOS 13.5's userland. Goal of the mission: a PNG of the
framebuffer drawn by macOS's own `WindowServer`, with the log of the same boot and ten minutes without a
respawn. **Not reached in this session**; the boot now reaches `WindowServer`'s display open, which is
where this note stops.

Every log named here is in `~/dev/darwintv-apple/m5/work/` (outside the repository); every boot carries its
provenance header (kernel and image digests, command line, `endpointsecurity=NEUTRALISED`,
`rootless=SF_RESTRICTED-ADR0017`, and `security=PERMISSIVE-ADR0019` on the boots that use the profile).

## Resume

- **Lot A (baseline) reproduces:** `m5-v19b`, kernel `prelink/hfs-ios-kc-mac14g.macho`, root
  `root-mac-v17.img`, `--machine-identifier`, `dtvexit=WindowServer`: `dtv exit: WindowServer[442] exit(1)`,
  frames `bt 0x1044db680 0x1044db3b0`, that is binary `+0x3680` ← `+0x33b0`, the frames of `m5-v18f`.
- **The exit site read on the host.** `main` (`+0x337c`) does `setegid(88)`, `seteuid(88)`, calls the
  environment set-up at `+0x33fc` (return address `+0x33b0`) and then `_SLXServer(argc, argv)`. **Every**
  failure of the set-up funnels into `mov w0, #1 ; bl _exit` at `+0x3678`, and each logs one `os_log` line
  first: `HOME` unset or `getpwuid` NULL, `realpath` of `HOME` failing, `_set_user_dir_suffix("WindowServer")`
  false, the two `confstr`, the two `mkdir` (anything but `EEXIST`), the two `realpath` of those
  directories, `sandbox_init_with_parameters` non-zero.
- **The `os_log` line cannot be read on this route, measured.** `launchctl debug … --environment
  OS_ACTIVITY_DT_MODE=YES` (already in `configs/macos-root`, `com.darwintv.windowserver-kickstart`) and a
  plist that sends the daemon's `stdout`/`stderr` to `/dev/console` with `OS_ACTIVITY_DT_MODE=YES`
  (`m5-v19c`, image `root-mac-v18.img`) both print nothing: `logd` keeps the message and
  `/var/db/uuidtext` is empty, so nothing composes it. The instrument that answers instead is
  `dtvtrace=<names>` (below).
- **Wall 1, named by `dtvtrace`: the per-user temporary directory.** `m5-v19e`, `m5-v19f`:
  `mkdir` under `/var/folders/zz/zyxvpxvq6csfxvn_n00000b000002r/` returns `EACCES` — `launchd` creates
  that tree as root with mode 0755, so `uid` 88 cannot create anything inside it, `confstr` fails and the
  set-up exits. Two other things were missing on the way: `/System/Library/Sandbox/Profiles` (Apple's
  `com.apple.WindowServer.sb` and its imports, read by `sandbox_init_with_parameters`) was absent from the
  root, and `--fb` alone changes nothing (`m5-v19h`). The reproducible repair is a LaunchDaemon of ours,
  `configs/macos-root/System/Library/LaunchDaemons/com.darwintv.usertemp.plist` (laid in by
  `scripts/mkroot-macos.sh --extra configs/macos-root`), which makes the trees of `/var/folders/zz` world-writable
  before `WindowServer` starts; the boots read here instead have the modes set on `root-mac-v18.img` by hand, since
  the image predates the plist. With `T`, `C` and `m` present and world-writable in
  the image, and the profiles in it, the set-up completes (`m5-v19g` onwards).
- **Wall 2, named in SkyLight's own strings: the HID system.** `_SLXServer` calls `exit(1)` at
  `SkyLight+0x232cec` after `IOServiceOpen failed %x` / `IOHIDCreateSharedMemory failed %x` and then
  `Cannot open the HID and display/cursor system.` (the three strings at `0x1854e9e3c`, `0x1854e9e54` and
  `0x1854e9ddf` in the 13.5 cache). Our kernel had no `IOHIDSystem` at all. `com.apple.iokit.IOHIDFamily`
  costs two modules (it brings `IOReportFamily`), resolves with **0 names unresolved** — no AMFI, no
  corecrypto — and its `IOHIDSystem` personality matches on `IOResources`, so it registers as soon as it
  is prelinked (`m5-v19i`).
- **What the display does today (`m5-v19i`).** With `IOHIDFamily` prelinked beside HFS+, `IOSurface` and
  the framebuffer, `WindowServer` opens our `DtvFramebuffer`'s user client: the kernel prints
  `dtv fb: WindowServer opened the display` and the first selector (83). It is then killed, `SIGKILL`,
  exit reason namespace 23 (`OS_REASON_GUARD`), code `0x2000002000000203`, a few hundred milliseconds
  later, while blocked in `mach_msg`: the virtual-memory guard AST of `osfmk/vm/vm_map.c`
  (`virt_memory_guard_ast`) with `TASK_EXC_GUARD_VM_FATAL`, which the task itself had asked for. The
  same kill (`ns 23`) takes other processes of the boot, so the fault is systemic on this route, not
  specific to the framebuffer. **This is where the session stopped:** the user-client interface our
  `DtvFramebuffer` answers is ios-sweet's, written for `backboardd`, and nothing says what SkyLight 13.5
  expects from selector 83 and the ones after it — which is exactly the cost ADR 0018 chose to avoid by
  taking Apple's own families instead. The session continued past it; see *After the guard* below.
- **The permissive profile's first use (ADR 0019).** `dtv_permissive=1` skips the *start* of the kexts
  whose own start routine refuses this board: corecrypto (`m5-v19j`, `dtv: corecrypto's kernel FIPS
  self-test permissive (ADR 0019)`, no FIPS panic, the wall of Q110 passed) and `AppleImage4`, whose start
  panics next with `failed to get previous splat manifest hash: 19`. Both are rows of
  [`docs/security-debt.md`](../security-debt.md).

## The instrument: `dtvtrace=<names>` (proposed patch 0105)

A daemon of this route writes its complaints to `os_log`, and this image cannot compose `os_log`
(`/var/db/uuidtext` empty): the message of a failing branch is lost. `dtvtrace=WindowServer` keeps a ring of
the 64 last BSD system calls of the named processes, and prints it when one of them exits with a status
other than 0: one line per call, `code`, the first argument quoted when it is a readable path, and the
answer (`-> -2` for `ENOENT`, `-> -13` for `EACCES`). It named both entries of wall 1 in one boot each.

It sees BSD system calls only: Mach traps (`mach_msg`, `io_connect_*`, `io_service_open_extended`) and the
Mach part of IOKit are invisible to it, which is why wall 2 had to be read in SkyLight's binary and in the
kernel's own `dtv fb:` lines instead.

## What was checked, what was not

- **Verified under QEMU:** every boot named above. The kernel variant boots with `IOHIDFamily`,
  `IOGPUFamily`, `IOMobileGraphicsFamily`, `AppleMobileFileIntegrity`, `CoreTrust` and `AppleImage4`
  prelinked; the FIPS self-test no longer panics once its kext's start is skipped.
- **Not verified:** nothing on the board (the bench was not used); no `IOGPUFamily` or
  `IOMobileGraphicsFamily` instance has been seen in the guest yet; no surface was sent to our framebuffer
  by SkyLight; no PNG shows anything `WindowServer` drew.

## After the guard: three more walls, and where the session ended

The guard of `m5-v19i` was not the last wall of the day. Each of the three that followed was read in the
kernel's own lines and in SkyLight's binary, and two of them were passed.

- **Wall 3, the guard, decoded and lifted.** `EXC_GUARD`, namespace `23`, type 1 (Mach port), flavor
  `kGUARD_EXC_IMMOVABLE` (`0x20`), target `0x203`: the process itself asked for its control ports to be
  immovable and pinned (`ipc_control_port_options`, macOS default `IMMOVABLE_1P_HARD|PINNED_1P_HARD`) and
  then the boot's own traffic tripped the guard. Booting with `ipc_control_port_options=0` removes the
  systemic kills: in `m5-v19m` `WindowServer` is alive and driving our display, 171 `dtv fb:` lines,
  selectors 83, 57, 8, 28, 29, 33, 79, 74, never a `dtv kill:`. A row of
  [`docs/security-debt.md`](../security-debt.md) records the relaxation and the test that raises it.
- **Wall 4, the work-interval entitlement.** The kill became `SIGSEGV`, `far 0x10`, `pc` in
  `libsystem_kernel` — and the call chain said everything: the block after `_SLXServer`'s display set-up
  calls `work_interval_create(&g, WORK_INTERVAL_TYPE_CA_RENDER_SERVER|WORK_INTERVAL_FLAG_JOINABLE)`
  (`SkyLight+0x2321e4`), the call fails and leaves `g` NULL, and the next call,
  `work_interval_instance_alloc(NULL)` (`SkyLight+0x2321e8`), dereferences `NULL+0x10`. The kernel side of
  that call asks `priv_check_cred(cred, PRIV_WORK_INTERVAL)` (`bsd/kern/sys_work_interval.c`), a privilege
  that only an entitlement grants to a process that is not root — and `WindowServer` drops to uid 88 in its
  own `main` before `_SLXServer`. The binary carries `com.apple.private.kernel.work-interval`; the kernel's
  static AMFI (`bsd/kern/amfi_static.c`, patch 0047) had no `mpo_priv_grant` hook, so nothing could read it.
  With the hook (proposed patch 0108) the boot says
  `dtv: privilege 1008 granted to WindowServer by com.apple.private.kernel.work-interval` and SkyLight runs
  on past the work interval (`m5-v19n`).
- **Wall 5, where it ends today: SkyLight's own display objects.** The next fault is inside `_SLXServer`'s
  display set-up, deterministic and independent of what the driver answers:
  `pc SkyLight+0x319a28`, `lr SkyLight+0x1ac934`, `bt SkyLight+0x1ac934 SkyLight+0x232414
  SkyLight+0x33d350 binary+0x33bc`, `far 0x4b`, with `x0 == 0x33`. Read in SkyLight's text, the callee
  (`SkyLight+0x319a14`) sets a bit of the object it is given (`ldrb w8,[x0,#0x18]`), and the caller walks
  four fields of its display graph before the call — `[[[[0x1d8c4d490]+0x20]+0xf8]+0x198]` — so the
  process is taking `0x33` for an object pointer. The same fault comes back on every respawn (21 of the 25
  crash reports of `m5-v19p`, the others `SIGBUS` at the same place plus four bytes), and it does not move
  when the selectors our driver does not implement answer `kIOReturnUnsupported` instead of success with
  zeroed buffers (`m5-v19p` against `m5-v19n`): the zeros of the user client are not the cause. Neither is
  the guard, since `ipc_control_port_options=0` is on in both.
- **What `WindowServer` asks of the display.** `m5-v19p`: 509 `dtv fb:` lines over 59 openings of the
  display, selectors 83, 79, 74, 57, 33, 29, 28, 22, 15, 12, 8, 7, 72, 17 and 0. Our driver answers 3, 4,
  5, 6, 7, 8, 18, 28, 52 and 72, so 7 (ID), 8 (display size), 28 (dot pitch) and 72 (notifications) are the
  only ones of the ABI the two sides share; 79 (a 1 580-byte structure out, and a 40-byte one later), 74
  (64 bytes out) and the rest are unanswered. Naming them needs the caller: SkyLight 13.5's own
  `IOConnectCallMethod` sites, or Apple's display kext in the collection, not a guess.
- **What the frame buffer holds.** Nothing `WindowServer` drew. `python -m tools.qemufb read
  work/m5-v19p.ram.img out.png --address 0x2bf000000 --width 1280 --height 800 --stride 5120 --stats` reads
  two distinct values, mean 9/9/9 — the XNU boot log the kernel prints on the console
  (`work/m5-v19p-fb.png`), which is the same picture before and after `WindowServer` starts.

### Instruments added for this hunt, and their limits

- `dtvtrace=<names>` (proposed patch 0105) now prints its ring at a **fault** as well as at a failed
  `exit()` — `dtv trace: WindowServer[101] ended(-11), last 64 of 64 system calls` — which is what named the
  `abort()` of the first `WindowServer` of `m5-v19n` (`__pthread_kill(_, SIGABRT)` four calls after two
  failed `stat64`). It sees BSD system calls only; the work-interval wall was invisible to it because
  `io_connect_*` and `mach_msg` are Mach traps.
- `dtvcrashscan=<names>` scans the heap of a process that dies of `SIGABRT`/`SIGTRAP` for printable runs, for
  the assertion message of a daemon that has no console. It printed nothing useful here: the only
  `SIGABRT` seen was `m5-v19n`'s first `WindowServer`, and by then the `SIGSEGV` above had become the
  repeatable one.
- A `dtvguard=1` line in `virt_memory_guard_ast` (`osfmk/vm/vm_map.c`) never fired — the guard kills of
  `m5-v19i` go through `exit_with_guard_exception` in `bsd/kern/kern_exit.c`, not through that AST — and was
  reverted.

### What was checked, and what was not

- **Verified under QEMU** (`m5-v19m`, `m5-v19n`, `m5-v19o`, `m5-v19p`): `WindowServer` opens our display,
  drives its user client, and is never killed by the port guard nor by the work-interval privilege any
  more; the kernel grants `PRIV_WORK_INTERVAL` from the entitlement and says so; the frame buffer is
  readable and holds the console's text only.
- **Not verified:** a `WindowServer` that survives its display set-up, any surface sent to our framebuffer,
  and therefore any drawing. The bench was not used; nothing was committed.

## Supervisor's review (2026-12-12, after the session)

- **Corrected before the commit.** Patch 0108's privilege grant and patch 0107's argument log were compiled
  into the default build too; both are now in the macOS kext ABI variant only. `ipc_control_port_options` other
  than the default is now honoured only under `dtv_permissive=1` and prints `dtv: Mach control ports
  (ipc_control_port_options=0x0) permissive (ADR 0019)` (patch 0106, `osfmk/ipc/ipc_init.c`). The world-writable
  `/var/folders/zz` trees of `com.darwintv.usertemp.plist` got their row in `docs/security-debt.md`.
- **Checked.** The default kernel rebuilt after the corrections (`kernel.default-0111`): 5,815 exported names,
  `diff` empty against `kernel.default-0104`, no string of the profile or of the grant in it. The variant
  (`hfs-ios-hid-0111.macho`, `m5-v20a`, `--machine-identifier`, `dtv_permissive=1 ipc_control_port_options=0`):
  the lines of ADR 0017 and 0019 and `dtv: privilege 1008 granted to WindowServer by
  com.apple.private.kernel.work-interval`, no `EXC_GUARD` kill, no panic.
- **Q114 does not need a display.** `m5-v20a` booted without `--fb`, so no display service is registered (no
  `dtv fb:` line, no `IOMobileFramebuffer` in the log); `WindowServer` still dies at `SkyLight+0x319a28` under
  `_SLXServer+0x404`, the site of `m5-v19p`. What SkyLight dereferences there is not filled by our display's
  answers, with or without our display.
- **The display path of `m5-v19p` is ADR 0018's refused option A.** `WindowServer` spoke to our `DtvFramebuffer`
  because Apple's families were not in that kernel (HFS+, `IOSurface`, `IOHIDFamily` only). The families' own
  road stopped at `m5-v19k`: with corecrypto's and AppleImage4's starts skipped, `AppleARMPlatform`, which the
  closure of `IOGPUFamily` and `IOMobileGraphicsFamily` brings (28 kexts), panics with `"CPU configuration in
  device tree is invalid" @AppleARMCPU.cpp:111`. That is where the next session resumes.
