# kexts/ — our kexts on the macOS route (ADR 0020)

A kext of ours lives here as `kexts/<Name>/`: C++ sources and an `Info.plist`, with the class
and bundle names of ours (`Dtv…`, `com.darwintv.…`). It is compiled for the kernel variant
at macOS's kext ABI (`-DDARWIN_TV_KEXT_ABI_MACOSX`), linked by Apple's `ld -kext` at the final
addresses `tools/prelink` plans for its segments, and placed after the prelinked closure by
`tools/prelink --external-kext` — ADR 0020. Nothing of Apple's enters the repository.

## DtvGraphics

One kext, twelve classes (ADR 0018 point 2):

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
- `DtvEthernet`, a subclass of Apple's `IOEthernetController` driving the Pi 5's real
  Ethernet — RP1's Cadence GEM at RP1 offset `0x100000` with the BCM54213PE PHY in RGMII-ID
  at MDIO address 1, interrupt RP1 vector 6 — over the core `dtv_gem.c` (After Project
  Malum's `eth_rp1_macb.cpp`, MIT). Off by default: without the boot argument `dtveth=1` its
  `start()` logs nothing and returns false, and `DtvNullEthernet` starts instead (the two
  share the one reading of the argument in `DtvEthArg.h`, so two controllers are never both
  `en0`). With it, the interface is registered in `start()` at once — `IOBuiltin` and
  `IOMACAddress` in `DtvNullEthernet`'s order, the MAC from the firmware's property call
  `0x00010003`, else `dtvether_mac=`, else the default — so `WindowServer`'s wait ends even
  when the GEM never comes up; the link is reported later, when the core's once-a-second
  poll sees it change. The bring-up (the halt of a controller the firmware may have left
  running, the PHY, the rings) runs on a thread of its own, since `start()` runs in the
  matching thread that also brings the root disk. The rings and buffers are physically
  contiguous, write-combined `IOBufferMemoryDescriptor` memory (RP1 is not coherent with the
  CPU's caches; the core's `clean`/`invalidate` are barriers there, as in `DtvXHCI.cpp` on
  the same bus), the DMA addresses are the CPU physical address plus RP1's `dma_offset`, and
  the data path copies: received frames into mbufs (`mbuf_allocpacket`/`mbuf_copyback`,
  queued with `inputPacket`'s queue option and flushed with `flushInputQueue` outside the
  transmit lock), sent frames from their mbuf chain into one staging buffer and then into
  the core's fixed transmit buffers. Every frame, in and out, passes the network guard
  `dtv_netguard_allows` (`dtv_netguard.h`, on unless `dtvnet_open=1`); refused frames are
  freed and counted by decade. No checksum offload, jumbo frames refused. Its parent's
  declaration is the same generated `build/kexts/gen/IOEthernetController.h` as
  `DtvNullEthernet`'s, and the interface's slots (`inputPacket` 277, `flushInputQueue` 278)
  come from the generated `build/kexts/gen/IOEthernetInterface.h`.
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
- `DtvNVMe`, a subclass of Apple's `IOBlockStorageDevice` (`com.apple.iokit.IOStorageFamily`)
  over the core `dtv_nvme.c`: an NVMe controller as a block disk, on QEMU `virt`'s generic
  ECAM host and on the Pi 5's external PCIe 1. Matched on `IOResources` with
  `IOResourceMatch IOKit`; without the boot argument `dtvnvme=1` its `start()` logs nothing
  and returns false. The bus is the kernel half `iokit/Kernel/arm/dtv_nvme_pci.c` over
  `DtvNVMePCI.cpp`, reached through `dtv_platform_nvme()` (`dtv_nvme_platform.h`): under
  QEMU it reuses `dtv_pcie_ecam.c` and assigns BAR0 at the top of the mem32 window (the xHCI
  glue assigns bottom-up, so the two cannot collide); on the Pi it brings PCIe 1 up from
  reset at gen 2 with a 64 GiB inbound window, as Project Malum does (MIT, commit `95b707d`),
  and never touches PCIe 2, which drives RP1 and the USB disk the system runs from. The core
  resets and identifies the controller and its first namespace, creates one I/O queue pair of
  64 entries, and moves blocks with PRP lists, MDTS splitting, read, write and flush;
  completions are polled by a thread of its own (50 us of spin, then sleeps of at most 1 ms
  while a command is in flight; no interrupt yet — with MSI the handler would only wake that
  thread). The class serves `doAsyncReadWrite` through a 1 MiB write-combined bounce buffer
  on a feeder thread (the caller's buffer is never DMA'd into: it may be cached, and no cache
  maintenance is exported to a kext), one core request in flight at a time;
  `doSynchronize`/`doSynchronizeCache` queue a flush behind the pending transfers and wait
  for it; `systemWillShutdown` sends the normal shutdown notification (CC.SHN) while the
  completion thread still reaps. Every wait is bounded; a command that never completes is
  aborted, then the controller is reset and the request tried once, never lost and never
  completed twice. Tested on the host over the strict fake controller of `tests/nvme_host.c`
  and the fake root complexes of `tests/dtv_nvme_pci_host.c`, and used by macOS under QEMU
  (`python -m tools.qemuboot disk … --nvme-disk FILE`, `m27-nvme-01`); on the board, whose connector
  is empty, it finds no link in 100 ms and stops (`m27-hw-12`). Its parent's declaration is the same generated `build/kexts/gen/IOBlockStorageDevice.h`.

- `DtvWiFi`, a plain `IOService` over the core `dtv_cyw43455.c`: the Pi 5's CYW43455 on
  BCM2712's SDIO2 (`0x10_01100000`; `docs/research/2026-12-19-wifi-cyw43455.md`). Matched on
  `IOResources` with `IOResourceMatch IOKit`; without the boot argument `dtvwifi=1` its `start()`
  logs nothing and returns false; `dtvwifi_country=XX` sets the regulatory country. Everything the
  board gives it comes through `DtvPlatform.h` (kernel patch 0178): the register windows, the
  card's interrupt (DAT1, GIC SPI 274, unmasked once the card is drained; a 100 ms poll under it),
  the firmware, NVRAM and CLM blobs of the payload (`tools.payload pack --blob cyw43455-fw=…`), the
  board's revision and MAC. The bring-up runs on a thread of its own, since `start()` runs in the
  matching thread that also brings the root disk; every byte moves by programmed I/O.
  Once the firmware runs, that thread makes the network interface (`DtvWiFiInterface`, an
  `IOEthernetController` that is not built-in: the Ethernet stays `en0`) and moves its frames.
  **Nothing is joined by itself.** `tools/wifi/dtv-wifi.c` (`scripts/build-wifi-tool.sh`) asks for a
  scan, a join or a leave through `DtvWiFiUserClient`, which root alone opens; it only posts a
  request, and the thread carries it out. The join is WPA2-PSK with CCMP: open, WEP, TKIP and
  WPA3-only networks are refused with their reason. The tool turns the passphrase into the PMK and
  never gives the passphrase away; the driver keeps the PMK while the network is wanted, wipes it
  after, and logs neither it nor a network's name (a name is personal data of the neighbours).
  Frames pass only while the keys are set. The handshakes are `dtv_wpa2.c`'s.
  The core is C11 over a struct of ops, tested over the strict fake of `tests/cyw43455_host.c`:
  a firmware that refuses a command sent while another waits for its answer, a key set twice, a key
  set before the access point has M4, an access to the card under the lock. On the board, with the
  firmware 7.45.234 of Raspberry Pi OS, which is not ours to give, it scans both bands (`m27-hw-15`,
  `m27-hw-16`); **no network was joined there yet**.
- `AppleSMC`, a plain `IOService` over the core `dtv_smc.c`, with the user client
  `DtvSMCUserClient`: the SMC service this machine does not have. libSMC finds the service by
  CLASS name -- `SMCOpenConnectionWithDefaultService` calls `IOServiceMatching("AppleSMC")` -- so
  the class is named `AppleSMC` (Apple's own kext of that name, `com.apple.driver.AppleSMC`, is not
  in our collection); off unless the boot argument is `dtvsmc=1`. It answers as an SMC whose keys
  are the few sensors this board really has -- `#KEY`, the die temperature under the names Project
  Malum uses (`Tp01`, `Tp05`, `TC0P`, `TC0D`, `Tg0f`), and `FNum` / `F0Ac` while `DtvFan` runs,
  read from `DtvFan`'s export, never the tachometer register a second time; without `dtvfan` there
  is no fan key -- so `PerfPowerServices`' enumeration by index ends: an index past the end answers
  the result byte `0xb8`, which this Mac's libSMC turns into -4 in `SMCGetKeyFromIndex`
  (`_SMCGetKeyFromIndex` at 0x1958CD094; any other nonzero byte becomes -3 and the loop would never
  end -- Malum's 0x84 is wrong here). The wire structure is the 168 bytes `_SMCKextCall` passes
  (selector 2, both directions), not Malum's 80; the die temperature is cached, at most one
  firmware call a second; every write is refused. The protocol and the number formats are after
  Project Malum's (MIT), corrected against the libSMC binary where the two disagree.

## The network guard

`dtv_netguard.c` / `dtv_netguard.h` (no class, no boot argument of its own): one pure
function of a frame, `dtv_netguard_allows()`, which the network drivers (Ethernet, Wi-Fi)
call to keep macOS on the LOCAL network — AGENTS.md's rule that nothing the image runs
talks to an Apple server. No state, no allocation, no kernel header, no ops; the same
file builds in the kext and on the host (`tests/netguard_host.c`, which also cuts every
frame at every length in an exact-size buffer and compares a million random frames
against a second, naive implementation of the rules).

With `local_only` 0 every frame of 14 bytes or more passes. With it on, the guard judges
the REMOTE address (the destination when sending, the source otherwise) and refuses
whatever it cannot parse: Ethernet II only, one 802.1Q tag; EAPOL and ARP when whole;
IPv4 whose remote is private (RFC 1918), link-local, local multicast, broadcast, or
DHCP's 0.0.0.0; IPv6 whose remote is link-local, ULA, ff01/ff02/ff05, or :: for neighbour
discovery and MLD — and refuses everything else, 127/8, 100.64/10 and global addresses
included, and the tunnel protocols (4, 41, 47, 50, 51) even to a local address. Each
prefix carries its RFC in the header; `dtv_netguard_verdict()` gives the drivers a reason
per refusal, for their counters.

What it cannot see: a proxy or a VPN on the local network, DNS asked by a local resolver,
a tunnel behind an IPv6 extension header. It is a development guard, not a firewall.

## Building

```
scripts/build-kext.sh --kernel K --kernel-symbols K_UNSTRIPPED --collection KC \
    --output OUT.macho [--report R.json] -- <the tools.prelink arguments of the closure>
# or: make kext KERNEL=... KERNEL_SYMBOLS=... COLLECTION=... KEXT_OUT=... PRELINK_ARGS='-- ...'
```

The steps, all under `build/kexts/` (git-ignored): `tools/kexthdr generate` writes the
declarations of Apple's classes into `build/kexts/gen/`; the sources compile with Xcode's
clang against the variant's exported headers; `tools.prelink --external-plan` writes
`build/kexts/plan.json` (one address per kext segment: the 16 KiB-aligned end of its family, or its largest hole when the end is too narrow);
`ld -kext -segaddr` links the kext there; `tools/kexthdr check` compares the twelve classes' vtables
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
- `DtvFan` (`DtvFan.cpp` over the core `dtv_fan.c`; `dtvfan=1|quiet|max|off`, off without it): the fan of the Pi 5's
  connector, on RP1's PWM1, regulated once a second on the firmware's temperature by Raspberry Pi OS's curve. Whatever is in
  doubt is full speed: a temperature that cannot be read, a driver that stops, a system that powers off. It publishes
  `temperature-millicelsius`, `fan-duty`, `fan-rpm` and `throttled`. After Project Malum's (MIT).
- `DtvClock` (`DtvClock.cpp` over the cores `dtv_clock.c` and `dtv_clockgov.c`; `dtvclock=1|2|3`, off without it): the ARM cores' clock through the
  VideoCore firmware's property tags. `dtvclock=1` logs one line of the ARM, V3D and CORE clocks (rate and measured), the
  temperature, the core voltage and the throttle word at the start and then every 10 s for 120 s. `dtvclock=2` also raises
  the ARM clock once to the firmware's announced maximum -- every rate asked clamped into the clock's own [min, max], the
  rate the firmware answers recorded, V3D re-requested at its previous rate if the ARM change moved it -- and then logs
  every 10 s for 600 s with a thermal guard on each sample: at 80 C (or when the temperature cannot be read) the ARM
  clock drops to its minimum and is never raised again in that boot; after the 600 s the guard goes on every 10 s,
  silent, for the whole boot. `dtvclock=3` runs a load governor instead of the fixed maximum (the core `dtv_clockgov.c`,
  a C11 port of Pectin's `drivers/power/cpu_dvfs_governor.hpp`, MIT, commit `3c57ff2`, with Pectin's defaults): every
  100 ms it reads each CPU's idle ticks from the kernel (`processor_info` with `PROCESSOR_CPU_LOAD_INFO`, the counters top
  and Activity Monitor read), takes the busiest CPU's load, and follows it -- above 50 % the top level at once, held 50
  samples (5 s) before re-evaluating; otherwise the level that would run the work at 40 %, frequency-scaled, with a
  one-step hysteresis -- writing `SET_CLOCK_RATE(ARM, level)` only when the level changes, clamped into [min, max], the
  answered rate checked and recorded. The thermal guard runs on the same 10 s cadence with the same lines; when it fires
  the governor stops for the boot. One line is logged at each of the first 20 changes, then one summary line every 60 s
  (the time spent at each level, the changes, the last load), and nothing more. `dtvclock_v3d=1` (only with `dtvclock=2`
  or `3`, otherwise said once and ignored) also raises the V3D clock to the firmware's announced maximum under the same
  guard -- the target an ARM change or a governor ARM write re-asks instead of the previous rate, dropped to its own
  minimum when the guard fires, and re-asked on each 10 s guard tick when the V3D drifts from it (logged the first 4
  times). `dtvclock_core=1` (only with `dtvclock=2` or `3`, otherwise said once and ignored) does the same for the CORE
  clock (id 4) -- raised to the firmware's announced maximum after the ARM raise (and after the V3D raise when both are
  given), the target re-asked when an ARM change or a governor ARM write moves the CORE, dropped to its own minimum
  when the guard fires, and re-asked on each 10 s guard tick when the CORE drifts from it (logged the first 4 times).
  Only ARM, CORE and the V3D are ever written (without `dtvclock_v3d=1` the V3D only ever gets its previous rate
  re-asked, without `dtvclock_core=1` the CORE is never written, and the governor writes ARM only). Tag values from Linux's
  `include/soc/bcm2835/raspberrypi-firmware.h` (facts), the V3D re-request after Pectin's `platform/bcm2712/vc_mailbox.cpp`
  and the governor after its `drivers/power/cpu_dvfs_governor.hpp` (MIT, commit `3c57ff2`).
