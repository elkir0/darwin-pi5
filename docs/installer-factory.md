# The installer factory

For who maintains the project: how a kit is made, what may be in it, what the installer does with it. The user's guide is
[Making a disk](install.md), the reasons are in [ADR 0024](decisions/0024-an-installer-factory.md).

```text
builds of this repository ──► python -m tools.installer kit ──► dist/darwin-pi5-installer-<version>.zip
                                 closed list + two refusals
user's restore image + kit ──► ./darwin-pi5-install image ──► one file, a whole disk ──► write ──► the Pi 5, alone
```

## Making a kit

```sh
make installer-loader CROSS_COMPILE=aarch64-linux-gnu-     # kernel8.img linked at 0x80000, for payloads of 128 MiB
make installer INSTALLER_ARGS='--inputs my-builds.json'    # dist/darwin-pi5-installer-<version>.zip and its .sha256
python -m tools.installer inputs --inputs my-builds.json   # what is needed, where, and what is there
python -m tools.installer check dist/….zip                 # both refusals and the digests, on a kit that exists
```

`my-builds.json` says where the products of the builds are, relative to itself; what it does not say is looked for at the usual place:

| Input | Made by |
|---|---|
| `kernel`, `kernel-symbols` | `scripts/build-xnu.sh`, the macOS variant: stripped, and unstripped of the same build |
| `kext` | `scripts/build-kext.sh`, linked for **this** kernel, the collection of 27.2.1 and the arguments of `prelink` |
| `prelink`, `kext-plist` | the arguments of that closure and the kext's `Info.plist`, the repository's by default (`configs/installer/prelink.json`, `kexts/DtvGraphics/Info.plist`): give others for a kext of another day |
| `loader` | `make installer-loader` |
| `device-tree` | `make fetch-dtb` |
| `metal` | `scripts/build-metal-macos.sh`: `DtvMetal.bundle` with `libdtv-air.dylib` inside. The film decoder's front end is in it |
| `hdmi-audio`, `null-audio` | `tools/audio/*/build.sh` |
| `display-keep` | `tools/guest-update/display-keep` |
| `wifi-tool` | `scripts/build-wifi-tool.sh` |
| `companion` | `scripts/build-companion.sh`: `dtv-companion-helper` (`/usr/local/libexec/dtv/`) and `Pi Companion.app` (`/Applications/`); its launchd job (`org.darwin-pi5.companion.plist`) comes from the repository |
| `lzfse-lib` | `scripts/build-lzfse.sh`: Apple's open-source LZFSE for Linux (x86-64, arm64) and Windows (x86-64), at a pinned commit; a Mac has its own |
| `apsl` | `APPLE_LICENSE` of the XNU sources: a binary of XNU travels with the whole text |

Options worth knowing:

- `--collection FILE`: your copy of Apple's kernel collection (`kernelcache.release.vma2`, opened). The kernel is joined once
  here and its SHA-256 recorded; each user's Mac must then get the same. The file itself never enters the kit.
- `--scrub OLD=NEW`: writes NEW over OLD in the programs, at the same length, and signs again ad hoc what was signed. For builds that
  have the builder's folder in their strings. The manifest marks them `scrubbed`. **Prefer to build without the paths**
  (`-ffile-prefix-map`), since a scrubbed program is not, byte for byte, the one that was tried on the board.
- `--forbid WORD`: one more word that must not be there. The name of the account that builds always is one.
- `--partial`: goes on without the inputs that are missing. The kit is named `…-partial.zip`, says so in its manifest, and its
  installer refuses to make a disk.

The same inputs at the same commit give the same bytes: sorted, dated from the commit, no trace of when or where.

## Making the application

