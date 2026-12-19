# Lab inputs of the macOS 27 root (lot L9)

What the lab boots of the macOS 27 route add to the root of [`configs/macos-27`](../README.md), as inputs of
`scripts/mkroot-macos.sh`, so that no image is changed by hand any more (`NEXT_TASK.md`, 2026-12-14). Nothing of
Apple's is in this directory: files of ours, guest paths and edit operations. None of it is a security
relaxation but the account, the `dtv` / `darwintv` row of [`docs/security-debt.md`](../../../docs/security-debt.md);
the workarounds below are lab answers to open questions, and each boot that uses one says so in a tag.

- `logread/` (an `--extra` directory): `com.darwintv.lab-logread`, a read-only probe that waits 300 s, then prints
  on the console, each line tagged `dtv logread <part>:`, the state of logd's store, `launchctl print` of `logd` and
  `diagnosticd`, every error and fault of the last 15 minutes and every message of `WindowServer`,
  `runningboardd`, `opendirectoryd`, `clocksyncd`, `logd` and `diagnosticd`, through `log show` (Q143: `log
  stream` needs `diagnosticd`, which is never spawned on this route; `log show` reads logd's store).
- `sync/` (an `--extra` directory): `com.darwintv.lab-sync`, `/bin/sync` every 20 s, so that what the guest
  writes reaches the disk before QEMU stops; with the kernel's `dtv_mock_rw=1` the disk is the RAM disk in
  QEMU's RAM file, which `scripts/harvest-boot.sh` reads after the boot.
- `csprobe/` (source and `build.sh OUT`, whose output is an `--extra` directory): `dtv-csprobe`, which asks the kernel,
  for named processes, what libxpc asks when a server checks a client's entitlement (`csops` 0, 7 and 16: the
  code-signing flags, the XML and the DER entitlements); `dtv-logread` runs it.
- `sessionprobe/` (an `--extra` directory): `com.darwintv.lab-session`, a read-only probe of the session and of the
  memory: 120 s after its start, then every 120 s and at most 40 passes, it appends a pass to
  `/private/var/tmp/dtv-session.txt` (never overwrites it), between `dtv session: begin <n> <epoch>` and
  `dtv session: end <n> <epoch>`, and prints it on the console, each line tagged `dtv session <n>:`. A pass holds
  `date`, the kernel's boot time and load (`sysctl kern.boottime vm.loadavg`: what `uptime` reads after its
  resolver), the whole table of `ps` (the state of each process too), what is left of the RAM root (`df -k /`: it
  holds 367 MiB free at its mount), the first 40 lines of `launchctl print gui/501` (its error line as long as the
  domain of uid 501 does not exist: that is the information too), and a
  line per watched process (`WindowServer`, `loginwindow`, `Dock`, `Finder`, `SystemUIServer`, `ControlCenter`,
  `WallpaperAgent`, `pboard`, `launchd`, `lsd`, `SecurityAgent`, `authorizationhost`), read from the `ps` of the
  pass: its pid, uid, elapsed time and state, or `absent`. It shows that the session of uid 501 runs. After the
  end of the pass, for the file only, come the measures that may not answer: `vm_stat`, the memory size and the
  swap use, what the kernel says of the CPU's instruction set (`hw.optional.arm.FEAT_SHA3`, `FEAT_SHA512`,
  `hw.cpusubtype`), `memory_pressure`, `uptime` last (its resolver's request to `configd` never came back in
  `m27-b66`, Q147). A command that fails leaves its error in the pass, and one still running 30 s after it
  started is killed and said so (`hung: ... killed after 30 s`); the measures get 5 s. `sysctl hw.memsize
  vm.swapusage` never returned from `m27-b70` to `m27-b74` (Q156): while it was in the pass, the first pass never
  ended, no summary was written and no second pass came.
  After the first pass the probe also writes the images mapped in `opendirectoryd` (`vmmap`, on the pid `pgrep`
  finds, the executable regions; then `lsof`): the backtrace of its crash of the login (`m27-b70` to `m27-b74`)
  has frames in an image that is neither the dyld cache nor the executable.
  `DTV_SESSION_DELAY`, `DTV_SESSION_INTERVAL`, `DTV_SESSION_MAX`, `DTV_SESSION_LIMIT` and
  `DTV_SESSION_MEASURE_LIMIT` change the five numbers; `DTV_SESSION_ODIMAGES=0` does without the images.
  Each measure is named by a line first (`dtv session: measure <n>: <command>`) and the last is followed by
  `dtv session: measured <n> <epoch>`: in `m27-b75` nothing followed "measures 1", and the file could not say
  which measure never answered.
- `paths.txt`: the guest paths of the files of `logread/`, `sync/` and `sessionprobe/` (the recipe copies only listed
  paths, extras included) and the programs the probes run (`/usr/bin/log`, `/bin/sync`, `dsmemberutil`, `getconf`,
  `ioreg`; every program `dtv-sessionprobe` runs: `sh`, `date`, `ps`, `df`, `launchctl`, `sed`, `vm_stat`,
  `sysctl`, `memory_pressure`, `uptime`, `grep`, `sleep`), to merge into the `--paths` list (comment lines out),
  and the
  wallpaper's two images: `/System/Library/CoreServices/DefaultDesktop.heic`, the link to the system default
  (`.default/DefaultAerial.heic`), which `WallpaperAgent` and `loginwindow` name, and `Desktop Pictures/Sonoma.heic`,
  a second static candidate (32 MiB with the trees of `../include-trees.txt`); and `coreduetd`'s event streams,
  `/System/Library/DuetKnowledgeBase/Events/com.apple.coreduet.interaction.policies.plist`: without the file
  `coreduetd` logs "Unable to determine system event stream plist path." and aborts on a nil path at each of its
  launches (13 in seven minutes of `m27-b78`).
- `dirs.txt`: `/private/var/db/uuidtext`, where logd keeps the format strings of the programs that log (the Data
  template has no such directory), and `/Library/Keychains` and `/Library/Preferences`, which the Data template has
  (root:wheel 0755) and the closure's list had not: the system keychain is made in the first, the account's
  `com.apple.loginwindow.plist` goes in the second (to merge into the `--dirs` list); `/System/Library/Wallpapers/.default`
  and `/System/Library/Desktop Pictures`, the directories of the wallpaper's images; `/System/Library/DuetKnowledgeBase`
  and its `Events`, the directories of `coreduetd`'s event streams.