- `DtvSysInfo` (`DtvSysInfo.cpp` over the core `dtv_sysinfo.c`; `dtvsysinfo=1`, off without it): what System Information
  and user space read about the machine, published on the LIVE `IODeviceTree` registry entries after boot (the boot device
  tree is not changed): `/chosen` `effective-production-status-ap` = 1 (shipping silicon, not a dev-fused prototype),
  `dram-vendor-id` / `dram-vendor` from the firmware's gencmd `readmr 5` (the LPDDR4X's JEDEC manufacturer) and
  `system-firmware-version` from gencmd `bootloader_version` (first 2 lines, made one line); `/cpus/cpu0..3`
  `cluster-type` = "P" and `/cpus` `p-core-count` = 4, only when there are exactly 4 CPUs. Each property is `OSData`,
  like the DeviceTree properties it lives next to. After Project Malum's `sysinfo_pi5.cpp` (MIT, `b576465`), itself
  ported from Pectin with permission.
- `DtvPowerButton` (`DtvPowerButton.cpp` over `dtv_pwrbtn.c`; `dtvbutton=1`): the power button as an `IOHIDDevice` with one
  Consumer Power key, polled every 20 ms. It reconfigures nothing. After Project Malum's (MIT).
- `AppleSMC` (`DtvSMC.cpp` over the core `dtv_smc.c`; `dtvsmc=1`, off without it): the SMC service
  libSMC looks up by class name, so the class is named `AppleSMC` (Apple's own kext of that name is
  not in the collection). It answers `#KEY`, the die temperature under Malum's names, and the fan
  keys while `DtvFan` runs, so `SMCGetKeyFromIndex` answers -4 on an index past the end (result byte
  `0xb8`) and the enumeration ends. Writes are refused; the temperature is read at most once a
  second. After Project Malum's (MIT), with the result byte and the structure size corrected
  against this Mac's libSMC.
