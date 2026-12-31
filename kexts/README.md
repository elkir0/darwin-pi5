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
  at MDIO address 1 (0 on a Compute Module 5), interrupt RP1 vector 6 — over the core `dtv_gem.c` (After Project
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
  `dtv_netguard_verdict` (`dtv_netguard.h`, mode from `dtvnet_open=0|1|2` via `DtvEthArg.h`,
  default `0` local); refused frames are freed and counted by verdict and decade. No checksum offload, jumbo frames refused. Its parent's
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
  `IOResources` with `IOResourceMatch IOKit`; without the boot argument `dtvwifi=1` or `2` its `start()`
  logs nothing and returns false; `dtvwifi_country=XX` sets the regulatory country. Everything the
  board gives it comes through `DtvPlatform.h` (kernel patch 0178): the register windows, the
  card's interrupt (DAT1, GIC SPI 274, unmasked once the card is drained; a 100 ms poll under it),
  the firmware, NVRAM and CLM blobs of the payload (`tools.payload pack --blob cyw43455-fw=…`), the
  board's revision and MAC. The bring-up runs on a thread of its own, since `start()` runs in the
  matching thread that also brings the root disk; every byte moves by programmed I/O.
  The link starts at 50 MHz high speed and goes to DDR50, twice as fast on the wire and the one faster
  mode that the board's device tree allows, when the card and the host both offer it. 64 KiB of patterns
  are moved each way through the chip's RAM first and compared, then the firmware, which is read back; at
  the first fault the link is at high speed again, and so it stays until the machine restarts, as after an
  error in traffic (after Project Malum's `try_ddr50`, MIT). One line of the log says which:
  `link: DDR50, …` or `link: high speed (…)`. `dtvwifi_ddr=0` keeps high speed. On the board
  (`m27-ssd-24`): what the Pi receives went from 7.2 to 10.4 MB/s; what it sends stayed at 9.9.
  Once the firmware runs, that thread makes the network interface (`DtvWiFiInterface`, an
  `IOEthernetController` that is not built-in: the Ethernet stays `en0`) and moves its frames.
  **Nothing is joined by itself.** `tools/wifi/dtv-wifi.c` (`scripts/build-wifi-tool.sh`) asks for a
  scan, a join or a leave through `DtvWiFiUserClient`, which root alone opens; it only posts a
  request, and the thread carries it out. The join is WPA2-PSK with CCMP: open, WEP, TKIP and
  WPA3-only networks are refused with their reason. The tool turns the passphrase into the PMK and
  never gives the passphrase away; the driver keeps the PMK while the network is wanted, wipes it
  after, and logs neither it nor a network's name (a name is personal data of the neighbours).
  Frames pass only while the keys are set. The handshakes are `dtv_wpa2.c`'s.
  The card's interrupt needs the SDHCI host's two enables, status and signal, and is taken by turning
  both off and on again (after Project Malum's `wifi_sdio_bcm2712.cpp`, `enable_dat1`, MIT, read at
  `95b707d` and `9e7ee669`, ported there from Pectin `60541f9`). `dtv_cyw43455_service` sleeps first
  and drains after, so that what it received and the credits it brought are used before the next sleep.
  The firmware's power save is turned off when the interface comes up, and looked at again with the
  link (Malum's `tune_radio`, Linux's `brcmf_config_dongle`). `dtv-wifi status`, and one line of the
  log when a link ends, count since the link came up: the interrupts, the wakes by the card, by work and
  by the poll, the frames that only the poll found (`late`; the log then says how far the interrupt
  went), the frames in and out, and the power save mode.
  When the firmware halts or the card stops answering, the link ends at once and the card is started
  again on the same thread (`dtv_cyw43455_restart`, after Pectin's `0a64020`, MIT): WL_REG_ON off and
  on, the firmware loaded again, the country and the address that macOS had chosen asked for again; a
  network joined by `dtv-wifi` is joined again. Three times in a row at most, counted anew once the card
  has run for a minute; then the driver stops, as it did before at the first error. A frame to send goes
  in one transfer, padded to the 512-byte block (Pectin's `e46f20b`). **None of this ran on the board.**
  The core is C11 over a struct of ops, tested over the strict fake of `tests/cyw43455_host.c`:
  a firmware that refuses a command sent while another waits for its answer, a key set twice, a key
  set before the access point has M4, an access to the card under the lock, a frame that would wait for
  the poll. On the board, with the firmware 7.45.234 of Raspberry Pi OS, which is not ours to give, it
  scans both bands (`m27-hw-15`, `m27-hw-16`) and joined a WPA2 network on 2026-12-26, where a ping took
  two polls, 200 ms: the signal enable was missing and the sleep came between the drain and the
  delivery. With both mended (`m27-hw-289`) a ping takes 10 ms on average, 50 MB come at 31 Mbit/s in
  2.4 GHz, and no frame waits for the poll.
- `DtvAirController`, an `IO80211Controller`, and `DtvAirStation`, an `IO80211InfraProtocol` (Apple's
  `IO80211Family`, declared by the headers `tools/kexthdr` generates): the same card, core and thread
  with `dtvwifi=2`, as a Mac's own Wi-Fi card, so that macOS's Wi-Fi menu, airportd and System Settings
  drive it. They stand in place of `DtvWiFiInterface`; `dtvwifi=1` is unchanged. After
  [Pectin](https://github.com/Cosmo/pectin) (MIT, read at `8faf196`: `drivers/wifi/wifi_native_*.cpp`),
  which found the order of the calls, their values and the messages on the same build of macOS, and
  Project Malum's port of it (MIT, read at `9e7ee669`). Pectin copies Apple's vtables as it starts; ours
  are C++ subclasses, checked slot by slot by `scripts/build-kext.sh`. The bytes exchanged with macOS are
  laid out by `dtv_wcl.c`, but for the answers of a word or two (`DtvAir.cpp`).
  macOS calls on threads of its own: a getter answers from the shell's state, a setter copies the
  request and wakes the core's thread, which carries it out after its next pass and posts what happened
  under the controller's command gate, our lock never held (`DtvAirWork.cpp`). A scan only
  listens, unless macOS names the networks that it looks for: one that hides its name answers nothing
  else, so the scan then asks for them by name, on the air (Pectin's `250624d` and `76cb1c7`), and a join
  takes an access point without a name when macOS chose that very one (`7b9528a`). What a scan
  hears goes to a table and to macOS when it is over, and each request has its one end, also when it is
  given up. A join takes the PMK that macOS gives; the core does the four-way handshake. macOS decides
  whether a link that was lost is joined again, sets the country, and may give the station a private
  address. While the card is started again the driver is said to be gone, then back. The packets are `IOSkywalkFamily`'s, from four queues through a ring of 128
  (`DtvAirPackets.cpp`), and **every frame passes the network guard both ways**, by the code
  `DtvWiFiInterface` calls (`DtvWiFiGuard.h`), with the same `dtvnet_open`. `dtv-wifi` still shows the
  state and scans; its `join` and `leave` are refused.
  A step of the start that fails is named in the log (`dtv air: … FAILED`), the steps before it are undone
  and the machine runs without Wi-Fi. The first time macOS asks for something that is not served, the log
  names it. No name of a network, no address and no key is logged.
  Joined from the menu on the board on 2026-12-27, and again by macOS alone after a restart (`m27-ssd-05`, `-06`).
  **WPA3** is the firmware's work: ours, 7.45.234, has a supplicant and SAE (`dtv_cyw43455_has_sae()` asks it; the 7.45.265 that
  Pectin loads has neither). It is given the password, does SAE, the handshakes and the protection of the management frames, and says
  when the keys are set; no EAPOL frame is ours then. macOS goes as far as asking us only when the card says two things, SAE and
  protected management frames (`dtv_wcl_card_capabilities()`); it then gives the password with the join, and the secret of a WPA2
  network in another place than before (`wcl_join_secret()`). `dtvwifi_sae` has three values: `1`, the default, where a network that
  takes WPA3 and WPA2 is given to macOS as WPA2 (`dtv_wcl_ies_as_wpa2()`) and one of WPA3 alone as it is; `2`, both as they are; `0`,
  the card is one of WPA2 and a network of WPA3 alone is kept back (`dtv_wcl_wpa3_alone()`), as with a firmware that has no SAE.
  macOS keeps the strongest security that it reads under a name and never falls back: when SAE has failed twice in a row under a name
  that another access point sends with WPA2, those of WPA3 alone are kept back until the next start (`struct dtv_wcl_sae_tries`).
  **On the board** a network of WPA3 alone was joined from macOS's list at the first try, 0.6 s from the request to the
  keys (`m27-ssd-08`).
  Not done: open networks, hash-to-element, a passphrase in place of a PMK, roaming, AWDL (AirDrop), an access
  point of ours, the transmit power. `IO80211Family` and CoreCapture join the closure by the kext's
  `OSBundleLibraries`, whatever the argument. On the board (`m27-hw-290`) every step passes, and macOS
  lists the networks around with their level and their security, 46 minutes long, 419 scans, without a
  fault. **No network was joined from the menu yet.**
- `DtvBluetooth`, an `IORS232SerialStreamSync` (Apple's `IOSerialFamily`, declared by the header
  `tools/kexthdr` generates) named `BLTH` over the core `dtv_bt.c`: the Bluetooth half of the
  same CYW43455 on BCM2712's UARTA (`0x10_7d50c000`, GIC SPI 276), as `/dev/cu.BLTH` for macOS's
  own `bluetoothd` and `BlueTool` (`docs/research/2026-12-24-bluetooth.md`). Matched on
  `IOResources` with `IOResourceMatch IOKit`; without `dtvbt=1` it logs nothing and does not
  start. Everything the board gives it comes through `DtvPlatform.h` as for the Wi-Fi, the
  firmware being the blob `cyw43455-bt` of the payload (`--blob cyw43455-bt=BCM4345C0.hcd`,
  not ours to give); the GPIO and pin-controller words are changed under the lock the two
  drivers share (`DtvRadioPins.h`). The bring-up runs on a thread of its own and says in one
  line when the chip does not answer; the link is driven by the UART's interrupt, whose handler
  only moves the FIFOs under the UART's spin lock, with the thread's poll as the safety net. The
  core is C11 over a struct of ops, tested over the strict fake of `tests/bt_host.c`: the
  bring-up, a chip that does not answer, CTS held low, an interrupt that never comes, a lost
  byte, a storm of 200,000 bytes, a port closed while it opens or in the middle of a packet, and
  20,000 mutated H4 streams under the sanitizers; the port itself over `tests/bt_port_host.cpp`: a
  flush, a close and a slow reader. **Nothing ran on the board.** `tools/bt/dtv-btprobe.c`
  (`scripts/build-bt-tool.sh`) sends HCI_Reset and Read_Local_Version and prints the answers.
- `AppleSMC`, a plain `IOService` over the core `dtv_smc.c`, with the user client
  `AppleSMCClient` (the name Apple's Sandbox profiles allow): the SMC service this machine does not have. libSMC finds the service by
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

`dtv_netguard.c` / `dtv_netguard.h` (no class; mode read once from `dtvnet_open=0|1|2` by
`DtvEthArg.h`): one pure function of a frame, `dtv_netguard_verdict()` / `dtv_netguard_allows()`,
which the network drivers (Ethernet, Wi-Fi) call to keep macOS off Apple's servers and, by
default, on the LOCAL network — AGENTS.md's rule that nothing the image runs talks to an Apple
server. No state, no allocation, no kernel header, no ops; the same file builds in the kext and
on the host (`tests/netguard_host.c`, which cuts every frame at every length in an exact-size
buffer, fuzzes 25,000 mutated DNS frames and compares a million random frames against a second,
naive implementation of the rules).

Three modes (`enum dtv_netguard_mode`, any other value treated as `0`):

- `0` (`local`, default): judges the REMOTE address (the destination when sending, the source
  otherwise) and refuses whatever it cannot parse: Ethernet II only, one 802.1Q tag; EAPOL and
  ARP when whole; IPv4 whose remote is private (RFC 1918), link-local, local multicast,
  broadcast, or DHCP's 0.0.0.0; IPv6 whose remote is link-local, ULA, ff01/ff02/ff05, or :: for
  neighbour discovery and MLD — and refuses everything else, 127/8, 100.64/10 and global
  addresses included, and the tunnel protocols (4, 41, 47, 50, 51) even to a local address.
- `1` (`open`): every frame of 14 bytes or more passes.
- `2` (`web`): keeps local addresses and tunnel refusals, and allows global unicast IPv4 and
  IPv6 except Apple's verified prefixes (`17.0.0.0/8`, `2620:149::/32`, `2a01:b740::/32`,
  `2403:300::/32`); parses outgoing UDP/53 DNS queries against Apple's domains/TLDs (same list
  as `hil_tools/relay/webrelay.py`), refuses compressed or malformed questions, refuses TCP/53
  and port 853 (DoT/DoQ), and lets QUIC (UDP 443) and mDNS pass.

Each prefix carries its RFC or RDAP source in the code; `dtv_netguard_verdict()` gives the
drivers a reason per refusal, for their counters.

What it cannot see: DNS over HTTPS (DoH over port 443), a proxy or a VPN, in mode `0` DNS asked
by a local resolver or a tunnel behind an IPv6 extension header, and in mode `2` an Apple host
on a third-party IP reached without UDP/53 DNS. It is a development guard, not a firewall.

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
- `DtvNvram` (`DtvNvram.cpp` over the core `dtv_nvram.c`; `dtvnvram=0` = off, absent or 1 = on; off too
  without `/chosen/dtv-nvram-banks`): **the NVRAM of macOS is kept on the disk**, so that what it stores there
  (Lockdown Mode, the values the `nvram` command sets) is there at the next start. It is an `IONVRAMController`,
  as a flash chip's driver is: `IONVRAMController::registerService()` hands it to `IODTNVRAM`, which reads the
  header of each bank through `select()` and `read()` (`IONVRAMCHRPHandler::setController()` ->
  `findCurrentBank()`) and publishes the resource `IONVRAM`; a save of macOS is then `select()`, `eraseBank()`,
  `write()` of the whole bank and `sync()` (`serializeVariables()`). The driver answers from memory: the two
  banks that `bootloader/src/nvram.c` copied into `/chosen/dtv-nvram-banks` from `nvram.bin`, the 32 KiB file of
  the FAT32 partition `BOOT` that the firmware loads behind the payload (`ramfsfile=payload-strict.bin,nvram.bin`).
  What macOS changed is written back to the file by the core, through the BSD layer. The root is mounted from a
  volume that `vfs_statfs()` names (`f_mntfromname`, `disk2s1`), on a disk that APFS makes for its container: the
  driver goes up from it in the registry to the last `IOMedia` under the `IOBlockStorageDriver` (`disk0`), whose
  first partition is `BOOT`. It is read and written as an `IOMedia` (`IOStorage::read()`, `write()`, `synchronize()`),
  on a thread call of the driver's own; the core copies what is to be written under the lock, and writes the copy
  under none. As long as there is no root it tries again. **Never through `/dev`**: macOS unmounts it before the last
  save, and a device of it that a driver holds open stops `fskit_helper`, then the shutdown, for ever (two restarts of
  two on the board, 2026-12-30). The partition is open for a read or a write only; a save waits while a person has
  `BOOT` mounted. So USB, NVMe, virtio and a disk
  behind Apple's own USB stack are all alike. Only whole sectors inside the clusters of `nvram.bin` are ever
  written, and only once the file was found to hold the banks this start was handed: another disk's file, or one
  replaced while macOS ran, is left alone for good. The bank that is not the current one is written first and
  whole, then flushed (`VNOP_FSYNC`): a power cut at any moment leaves one whole bank. Saves in a burst are
  written once a second; what is pending is written before a power off (`systemWillShutdown`), with a wait of at
  most 5 s, so that a dead disk never holds the shutdown. Before the disk is found the changes wait in memory.
  **The secrets are never kept** (`current-network` and `preferred-networks`, which hold the password of the Wi-Fi; the
  tokens of Find My; the keys of the Bluetooth; the passcode blobs): a Mac has them in a chip, and `BOOT` is a FAT
  partition that anybody who holds the disk reads. Nor are the names that could change the next start (`boot-args`,
  `boot-command`, `security-mode`, the nonces, `csr-active-config`): all are taken out of a bank before it is stored, with
  or without a GUID before the name, and out of the file of a version that kept them. The boot line of this machine is
  its payload's, and root may set any NVRAM variable with SIP on (`IONVRAM.cpp`: `verifyPermission()` consults
  `csr_check()` for the internal build bit alone). The log has one line at each change of state, prefix `dtv nvram: `, and never the value of a
  variable. Its parent is a class of the kernel: the header `tools/kexthdr` generates names the slot its kernel
  entry does not export (`getMetaClass`) from our kernel's own vtable. The core is C11 over a struct of ops,
  tested on the host over a strict fake disk (`tests/dtv_nvram_host.c`): the banks as xnu reads them, the FAT32
  volume at 1, 8 and 64 sectors a cluster, a file short, long, absent or of another disk, a write cut at every
  sector boundary (a child process ended in the write), and the file replaced in five ways while macOS runs.
  The image of the fake is read by the installer's own FAT32 reader, and the core finds the file in the image the
  installer's own writer builds. On the board since 2026-12-30.
  The hand-over needs kernel patch 0264: `IODTPlatformExpert::registerNVRAMController()` gives the controller to a
  member that only Apple's own `processTopLevel()` sets, which the board's `BCM2712PlatformExpert` replaces. Without
  it macOS reads what the file holds and writes nothing back ("No _nvramController").
- `DtvHardwareReset` (`DtvHardwareReset.cpp` over the core `dtv_wdog.c`; `dtvwatchdog=N` with `N` in 5..15 s, absent or 0 = off and
  touches nothing; 15 in the daily and strict profiles): **the board starts again by itself when the kernel stops**, by the
  hardware watchdog of BCM2712's power manager at physical `0x107d200000` (`pm@7d200000`, mapped solely through
  `dtv_platform_map`; on a non-Pi machine it gives up quietly). It checks `RSTC` first and refuses to arm if somebody else
  already armed a watchdog; otherwise it loads `WDOG` (20 bits, 65536 ticks/s) and arms `RSTC` (full reset on expiry), every
  write carrying password `0x5a000000`. A heartbeat from the timer's interrupt feeds it at `N/3`
  (`dtv_platform_heartbeat`, kernel patch 0261): a thread could be kept waiting by a kernel that works hard, an interrupt is
  not. The board starts again `N` seconds after a panic, which ends the heartbeat, or after the core of the timer took its
  last interrupt, and 2 minutes and `N` seconds after a thread call of ours last ran. A desktop, a program or a drive that
  hangs is none of these. The heartbeat ends and the counter is disarmed on `systemWillShutdown`, for the firmware restarts
  the board by the same counter; a kernel that stops while it shuts down stays so. `ioreg -r -c DtvHardwareReset -l` has the
  longest gaps seen. To read a panic on the screen: `dtvwatchdog=0`. For the bench only, `dtvwdogtest=1|2|3` stops the kernel
  on purpose after 120 s. After Pectin (`b831063`, `f1f70b5`) and Project Malum (`e01c4d8`), MIT; tested on the host over a
  fake time-running counter (`tests/dtv_wdog_host.c`) and on the board (`m27-ssd-23`).
- `DtvPanicLog` (`DtvPanicLog.cpp` over the core `dtv_paniclog.c`; `dtvpaniclog=0` turns it off, absent or 1 leaves it
  on): the **kernel's panic log kept across the restart**, as a report in `/Library/Logs/DiagnosticReports`. The
  watchdog restarts the board 15 s after a panic, and the text on the serial port is lost. The bootloader copies the log
  to RAM the kernel withholds (`bootloader/src/paniclog.c`) and names the copy in `/chosen/dtv-panic-log`; the driver
  reads the copy once by its address and shows it as a read-only disk of 1 MiB that carries
  `EmbeddedDeviceTypePanicLog`, the disk macOS's `DumpPanic` searches for. The disk is registered only once the kernel's
  own wait for the startup disk is over (the media of the UUID in `/chosen/root-matching`, else what `rd=` names), on a
  thread call: it never takes a disk number ahead of the startup disk and never delays the start. It is taken away 5 s
  after it was read from its first byte to its last, since macOS cannot mount it. A start without a panic publishes
  nothing. One line of `dtv paniclog: ` at each step. On the board since 2026-12-30. Tested on the host
  (`tests/dtv_paniclog_host.c`). The header the core reads is checked against the kernel's own `debug.h` when the
  kernel's sources are there (`DTV_XNU_SOURCE`), and the shell's vtable against Apple's `IOBlockStorageDevice` when the
  collection and an unstripped kernel are named (`DTV_KEXT_COLLECTION`, `DTV_KERNEL_SYMBOLS`): both in
  `tests/test_dtv_paniclog.py`, skipped with their reason otherwise. After Pectin (`ddc8073`), MIT; `docs/install.md`,
  "After a crash".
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
  says, a plane larger than the console frame — is logged and nothing is written. It is a proof
  only: the frames are flipped by `dtvfbring`, below, which refuses to start with it. After
  Pectin's (MIT, commit `3c57ff2`, `drivers/display/`); tested on the host over a fake register
  file that holds a firmware-like list built from Pectin's own words (`tests/dtv_hvs_host.c`),
  and by thirty mutations of the core, twenty-eight of them caught by a check and the two
  others shown to change nothing. **Not run on the Pi 5 yet.**
- `dtvfbpace=1`: a frame's 1/60 s runs from the end of the frame before, when that is sooner than the start of its own copy.
  WindowServer begins a frame at the end of the last one; held a whole period more, a frame that took 20 ms to draw was shown
  every 37 ms. A window moved on the Pi 5: 27 images a second instead of 23, and 50 to 55 with `dtvmetal_gpuout=1`
  (`m27-hw-120`). A frame that is ready early still waits for the 1/60 s.
- `dtvfbring=1` or `2` (with `dtvfbgpu=1`, which it needs; off without it): three buffers of ours, of the console frame's size, in
  the place of the console's frame. `DtvMobileFramebuffer` gives each frame to a thread, which has the GPU copy it into a buffer
  the HVS neither scans nor has armed (kernel patch 0227), draws the cursor on it and arms its list: the HVS takes it at its next
  frame. WindowServer does not wait for the copy, and nothing is written where the panel reads. A frame's swap may complete while
  the frame is copied, never while the frame before it is (`dtv_fbring.h` says why; `tests/dtv_fbring_host.c` walks it). `2`: the
  GPU's jobs run beside the copy too (the everyday profile since `m27-hw-203`: a film goes from 50 to 53 images a second). The smaller modes of `dtvfbmodes` keep the console's frame and come back to the ring, and
  so does everything after a doubt: a GPU that refuses is followed by a copy by the processor, a list the firmware changed ends
  the ring with one line. Measured: a window moved over an inactive Finder window goes from 30 to 49 images a second, over the bare desktop from 37 to 54 (`m27-hw-165` to `-169`).
  A frame may come while the GPU still draws it (`dtvmetal_early=1`, `tools/gpu/metal/README.md`): it goes to the thread as it is, unread, and the thread waits
  for the jobs that name its surface, ten seconds at most, then copies. The last three surfaces given are in the property `DtvShownSurfaces`, for the Metal
  driver. The `ring:` line of `dtvfbcost` counts the frames given early.
- `dtvfbdamage=1` or `2` (with `dtvfbring`, which it needs; off without it): a frame's copy covers only what its buffer does not
  hold yet, after the idea of Project Malum's `bufage`. The GPU's driver tells the kernel, with each job, which rectangle of a
  surface it writes (mesa patch "the kernel is told what a job writes in a surface"); the kernel keeps the sum for each surface
  that is shown, and `DtvMobileFramebuffer` takes it when a frame is given. A buffer that holds an older frame gets the damage of
  that frame and of all those since, and what the cursor covered in it, in one or two rectangles; nothing at all when they are empty.
  A frame is copied whole when anything is in doubt: a job that did not say what it writes, a surface mapped or locked to
  write by the processor, seen for the first time or changed, a buffer more than 7 frames old, the
  console's frame or another mode shown in between. The rules and why they are enough are in `dtv_fbdamage.h`;
  `tests/dtv_fbdamage_host.c` runs them against a model of WindowServer, of the driver and of the buffers, with random frames.
  They rest on WindowServer drawing again, in a surface that comes back, all that changed since it was last shown. `2` proves it:
  the buffer is compared with the frame after each copy, all rows, a difference is logged (8 lines, then one by power of ten)
  and the frame copied whole; it reads 8 MB of uncached memory each time, so it is slow. `dtvfbcost` adds the mean share of the
  frame copied to its line, and a line `damage:`. On the Pi 5: every frame compared, none wrong, from the start to a film (`m27-hw-206`); under a film
  in a window of Safari 50 to 56 % of the frame is copied, in 3.9 ms (`m27-hw-207`).
- `dtvgpu_overlap=1` is the kernel's, not a kext's (`DtvV3D.cpp`; with `dtvgpu_queue=1`, which it needs; off without it): the GPU
  bins the next job while it renders the one before. The next job only, never another, so the renders keep their order; and only
  if its submission names nothing for its bin to wait for (`in_sync_bcl`), neither of the two has shaders that write to memory
  (`DRM_V3D_SUBMIT_CL_FLUSH_CACHE`) and they share no surface. For the presents of `dtvfbring` nothing changes: one that waits
  for the GPU gets it with nothing on the core, after the bin begun and before its render. Tested on the host over a fake GPU
  whose binner and renderer run at once (`tests/test_dtv_v3d_overlap.py`), and on the Pi 5 under a film (`m27-hw-213`): it works
  and gains nothing one can see, so it is in no profile (`docs/boot-profiles.md`).
- `dtvgpu_slice=N` is the kernel's, not a kext's (`DtvV3D.cpp`, `dtv_v3d_hw.c`; with `dtvgpu_queue=1`, which it needs; off
  without it, and absent or 0; N is 1 to 100 ms): a compute job (`DTV_V3D_SEL_SUBMIT_CSD`) of more than 1,024 batches runs in
  slices. The CSD begins a dispatch at any workgroup of the grid (`cfg[0..2]`: the count in bits 31..16, the first index in
  bits 15..0), and a shader has its workgroup's index from the payload the hardware makes and the grid's size from a uniform,
  so one box of the grid run alone writes what it writes in the whole: whole planes while it can, else whole rows of one, else
  a part of a row in whole supergroups. The first slice is at most 1,024 batches; each next one is sized by the time the last
  took towards N ms, at most four times it, one supergroup at least; each has its own timeout. `cfg[4]` of a slice is Mesa's
  count for its own workgroups, and a job whose `cfg` is not what Mesa submits for its whole grid runs whole. Between two
  slices the queue has the job again at the head of its connection, with its slot and its number: the jobs of the others pass
  one each in turn, and a present; the next job of its connection, and a job that names a surface it names, wait for its last
  slice; a connection that closes between two drops it. Its surfaces are cleaned before the first slice and invalidated after
  the last. For the presents nothing changes but the wait. Tested on the host (`tests/test_dtv_v3d.py`,
  `tests/test_dtv_v3d_queue.py`, `tests/test_dtv_v3d_driver.py`) and on the Pi 5 (`m27-hw-223`): `dtvgpu_slice=8` is in the
  `daily` profile (`docs/boot-profiles.md`).
- `dtvhdmirange=1` (off without it): the levels of the picture on HDMI. The firmware announces a television format (VIC 16, no
  quantization bits), which by CTA-861 promises levels of 16 to 235, and leaves the HDMI block's colour matrix off: 0 to 255 is
  sent. A display that believes the promise shows everything under 16 as black and everything over 235 as white, so the light
  greys of macOS are gone (the round buttons of an inactive window). `dtvHdmiRangeStart()` reads the InfoFrame the firmware
  sends and, if it promises limited levels, turns the matrix on with a scale of 219/255 and an offset of 16. Our firmware's
  channel crossbar is the identity and the matrix then turns the three channels by one, so the matrix's rows are turned
  back; any other crossbar, a matrix already on, a format of a computer or a DVI display is left alone, with one line in the
  log. The rules are in `dtv_hdmirange.h`, tested on the host (`tests/test_dtv_hdmirange.py`); on the Pi 5: `m27-hw-178`, `-180`.
- `dtvfbmodes=1` (with `dtvfbmode=1`, which it needs; off without it; `2` is the same with the Underscan slider, below): several modes in System Settings > Displays, on an HDMI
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
- `dtvfbmodes=2`, the same as `dtvfbmodes=1 dtvunderscan=1` in one argument (`dtvunderscan=0` beside it turns the slider off;
  off without them): macOS's Underscan slider (System Settings > Displays >
  Underscan) for televisions that overscan HDMI. Sets field 76 (`0x4c`) of the 80-byte `IOAVVideoTimingData` to `1` in every
  timing element so `IOAVVideoTimingElement` publishes `IsOverscanned` (After Project Malum, `docs/OVERSCAN.md`, MIT; without
  the slider not one byte changes). It also publishes `external` = true and, unless `dtvfbuuid=` gives another, the
  identity `IOMFBUUID` `D77D15B0-0001-4000-8000-000000000001`: QuartzCore 27.2.1 insets the picture of an external display
  alone, and SkyLight takes an external display that has no identity for an unplugged one (no desktop, `m27-hw-215`). When WindowServer hands over a centred destination rectangle smaller than the panel and
  at least 75 % of it in each direction (`dtv_modes_underscan()`), `dtv_hvs_scale_rect()` arms a scaled HVS plane into that
  rectangle with `CTRL1` `BGENB` filling the border black, keeps frames on the console frame instead of `dtvfbring`, and maps the
  cursor as for a scaled mode; back at "Off" (the full rectangle) it restores the normal list and the ring. Refused rectangles are
  not retried until another arrives, and slider drags log only the first step and the settled rectangle. Tested on the host
  (`tests/dtv_modes_host.c`, `tests/dtv_hvs_host.c`). On the Pi 5 (`m27-hw-216`): 0.90 shows the desktop in 1728x972 with black
  borders and the pointer in its place, a drag down to 0.76 follows, and 1.0 brings back the whole frame. macOS does not save
  the value: `tools/guest-update/display-keep` keeps it and gives it back at boot, before the login (`m27-hw-230`, `-231`).
- `dtvfbident=1` (off without it): `DtvMobileFramebuffer` reads EDID
  block 0 through the firmware mailbox ops shared with `DtvEdid` (`DtvEdidOps.h`) before
  `registerService()` and publishes the monitor's own identity and colours in `DisplayAttributes`
  through the pure core `dtv_ident.c` — `ManufacturerID`, 32-bit `LegacyManufacturerID`,
  `ProductID` (0 becomes 1; `dtvfbpid=1` keeps its 64-bit `"A1"` meaning), `SerialNumber` (0
  becomes 1), `AlphanumericSerialNumber` (only when descriptor `0xFF` is present), `ProductName`
  (descriptor `0xFC`), `WeekOfManufacture`, `YearOfManufacture`, `MaxHorizontalImageSize` /
  `MaxVerticalImageSize` when non-zero, `Chromaticity` when usable (with each primary's CIE Y
  computed from the primaries and white point in integer arithmetic, and `DefaultWhitePoint` also
  directly in `DisplayAttributes`), and `DefaultColorSpaceIsSRGB` from byte 24 bit 2 when EDID
  primaries are used. Absent, 0, no EDID, a bad header or a bad checksum keeps the fixed values
  bit for bit. Tested on the host (`tests/dtv_ident_host.c`).
- `DtvScreen` (`DtvScreen.cpp` over the cores `dtv_kms.c`, `dtv_timings.c` and `dtv_screen.c`; `dtvscreen2=1|2`, off and silent
  without it) and `DtvScreenFramebuffer` (`DtvScreenFramebuffer.cpp`, `DtvScreenFrames.cpp`), a second subclass of Apple's
  `IOMobileFramebufferLegacy`: a second screen, on the HDMI port that does not show the console's frame, its signal ours from
  the pixels to the wires. The first display's file, `DtvMobileFramebuffer.cpp`, is not touched and its object file is the same to
  the byte: a step of the second one that fails says so in one line, prefix `dtv screen2: `, and leaves it out. One thread of its
  own does all that touches the port or takes time. It waits for the first display to have started; takes the port that
  `dtv_kms_init` finds free, and only if the other one shows the console; takes three buffers of 3840x2160 in one piece each
  (99 MB; or of 2560x1600, 1920x1200, 1920x1080 when there is no room, and then the larger signals are not offered) and gives them
  to the GPU as targets 3 to 5; and makes the framebuffer, before any monitor is known, with a node
  `/arm-io/disp-hdmi-secondary` by which `IOMobileFramebuffer.framework` counts two displays: WindowServer looks once, as it starts.
  Then it reads the hot-plug line every second. Two readings that agree make a change. A monitor: its EDID, its list of signals as
  timing elements with `dtv_timings.h`'s IDs, the preferred one lit on a black picture, then macOS is told by Apple's own
  `hotPlug_notify()`. No monitor any more: macOS is told, then the port goes dark. A mode chosen in System Settings changes the
  signal (slot 291 waits for the thread), and the one before comes back when it does not start. The display's sleep, which macOS
  asks through the power state that `AppleParavirtDisplay` lets programs change, and the machine's stop make the port dark.
  What comes next is decided in `dtv_screen.c`, tested on the host (`tests/dtv_screen_host.c`: scenarios, a random walk, 34
  mutations all caught). `dtv_kms_start` answering that there is no room beside the first screen, or a port that does not go dark,
  end the second screen for the boot; in the last case its buffers may still be read, so nothing is written there again.
  The frames go as with `dtvfbring=2 dtvfbcursor=1 dtvfbpace=1`, at the signal's own rate, and are always copied whole: the
  kernel's record of what changed in a surface is forgotten once read, and the first display would miss what the second one
  took. A picture smaller than the signal is scaled by the HVS, for which the signal has to be lit again: a dark moment at each
  change of size. HiDPI sizes are offered up to the signal's own size (`IOMFBMaxSrcPixels`, `IOMFBScalingLimits`), not above,
  because the HVS only enlarges here. No Underscan slider. `dtvscreen2=2` lights the port with no monitor on it, 1920x1080 at 60 Hz,
  and tells macOS that a display is there: for the bench. `dtvscreen2_cob=1` lets the HVS's line buffer be shared out anew under the
  first screen when nothing is left of it. `dtvfbcost=N` gives it a line of its own. The HDMI sound keeps to the port of the
  console's frame (`DtvHdmiPorts.h`), and the two drivers take turns on the register that has the clocks of both ports. After
  Pectin (MIT, commit `8faf196`, `drivers/display/display_bcm2712.cpp`, `display_hotplug.hpp`) and Project Malum's port of it
  (MIT, `9e7ee66`): the framebuffer that waits for its monitor, the node, the properties, the order at a hot plug.
  A program is given the services that were there before it the last one first, and WindowServer takes the first display it gets
  for the main one: once ours is published, `dtv_metaclass_instance_last()` of our kernel puts the first display after it, which
  keeps the menus and the Dock. **On the board with no monitor on the port** (`m27-hw-291` to `293`): lit beside the first
  display, two desktops, the change of size, the sleep and the halt; a real monitor, and one plugged in while it runs, are to be
  tried.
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
- `DtvHevc` (`DtvHevc.cpp` over the cores `dtv_hevc.c`, `dtv_hevc_session.c`, `dtv_hevc_regs.c`, `dtv_hevc_layout.c` and
  `dtv_hevc_check.c`; `dtvhevc=1`, off without it): the BCM2712's HEVC decoder. The driver takes jobs, not films: a program's side
  (`tools/video/hevc`, inside the Metal plug-in) reads the stream and writes the register commands, and the kernel copies them,
  checks every one against the session's own buffers and runs them. Nothing is touched before the first session: then clock 11,
  the decoder at `0x1000800000`, IOMMU2, which lets the decoder reach the session's buffers and no other memory, and SPI 98. Its
  user client, `DtvHevcUserClient`, is a connection type of `DtvMetalAccelerator` (`dtv_hevc_uapi.h`), the one service of ours that
  Apple's Sandbox profiles let a program open. Four sessions, one job at a time, every wait bounded; a decoder that does what it
  should not is left alone until the restart, and the programs go on with Apple's software decoder. `ioreg -rc DtvHevc` shows the
  pictures decoded, those that failed and the time each took. The clock stays on once a film has played. After Pectin's (MIT,
  commit `83945a2`, `drivers/video/`), rewritten as plain C; tested on the host over a model of the decoder
  (`tests/dtv_hevc_host.c`). On the Pi 5 (`m27-hw-184`): the pictures of Apple's software decoder, bit for bit, at 368 a second in
  1920x1080 and 85 in 3840x2160.

They are written against `DtvPlatform.h`, what kernel patch 0178 gives our kext of the board, as every driver of a device of
the Pi 5 is. A core has no kernel header and is tested on the host over a strict fake (`tests/dtv_fan_host.c`).