- (`membership-off.edits`, the lab workaround of Q140, is gone: patch 0131 answered Q140, and `m27-b60` runs
  `opendirectoryd`'s membership services as Apple ships them.)
- `clocksyncd-off.edits` (`--plist-edit`, tag `clocksyncd=OFF-LAB`): `clocksyncd` left out, the lab workaround of
  Q141.
- `push-off.edits` (`--plist-edit`, tag `push=OFF-LAB`): `apsd` and `mobileactivationd` left out. `apsd` aborts at
  each launch on `object cannot be nil (key: ProductType)` (9 times in `m27-b76`), `mobileactivationd` traps at its
  start (15 times), and launchd relaunches each at every request. Both are clients of Apple's servers, which
  nothing the image runs may talk to.
- `loops-off.edits` (`--plist-edit`, tag `loops=OFF-LAB`): `contextstored`, `airportd` and `digest-service` left
  out. The first aborts about once a minute on `+[_CDPaths knowledgeDirectory]`, nil here, and CoreDuet's
  directories do not change it (`m27-b77`); `airportd` ends 43 of its launches in exit(255) in ten minutes of
  `m27-b78` (its sandbox cannot be entered: containermanagerd answers 149 to its look-up of an app-group
  container, see the configuration plists of `include-trees.txt`); `digest-service` (Kerberos) ends
  11 in exit(1) (no local realm). `nsurlsessiond` was left out in `m27-b78` too: without the service `cloudd`
  retried its look-up 8161 times in twenty minutes, so it is back, its relaunch throttled (`nsurlsessiond.edits`).
- `xprotectd.edits` (`--plist-edit`, tag `xprotectd=NO-RELAUNCH-LAB`, a row of `docs/security-debt.md`): `KeepAlive`
  removed from the plist of `xprotectd`. It exits with 1 a minute after each of its launches on this root (37 in
  `m27-b78`, 91 in `m27-b79`, Q165), and `launchd` relaunched it at once.
- `nsurlsessiond.edits` (`--plist-edit`, tag `nsurlsessiond=THROTTLED-LAB`): `ThrottleInterval` set to an hour in
  the plist of `nsurlsessiond`'s privileged daemon. It exits with 1 eight seconds after each of its launches: it
  issues itself a sandbox extension on the `mds` folder of its cache and the call answers ENOENT, with or without
  the folder laid in the image (114 launches in 25 minutes of `m27-b79`; the folders of `a6b5cbd` are removed). No
  sandbox runs on this kernel: its policy named "Sandbox" is a stand-in (patch 0048) that answered ENOENT to every
  issue of an extension; since `m27-b81` and `m27-b83` it answers the issue and the consumption of a token of ours
  under the permissive profile (patches 0135 and 0136, Q166), and the daemon is launched once in a boot
  (`m27-b80` to `m27-b84`).
- `wallpaperagent.edits` (`--plist-edit`, tag `wallpaperagent=RUNATLOAD-LAB`): `RunAtLoad` set to true in the
  LaunchAgent of the agent that draws the desktop picture on macOS 27 (`com.apple.wallpaper.agent`, Aqua only; on a
  Mac it is on demand). In a boot of 1500 s nothing asks for it: launched 19 minutes in, right after the display was
  put to sleep, in `m27-b79` and `m27-b80`, never in `m27-b83` and `m27-b84` where the display stays awake, while
  the Dock logs "Bypassing wallpaper window creation in the Dock" (Q168). With the edit launchd starts it when the
  session of uid 501 is loaded.
- `prefs/` (`--extra`, tags `screensaver=OFF-LAB` and `displaysleep=OFF-LAB`): `/Library/Preferences/
  com.apple.screensaver.plist`, `idleTime` and `loginWindowIdleTime` at 0, and `/Library/Preferences/
  com.apple.PowerManagement.plist`, `Display Sleep Timer` 0 and `Display Sleep Uses Timer` false on every power
  source. The screen saver never starts: under QEMU no input ever comes, and 20 minutes after boot loginwindow's
  idle timer locked the session and the lock screen's avatar crashed it (`m27-b78`, the stack of Q158). The display
  never sleeps either: SkyLight dims it and puts it to sleep after ten minutes without input (`m27-b79`,
  `m27-b80`: "Display 1 set power state 0" four minutes after the session's agents registered), and the last frame
  of every boot was black (`paths.txt`).
- `windowserver-debug.edits` (`--plist-edit`, tag `wsdebug=NO-COUNTDOWN-LAB`): `WindowServer` gets `-debug` after
  `-daemon`. The lab workaround of Q153: SkyLight's countdown of 5 s, which ends in exit(0) when nobody
  connected, is armed only without `-debug`, and under QEMU the first `loginwindow` comes 40 s late.
- `windowserver-dirs.txt` (to merge into `--dirs`) and `windowserver-owners.tsv` (`--owners`), tag
  `user-folder=LAB-WINDOWSERVER`: the per-user folder of uid 88 (`_windowserver`) with its `0`, `C`, `T`, `X`, and
  iconservicesd's store under `/Library/Caches`, with the owners and modes this Mac's macOS 27.0.1 gives them.
  They replace the lab image's hand-made folder and the two LaunchDaemons that made those directories at boot
  (`com.darwintv.librarycaches`, `com.darwintv.usertemp`, outside the repository): on macOS `dirhelper` makes the
  per-user folder once the account's UUID can be had, which Q140 prevents.
- `homes-dirs.txt` (to merge into `--dirs`) and `homes-owners.tsv` (`--owners`), tag `homes=DATA-HOMES-LAB`: the
  home folders under `/private/var/db` of 28 system accounts, with the uid, gid and mode this Mac gives them. A
  Mac's Data volume has the 40; the root had 12. Without them a daemon that sandboxes exits with 1 before it
  answers, at every request: `analyticsd` 117 times and `nsurlsessiond` as often in `m27-b76` ("[Sandboxing] failed
  to resolve user's home directory"), which left ASL's synchronous MessageTracer call without an answer and ASL's
  lock held, and `loginwindow`'s main thread blocked on its next `syslog`; and `SecurityAgent` could not make the
  caches of its avatar (Q158: "GetUserDomainRootRef: Failed looking up user domain root;
  url='file:///var/db/securityagent/'", `m27-b75`).
- `coreduet-dirs.txt` (to merge into `--dirs`) and `coreduet-owners.tsv` (`--owners`), tag `coreduet=DIR-LAB`:
  `/private/var/db/CoreDuet` with its `Caches` and `People`, and `/private/var/db/DuetActivityScheduler`, as this
  Mac has them. `contextstored` aborts every minute on a nil knowledge directory (`+[__CDPaths
  knowledgeDirectory]`): measured in `m27-b77`, the directories do not change it (the daemon is left out instead,
  `loops-off.edits`); the two files stay as a Mac's Data volume has them.
- `account.conf` (`--account`) and `loginwindow.plist` (`--loginwindow-plist`): the lab account `dtv` (uid 501) with
  automatic login, as files of ours written by `tools.rootimage.account` (boot tag `account=DTV-AUTOLOGIN-ADR0019`).
  The conf carries the version and the build of the image's OS (`27.2.1`, `26B131`, from its `SystemVersion.plist`):
  they become the stamps of the account's Setup Assistant plist.
  The plist carries the two stamps that `loginwindow` reads (`SystemVersionStampAsString`,
  `BuildVersionStampAsString`); the recipe's default carries 13.5's.
  With the account, the tool writes `/private/var/db/.AppleSetupDone`, the marker that the installation is
  finished: without a local user and without it, `loginwindow` takes the Setup Assistant's path ("No local users
  found", `m27-b64`; its main thread then waits in `SetupAssistantFramework`, `m27-b65`) and no panel ever shows.
  It also writes the account's `.skipbuddy`, so that Setup Assistant's MiniBuddy does not run for it (the form of
  the OnePlus Pad 2 Pro ports of macOS 27).
  The account's 17 paths join the recipe's list by themselves, so `paths.txt` needs nothing for them.
  The recipe takes `--account configs/macos-27/lab/account.conf --loginwindow-plist
  configs/macos-27/lab/loginwindow.plist`.
- `logs-dirs.txt` (to merge into `--dirs`) and `logs-owners.tsv` (`--owners`), tag `logs=DATA-TEMPLATE-LAB`: the
  directories Apple's Data template holds under `/Library/Logs` and `/Library/CoreAnalytics`, with the owners and
  modes this Mac's template gives them. `ReportCrash` writes nothing without the first two: the root had no
  `/Library/Logs` ("harvest: missing /Library/Logs", `m27-b71`), so no crash report ever left the guest, and the log
  store keeps `<private>` where an exception names a resource (`SecurityAgent`'s image missing from an asset catalog,
  `m27-b72`). With them the harvest holds the reports under `/Library/Logs/DiagnosticReports`. The 13.5 route met the
  same family with `analyticsd` and `/Library/CoreAnalytics` ([`docs/facts.md`](../../../docs/facts.md)).
- `sepguard.edits` (`--code-edits`, tag `sepcredentials=NULL-GUARD-LAB`): a lab workaround of Q157, not a fix, and no
  security relaxation: three instruction words of Open Directory's PlistFile module, which
  `tools.rootimage.codeedit` writes after the pointer-authentication rewrite and before the signature, and only
  where Apple's words are as the file says. After a password is verified the module lists the SEP credentials of
  the user; on a root that is not APFS their context is NULL ("SecureTokens are not supported for
  '/private/var/db/dslocal/nodes/Default' (root_device), requires APFS", "failed to get token path"), and the
  path the module then takes ends with a call of `_securetoken_helpers_list_unlockrecords` on that context
  without a NULL check: opendirectoryd dies of SIGSEGV in `os_unfair_lock_lock` the moment the automatic login's
  password is verified, PAM answers 10002 and no session opens (`m27-b70` to `m27-b75`). The three words make that
  call answer NULL, what the function answers for a NULL argument and what its caller handles; the password is
  verified as Apple's code verifies it. The root of this route is HFS+ on the bench and on the board.

A root with the probes, the account and without the workaround, from the lists of [`configs/macos-27`](../README.md):

```sh
{ cat paths.txt; grep -v '^#' configs/macos-27/lab/paths.txt; } | sort -u > paths-lab.txt
{ cat dirs.txt;  grep -h -v '^#' configs/macos-27/lab/dirs.txt configs/macos-27/lab/logs-dirs.txt; } | sort -u > dirs-lab.txt
scripts/mkroot-macos.sh --base BASE --os OS --cryptex CRYPTEX --paths paths-lab.txt --dirs dirs-lab.txt \
    --out root.img --size 9900m --extra data/extra \
    --account configs/macos-27/lab/account.conf --loginwindow-plist configs/macos-27/lab/loginwindow.plist \
    --apple-signed configs/macos-27/apple-signed-trees.txt \
    --extra configs/macos-27/lab/logread --extra configs/macos-27/lab/sync \
    --extra configs/macos-27/lab/sessionprobe --extra configs/macos-27/lab/prefs \
    --restrict-system --neutralise-endpointsecurity --owners configs/macos-27/lab/logs-owners.tsv \
    --code-edits configs/macos-27/lab/sepguard.edits \
    --plist-edit configs/macos-27/lab/clocksyncd-off.edits --plist-edit configs/macos-27/lab/push-off.edits \
    --plist-edit configs/macos-27/lab/loops-off.edits \
    --plist-edit configs/macos-27/lab/windowserver-debug.edits \
    --plist-edit configs/macos-27/lab/xprotectd.edits --plist-edit configs/macos-27/lab/nsurlsessiond.edits \
    --plist-edit configs/macos-27/lab/wallpaperagent.edits
```

With the WindowServer lab entries, `windowserver-dirs.txt` goes into `dirs-lab.txt` too, and the recipe gets
`--owners configs/macos-27/lab/windowserver-owners.tsv` (after the one above: on a shared path the later wins).
With the system accounts' home folders, `homes-dirs.txt` and `coreduet-dirs.txt` go into `dirs-lab.txt` too,
and the recipe gets `--owners configs/macos-27/lab/homes-owners.tsv --owners configs/macos-27/lab/coreduet-owners.tsv`.

## The APFS turn: the volume group, the guest pass, the probes (ADR 0023, 2026-12-16)

On this route the root is the System volume of a 64 GiB APFS container, and its Data volume is mounted by
`launchd` and carries the account, so the lab works on the image directly, with the guest's own APFS code.

- `scripts/apfs-guest-pass.sh` — clones `--base` to `--out` (APFS clone, `cp -c`), stages files into the
  volume group's Preboot directory (`--stage SRC:preboot:PATH[:UID:GID[:MODE]]`, `PATH` relative to
  `Preboot/<GROUP>/dtv/`), writes the pass (`getrole`, a tolerant `vgadd`, the `chown`s of `--owners`), boots
  QEMU and prints the command it would run. `--check` reads the result back from the host with
  `diskutil mount readOnly -mountOptions owners` (without `-mountOptions owners` APFS mounts `noowners` and
  every file looks as if it belonged to the mounting user), `--resume` continues an interrupted pass,
  `--commit` ends the pass with `sync`, a marker and `halt` — the Data volume is a system mount, `umount` of it
  is refused with `MNTK_SYSTEM`, and only the halt path's `vfs_unmountall(system)` commits the writes.
- `scripts/build-dtv-apfsvg.sh` builds `tools/apfsvg/dtv-apfsvg.c` (the APFS user client's `getrole`,
  selector 9, and `vgadd`, selector 41, from cam396/ProjectMalum's `malum-xlate/apfs_grow.c`, MIT) for the
  guest; `scripts/harvest-apfs.sh` attaches an image read-only and lists a Data volume's paths.
- `configs/macos-27/lab/dtv-probe` (and `dtv-probe-read`, `dtv-probe.plist`) are the probes of a session: a
  root LaunchDaemon that runs a script from the Data volume's `/private/var/tmp/dtv-probe/` and writes its
  output there. The staging step has to create that directory before the daemon is loaded.
- Boot tags of this route: `multiuser=APFS-VG` with `group=<uuid>` for a multiuser boot, `pass=APFS-GUEST-PASS`
  and `commit=HALT-UNMOUNTALL` for a guest pass, `g3=APPLESEC-<mask>` with `applesec=0x<mask>` for a boot of
  the `dtvapplesec=` mask, and `m2=APFS-REGISTRY-PROBE` for a registry probe.

## The relaunch of 2026-12-16: the iSC container on a GPT disk (ADR 0023, M2, M3, the per-bit half of G3, M4)

What the relaunch adds to the APFS turn above: the boot disk becomes a **two-partition GPT** — p1 Apple's iSC
(a partition of type `69646961-6700-11AA-AA11-00306543ECAC` holding an APFS container whose only volume carries
the xART role `0x100`), p2 our container. `mount-phase-1` then mounts xART and goes on to Data, and the
multiuser boot reaches M2 and M3. The lab scripts of the relaunch live in the bench tree, **not in this
repository**: `~/dev/darwintv-apple/macos27/work/mission-apfs/` (the passes and the per-boot scripts) and
`~/dev/darwintv-apple/macos27/work/` (the boot wrappers, the bases in `work/apfs/`, the kernels in
`work/kernel.variant-w*`, the prelinks in `work/prelink/`).

- The GPT base, built on the host: `work/apfs/isc-xart.img` (512 MiB, `newfs_apfs`, volume `xART`, container
  `B0AAC194-…`), the role set offline with `tools/rootimage/apfsrole.py` (`apfsrole set`; `diskutil` then shows
  `(xART)` — the role is not set by `newfs_apfs -s xart`), then `work/apfs/base-27.2.1-gpt.img` (+ `.json`) by
  `tools/rootimage/gptdisk.py` (`gptdisk build`: p1 the iSC partition wrapping the xART-role image, p2 the M1
  base `base-27.2.1-vg.img`; `gptdisk check` 0; 20 GiB real, 27 s).
- The guest passes, staged and run in the single-user shell (scripts in `work/mission-apfs/`, boots
  `boot-isc-01.sh`, `boot-tpl-01.sh`, `boot-tpl-02.sh`, `boot-own-01.sh`, `boot-gpu-01.sh` there):
  - `pass-isc.sh` (`m27-isc-01`): shows what the kernel sees (partition scheme, media, volumes and roles), lays
    the probes root:wheel; the host `--check` reads the clone back (`diskutil mount readOnly -mountOptions
    owners`): group intact, 3/3 owners. The clone becomes `base-27.2.1-gpt-xart.img`.
  - `pass-tpl.sh` (`m27-tpl-01`): `cp -Rpn` of `/System/Library/Templates/Data` into Data — killed by SIGSYS in
    `_fchflagsat+0x8` (`mov w16, #214`, syscall 214 `fchflagsat`, `nosys` in `xnu-12377`), proved on `chflags` in
    `m27-gpu-02` (the preceding `dtv quarantine: cp op 82` line was a coincidence; patch 0152 in kernel
    `w12` implements syscall 214 under the macOS variant, **exercised and proved in the guest in `m27-fcf-01`**
    (kernel `w14`, tag `pass=FCHFLAGSAT-CHECK`): `chflags uchg` → 0 with `uchg` in `ls -lO`, `chflags nouchg` →
    0, `cp -Rpn` of `/Library/GPUBundles` → 0, `chflags -R restricted` → 0 with `restricted` on
    `DtvMetal.bundle`, no SIGSYS).
  - `pass-tpl2.sh` (`m27-tpl-02`): `pax -rw -pe -k` of the template instead (owners, modes, times kept, extended
    attributes not); the clone becomes `base-27.2.1-gpt-tpl.img`.
  - the generated pass + `owners-data-dirs.tsv` (21 Data directories at the template's owners and modes,
    `dslocal`/`nodes`/`Default`/`users` at `0:0`, `Default` 0600, `users` 0700) (`m27-own-01`); the clone becomes
    `base-27.2.1-gpt-own.img`.
  - the Metal pass (`m27-gpu-01`): `DtvMetal.bundle` (arm64e) into `/Library/Extensions` and `libdtv-air.dylib`
    into `/usr/local/lib` on Data, as root; the clone becomes `base-27.2.1-gpt-gpu.img`.
- The named bases in `work/apfs/`: `base-27.2.1-gpt.img`, `base-27.2.1-gpt-xart.img`, `base-27.2.1-gpt-tpl.img`,
  `base-27.2.1-gpt-own.img`, `base-27.2.1-gpt-gpu.img`, `base-27.2.1-gpt-gpu2.img` (`DtvMetal.bundle` in
  `/Library/GPUBundles`, `libdtv-air` in `/usr/local/lib`, used for `m27-mu-12`/`m27-mu-13`), each with its `.json`.
- The boot wrappers in `work/`: `work/mubootgpt.sh NAME [--base IMG] [--kernel MACHO] [--mask N] [--fb WxH]
  [--seconds S] [--tag k=v]…` — a multiuser boot from a fresh clone (`cp -c`), `--mem 8`, the line of `m27-mu-03`
  plus `dtvpacpager=1` and an optional `dtvapplesec=N`, tags `multiuser=APFS-GPT-ISC`, `disk=<name>`,
  `security=PERMISSIVE-ADR0019`; and `work/g3bootgpt.sh NAME MASK KERNEL_MACHO [--trust-cache FILE]` — a
  single-user boot of the mask from a fresh clone of `base-27.2.1-gpt-own.img`, tags `g3=APPLESEC-<mask>`,
  `applesec=0x<mask>`, `disk=GPT-OWN`, `security=PERMISSIVE-ADR0019`. Kernels `work/kernel.variant-w6` to `w18`,
  prelinks `work/prelink/g1-g.macho` to `g1-t.macho` (`g1-t` = `g1-s` + `--probe-score
  com.apple.filesystems.apfs:com_apple_filesystems_apfs=1000`, for Q177).
- The QEMU boot of that disk is `tools.qemuboot disk NAME --disk IMG` (a virtio-mmio block device, ADT
  node `/arm-io/virtio-mmio`); `--usb-disk FILE` is the other transport of the same image — QEMU's
  `qemu-xhci` and a `usb-storage` disk, with `/arm-io/pcie` published — and the two may be given
  together. The board's USB SSD route is [`docs/hardware/usb-ssd-root.md`](../../../docs/hardware/usb-ssd-root.md).
- Boot tags of the relaunch: `isc=GPT-P1-XART-OFFLINE-ROLE`, `template=DATA-TEMPLATE-CP-RPN` (the failed `cp`),
  `template=DATA-TEMPLATE-PAX`, `owners=DATA-DIRS-FROM-TEMPLATE`, `gpu=DTVMETAL-ARM64E-DATA`, `pass=FCHFLAGSAT-CHECK`
  (`m27-fcf-01`), `g3=FULL-MASK-15` (`m27-mu-16` to `m27-mu-27`), plus the APFS-turn
  tags above (`pass=APFS-GUEST-PASS`, `multiuser=APFS-GPT-ISC`, `g3=APPLESEC-<mask>`, `disk=<name>`,
  `security=PERMISSIVE-ADR0019`).

### The G3 state of the relaunch's evening (2026-12-16, `m27-g3-15` to `m27-g3-22`, `m27-mu-14` to `m27-mu-27`)

- **Q173 answered** (kernels `w13`/`w15`, patch 0156): trust-cache query types 0 to 3 are passed to
  Apple's AMFI (`bsd/kern/kern_trustcache.c`, `osfmk/arm/pmap/pmap.c`) — the AMFI of 27.2.1 asks a type 3 the KDK
  header ignores — with the line `dtv: trust cache query type 3 passed to Apple's AMFI (ADR 0023)`; `m27-g3-22`
  (kernel `w16`, `dtvapplesec=14`) prints `loaded external trust cache module: 0` and
  `__PLK_DATA_CONST and __DATA_CONST read-only now, before launchd` (`m27-g3-19` to `m27-g3-21` had answered
  `invalid query type: 3` themselves).
- **Q174 answered** (`reports/q174`, bench tree): `libignition` is linked into `/usr/lib/dyld` and makes a single
  `sysctlbyname("security.mac.img4.ignition_blob")` before its first step; AppleImage4 registers the OID but
  publishes the 132-byte blob only with an iBoot manifest (its `start` stops at `root power domain not yet
  available: 19`), and its handler waits forever. Provisional patch 0154 (kernel `w16`,
  `bsd/kern/kern_newsysctl.c` `name2oid()`; row of `docs/security-debt.md`): under `dtv_permissive=1` and
  `dtvignitionblob=0` (default) the one name answers `ENOENT`, line
  `dtv: security.mac.img4.ignition_blob hidden: …` — `m27-g3-22` then prints `libignition: 1: ignition blob not
  available`.
- **G3's kernel half complete in single-user** (`m27-g3-22`, `w16`, mask 14): root mount, trust cache, libignition
  (`hello`, `preboot`, `cryptex1 sniff: ignition failed: 8` as without G3), `launchd`, `*** Single-user boot ***`.
- **G3 multi-user (`dtvapplesec=15`) proved to `loginwindow`** (`m27-mu-17`, kernel `w17`, prelink `g1-r`):
  `loginwindow[106]` spawned 11:37:52, alive at `launchd`'s last line 11:51:25 (13 min 33 s), probe pass
  `20261216T194308Z` `etime 08:27`. `WindowServer` (uid 88) crashed in a loop in `m27-mu-16` (9 times in 200 s,
  `far 0x10` in `_work_interval_instance_alloc+0x4c`, `priv_check_cred(PRIV_WORK_INTERVAL)`): Apple's AMFI 27.2.1
  has no `mpo_priv_grant` — on macOS Apple's `sandbox` kext grants `com.apple.private.kernel.work-interval`
  (`reports/g3-privgrant`) — and our grant lived in our AMFI policy, off under bit 8. Provisional patch 0155
  (kernel `w18`, `bsd/kern/amfi_static.c`) carries `mpo_priv_grant` on our Sandbox policy, entitlement read through
  `IOCurrentTaskHasEntitlement`; **proved and reproduced**: `m27-mu-18` (`w18`, mask 15) prints
  `dtv: privilege 1008 granted to WindowServer by com.apple.private.kernel.work-interval`, then
  `dtvmetal[WindowServer 108]` and `[208]` (probe pass: `loginwindow[105]` `etime 11:22`, `WindowServer[208]`
  `etime 08:56`, no exit, no crash); reproduced in `m27-mu-22` (`WindowServer[210]` from 12:27:03, alive
  14 min 45 s at `launchd`'s last line 12:41:48; `loginwindow[105]` 17 min 18 s; 247 `dtvmetal` lines);
  non-regression without G3 on the same kernel `w18` in `m27-mu-20` (grant and Metal). **WindowServer under full G3,
  with Metal: proved.**
- **Q177 answered** (the root-mount race; `reports/q177/RAPPORT.md`, bench tree): a deadlock in the `IOBSD`
  matching pass — APFS's `is_arv_enabled()` waits `resourceMatching("IOBSD")` with no timeout **while holding
  APFS's global mutex**, and the `IOResources` pass triggered by `IOBSD` starts its null-score candidates in
  catalog order (`AppleMobileFileIntegrity`, then `com_apple_filesystems_apfs` whose `start` takes that mutex,
  `IOSurfaceRoot`, `AppleImage4`…); under G3 Apple's AMFI and AppleImage4 lengthen the pass and the cycle can
  close (`!BSD`, `Failed to mount root device`). Settled by the `dtvpanicall=1` dump of `m27-mu-19` (50 threads,
  patch 0153 in `w17`). **Fix: the order of the pass, no kernel patch** — prelink `g1-t` = `g1-s` + `--probe-score
  com.apple.filesystems.apfs:com_apple_filesystems_apfs=1000`. **Measured:** before, 4 G3 multiuser boots of 8
  blocked (`m27-mu-14`, `15`, `19`, `21`); after, `m27-mu-23` to `m27-mu-27`: root mounted **5 of 5**,
  `apfs_sysctl_register` before `is_arv_enabled` in all five, 4 reaching `loginwindow` with the grant and
  `DtvMetal`. `m27-mu-24` panicked **after** the root mount on `Non-monotonic time: last_dispatch …
  @sched_prim.c:813`, a first in the lab's logs, while the host ran a prelink and tests: **Q178 opened** (watch;
  hypothesis: host load with `-smp 4`).
- **Next:** Q168 (black screen: nothing composited onto the simple-framebuffer, read at RAM-file offset
  `0x1ff000000`), Q178 (the `sched_prim.c:813` panic of `m27-mu-24`), Q176 (`qemufb read`: the right offset is
  `fb − 0x40000000`, the tool not fixed yet), Q153 (`WindowServer`'s exit 0 in the first minutes — now seen
  only without G3), then the PAC rewrite and the card (ADR 0023).

### The first desktop: the recipe of `m27-mu-37` (2026-12-17, Q168 answered, QEMU only)

The boot that drew the first desktop of macOS 27.2.1 on our kernel (`m27-mu-37`, capture `m27-mu-37-t055.png`
in the bench tree: the Finder's menu bar, the « Macintosh HD » label, the Dock with the Finder and the Trash,
black background). Everything below lives in the bench tree except the patches and the tool options; the boot
wrapper is `work/mubootgpt.sh` (see above), the per-boot script is `work/run-mu37.sh`.

- **The base: `work/apfs/base-27.2.1-gpt-gpu3.img`** — `gpu2` plus, on Data only (the System volume is not
  touched): the lab preferences for power and screen saver (`/Library/Preferences/com.apple.PowerManagement.plist`
  and `com.apple.screensaver.plist`, root:root 0644 — display sleep off, so SkyLight never puts the display to
  sleep: `m27-mu-36` had `Will Dim`/`Will Sleep` ten minutes after the session, `m27-mu-37` has none), the
  Dock's plist with `static-only` (`/Users/dtv/Library/Preferences/com.apple.dock.plist`, dtv 501:20 0600) and
  the Dock's directory (`/Users/dtv/Library/Application Support/Dock`, 501:20 0755, which the earlier bases
  lacked — `desktoppictures.db` was `SQLITE_CANTOPEN` there). It is made by one guest pass:
  `scripts/apfs-guest-pass.sh --stage <the files above>:preboot:… --owners mission-apfs/gpu3/owners-gpu3-dirs.tsv …`
  stages the files into `Preboot/<GROUP>/dtv/` and runs `mission-apfs/gpu3/pass-gpu3-01.sh` in the single-user
  shell (Data mounted at `/usr/libexec`, the owners and modes of the TSV applied on Data, `sync`, `halt` —
  only the halt path commits, `umount` of Data is refused with `MNTK_SYSTEM`); the boot `m27-gpu3-01` ran the
  pass and the clone became the `gpu3` base.
- **The kernel:** `work/kernel.variant-w20` — the series through patch **0159** (`patches/0148-0157` committed,
  0158 `dtvpanicname` and 0159 `dtvhidepath` exported from `darwintv-12377` `285c896` and `5478bd0`).
- **The prelink: `work/prelink/g1-x.macho`** — `g1-t`'s arguments (the closure of `kexts/README.md`, the roots
  above) plus `--probe-score com.apple.filesystems.apfs:com_apple_filesystems_apfs=1000` (Q177's fix, in
  `g1-t`), and the **rebuilt kext**: `DtvMobileFramebuffer`'s slot 343 `swap_set_color_matrix` now keeps the
  matrix and answers `kIOReturnSuccess`, as `AppleParavirtDisplay` does, instead of the base class's
  `kIOReturnUnsupported` that made WindowServer loop at ~50 Hz on `IOMFB was not able to set accessibility
  matrix` (`m27-mu-33`/`m27-mu-34`: 30 195/19 281 lines; `m27-mu-35`: 5 lines, 567 presents in 60 min).
- **The boot line** (the `mubootgpt.sh` line plus `EXTRA_LINE`):

  ```text
  dtvcrash=1 dtvsha3=1 dtvtrap=1 dtv_permissive=1 ipc_control_port_options=0 rootauth=0 dtvpacpager=1
  dtvmetal_software=1 dtvmetal_generic=1 dtvmetal_fc=1
  dtvhidepath=/System/Library/CoreServices/UserAccountUpdater dtvmetal_procs=WindowServer
  ```

  i.e. `work/run-mu37.sh`: `mubootgpt.sh m27-mu-37 --base …/base-27.2.1-gpt-gpu3.img --kernel …/g1-x.macho
  --fb 1280x800 --max-vnodes 132096 --seconds 3600 --tag q168=GPU3-PREFS-DISPLAY-AWAKE --tag kernel=w20
  --tag prelink=g1-x`, with `EXTRA_LINE` above; `mubootgpt.sh` adds `--multiuser --mem 8 --apfs-route
  --machine-identifier --sleep-disabled --host-time` and the UUIDs of the volume group, tags
  `multiuser=APFS-GPT-ISC security=PERMISSIVE-ADR0019`.
- **The ADT:** `--max-vnodes 132096` → `/defaults/kern.maxvnodes` (the `xsmall` cap of 1024 made vnode jetsam
  kill daemons: 388 `OS_REASON_JETSAM` code 3 in `m27-mu-30`, 0 in `m27-mu-31`; see
  `docs/open-questions.md`).
- **Duration:** first desktop content around **T+30 min**, the full frame (menu bar, label, Dock) at T+55 min,
  under QEMU on **one core** (the loader's DTB describes only `cpu@0`; Q181).
- **Reading the framebuffer:** in QEMU's RAM file at `0x23f000000 − 0x40000000 = 0x1ff000000`, with periodic
  captures (`work/fbsnap.py m27-mu-37 300`, one PNG every 5 min).

### The full desktop mission (2026-12-17, `m27-mu-38` to `m27-mu-49`)

The mission that tried to complete the `m27-mu-37` frame — the wallpaper, the right of the menu bar, the Dock's
background and icons, the « Macintosh HD » icon — over twelve boots (`m27-mu-38` to `m27-mu-49`, plus the
reproduction boot `m27-mu-50`).
Everything of the mission lives in the bench tree, not here:
`~/dev/darwintv-apple/macos27/work/mission-apfs/` (`ETAT.md`, section « Mission bureau complet »; the worker
reports `reports/desk-a/` multi-core, `desk-b/` wallpaper, `desk-c/` Dock and icon, `desk-d/` menu bar, `desk-r/`
the `m27-mu-40` regression; the guest passes `gpu4/RUN.md` and `gpu5/README.md`).
The goal, measured by `work/deskcheck.py` on the `fbsnap.py` captures: (a) wallpaper ≥ 60 % non-black outside
the menu bar and the Dock, (b) a readable clock and Control Center on the right of the menu bar, (c) the Dock's
background and at least 3 icons, (d) the « Macintosh HD » icon and its label — held 10 min over successive
captures and reproduced on a second boot.
**Outcome: partial.** (a) not reached — the wallpaper extensions live and the `gpu5` store is accepted
(`m27-mu-49`: 0 `Unable to read Index`), but the image extension never receives a content request and the desktop
stays black; (b) not reached — `Unknown Display ID` ×52, and the `IOMFBUUID` route dropped after `m27-mu-48`
(Q182 open); (c) not reached — the Dock's glass samples the wallpaper behind it, which is black; (d) seen once
(`m27-mu-47` T+35, `d=img 2837/label 481`) and lost at T+40, not held. Milestones reached: the wallpaper
extensions no longer crash (Q179's `brk` fixed, measured in `m27-mu-40` and `m27-mu-47`), the store is read and
kept, four cores start (Q181, in part), the `m27-mu-40` session regression found and fixed, `deskcheck.py` in
routine use. The reproduction boot (`m27-mu-50`, a new clone of `gpu5`) did not reproduce it — see the last line of this
section.

- **The base of the final recipe: `work/apfs/base-27.2.1-gpt-gpu5.img`** — a clone of the `gpu4` base plus one
  guest pass (`m27-gpu5-01`, `mission-apfs/gpu5/run-gpu5.sh`, stages and owners in `gpu5/README.md`), on Data
  only: a wallpaper store whose `Files` elements are **dictionaries** (`path`/`file`/`relative`/`url`;
  `m27-mu-47` showed the agent decodes a dictionary there and rejects a plain string — `Unable to read Index:
  DecodingError.typeMismatch … Files[0] … Expected … Dictionary` — and the one-time Sonoma migration then
  rewrote the store to `Provider = default`; in `m27-mu-49` the agent reads the `gpu5` store and normalises it
  to the single key `relative` = `file:///System/Library/Desktop%20Pictures/Mac%20Blue.heic`), and
  `com.apple.wallpaper.plist` with `SonomaFirstRunMigrationPerformed = true` and `StoreIndexMigrationVersion = 10`
  (copied from `m27-mu-47`'s Data) so that migration cannot overwrite the store again, plus the DtvMetal bundle
  C3 (below).
  The earlier `gpu4` base (`work/apfs/base-27.2.1-gpt-gpu4.img`) is a clone of the `gpu3` base plus the pass
  `m27-gpu4-01` (`scripts/apfs-guest-pass.sh`, `gpu4/RUN.md`): the store with `Files` as strings, the two per-user
  icon-store directories `Users/dtv/Library/Caches/com.apple.iconservices` and `…/com.apple.iconservices.store`
  (`.keep`, 501:20 0755/0644), and the rebuilt arm64e `DtvMetal.bundle` over `/Library/GPUBundles/` with
  `chflags -R restricted`. A pass commits on `halt` only (an `umount` of Data is refused with `MNTK_SYSTEM`);
  the clone becomes the base when the serial log carries `DTV-GPU4-01-DONE` / `DTV-GPU5-01-DONE` and
  `CPU halted`.
- **The prelink: `g1-z6`** — kernel `w25` + the rebuilt kext, made by the bench
  `work/prelink/mkprelink.sh W/kernel.variant-w25 W/prelink/g1-z6` (the arguments are read back from `g1-x.json`:
  the 14 roots, the dropped `AppleARMCPU` personality, the PAC rewrite, the three `--data-word` sites, the
  interior pointers, `--fips-reseal`, Q177's `--probe-score
  com.apple.filesystems.apfs:com_apple_filesystems_apfs=1000`, and the external kext `build/kexts/DtvGraphics`
  with `kexts/DtvGraphics/Info.plist` as its plan; the proof the reconstitution is exact:
  `mkprelink.sh W/kernel.variant-w20 W/prelink/g1-x-check` reproduces `g1-x.macho` at sha256 `daac0c06…`).
  `g1-z6` carries the kext with `IOMFBUUID` and `DisplayContainerID` behind **separate** boot-args
  (`dtvfbuuid=1` / `dtvfbcontainer=1`); the final recipe leaves both off.
- **The boot line:** the `m27-mu-37` line plus `dtvsbcheck=1`, e.g. `work/run-mu49.sh` (the final recipe, one
  core, 55 min):
  `mubootgpt.sh m27-mu-49 --base …/base-27.2.1-gpt-gpu5.img --kernel …/g1-z6.macho --fb 1280x800
  --max-vnodes 132096 --seconds 3300 --tag desk=GPU5-1CPU-W25 --tag kernel=w25 --tag prelink=g1-z6` with
  `EXTRA_LINE="dtvmetal_software=1 dtvmetal_generic=1 dtvmetal_fc=1
  dtvhidepath=/System/Library/CoreServices/UserAccountUpdater dtvmetal_procs=WindowServer dtvsbcheck=1"`;
  captures every 5 min (`fbsnap.py`), then the harvest with the **full** uuidtext store
  (`scripts/harvest-apfs.sh --disk … --uuidtext $W/uuidtext-27.2.1`).
- **The boots** (from `ETAT.md`, « Mission bureau complet »; details in the `reports/desk-*`):

  | Boot | Change | Result |
  |---|---|---|
  | `m27-mu-38` | baseline: `run-mu37.sh` as is (`gpu3`, `g1-x`, w20) | `m27-mu-37` reproduced: menu bar from T+30 (Spotlight only on the right), « Macintosh HD » label without image, Dock 2 icons without background, black wallpaper; 0 `Will Dim`, 0 loginwindow crash |
  | `m27-mu-39` | + `dtvsbcheck=1` (w22, `g1-z`) + ProductID/Serial 1 + `--dtb-cpus 4` | SMP panic at T+~1 min: `processor_start failed: 5` |
  | `m27-mu-40` | mu-39 on one core | `dtvsbcheck` proved (1 `sandbox_check answered` line, 0 extension crashes) but the session 33 min late (Dock T+49 vs T+16) — `reports/desk-r` |
  | `m27-mu-41` | `gpu4` + `g1-z2` (w23) + `dtvsbcheck=1` + `--dtb-cpus 4` | `DtvCPU: 4 of 4 CPUs running`, then `Ticket spinlock … timeout after 4347000 ticks` at T+12 |
  | `m27-mu-42`/`43` | + `ml-timeout-global-scale=100`, then the lock-only scales; `43` also `dtvfbuuid=1` | both panic at T+1 min on the `/psci` conduit race |
  | `m27-mu-44` | one core, `g1-z3` + `dtvsbcheck=1 dtvfbuuid=1` | stopped at T+7 (the unrestricted `dtvsbcheck` stall expected, `desk-r`) |
  | `m27-mu-45` | `gpu4` + `g1-z5` (w25) + `dtvsbcheck=1 dtvfbuuid=1` + lock scales + `--dtb-cpus 4` | 4 cores stable, 0 panics in 17 min; but the first WindowServer never exits, nothing presented, 1920×1080 surfaces (`IOMFBUUID` published, panel disabled) |
  | `m27-mu-46` | mu-45 without `dtvfbuuid=1` | 4 cores stable, 1280×800 kept, but no first-WindowServer exit and no session by T+31 — the SMP route set aside (Q183) |
  | `m27-mu-47` | one core, `gpu4` + `g1-z5` (w25) + `dtvsbcheck=1` | regression gone (Dock T+20, WallpaperAgent T+21); disk icon image + label at T+35 (`d=img 2837`), lost at T+40, with 0 `nil client storage texture`; the `gpu4` store rejected (`DecodingError.typeMismatch … Files[0] … Dictionary`) and rewritten to `Provider = default` (the aerials video); menu bar at T+55, `Unknown Display ID` ×52; 0 `Will Dim`, 0 loginwindow crash, 0 jetsam |
  | `m27-mu-48` | mu-47 recipe + `g1-z6` + `dtvfbuuid=1` alone | **failed**: `IOMFBUUID` alone already disables the panel (36 lines at 1920×1080, console frozen to T+30) — the `IOMFBUUID` route dropped, Q182 stays open |
  | pass `m27-gpu5-01` | the `gpu5` base | store with `Files` as dictionaries + wallpaper prefs (migration done) + DtvMetal C3; marker ×2 → `base-27.2.1-gpt-gpu5.img` |
  | `m27-mu-49` | **one core, `gpu5` + `g1-z6` + `dtvsbcheck=1`, 55 min — the final recipe** | store accepted (0 `Unable to read Index`); the image extension runs (no Metal request, no crash) but the desktop stays black — the catalog walk fails (`Extension View Model Query` → `WallpaperExtensionError (3)` after 2–4 min, the 7 s watchdog already fired) and the image extension [775] never receives a content request (`reports/desk-b`, « m27-mu-49 »); desktop from T+40, menu bar at T+55 (Spotlight only, `Unknown Display ID` ×52), Dock 2 icons without background, label without image; 0 `Will Dim`, 0 loginwindow crash, 0 jetsam |
  | `m27-mu-50` | reproduction of the mu-49 recipe on a new clone of `gpu5` | not reproduced: first WindowServer `SIGTRAP` at T+20, no session, white screen T+30 to T+50 |

- **What each change does, and its proof line** (all uncommitted at writing):
  - `tools.qemuboot --dtb-cpus N` (Q181; `runner.py`, `layout.py`, `__main__.py`, `tests/test_qemuboot.py`, 71
    tests): the dumped machine DTB is dumped with `-cpu cortex-a76 -smp N` and its files get a `-cN` suffix,
    and the kernel line's `cpus=` is set to N (`with_cpus_arg`; on BCM2712 the kernel stays on the boot core
    alone without `cpus=N`); `--smp < --dtb-cpus` is refused (exit 2); the default 1 keeps the one-core dump
    command, file names and line byte for byte.
    Proof in the serial log: `DtvCPU: 4 of 4 CPUs running` (`m27-mu-41`, `m27-mu-45`, `m27-mu-46`).
  - xnu `iokit/Kernel/arm/DtvCPU.cpp`, macOS variant only (`unifdef -UDARWIN_TV_KEXT_ABI_MACOSX` of the file is
    identical to `HEAD`): the three SMP panics of the mission, one per boot — `m27-mu-39`
    `processor_start failed: 5` (on BCM2712 `ml_processor_register()` already boots the core, and
    `processor_start()` from a kext is the no-op alias `processor_start_from_kext()` returning KERN_FAILURE;
    `startAll()` no longer calls it, logs and skips the cores that did not come up, `w23`); `m27-mu-42`/`43`
    `the device tree names no PSCI conduit` (each `DtvCPU` instance starts its core in its own `start()`, in any
    order; the `/psci` conduit is now looked up lazily and atomically where it is first needed,
    `dtv_psci_conduit_get()`, `w24`); `m27-mu-41` `Ticket spinlock … timeout after 4347000 ticks` (not a
    `DtvCPU` bug: the kernel's `ticket-lock` machine timeout, 0.125 s by default, under TCG — raised with
    `ml-timeout-lock-scale=100 ml-timeout-ticket-lock-scale=100`, boot-args of `osfmk/kern/machine.c`, values in
    picoseconds, scales integer multipliers).
  - xnu `bsd/kern/amfi_static.c`, `dtvsbcheck=1` (patch 0160; the ADR 0019 row is already written in
    `docs/security-debt.md`): Sandbox call 2, libxpc's `sandbox_check(getpid(), NULL, 1)`, answers verdict 1 only
    for a process that is both entitled `com.apple.security.app-sandbox` (read through `IOTaskHasEntitlement`, the
    AMFI interface that is registered) and whose executable path holds `.appex/` or `/XPCServices/`; active only
    under `dtv_permissive=1` with `dtvsbcheck=1`, every other call keeps the stand-in's answer.
    Proof: one line `dtv: sandbox_check answered 1 for an app-sandbox entitled process in an .appex or an
    XPCServices bundle (permissive, ADR 0019)`, then **0** `dtv crash: Wallpaper*` (`m27-mu-40`; 8 in `m27-mu-37`);
    in `m27-mu-47` the restricted verdict also removed the `m27-mu-40` regression (Dock at T+20, not T+49).
  - `kexts/DtvGraphics/DtvMobileFramebuffer.cpp`: `ProductID`/`SerialNumber` 1 in `dtvAnnounceDisplayMode` (an
    identity ours to choose, not a hardware fact; cosmetic — the display uuid did not move in `m27-mu-40`);
    `IOMFBUUID` (16 bytes, `d77d15b0-0001-4000-8000-000000000001`, ours and never to change: a persisted
    per-display layout is keyed by it) under `dtvfbuuid=1`, and `DisplayContainerID` (the same value as a string)
    under `dtvfbcontainer=1` — **both routes failed** (below), so the final recipe leaves them off.
  - `tools/gpu/metal/DtvMetalDevice.m:2339-2367`, `newTiledTextureWithBytesNoCopy:length:descriptor:offset:bytesPerRow:`:
    CoreAnimation's bufferless « client storage texture » (the 64×64 desktop icon, whose loss logged `nil client
    storage texture from buffer: … w:64 h:64` in `m27-mu-37`) is now served over a no-copy buffer of the
    caller's pages, copied again when they change.
    Proof in `m27-mu-47`: 0 `nil client storage texture` (2 in `m27-mu-37`) and `client storage texture 256x1
    bpr 2048: …` — the path answers; the icon was still lost at T+40, for the hash reason below.
  - `tools/gpu/metal/DtvMetalDevice.m`, `-[DtvMetalTexture copyFromBuffer:offset:bytesPerRow:]` (~l. 3794): the
    buffer→texture copy now hashes **every** word (`rw_bytes_hash_all`) instead of a sampled one (`rw_bytes_hash`)
    — in `m27-mu-47` a write caught at the buffer stage could fall between the sampled words at the texture
    stage, so the icon's texture kept its first, empty copy and the image vanished at the window-11 recompose
    (`reports/desk-c`, « m27-mu-47 »). Bundle C3, staged by the `gpu5` pass.
    Proof next boot: `d=img > 0` at t040 and beyond in `deskcheck.py`.
- **What failed, and why:**
  - **Four cores** (`m27-mu-41` to `m27-mu-46`, `--dtb-cpus 4`): once the three panics above were fixed, the four
    cores run stably (0 panics in 17 min in `m27-mu-45`, 32 min in `m27-mu-46`), but the first `WindowServer`
    never exits (41 s on one core, Q153's clientless countdown) and presents nothing: the render stalls on
    `rw_pipe_lock`, the lock that serializes every call into the single Gallium softpipe context
    (`tools/gpu/metal/DtvMetalDevice.m:169-195`) — command buffers of 161 s and 288 s whose fragment shader took
    milliseconds and « the rest waiting », `timed out fence`, every `present` black.
    The SMP route was abandoned for this mission (`m27-mu-47` went back to one core); the stall is open as Q183.
  - **`dtvfbuuid=1`** (`m27-mu-44`/`m27-mu-45`, and `m27-mu-48` with the split `g1-z6`): publishing `IOMFBUUID`
    alone already disables the panel — WindowServer logs `Display 1 setEnabled:0`, brings up a virtual display
    at 1920×1080 instead (36 lines in `m27-mu-48`, console frozen to T+30) and presents nothing into the
    1280×800 panel; `m27-mu-46` without `dtvfbuuid` keeps 1280×800. The `IOMFBUUID` route is dropped; the menu
    bar's right side stayed empty throughout (`Unknown Display ID '8859EB0C-…'` ×52, Q182 open).
  - **The wallpaper store and the extension walk** (`m27-mu-47`, `m27-mu-49`): the `gpu4` store was rejected on
    one node (`Files[0]` must be a dictionary, not a string) and the one-time Sonoma migration rewrote it to
    `Provider = default` — the aerials video, which draws nothing without a Metal device. The `gpu5` store is
    accepted and kept in `m27-mu-49`, but the desktop stays black: the agent's catalog walk (`Extension View
    Model Query`, one per provider, aerials first) fails with `WallpaperExtensionError (3)` after 2–4 min while
    a 7 s watchdog (`Watchdog timeout during Coordinator-initialize`) has already fired, and the image extension
    [775] never receives a content request — no desktop window is created (`reports/desk-b`, « m27-mu-49 »).
    **Next experiment:** one guest pass on the `gpu5` base laying
    `/Library/Managed Preferences/com.apple.desktop.plist` (root:wheel 0644) with `override-picture-path =
    /System/Library/Desktop Pictures/Mac Blue.heic` — the agent already probes that key (`force-overrides [key
    'override-picture-path'/'com.apple.desktop'] … IS NOT forced`); proof: `IS forced` / `Found override`, and a
    `present #N … nonblack` in the hundreds.
- **Bench pitfalls learned** (bench tree, not the repository):
  - the boot wrapper `mubootgpt.sh` refuses to start a boot while a harvest is still running
    `tools.qemuboot logarchive` on the same image — let the harvest finish (`waitqemu.sh`, then
    `scripts/harvest-apfs.sh`) before the next boot;
  - harvests must use the full uuidtext store `work/uuidtext-27.2.1` (357 MB, `tools.uuidtext build` from the 27.2.1
    System snapshot): the `-apple` store has 3 entries and leaves every `MenuBarAgent`/`Dock`/`Finder` line as
    `<compose failure [UUID]>`;
  - a four-core boot goes through `mubootgpt.sh NAME --dtb-cpus 4` (`--smp` defaults to 4; `--smp 2 --dtb-cpus 4`
    is refused, exit 2);
  - `mkprelink.sh` reproduces a prelink byte for byte from the previous json (`daac0c06…` for `g1-x`), so a new
    prelink is one command once `scripts/build-kext.sh` has rebuilt the kext;
  - `work/deskcheck.py NAME` measures the four criteria on the captures after every boot (`a=…%`, `b=…` clusters,
    `icons=…`, `d=img …/label …`).
- **Reproduction boot `m27-mu-50`: not reproduced: the first WindowServer did not take its early exit (Q153's clientless countdown), died of `SIGTRAP` at T+20, and its successors never got a user session (no Dock, no Finder); from T+30 to T+50 the framebuffer is uniformly white (`surface 7 … written back: bytes on average 255 255 255 255`); 0 `Will Dim`, 0 loginwindow crash, 0 jetsam. The `m27-mu-49` recipe is not stable: whether the first WindowServer exits early decides the boot.**

### The usable desktop mission (night of 2026-12-18)

**Goal:** a desktop one can use under QEMU, held 10 min over successive captures and reproduced on a second boot from a
new clone, then the same desktop on the Pi 5 (the PiKVM's HDMI capture).
**Criteria:** (a) wallpaper ≥ 60 % non-black, (b) a clock and Control Center on the right of the menu bar, (c) the Dock's
background and ≥ 3 icons, (d) the « Macintosh HD » icon and its label, (e) an injected keyboard and mouse that change the
frame.
The mission ran from 01:36Z to 09:36Z on 2026-12-18, from `macos-27` at `cb83a9c` and the kernel tree at `d67ccac`.
Everything of it lives in the bench tree, not here: `~/dev/darwintv-apple/macos27/work/mission-apfs/` (`ETAT.md`, section
« Mission bureau utilisable (nuit) »; the worker reports `reports/night-a/` (the first WindowServer's race, the swap
completion, the cursor plane), `night-a2/` (the `audiomxd` loop), `night-b/` and `night-b9/` (the display identity and the
menu bar), `night-b8/` and `night-b10/` (WallpaperAgent), `night-c/` (the Dock, the disk icon, the Metal plug-in),
`night-d2/` (USB HID up to WindowServer), `night-f/` (the Pi 5 set and the SSD), `night-q/` (tccd and the Quarantine
stand-in); the guest passes `gpu6/` and `gpu7c/`; the Pi 5 files `pi5/`).

**Outcome at writing: partial.**
(c) half reached: five Dock tiles (`m27-mu-52`, `m27-mu-53`, `m27-mu-58`; held from T+40 to T+55 in `m27-mu-53`), but
the Dock's background is not visible on the black wallpaper.
(e) half reached: the mouse works on the captures — in the best boot `m27-mu-58` macOS's cursor follows the injected
move and hovering the Finder in the Dock shows its label — while the keyboard's reports reach IOHIDFamily with no
visible effect (no Spotlight on Cmd-Space).
(a), (b) and (d) not reached; the disk label is drawn without its image in every boot.
The best boot is `m27-mu-58` (the cursor plane with aligned console accesses, prelink `g1-hq4`).
Its reproduction (`m27-mu-59`, a new clone, 55 min): **not reproduced**: 0 panic and the plane accepted at first (`cursor surface 6 set 128x128`), but WindowServer[207] logged `Cursor disabled: failed set_cursor_surface` at 00:01:10 and 00:15:36 and stayed on the software cursor: 23 040 full-frame swaps by T+45 (`layers 0x1`), the desktop never drew (black at T+40 and T+45); `m27-mu-58` had the same failure twice but WindowServer took the plane back. The cursor plane's acceptance is a race (Q184).
On the Pi 5, once the author had written the SSD, the same recipe draws a desktop with a wallpaper, on one core
(`m27-desk-3`) and on four (`m27-desk-4`): see « The desktop on the Pi 5 » below.

- **The bases** (each a clone of the previous plus one guest pass on Data, committed on `halt`; the marker printed twice):
  - `work/apfs/base-27.2.1-gpt-gpu5.img`, the base of `m27-mu-49` (section above);
  - `base-27.2.1-gpt-gpu6.img` = `gpu5` + the pass `m27-gpu6-01` (`mission-apfs/gpu6/run-gpu6.sh`):
    `/Library/Managed Preferences/com.apple.desktop.plist` and `/Library/Managed Preferences/dtv/com.apple.desktop.plist`
    with `override-picture-path` = `Mac Blue.heic` (root:wheel 0644; `plutil` reads the key back) — the managed
    preferences, which 27.2.1 turned out not to count as forced (Q179);
  - `base-27.2.1-gpt-gpu7c.img` = `gpu6` + the pass `m27-gpu7c-01` (`mission-apfs/gpu7c/run-gpu7c.sh`): the DtvMetal
    bundle of `reports/night-c` (sha256 `78853552…`, root:wheel, `chflags -R restricted`; the pass prints
    `DTV-GPU7C: the plug-in knows dtvmetal_xrclamp: 1`) and `/Users/dtv/Library/Preferences/com.apple.dock.plist`
    (501:20 0600: `static-only = false`, System Settings, Terminal and TextEdit as `persistent-apps`).
    The night's QEMU boots from `m27-mu-52` on and the Pi 5's SSD image use this base.
    The `gpu7` pass (display overrides, `reports/night-b`) was prepared and never run.
- **The kernels** (macOS variant, `darwintv-12377`): `w26` = `d67ccac` (`w25` + the USB series 0162-0170); `w27` = `w26`
  + the USB HID work (patch 0171, `b3b2d8e`); `w28` = `w27` + the Quarantine stand-in's answers to the responsibility
  calls 180 and 182 (patch 0172, `bc0bbec`, ADR 0019).
- **The prelinks** (`work/prelink/`, the closure and arguments of `mkprelink.sh`, 0 unresolved, vtable checks 0
  mismatches):
  - `g1-z7` = `w26` + the kext with `dtvswapexact=`, `dtvfbpid=1` and `dtvfbuuid=2`, all off by default (sha256
    `0118df6b…`);
  - `g1-hid1` = `w27` + `g1-z7`'s kext + `DtvUSBHID` (`cb4cd09b…`); `g1-hid2` = the same with the personalities fixed
    (no `HIDDefaultBehavior`, `598b1a79…`);
  - `g1-hq2` = `w28` + `g1-hid2`'s kext (`e3a2fc76…`); `g1-hq3` = `w28` + the first cursor plane `dtvfbcursor=1`
    (`09bdca2e…`; it panicked `m27-mu-56`); `g1-hq4` = `w28` + the cursor plane whose console accesses are aligned
    32-bit loads and stores (`bd975d76…`, commit `78ab3af`);
  - `g1-q1` and `g1-hq1` (Apple's Quarantine, Sandbox and AppleMatch rooted in) are built and not bootable: Apple's
    `kmod_start` would panic on `mac_policy_register failed: 17` against our stand-ins (`reports/night-q`).
- **The boot line of the best boot** (the `mubootgpt.sh` line plus `EXTRA_LINE`):

  ```text
  dtvcrash=1 dtvsha3=1 dtvtrap=1 dtv_permissive=1 ipc_control_port_options=0 rootauth=0 dtvpacpager=1
  dtvmetal_software=1 dtvmetal_generic=1 dtvmetal_fc=1
  dtvhidepath=/System/Library/CoreServices/UserAccountUpdater,/usr/libexec/audiomxd dtvmetal_procs=WindowServer
  dtvsbcheck=1 dtvfbpid=1 dtvswapexact=2 dtvmetal_xrclamp=1 dtvfbcursor=1
  ```

  i.e. `work/run-mu58.sh`: `mubootgpt.sh m27-mu-58 --base …/base-27.2.1-gpt-gpu7c.img --kernel …/g1-hq4.macho
  --fb 1280x800 --input --max-vnodes 132096 --seconds 3900 --tag desk=NIGHT-QDC-1CPU-W28 --tag kernel=w28
  --tag prelink=g1-hq4 --tag input=usb-kbd+usb-tablet`; `mubootgpt.sh` adds `--multiuser --apfs-route --mem 8
  --machine-identifier --sleep-disabled --host-time --no-hash-image`, the three APFS UUIDs (System, Preboot, volume
  group) and the 128 MiB loader, and `--input` adds `highmem=on`, `qemu-xhci` with `usb-kbd` on port 2 and
  `usb-tablet` on port 3, and the QMP socket `work/m27-mu-58.qmp.sock`.
  One core (`cpus=1`), 65 min, a capture every 5 min (`fbsnap.py`), the harvest with the full uuidtext store.
  What the night added to the `m27-mu-49` line, one token each: `,/usr/libexec/audiomxd` (`reports/night-a2`: its
  no-user loop starves the first WindowServer; Q185), `dtvfbpid=1` (`reports/night-b`: SkyLight decodes the product id),
  `dtvswapexact=2` (measurement only, the swap engine unchanged), `dtvmetal_xrclamp=1` (`reports/night-c`: negative
  half floats of an RGBA16Float upload taken as 0), `dtvfbcursor=1` (`reports/night-a`, « m27-mu-54 »: the cursor on
  layer 1; Q184). `dtvfbuuid=2` was dropped after `m27-mu-54` (no gain for the menu bar, Spotlight lost in `m27-mu-53`).
  **Result (`m27-mu-58`):** 0 panic; the cursor plane holds (~9 400 swaps at T+30, almost all cursor-only and
  completed at once, against the 42 060 full frames of `m27-mu-54`); Dock T+25, Finder T+26, WallpaperAgent T+26; the
  desktop at T+40 (the Finder's menu bar, Dock 5 icons, the « Macintosh HD » label without image, black background;
  `deskcheck` t040: icons=5, label 481, a=0 %); the injected pointer moves macOS's cursor and a Dock hover shows its
  label; the keyboard has no visible effect; from T+45 a white Finder-like window covers the centre.
  **Reproduction** on a new clone of `gpu7c` (`m27-mu-59`, `work/run-mu59.sh`, 55 min): **not reproduced**: 0 panic and the plane accepted at first (`cursor surface 6 set 128x128`), but WindowServer[207] logged `Cursor disabled: failed set_cursor_surface` at 00:01:10 and 00:15:36 and stayed on the software cursor: 23 040 full-frame swaps by T+45 (`layers 0x1`), the desktop never drew (black at T+40 and T+45); `m27-mu-58` had the same failure twice but WindowServer took the plane back. The cursor plane's acceptance is a race (Q184).
- **The boots** (from `ETAT.md`, « Mission bureau utilisable (nuit) »; details in the `reports/night-*`):

  | Boot | Change | Result |
  |---|---|---|
  | pass `m27-gpu6-01` | `gpu6` = `gpu5` + the managed `com.apple.desktop.plist` (any host and `dtv`) | marker ×2, `plutil` reads `override-picture-path` back → `base-27.2.1-gpt-gpu6.img` |
  | `m27-mu-51` | baseline: the `m27-mu-49` recipe on `gpu6` (`g1-z6`, `w25`, `dtvsbcheck=1`, one core, 55 min) | first WindowServer `exit(0)` after 83.6 s; Dock T+19, Finder T+23, WallpaperAgent T+24; at T+40 the Finder's bar (nothing on the right), Dock 2 icons without background, label without image, black (`deskcheck` t040: a=0 %, b=0, icons=2, d=img 0/label 481); 0 `Will Dim`; WallpaperAgent waits 13 min 50 s in `TCCAccessLaunchDisclosurePromptIfNeeded` (tccd `#103 Policy not found`) and never probes the override (`reports/night-b8`) |
  | pass `m27-gpu7c-01` | `gpu7c` = `gpu6` + the DtvMetal bundle of `night-c` + the Dock's plist | marker ×2, the plug-in knows `dtvmetal_xrclamp` → `base-27.2.1-gpt-gpu7c.img` |
  | `m27-mu-52` | `gpu7c` + `g1-hid1` (`w27`) + `--input` + `dtvfbpid=1 dtvswapexact=2 dtvmetal_xrclamp=1` | keyboard (`hid0`, 3/1/1, report descriptor 63 bytes) and tablet (`hid1`, 74 bytes) bound by our xHCI, `DtvUSBHID` published; first WindowServer `exit(0)` after 170 s; Dock T+25, Finder T+26; injection at T+43 (click on the disk, click on the Apple menu, Cmd-Space, « mac »): reports reach the kernel and the kext (`first report to IOHIDFamily`), **no frame change** (`e0` to `e4`: 7/10556); T+50-55: the bar with Spotlight alone on the right, **Dock 5 icons** (Finder half black, System Settings, Terminal, TextEdit, Trash; `deskcheck` icons=5, background invisible on black), label without image, black; `Using Gestalt Model ID` 3 → 0 but `(primary, Unknown)` and `Unknown Display ID` ×52; WindowServer adds only the `IOHIDSystem` service (no event driver above our IOHIDDevice, `reports/night-d2`, D2b); tccd 302 `#103` |
  | `m27-mu-53` | `gpu7c` + `g1-hid1` without `--input` + `dtvfbpid=1 dtvfbuuid=2 dtvswapexact=2 dtvmetal_xrclamp=1` + a WallpaperAgent dump at 69 min; 70 min | `IOMFBUUID` as a 36-character string and a 128-byte EDID published, **the panel kept** (0 lines at 1920×1080); two WindowServers exit early (57 s, 41 s), the third takes the session; Dock, Finder, WallpaperAgent T+23; Dock 5 icons from T+40 to T+55; the bar at T+45, nothing on its right at T+50-55 (b=0); label without image, black; stopped at T+56 for the harvest, before the dump |
  | `m27-mu-54` | `gpu7c` + `g1-hq2` (`w28`) + `--input` + `dtvfbpid=1 dtvfbuuid=2 dtvswapexact=2 dtvmetal_xrclamp=1` + `audiomxd` hidden; 65 min | `IOHIDInterface` + `IOHIDEventDriver` (keyboard) and `DtvUSBHIDPointer` (tablet) attached; `audiomxd` answered `ENOENT`; two WindowServers exit early; `tccd op 182` answered self, tccd `#103` 302 → 206; login T+22, Dock T+24, Finder T+25; at T+45 **a cursor (the wait cursor) at (0,0)**, an injected move gives `absolute pointer event 1 (x 16396, y 16404)` and the cursor leaves the corner, not redrawn elsewhere; **the desktop is never drawn** (black to T+55): **42 060 swaps** (`m27-mu-51` 11 880, `m27-mu-52` 4 620, `m27-mu-53` 240), full frames with the cursor composed into layer 0; harvest: WindowServer adds the `IOHIDEventDriver` and `DtvUSBHIDPointer` services, `Cursor disabled: failed set_cursor_surface`; WallpaperAgent reaches its store, its override probe (`IS NOT forced`) and its 11 extensions, six of them launched by the end (`reports/night-b10`); T+60: a blank white window |
  | `m27-mu-55` | the `m27-mu-54` recipe without `--input` and without `dtvfbuuid=2` (`g1-hq2`); 60 min | stopped at T+6 to free the QEMU slot for `m27-mu-56`: no result |
  | `m27-mu-56` | the `m27-mu-55` recipe + `g1-hq3` (`dtvfbcursor=1`) + `--input`; 65 min | `dtvfbcursor=1: cursor plane on layer 1 (CursorPlane 1)…`, the keyboard's `IOHIDEventDriver` and the tablet's `DtvUSBHIDPointer` attached; macOS takes the plane (`cursor surface 6 set 128x128`, `cursor at (5, 5)`), then **a kernel panic right after swap #2**: `Unaligned kernel data abort` (esr `0x96000021`) in the cursor plane's `memcpy` of the pixels under the cursor to the console, device memory at an unaligned address; the kernel dead, the screen frozen; **failed** (missed live: only the T+40 capture was watched); fixed in `g1-hq4` (aligned 32-bit accesses, commit `78ab3af`) |
  | `m27-mu-57` | the `m27-mu-55` recipe run again (`g1-hq2`, no `--input`); 60 min | stopped at T+13 to free the QEMU slot for `m27-mu-58`, 0 panic until then: no result |
  | `m27-mu-58` | **the best boot:** `gpu7c` + `g1-hq4` (`w28`) + `--input` + `dtvfbpid=1 dtvswapexact=2 dtvmetal_xrclamp=1 dtvfbcursor=1` + `audiomxd` hidden; 65 min (`work/run-mu58.sh`) | **0 panic**, the cursor plane holds (~9 400 swaps at T+30, almost all cursor-only, completed at once); Dock T+25, Finder T+26, WallpaperAgent T+26; **desktop at T+40** (the Finder's bar, Dock 5 icons, label without image, black; `deskcheck` t040: icons=5, label 481, a=0 %); injection at 07:40Z (`work/inject-e2.sh`): **e1 macOS's cursor follows the move to (640,400)**, e2 a click on the Apple menu puts the cursor at (27,13) and a window opens (5 051 non-black samples against 88; not attributable to the click), **e6 hovering the Finder in the Dock shows macOS's « Finder » label**; keyboard: `08 00 2c` (Cmd-Space) and the letters reach `handleReport` (0x0) but **no visible effect** (no Spotlight); t045-t055: a white Finder-like window covers the centre (`deskcheck` a=56 % is that window, median `#ffffff`, not a wallpaper); stopped at T+56; harvest: WindowServer adds the `IOHIDEventDriver` and `DtvUSBHIDPointer` services (×4), tccd `#103` 229, `IS NOT forced` ×2, `Found 11 Wallpaper extensions`, `Unknown Display ID` ×52 |
  | `m27-mu-59` | reproduction of the `m27-mu-58` recipe on a new clone of `gpu7c`; 55 min (`work/run-mu59.sh`) | **Not reproduced**: `failed set_cursor_surface` at 00:01 and 00:15, software cursor, 23 040 full-frame swaps by T+45, black desktop; 0 panic; stopped at T+46 |

- **What each criterion reached** (seen in the logs, seen on a capture, reproduced, seen on the Pi 5; the captures are
  `work/m27-mu-NN-tMMM.png` and their crops `-dock`, `-disk-x2`, `-menuright-x4`):
  - (a) wallpaper: **not reached**, on no capture (a=0 % on every capture of `m27-mu-51`, and at t040 of `m27-mu-58`;
    the a=56 % of `m27-mu-58` from t045 is a white window, not a wallpaper).
    Seen in the logs: WallpaperAgent went further in `m27-mu-54` than ever (store, probe, extension catalog, six
    extensions launched), but no extension was asked for content (Q179); `m27-mu-58` repeats `IS NOT forced` and
    `Found 11 Wallpaper extensions`.
  - (b) clock and Control Center: **not reached**.
    Seen in the logs: the Gestalt fallback is gone with `dtvfbpid=1` (`m27-mu-52`) and CoreAnimation and WindowManager take
    our uuid with `dtvfbuuid=2` (`m27-mu-53`), but MenuBarAgent still refuses its 26 items; on the captures, Spotlight
    alone (`m27-mu-52-t055-menuright-x4.png`) or nothing (`m27-mu-53-t055-menuright-x4.png`); `Unknown Display ID`
    ×52 again in `m27-mu-58` (Q182).
  - (c) Dock: **the icons reached, the background not**: five tiles on the captures of `m27-mu-52` (T+50, T+55;
    `m27-mu-52-t055-dock.png`) and of `m27-mu-53` from T+40 to T+55 (`m27-mu-53-t040-dock.png`,
    `m27-mu-53-t055-dock.png`) and of `m27-mu-58` (`deskcheck` t040 icons=5), the Finder's tile half black; the band
    stays black because the glass samples the black wallpaper (Q180). Reproduced across three boots (`m27-mu-52`,
    `m27-mu-53`, `m27-mu-58`); held 15 min in `m27-mu-53`.
  - (d) the disk: **the label only** (`d=img 0/label 481` in `m27-mu-51`, `m27-mu-51-t040-disk-x2.png`); the image is
    lost in every boot of the night (Q180).
  - (e) input: **the mouse yes, the keyboard not yet**. Seen in the logs: the kernel and the kext receive the injected
    reports (`m27-mu-52`); the event drivers attach and WindowServer adds their services (`m27-mu-54`, `m27-mu-58`).
    Seen on a capture: in `m27-mu-54` the cursor at (0,0) (`m27-mu-54-m0-before.png`) leaves the corner after the
    injected move (`m27-mu-54-m1-moved640.png`); with the cursor plane, macOS's cursor follows the move to (640,400)
    (`m27-mu-58-e1-moved.png`) and hovering the Finder in the Dock shows its « Finder » label
    (`m27-mu-58-e6-typed.png`). The keyboard's reports (`08 00 2c`, then the letters) reach `handleReport` (0x0) with no
    visible effect, and the window that opened after the click on the Apple menu cannot be attributed to the click.
  - Held 10 min with all five criteria: **no** ((a) and (b) are not reached).
    The reproduction of `m27-mu-58`: **not reproduced** (WindowServer fell back to the software cursor, `failed set_cursor_surface`; 23 040 full-frame swaps, black desktop at T+45; Q184).
    On the Pi 5: a desktop with a wallpaper, held 19 min on one core and 23 min on four (« The desktop on the Pi 5 »).
- **Injecting input under QEMU:**
  - `tools.qemuboot … --input` (through `mubootgpt.sh NAME … --input`) attaches `usb-kbd` (port 2) and `usb-tablet`
    (port 3) on one `qemu-xhci` and opens QMP at `<work>/<NAME>.qmp.sock` (the `# qmp:` line of `NAME.meta.txt`);
    in the guest our xHCI binds them as `hid0`/`hid1` and the kext publishes them as IOHIDDevices.
  - `python -m tools.qemuinput --sock work/NAME.qmp.sock click X Y | move X Y | key meta_l-spc | type TEXT`: the
    pointer is absolute, in framebuffer pixels (`--fb`, 1280x800 by default) scaled to 0..32767.
  - `work/inject-e.sh NAME [WAIT]` runs the criterion (e) sequence: capture `e0`, click on the Apple menu at (27,13),
    Escape, Cmd-Space, type `terminal`, Escape, with a full-size capture after each step (`work/fbshot.py NAME LABEL`
    → `work/NAME-LABEL.png`, read at `0x23f000000 − 0x40000000` of the RAM file, with the non-black count over 10 556
    samples).
    `work/inject-e2.sh NAME` (used in `m27-mu-58`) is the second form: move to (640,400), click on the Apple menu at
    (27,13), Escape, click on the Finder in the Dock at (515,760), Cmd-Space, type `terminal`, a capture after each
    step (`work/NAME-e1-moved.png` to `-e6-typed.png`).
  - Proof lines: serial `dtv usb-hid: unit N: event driver … attached on the IOHIDInterface`, then `DtvUSBHIDPointer:
    absolute pointer event N (x …, y …, buttons …)`; WindowServer (harvest) `Service added: IOHIDService
    name:IOHIDEventDriver …` and `… name:DtvUSBHIDPointer …`.
- **The Pi 5** (`HIL_JOURNAL.md`, entries of 2026-12-18; the facts in `docs/facts.md`, « The macOS 27.2.1 set on the
  bench unit »):
  - The set: `bash work/mission-apfs/pi5/mk-pi5-set.sh PRELINK build/netboot/NAME "EXTRA_LINE"` builds the loader at
    `0x80000` from a copy of `bootloader/` with the payload cap raised to 128 MiB (the payload is 75 MB; the image
    differs from the board loader by one instruction), a `config.txt` with `ramfsaddr=0x10000000`, 1920×1080×32 and
    `pciex4_reset=0`, a payload packed with `--pcie-brcm` (checked after the pack: `/arm-io/pcie2` present, no QEMU
    ECAM, no virtio-mmio), the board's DTB and a `manifest.txt`.
    Sets so far: `m27-desk-1` (prelink `work/usb/u1.macho`) and `m27-desk-2` (`g1-hid1`, `EXTRA_LINE` =
    `dtvsbcheck=1 dtvfbpid=1 dtvswapexact=2 dtvmetal_xrclamp=1`).
  - The bench, from a neutral state back to it: `./hil_tools/hil setup`, `./hil_tools/hil-deploy build/netboot/NAME`,
    `./hil_tools/hil run --timeout 480 --wait-sd 0 --expect 'dtv usb-disk: unit 0'`, then `./hil_tools/hil-deploy
    --empty`, `./hil_tools/hil setup --uninstall`, `./hil_tools/hil-power off --wait-sd 0`.
    Once the SSD holds the root, the desktop run is `./hil_tools/hil run --timeout 3600 --wait-sd 0 --no-stop --expect
    'Darwin Kernel Version'` with `./hil_tools/hil-screen logs/<name>.jpg` captures taken alongside
    (`reports/night-f`, § 5).
  - `m27-desk-1` (02:41Z, `logs/uart_20261217-224207.log`, `logs/screen_20261217-224207.jpg`): the XNU banner of the
    macOS 27 kernel on the board at +71.0 s and its console on HDMI, then `dtv pcie: no brcm,bcm2712-pcie node, off`,
    no xHCI, `Still waiting for root device` and the panic: the set's ADT had no PCIe node (fixed by `--pcie-brcm`).
  - `m27-desk-2` (03:37Z, `logs/uart_20261217-233714.log`): PCIe2 up at gen2 x4, RP1, both DWC3 xHCI, a USB keyboard
    (`045e:0745`) bound and registered as an IOHIDDevice, the SSD found (`dtv msd: USB HIKVISION PSSD 1401: 250069680
    blocks x 512 B (122104 MiB)`, `dtv usb-disk: unit 0`), then `Still waiting for root device` and the root-wait panic
    at +144 s: the SSD does not hold the macOS image yet.
  - No input goes from the bench to the board: the bench wires only the UART, the HDMI capture, Ethernet and the smart
    plug (`reports/night-f`, § 6); a keyboard plugged into the board itself is bound (`m27-desk-2`).
  - **The step that was left to the author: writing the SSD** (`work/mission-apfs/pi5/WRITE-SSD.md`, nothing of it
    run by an agent; done on 2026-12-18 at 09:30Z, « The desktop on the Pi 5 »). The shape: an APFS clone of the base, `cp -c base-27.2.1-gpt-gpu7c.img ssd-27.2.1-gpu7c.img`
    (69 258 444 800 bytes); the SSD identified by what it is (`diskutil list external physical`, `diskutil info diskN`:
    a size at least the image's, not the Mac's boot disk — `diskutil info / | grep "Part of Whole"` must differ), then
    `sudo diskutil unmountDisk diskN` and `sudo dd if=<the clone> of=/dev/rdiskN bs=4m`; after it,
    `sudo fsck_apfs -n /dev/rdiskN s2` and the same number of whole MiB hashed on both sides (`WRITE-SSD.md`, § 4).
    The SSD goes into a USB 3 port of the Pi 5 and `BOOT_ORDER` stays as it is; the next bench run is a set of the
    current prelink with the `--expect 'dtv usb-disk: unit 0'` run above, then the desktop run (Q186).
- **In the repository** (commits `cb83a9c..78ab3af`): `a17d48a` `tools.qemuboot --input`/`--qmp` and
  `tools.qemuinput`; `4789576` `tools.adt`/`tools.payload --pcie-brcm`; `32d496b` the bench journal; `23599ff` the Metal
  plug-in (the first WindowServer's `SIGTRAP`, client-storage textures that follow their pages, `dtvmetal_xrclamp=1`);
  `dae51cf` the kext's `dtvswapexact=`, `dtvfbpid=1`, `dtvfbuuid=2`; `ed0ed4d` patch 0171 (USB HID over the xHCI core);
  `a5e130b` the kext `DtvUSBHID`; `f208481` patch 0172 (Quarantine answers calls 180 and 182); `78ab3af` the cursor
  plane (`dtvfbcursor=1` in `kexts/DtvGraphics/DtvMobileFramebuffer.cpp`, aligned console accesses, prelink `g1-hq4`).

### The desktop on the Pi 5 (2026-12-18, `m27-desk-3` and `m27-desk-4`)

The first macOS 27.2.1 desktop on the real board: the QEMU recipe of `m27-mu-58`, the root on the USB SSD, one core
and then four.
Sources: `HIL_JOURNAL.md` (entries of 2026-12-18 09:47Z and 10:28Z), the UART logs and HDMI captures in `logs/` (not in
git), `ETAT.md`, section « Suite (2026-12-18…) » (bench tree).
The board facts are in `docs/facts.md`, « The macOS 27.2.1 set on the bench unit »; Q186 is answered.

- **The SSD:** the author wrote the HIKVISION PSSD (128 GB) on 2026-12-18 at 09:30Z from the Mac, with `dd` of
  `work/apfs/ssd-27.2.1-gpu7c.img` (an APFS clone of the `gpu7c` base, 69 258 444 800 bytes, at 390 MB/s), as
  `WRITE-SSD.md` describes; the eject failed because macOS had mounted one of its volumes before it was unplugged.
- **The sets:** `work/mission-apfs/pi5/mk-pi5-set.sh`, which now takes `CPUS=` and `HIDEPATH=`; each set's
  `manifest.txt` records its line. Both use prelink `g1-hq4` (kernel `w28`, patches through 0172 and the kext with
  `DtvUSBBlock`, `DtvUSBHID` and the cursor plane; sha256 `bd975d76…`), the loader at `0x80000` with the 128 MiB payload
  cap, the same `config.txt` (`ramfsaddr=0x10000000`, 1920×1080×32, `pciex4_reset=0`) and an ADT with `--pcie-brcm`:

  ```sh
  W=~/dev/darwintv-apple/macos27/work
  HIDEPATH=/System/Library/CoreServices/UserAccountUpdater,/usr/libexec/audiomxd \
    bash $W/mission-apfs/pi5/mk-pi5-set.sh $W/prelink/g1-hq4.macho build/netboot/m27-desk-3 \
    "dtvsbcheck=1 dtvfbpid=1 dtvswapexact=2 dtvmetal_xrclamp=1 dtvfbcursor=1"
  CPUS=4 HIDEPATH=/System/Library/CoreServices/UserAccountUpdater,/usr/libexec/audiomxd \
    bash $W/mission-apfs/pi5/mk-pi5-set.sh $W/prelink/g1-hq4.macho build/netboot/m27-desk-4 \
    "dtvsbcheck=1 dtvfbpid=1 dtvswapexact=2 dtvmetal_xrclamp=1 dtvfbcursor=1 ml-timeout-lock-scale=100 ml-timeout-ticket-lock-scale=100"
  ```

  The line of `m27-desk-3` (its manifest):

  ```text
  debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress launchd_log_serial=1 dtvcrash=1 dtvsha3=1 dtvtrap=1
  dtv_permissive=1 ipc_control_port_options=0 rootauth=0 dtvpacpager=1 dtvmetal_software=1 dtvmetal_generic=1
  dtvmetal_fc=1 dtvhidepath=/System/Library/CoreServices/UserAccountUpdater,/usr/libexec/audiomxd
  dtvmetal_procs=WindowServer dtvsbcheck=1 dtvfbpid=1 dtvswapexact=2 dtvmetal_xrclamp=1 dtvfbcursor=1
  ```

  `m27-desk-4`: the same with `cpus=4`, then `ml-timeout-lock-scale=100 ml-timeout-ticket-lock-scale=100` at the end.
- **The bench:** `./hil_tools/hil setup`, `./hil_tools/hil-deploy build/netboot/m27-desk-3`, `./hil_tools/hil run
  --timeout 2400 --wait-sd 0 --no-stop --expect 'Got boot device'`, and `./hil_tools/hil-screen
  logs/screen_desk3_tNN.jpg` about every 4 min; then at once, the bench left armed, `hil-deploy build/netboot/m27-desk-4`
  and the same run with `--expect 'CPUs running'` (`logs/screen_desk4_tNN.jpg`); at the end `hil-deploy --empty`,
  `hil setup --uninstall`, `hil-power off --wait-sd 0`.
  The capture labels `tNN` are names, not minutes: the table gives each capture's time after the run's start.
- **One core against four** (times `+N s` are the UART capture's; the guest-clock times are launchd's own stamps,
  read in the log, never from the moment a line arrives — the serial console lags, below):

  | | `m27-desk-3`, one core | `m27-desk-4`, four cores |
  |---|---|---|
  | run, UART log | 09:47Z, `logs/uart_20261218-054710.log` | 10:28Z, `logs/uart_20261218-062802.log` |
  | boot of the SSD | the first (the first login's work happens here) | the second (the first login's work already done) |
  | XNU banner | +82.3 s | +86.8 s |
  | cores | one | `DtvCPU: 4 of 4 CPUs running` at +87.9 s |
  | root | `Got boot device = …DtvUSBBlock…HIKVISION PSSD…Container@2/…/Macintosh HD@1` at +84.7 s, `/sbin/launchd` at +85.0 s | the same at +88.9 s, `/sbin/launchd` at +89.2 s |
  | first WindowServer | `exit(0), ran for 27187ms`: the early exit, then `WindowServer[207]` is spawned | keeps the session and draws (no early exit) |
  | first WindowServer's spawn → Dock (guest clock) | **8 min 55.6 s** (01:40:00.30 → 01:48:55.88) | **5 min 00.7 s** (01:55:31.82 → 02:00:32.56) |
  | kernel → Dock (the guest clock from the payload's time, ±1 s) | 10 min 10 s | 6 min 19 s |
  | WallpaperAgent, Keyboard Setup Assistant (after the Dock) | +7.2 s, +1 min 21.3 s | +4.4 s, +17.9 s |
  | the desktop on HDMI | first on `t20` (16 min 28 s after the run's start; not on `t16`, 12 min 31 s), the same frame to `t40` (35 min 40 s): six byte-identical captures, 19 min | first on `t16` (12 min 17 s; not on `t12`, 8 min 26 s), the same frame to `t40` (35 min 23 s): seven byte-identical captures, 23 min |
  | panics | 0 | 0 |

  In both runs no `dtv crash` names WindowServer, loginwindow, the Dock, the Finder, SystemUIServer or WallpaperAgent;
  background daemons do crash (`mobileactivationd`, `apsd`, …).
- **What the screen shows** (`logs/screen_desk3_t36.jpg`, `logs/screen_desk4_t40.jpg`): a macOS desktop with a still
  Apple wallpaper drawn by macOS — a Golden Gate photograph, likely the Aerials still (the board was not harvested, so
  which provider drew it is not read); a black band under the menu bar; the Finder's menu bar (Apple, Finder, File,
  Edit, View, Go, Window, Help) with the Spotlight loupe and nothing else on its right; the Dock with five icons, the
  Finder's whole (QEMU's is half black, Q180); the « Macintosh HD » label without its icon; the cursor at the top
  left; and the Keyboard Setup Assistant that macOS opened for the USB keyboard (« Your DarwinTV USB device cannot be
  identified… »). In `m27-desk-4` the same window is drawn blank (white, no text).
- **The criteria on the Pi 5:** (a) **yes** — the route's first wallpaper, on both runs, held 19 and 23 min; (b)
  **partly** — the menus and Spotlight, no clock, no Control Center; (c) **five icons yes**, the Dock's background not
  assessed; (d) **the label only**; (e) **not injectable from the bench** (no HID link from the PiKVM to the board),
  but macOS reacted to the physical USB keyboard plugged into the board (the Keyboard Setup Assistant).
- **The serial console lags** (115 200 baud, `launchd_log_serial=1`), and the lag grows with the volume of launchd's
  lines: in `m27-desk-3` none at launchd's first lines, ≈ 6 min at the first WindowServer's spawn line, ≈ 16 min at the
  Dock's, ≈ 21 min at the Keyboard Setup Assistant's — the desktop is on HDMI at 06:03:39 AST while the Dock's spawn
  line arrives at 06:14:37; in `m27-desk-4`, a second boot with fewer lines, ≈ 36 s at the Dock's. Read the times from
  launchd's stamps (`docs/facts.md`, the row of the serial lag), and the screen from `hil-screen`.
- **What four cores change:** the Dock comes 3 min 55 s sooner after the first WindowServer (8 min 55.6 s → 5 min
  00.7 s) and the desktop is on HDMI by the capture before (`t16` against `t20`); the first WindowServer keeps the
  session instead of taking the early exit — the normal path, as `reports/smp-q183` reads it (Q183). Caveat: the
  four-core run is the SSD's second boot, so part of the gain may be the first login's work not redone; a one-core
  run on a second boot is the fair comparison (not run).
- **Next** (the author's priority of 2026-12-18): Metal on the board's V3D through Mesa instead of softpipe, then the
  comparison of software Metal against V3D on the Pi 5 (Dock time, the first WindowServer's exit, `hil-screen`);
  under QEMU, `dtvmetal_async` on four vCPUs (`m27-mu-60`, Q183): 0 panic, `DtvCPU` 4 of 4, the first WindowServer exits early after 39 s; the Dock 35 min 54 s after the first WindowServer's spawn (one vCPU, `m27-mu-58`: about 24 min) and the desktop forming at T+55 (menu bar, Dock with 5 icons); `dtvmetal_async=2` runs without deadlock, but command buffers run up to 554 s after their commit (`a command buffer of 4 draws … took 27568 ms … 554545 ms after`): the submission queue builds a backlog and nothing is gained under TCG — the mode stays opt-in, and the real GPU (V3D) on the Pi 5 is the lever.