- `DtvHvs` (`DtvHvs.cpp` over the core `dtv_hvs.c`; `dtvhvs=1|2`, off without it): the HVS, the
  BCM2712's display compositor, which scans the frame the firmware set up. `dtvhvs=1` maps its
  registers and logs a snapshot of every channel — enabled, mode, frame counter, the list armed
  and the list running, and the first plane decoded (format, position, size, pitch, address) —
  at 0 s and every 10 s to 60 s. `dtvhvs=2` does that too and, 30 s in, proves one page flip:
  a contiguous buffer below 4 GiB is filled with the frame on screen and a 64-pixel white band
  across its top, the core copies the firmware's display list into the free part of the list
  memory and points the copy at the buffer, the HVS takes it at its next frame, the band stays
  3 s, and the firmware's list is armed again. Nothing else is ever written: only the copy's
  words and the channel's list pointer. Any doubt — a disabled channel, a plane that is not
  linear, unscaled RGBA8888 of at most 4096x4096, a list that does not end where its first word
  says, a plane larger than the console frame — is logged and nothing is written. The flip is
  not wired into the frame path yet (`DtvMobileFramebuffer` still copies each frame). After
  Pectin's (MIT, commit `3c57ff2`, `drivers/display/`); tested on the host over a fake register
  file that holds a firmware-like list built from Pectin's own words (`tests/dtv_hvs_host.c`),
  and by thirty mutations of the core, twenty-eight of them caught by a check and the two
  others shown to change nothing. **Not run on the Pi 5 yet.**
