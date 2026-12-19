# kexts/ — our kexts on the macOS route (ADR 0020)

A kext of ours lives here as `kexts/<Name>/`: C++ sources and an `Info.plist`, with the class
and bundle names of ours (`Dtv…`, `com.darwintv.…`). It is compiled for the kernel variant
at macOS's kext ABI (`-DDARWIN_TV_KEXT_ABI_MACOSX`), linked by Apple's `ld -kext` at the final
addresses `tools/prelink` plans for its segments, and placed after the prelinked closure by
`tools/prelink --external-kext` — ADR 0020. Nothing of Apple's enters the repository.

## DtvGraphics

One kext, five classes (ADR 0018 point 2):

- `DtvMetalAccelerator`, an `IOAccelerator` matching on `IOResources` and carrying
  `MetalPluginName` / `MetalPluginClassName` — what macOS 13.5's Metal reads on services
  conforming to `IOAccelerator` (Q119); with the boot argument `dtvmetal_plugin=data` the class
  replaces its `MetalPluginName` with `../../../Library/Extensions/DtvMetal` in `start()`, so
  that Metal's `/System/Library/Extensions/<name>.bundle` reaches the bundle we place on Data
  through `/Library`'s firmlink instead of the read-only volume System (ADR 0023);
- `DtvMobileFramebuffer`, a subclass of Apple's `IOMobileFramebufferLegacy` and the
  accelerator's child in the registry: Apple's `com.apple.iokit.IOMobileGraphicsFamily`
  owns the user client, the swap queue and the notifications, the subclass supplies the pure
  virtuals (on this branch the slots and offsets read in macOS 27.2.1's collection
  `kc-vma2-27.2.1.bin`; the 13.5 kext, read in `kc-vma2.bin`, is frozen under the tag
  `macos-13.5-frozen`) and runs the swap engine:
  it accepts every swap, copies layer 0's IOSurface into the boot console's frame and retires
  the swap on a 16 ms timer (the lab notes (not published) section 5, after
  `AppleParavirtDisplay`). Slot 343, `swap_set_color_matrix`, keeps the last matrix received and
  answers `kIOReturnSuccess` — the base class answers `kIOReturnUnsupported` and `AppleParavirtDisplay`
  answers success in the collection — so WindowServer stops retrying the accessibility matrix at ~50 Hz
  (`IOMFB was not able to set accessibility matrix`: 30 195 lines in `m27-mu-33`, 5 with the rebuilt
  kext in `m27-mu-35`; Q168's chain).
- `DtvNullEthernet`, a subclass of Apple's `IOEthernetController`
  (`com.apple.iokit.IONetworkingFamily`) with no device behind it (Q141): Apple's
  `IOTimeSyncClockManager` registers only once it finds a built-in `IOEthernetInterface`
  carrying an `IOMACAddress` — it takes its clock identifier from the first built-in
  Ethernet-class interface's MAC — and QEMU runs with `-nic none`, so nothing we load is a
  network controller; without this class `clocksyncd`, and `WindowServer` behind it, wait
  for ever. The class attaches one interface with a locally administered MAC
  (`02:44:54:56:00:01`, overridable with the boot argument `dtvether_mac=`), publishes one
  automatic medium, reports the link valid and active, and drops every packet. Its parent's
  declaration is generated into `build/kexts/gen/IOEthernetController.h`; the pure slot 362,
  `getHardwareAddress`, which no Apple subclass of the collection implements, is named with
  `tools/kexthdr generate --pure-name`.
- `DtvVirtioBlock`, a subclass of Apple's `IOBlockStorageDevice`
  (`com.apple.iokit.IOStorageFamily`) driving QEMU's virtio-mmio block device, polled (ADR
  0023 point 2, phase P3): matched on `IOResources`, it reads the `/arm-io/virtio-mmio` node
  `tools/adt` writes when `tools.qemuboot` runs with `--disk`, scans the bank's slots for the
  first virtio 1.x block device, negotiates `VIRTIO_F_VERSION_1` (required) and
  `VIRTIO_BLK_F_FLUSH` / `VIRTIO_BLK_F_BLK_SIZE` when offered, and serves `doAsyncReadWrite`
  from one split virtqueue in contiguous memory, polling the used ring with a bounded wait;
  without the node (the card, or QEMU without `--disk`) it fails quietly. Apple's
  `IOBlockStorageDriver` and `IOMedia` then appear above it, and APFS can attach. Its
  parent's declaration is generated into `build/kexts/gen/IOBlockStorageDevice.h`; the 14
  pure slots are named from `AppleVirtIOBlockStorageDevice` with
  `tools/kexthdr generate --pure-names-from`.