**darwin-pi5 Installer** is the same kit with a window in front ([its parts and their contract](https://github.com/elkir0/darwin-pi5/blob/main/tools/window/README.md)).
Its engine is the kit's own program, started as `darwin-pi5-install serve`.

```sh
scripts/app-python.py cpython-3.13.18+20261215-aarch64-apple-darwin-install_only_stripped.tar.gz build/app-python
scripts/build-installer-app.sh --kit dist/unpacked/darwin-pi5-installer-<version> --python build/app-python
```

- The archive is of [python-build-standalone](https://github.com/astral-sh/python-build-standalone) (Astral): the script names the version, and refuses any file but the one
  whose SHA-256 it has. It keeps what the kit may import, 27 MB, with the licences (`tools/window/licences/PYTHON.txt`).
- The signature is *ad hoc*. A certificate of Apple's (Developer ID) and its notarisation would spare the user the detour by *Open Anyway*, and would write
  the name of its holder in the application: the author has not decided.
- To see the window with invented drives and nothing written: start the application's program with `DTV_INSTALLER_ENGINE=$PWD/tools/window/fake_engine.py` in its environment.

## Making the application for Windows

The same window and engine, packaged in a ZIP (`darwin-pi5-Installer-windows.zip`, with its `.sha256`).

```sh
scripts/app-python.py --system windows ARCHIVE build/app-python-windows
scripts/build-installer-exe.sh --kit dist/unpacked/darwin-pi5-installer-<version> --python build/app-python-windows --packages build/nuget
```

- It needs the .NET SDK, on a Mac or on Linux.
- The Python archive and the two NuGet packages (`microsoft.web.webview2` `1.0.4443.33`,
  `microsoft.netframework.referenceassemblies.net48` `1.0.3`, placed in `build/nuget`) are taken by hand.
- The result is not signed.

## What may be in a kit

`tools/installer/kitlist.py` is the list, file by file, with the licence of each. A file that it does not have stops the factory, even in
a bundle given as an input. On top of it, `tools/installer/refuse.py` reads each file whole, archives opened:

| Refused as Apple's | Refused as personal |
|---|---|
| IM4P, IMG4, AEA, DMG, APFS, HFS+, dyld cache, Apple Archive, `pbzx`, LZFSE, restore image | the home folder of a user (`/Users/…`, `/home/…`) |
| a Mach-O signed by a team, or with a certificate, or marked as a platform binary | an e-mail address |
| a signature identifier or a bundle identifier in `com.apple.` | an address of a private network |
| a Mach-O whose install name is a system library's | a private or public SSH key, a token |
| a kernel with kexts already in it, a kernel collection, a universal binary | the name of who builds, and the words of `--forbid` |
| any Mach-O that the list does not name, alone or inside another file | |

What the check cannot see: a file of Apple's that is plain text or data without a mark, put by hand in the list. The list is short to be
read in a review.

To add a file: a line in `kitlist.py` with its licence, its notice in `THIRD_PARTY_LICENSES.md`, a run of `tests/test_installer_kit.py`.

## What the installer does

The first start on the Pi runs `configs/installer/firstboot.sh` once, as root: the network services, the names, the time zone, then
`quiet-services.sh`, `rest-services.sh on` and `network-time.sh`, as the bench's update does. It then takes itself away.

`tools/installer/`, all of it in the kit but `kit.py`, `kitlist.py`, `refuse.py` and `__main__.py`. It runs with Python 3.9, the one a Mac
has (`py39.py` gives the repository's tools what they use of 3.11).

| Step of `image` | Module | What it makes |
|---|---|---|
| the restore image | `media.py` | System, SystemOS, AppOS images, the kernel collection, three trust caches; digests pinned |
| the kernel | `kernel.py` | Apple's kexts joined (`tools.prelink`), the trust cache of Apple's three lists and our programs |
| iSC | `rootfs.py` | 2 GiB, with the volumes xART, Preboot and Hardware |
| macOS | `rootfs.py`, `filetree.py`, `apfs.py` | a clone of Apple's System image grown, with Data, Preboot and VM; the administrator account, Pi Companion in `/Applications` and the Dock; `launchd-list.plist` (`tools.launchdlist`) |
| the payloads | `kernel.py` | `payload.bin` (*open*) and `payload-strict.bin`, both from `strict.conf` of `configs/macos-27/profiles`, the first with System Integrity Protection lifted (`--lp-sip0 2`), with `launchd-list` as a blob |
| the disk | `boot.py`, `fat32.py`, `gpt.py`, `compose.py` | one file: BOOT, iSC, macOS |
| the check | `verify.py` | our reading, then `fsck_msdos -n` and `fsck_apfs -n` |

With System Integrity Protection on, `launchd` ignores `launchctl disable` for Apple's services that are not in its `RemovableServices` list, so step 5 extends Apple's file with the kit's `services.tsv` and step 6 packs the result as the `launchd-list` blob for the kernel to substitute in memory at boot without touching the System volume. Pi Companion's root helper answers only an administrator of the machine, which `rootfs.add_account` makes the new account already.

`state.json` in the work folder has the digest of what each step was made from, never the password.

### Without root

macOS lets a user attach an image, add volumes, and write files whose owner it then ignores. It refuses the owner, the flags of the
super-user, the role xART and the group of System and Data. `apfs.py` writes these in the detached file:

- **owner, group, mode, flags** (`uid`, `gid`, `mode`, `bsd_flags` of the inode record), for each file that was put on Data and Preboot.
  The values are those of Apple's template and cryptexes, read in the images themselves;
- **the group** (`apfs_volume_group_id`, at `0x3F0` of the volume superblock): the UUID of Data on both volumes. It is what AppleAPFS's own call
  wrote in the lab's image `m27-vg-08`, found by comparing the superblocks before and after;
- **the roles** (`apfs_role`, at `0x3C4`).

Each block's checksum is checked before and written after, no block is allocated, and `fsck_apfs -n` must be content.

### The disk

| Partition | Type | Size | Content |
|---|---|---|---|
| `BOOT` | EFI system | 512 MiB, FAT32 | `config.txt`, `kernel8.img`, `payload.bin`, `payload-strict.bin`, `bcm2712-rpi-5-b.dtb`, `README.txt`, `install.json` |
| `iSC` | `Apple_APFS_ISC` | 2 GiB | xART, iSCPreboot, Hardware |
| `macOS` | `Apple_APFS` | what is asked | Macintosh HD, Data, Preboot, VM |

`config.txt` differs from the bench's (`configs/pi5/config-netboot.txt`) by `usb_max_current_enable=1`, for the USB drive's current with a supply
that does not announce 5 A. No overlay is needed: the loader reads memory, framebuffer and reserved ranges from the board's tree. On a larger drive, `write`
puts the second copy of the partition table at the drive's end; the container keeps its size.

### What depends on the kernel and the loader of the kit

The factory looks into both, and writes what it finds in the manifest; the installer goes by it:

| In the manifest | Seen by | What the installer does |
|---|---|---|
| `loader.features`: `compressed-payload` | the loader's message for a corrupt LZ4 block, in `kernel8.img` | compresses both payloads (`tools.payload compress`) |
| `kernel.features`: `kernel-args` | the name `dtv-kernel-args` in the kernel (patch 0238) | splits the boot line, as `tools.bootline render --split` does; without it, one line, from which what only measures (`dtvfbcost`, then `dtvmetal_stats`…) is taken out until it has 1,023 bytes |

The network is `dtvnet_open=2`, the profiles' own: the web without Apple's servers. `--local-network` makes it `0`. There is no option for `1`,
with which macOS would talk to Apple's servers by itself.

## In GitHub Actions

`.github/workflows/installer.yml` runs by hand and on tags `v*`. It builds the loader, runs the tests and the documentation, makes the kit
with `--partial`, checks it again as a stranger would, and keeps it as an artifact of the run. The tests of the installer run on
Windows too. It cannot build XNU, the kext or the Metal
bundle, and it **publishes nothing**: a release is made by a person, from a complete kit made on a Mac.

## Before a first publication

- [x] A disk made by the installer started on a Pi 5, from USB, without the bench, in *strict*, which is the installer's own default (2026-12-27,
      `m27-ssd-01` to `-08`).
- [x] The login window: a session closed and opened again with its password on the board (`m27-ssd-09`).
- [x] A cold start that waits at the login window, on the board, from a disk made by the kit without `--autologin` (`m27-ssd-11`).
- [x] A kernel and a prelink of the kit started on the board (`w114`, `g1-sb79`, `m27-ssd-12`).
- [x] The SSD next to a keyboard on one USB controller of the Pi, with the kernel that mends it (`w114`, patch 0253; `m27-ssd-12`): `w113` does not start there (`m27-ssd-10`).
- [x] The picture behind the login window, with the Metal module `u98` (`m27-ssd-12`): green with `u96` (`m27-ssd-11`).
- [x] The application's whole way with the target *file*: Apple's restore image opened and checked, the volumes, the disk, Apple's `fsck`, in 124 s through its own
      engine and its own Python (2026-12-27); the password in no line, no log and no file.
- [x] The application writes a real drive: `authopen` has macOS ask for the administrator's password, and hands the drive over (`m27-ssd-12`).
- [x] The application taken from a download, with macOS's quarantine: *Open Anyway*, once, and the Python inside it starts (`m27-ssd-12`). **Always try with the mark on**: the disk of that trial had it on our jobs too, and launchd refused them.
- [x] The application of the release page itself, taken with a browser: its disk starts, `first boot: done` is said, and the clock is right seconds after the Wi-Fi (`m27-ssd-13`).
- [x] A whole disk made from a full kit of the day (kernel `w105`, update `u91`, then `w107` and `w108` with `u95` and Pi Companion, 2026-12-26): right for our reading and for Apple's `fsck`, and a session
      opened from it under QEMU in the *strict* profile. The bench's own Pi has `BOOT_ORDER=0xf12` (network, card): it starts such a disk with `BOOT` on a card, or with another order.
- [ ] The first start's script (`firstboot.sh`) seen at work to its end (under QEMU it was putting the services to rest, one in thirty seconds, when the trial of 15 minutes ended; launchd had our list, and the helper of Pi Companion ran): macOS starts the jobs of `/Library` with the first session, and QEMU has no
      screen for one. Same for the names, the keyboard and the language that were chosen.
- [x] The programs built without the builder's paths, or the scrubbed ones tried on the board (the kits of 2026-12-27).
- [x] `write` tried on a real drive: a USB SSD of 128 GB, twice (2026-12-27).
- [x] The commit of the kit pushed on the public repository (the kit is made in the public checkout): the licence of XNU wants the source of what is given.
- [x] The notices of Mesa for `libdtv-air.dylib`: `licences/MESA.txt` of the kit, made by `scripts/mesa-notices.py` from the files that are compiled.
- [x] The download and the opening of a whole restore image done once with the kit (2026-12-27: 25.6 GB from Apple, stopped at 339 MB and gone on with; the disk in 137 s).