- `dtvfbpace=1`: a frame's 1/60 s runs from the end of the frame before, when that is sooner than the start of its own copy.
  WindowServer begins a frame at the end of the last one; held a whole period more, a frame that took 20 ms to draw was shown
  every 37 ms. A window moved on the Pi 5: 27 images a second instead of 23, and 50 to 55 with `dtvmetal_gpuout=1`
  (`m27-hw-120`). A frame that is ready early still waits for the 1/60 s.
- `dtvfbmodes=1` (with `dtvfbmode=1`, which it needs; off without it): several modes in System Settings > Displays, on an HDMI
  signal that never changes. The table is `dtv_modes.c`'s: the console's own mode (timing ID 0), then 1600x900 (1), 1280x720 (2),
  1440x900 (3), 1280x800 (4) and 1024x768 (5), those larger than the console left out. What is scaled is the picture of each
  frame, not the mode asked for: `DtvMobileFramebuffer` reads the surface's size and layer 0's rectangle on the panel (request
  +0x51) and takes the smaller of the two, because WindowServer has two ways -- for most sizes it sends a small surface and a
  larger rectangle and never calls slot 291; for 1440x900 and 1280x800, which are in our table, it calls it and draws only the
  top-left corner of a 1920x1080 surface. The frame is copied to the top-left of the console frame and the HVS scales that part
  to the panel, the aspect ratio kept, black around it: `dtv_hvs_scale()` writes a plane list into the free part of the list
  memory (words `0x630` or `0x660`, the filter at `0x690`), sets the channel's background bit when there are bars, and arms the
  list. The cursor's place is converted the same way. A list that is not taken within 100 ms is replaced by the one before it;
  the console's size is the firmware's own list again. A surface larger than the console (a HiDPI mode) is not handled. It does
  not need `dtvhvs=`, and refuses while `dtvhvs=2` proves its flip. One log line a switch, prefix `dtvfbmodes:`.
  `dtvfbmodes_test=ID` (IDs 1 to 5) arms the plane of that mode 60 s after the start over whatever the frame holds, for 5 s, with
  no request of WindowServer's. After Pectin's (MIT, commit `3c57ff2`, `drivers/display/hvs_plane.hpp`); the words are tested on
  the host against those Pectin's own header gives (`tests/dtv_hvs_host.c`, `tests/dtv_modes_host.c`). On the Pi 5: the six sizes
  shown and photographed, each list taken within two or three frames (`m27-hw-109`, `-110`, `-112`).