- `DtvUSBBlock`, a subclass of Apple's `IOBlockStorageDevice` (`com.apple.iokit.IOStorageFamily`)
  backed by the kernel's USB mass-storage disk (ADR 0023 point 2, "or a USB SSD"; the gate G3g
  of ADR 0014, `docs/hardware/usb-ssd-root.md`): matched on `IOResources` with
  `IOResourceMatch DtvUSBDisk`, the resource the kernel publishes once unit 0 of its USB stack
  is ready, it reads the geometry of unit 0 through the kernel's `dtv_usb_disk_*` functions
  (declared `extern "C"` in the source), and serves `doAsyncReadWrite` from a 1 MiB bounce
  buffer in chunks, on one thread call (a serialized command path: `dtv_usb_disk_rw` blocks, so
  the transfer never runs in the caller's context), with a lock serializing the queue, the
  transfers and the flush; `doSynchronize`/`doSynchronizeCache` call `dtv_usb_disk_flush`.
  Apple's `IOBlockStorageDriver` and `IOMedia` then appear above it, and APFS can mount the
  root from the USB SSD. Its parent's declaration is the same generated
  `build/kexts/gen/IOBlockStorageDevice.h` as `DtvVirtioBlock`'s.

## Building

```
scripts/build-kext.sh --kernel K --kernel-symbols K_UNSTRIPPED --collection KC \
    --output OUT.macho [--report R.json] -- <the tools.prelink arguments of the closure>
# or: make kext KERNEL=... KERNEL_SYMBOLS=... COLLECTION=... KEXT_OUT=... PRELINK_ARGS='-- ...'
```

The steps, all under `build/kexts/` (git-ignored): `tools/kexthdr generate` writes the
declarations of Apple's classes into `build/kexts/gen/`; the sources compile with Xcode's
clang against the variant's exported headers; `tools.prelink --external-plan` writes
`build/kexts/plan.json` (one address per kext segment, the 16 KiB-aligned end of its family);
`ld -kext -segaddr` links the kext there; `tools/kexthdr check` compares the five classes' vtables
with Apple's slot by slot; `tools/prelink --external-kext` places the kext and writes the
image and its report.

On this branch, against macOS 27.2.1's collection (`m27-b50`; the three data words are Libm's and
corecrypto's tables inside `__text`, `docs/facts.md`):

```
scripts/build-kext.sh --kernel K --kernel-symbols K.unstripped --collection kc-vma2-27.2.1.bin --output OUT.macho -- \
    --root com.apple.filesystems.hfs.kext --root com.apple.AppleFSCompression.AppleFSCompressionTypeZlib \
    --root com.apple.iokit.IOSurface --root com.apple.iokit.IOHIDFamily --root com.apple.iokit.IOGPUFamily \
    --root com.apple.iokit.IOAVFamily --root com.apple.iokit.IOGraphicsFamily \
    --root com.apple.iokit.IOMobileGraphicsFamily --root com.apple.iokit.IOTimeSyncFamily \
    --root com.apple.plugin.IOgPTPPlugin --root com.apple.iokit.IONetworkingFamily \
    --drop-personality com.apple.driver.AppleARMPlatform:AppleARMCPU --rewrite-pac \
    --data-word 0xfffffe0007f99558 --data-word 0xfffffe0009ccfefc --data-word 0xfffffe0009cd81bc
```

`--root com.apple.plugin.IOgPTPPlugin` is there for Q141: `IOTimeSyncDaemonService` lives in that plug-in, not in
`IOTimeSyncFamily`, and registers and matches once the plug-in is in the closure; the closure grows to 33 modules.
`--root com.apple.iokit.IONetworkingFamily` is there for Q141 too, for `DtvNullEthernet`'s parent class: it adds no
module — `IOTimeSyncFamily` and `IOgPTPPlugin` already list it in their `OSBundleLibraries` — so the closure stays at
33 modules from 11 roots. `--root com.apple.iokit.IOStorageFamily` (ADR 0023 P3, `DtvVirtioBlock`'s parent class) adds
no module either: `com.apple.iokit.IOStorageFamily` is already in the closure.

The image is 75218944 bytes (71.7 MiB): under the lab loader's 128 MiB payload cap (134217728 bytes), over the
default loader's 64 MiB cap (Q135).

The kernel it is built against is the one of `patches/` through 0136 (`xnu-12377.121.6`, `BCM2712`, the macOS
variant): the six kernel patches the login chain and the session needed (0131 to 0136) change no kext and
no collection, so the kexts of the image of the desktop's boots are those of `m27-b61`'s. The lab line under QEMU
boots it with `dtv_permissive=1` (ADR 0019),
`dtv_mock_rw=1` (the RAM disk written in place, patch 0130), `dtvmetal_software=1 dtvmetal_generic=1 dtvmetal_fc=1`
(the 13.5 route's Metal in software), and reads it with `dtvcrash=1` (a crash on the serial line, patch 0089),
`dtvexit0=1` (an exit of status 0 traced, patch 0132), `dtvsha3=1` (the SHA-3 group emulated, patch 0133),
`dtvtrap=1` (the table of the emulated classes, every 30 s of the guest) and, since `m27-b78`, the stand-in of
patch 0134 for AMFI's syscalls (a policy named "AMFI" that answers "match" under the profile only: libxpc's code
requirement check, Q162) and, since `m27-b81`, the stand-ins of patches 0135 and 0136 for the Sandbox's extensions (the issue of
an extension answered with a token of ours, and the consumption of that token answered, under the profile only, Q166).

The kext cannot be built without the author's kernel collection: the declarations of Apple's
classes are read from it at build time.

## Never commit anything from build/kexts/gen/

`build/kexts/gen/*.h` declares Apple's classes (`IOMobileFramebufferLegacy`,
`IOAccelerator`, …) with their virtual functions in Apple's vtable slots, read from the
collection. It is generated at build time and lives in `build/` only, which is git-ignored: no
Apple byte enters the repository. The same holds for `build/kexts/plan.json`, the objects
and the linked `build/kexts/DtvGraphics`.
