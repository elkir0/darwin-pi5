# The root of macOS 27 (lot L8)

Inputs of `scripts/mkroot-macos.sh` for a root of macOS 27.2.1, made from the restore image's system volume
and SystemOS cryptex mounted read-only (nothing of Apple's is in this directory: guest paths only).

- `paths-core.txt`: `launchd` and what it runs before any service (dyld, xpcproxy, the programs of its
  boot tasks, the HFS+ and APFS mount helpers, the root's links).
- `launchagents.txt`: the LaunchAgents the root carries (the 13.5 route's open session, Dock, Finder,
  SystemUIServer, ControlCenter and the per-user services around them, and what 27 adds: `WindowManager`,
  `NotificationCenter`, `usernoted`, `talagent`, the `UserEventAgent`s of Aqua and LoginWindow, and `WallpaperAgent`,
  which has the desktop picture drawn on 27 where 13.5's Dock drew it, Q127): about 130 MiB.
  All 487 LaunchAgents of 27.2.1 would add 1.67 GB to a root that lives in the guest's RAM.
- `include-trees.txt`: whole trees the root carries (`/System/Library/OpenDirectory` and the ICU data its
  `PlistFile` module needs, the file systems' bundles, the login chain the 13.5 route opened a session with:
  AccountPolicy, PAM, the SecurityAgent mechanisms, LoginUIKit, `/System/Library/Security`, the time zones, and the
  sandbox profiles `WindowServer`'s set-up enters, `m27-b28`; QuartzCore's and the MPS bundles' shaders, `m27-b61`;
  AppKit's built-in appearances, `m27-b63`; CoreFoundation's own bundle directory and LaunchServices'
  `CoreTypes.bundle`, which `lsd` and `systemstatusd` die without, `m27-b63` to `m27-b65`; the wallpaper's trees,
  which `WallpaperAgent` names: the image extension, the software HEVC decoder, the seven `Wallpaper*` frameworks'
  directories; ExtensionKit's 67 descriptors of extension points and `DeviceManagement.framework`, which `dmd`
  reads its models from, `m27-b86`: the closure follows code, and these are data; the four frameworks of the
  icons, whose metallibs and assets `iconservicesagent` fails without, `m27-b84` to `m27-b86`).
- `fonts.txt`: the 33 fonts of a Latin desktop (48 MiB): the system font, the Latin families and the fallback
  fonts, the top-level files of the volume's `/System/Library/Fonts` under 12 MiB without the fonts of the other
  scripts. The root held no font until `m27-b86` and `fontd`, once launched, ended Finder on each of its requests;
  the RAM disk of the lab is wired whole, so the whole directory (564 MiB) is for a root that is not in RAM.
- `apple-signed-trees.txt` (`--apple-signed`): the trees the root keeps as Apple signed them, neither rewritten
  nor signed: `SecurityAgent.bundle`, `authorizationhost.bundle` and the mechanisms of `SecurityAgentPlugins`.
  macOS 27's `authd` hard-codes an `anchor apple` code requirement on the first two and refuses the ad hoc
  copy the recipe makes of every other Mach-O, so no mechanism ever answers and `loginwindow` exits
  (`m27-b69`); 13.5's `authd` has no such requirement. The kernel emulates the instructions the rewrite would
  have replaced. Not a security relaxation: `authd`'s check stays and is met.

The services' programs and bundles come from `tools.rootimage.closure`:

```sh
python -m tools.rootimage.closure --os OS --also-root CRYPTEX --cache CRYPTEX/System/Library/dyld \
    --seed-dir /System/Library/LaunchDaemons \
    $(grep -v '^#' configs/macos-27/launchagents.txt | sed 's|^|--seed-plist |') \
    --include-file configs/macos-27/paths-core.txt --include-file configs/macos-27/include-trees.txt \
    --include-file configs/macos-27/fonts.txt \
    --out paths.txt --dirs-out dirs.txt --missing-out missing.txt --unreadable-out unreadable.txt \
    --missing-dylibs-out missing-dylibs.txt
```

`--also-root` adds the SystemOS cryptex's files to the volume's (the guest sees both at `/`), and `--cache`
follows every listed Mach-O's dylib dependencies that the dyld cache does not hold: on 27.2.1 two, among them
`/usr/lib/libLaunchServicesSupport.dylib`, a file of the cryptex that `loginwindow` loads (m27-b19: 17
crashes; m27-b22 on: it runs). The 30 dependencies the tool reports missing are weak links to Apple-internal
libraries and to frameworks this restore image does not ship.

The Data template's files, the local directory node and `/etc/master.passwd`, and the 13.5 route's `/sbin/mount`
stand-in come from `tools.rootimage.datatemplate`, as an `--extra` directory of `scripts/mkroot-macos.sh`:

```sh
python -m tools.rootimage.datatemplate --os OS --out data/extra --paths-out data/paths.txt \
    --dirs-out data/dirs.txt --unreadable-out data/unreadable.txt --mount-shim tools/init/dtv-shim-mount
```

The node and `master.passwd` are **reconstructions**, generated from the template's `/etc/passwd` and `/etc/group`:
Apple's own are mode 0600 and have not been read (Q139). The tool says so in the image too
(`/private/etc/dtv-dslocal-reconstructed`). Then `scripts/mkroot-macos.sh --paths` (the two lists merged) `--dirs`
(likewise) `--extra data/extra`.

`/bin/sh` is in `paths-core.txt`: the LaunchDaemons of ours run under it (`m27-b29`). Three things the lab boots of
`WindowServer` used are **not** in the recipe, because they are workarounds of open questions, not answers: the
per-user folder of uid 88 made in the image, the membership services taken out of `opendirectoryd`'s plist (Q140)
and `clocksyncd`'s plist set aside (Q141) (`docs/research/2026-12-13-macos-27-first-kernel.md`, L9).
Since 2026-12-14 they are recipe inputs of their own, with the probes of the lab boots, under [`lab/`](lab/README.md):
`--plist-edit` files, a `--dirs` list and an `--owners` manifest, each named by a boot tag; no image is changed by
hand any more. Patch 0131 answered Q140 (`m27-b60`): the membership workaround is gone.