- `DtvEdid` (`DtvEdid.cpp` over the core `dtv_edid.c`; `dtvedid=1`, off without it): the
  monitor's EDID, read once through the firmware and logged. It publishes `DtvEDID` (the raw
  bytes), `DtvEDIDPreferred` and `DtvEDIDAudio` (OSBoolean, true when the sink takes 2-channel
  LPCM at 48 kHz -- the core's `dtv_edid_takes_lpcm48()`, published only when the EDID parsed)
  on the service, and calls `registerService()` in `start()`: without it the service is
  invisible to user-space matching, and the audio plug-ins read `DtvEDIDAudio` through
  `IOServiceGetMatchingService` to choose the output device (tools/audio/common). Tested on the
  host over a fake firmware (`tests/dtv_edid_host.c`).
- `DtvHdmiAudio` (`DtvHdmiAudio.cpp` over the core `dtv_hdmiaudio.c`; `dtvhdmiaudio=1|2|3`, off without it): the BCM2712's HDMI
  audio -- the MAI block, the audio InfoFrame in packet-RAM slot 4, N/CTS, and DMA40 channel 10 in a self-looping ring. The DMA's
  request line depends on the chip's stepping, which the HVS's revision names: 10 and 17 on C0/C1, 12 and 13 on D0, the bench's
  (`dtv_hdmiaudio_dmas`). `dtvhdmiaudio=1` probes only: both ports' link checks are logged (the port whose hot-plug and scheduler
  bits pass carries the picture), with the PHY/RM words, the TMDS clock derived from them, the N/CTS a 48 kHz stream would use,
  and the MAI/DMA registers as they are; nothing is written. `dtvhdmiaudio=2` also plays a 1 kHz sine (stereo, 48 kHz, 16-bit,
  -20 dBFS) for `dtvhdmiaudio_secs=` seconds (default 60) and then stops, restoring what the firmware had; `dtvhdmiaudio_ramp=1`
  plays a count instead, in which a recording shows every frame lost or read twice. `dtvhdmiaudio=3` ("feed") is for Core Audio:
  the DMA loops over a silent ring of 12,288 frames for as long as the block is up, and the user client `DtvHdmiAudioUserClient`
  shares the ring of `dtv_hdmiaudio_ring.h` with the plug-in `tools/audio/hdmi`; the plug-in's method 0 starts a time-constraint
  thread that every 4 ms writes the new frames ahead of the DMA as IEC 60958 subframes and makes silent again what the DMA has
  read, so a late step leaves silence and never old sound. `dtvhdmiaudio_feed=1` is the feed of before the DMA worked: the
  processor writes the MAI's FIFO, every 150 us. The ring and its control block are one physically contiguous, write-combined
  buffer below 4 GiB; every wait is bounded and every failed start step is undone. After Pectin's (MIT, commit `3c57ff2`,
  `drivers/audio/`), rewritten as plain C -- none of its hooks of Apple's kernel binary is ported; tested on the host over a fake
  of both ports' blocks (`tests/dtv_hdmiaudio_host.c`). On the Pi 5 (`m27-hw-109`): 47,975 frames a second through Core Audio, no
  frame lost, none silent, about 5 ms of processor a second; the volume acts.

They are written against `DtvPlatform.h`, what kernel patch 0178 gives our kext of the board, as every driver of a device of
the Pi 5 is. A core has no kernel header and is tested on the host over a strict fake (`tests/dtv_fan_host.c`).
