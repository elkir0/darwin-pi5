# Open questions and research backlog

Each item has a priority, a reason, and a concrete way to answer it. When it is answered, move the
fact to `docs/facts.md` with a confidence level and close the item here.

> Imported from DarwinTV on 2026-12-11 ([ADR 0016](decisions/0016-a-repository-for-the-macos-route.md)),
> unchanged, numbers kept. The questions about tvOS's own daemons, setup and interface (much of Q41
> to Q100) belong to the tvOS route, paused in DarwinTV; they stay here as history, and an answer
> found on the macOS route that settles one of them is still written against its number.

## P0 — before the first hardware boot

| ID | Question | Why it matters | How to answer |
|---|---|---|---|
| Q1 | What is the actual debug UART clock and maximum reliable baud? | The DTS says 9.216 MHz; the real firmware clock and signal integrity may differ | Loopback at 115200/460800/576000; measure with a scope if possible; update `facts.md` |
| Q2 | Does the Raspberry Pi Debug Probe support 460800/576000? | Determines the recovery/kernel transfer speed | Loopback test on `/dev/ttyACM0`; `stty -F /dev/ttyACM0 460800`; update `facts.md` |
| Q4 | What are the firmware `/memory` and `/reserved-memory` ranges? | The loader must not hand reserved regions to XNU | Dump the DTB from the firmware or a Pi 5 Linux boot; parse with `dtc`; update `facts.md` **2026-12-06, from the loader on the Pi 5: `/memory` is `0x0+0x3f400000` and `0x40000000+0xc0000000`; reserved `0x0+0x80000` and `0x3fd23240+0x37` (`docs/facts.md`, "Memory as the firmware describes it"). The kernel is given the first bank alone: Q37.** |
| Q7 | Does the Pi 5 EEPROM TFTP boot fetch `config.txt`, `kernel8.img`, the DTB and `ramfsfile`? | The network-boot loop depends on it | `tcpdump -i <interface> port 67 or 69` during a network boot; update `docs/network-boot.md` |
| Q8 | Does the Pi 5 firmware honor `TFTP_PREFIX` for `config.txt`? | Determines the TFTP directory layout | Try `TFTP_PREFIX=1` with `darwintv/`; if not, root layout |
| Q9 | Does XNU accept the ADT and boot args of this loader? | The first real XNU milestone | **Under QEMU `virt`, yes: banner, then the platform panic (2026-12-05).** On the Pi 5: first network boot; serial banner |
| Q10 | Does the A76 accept the 16K XNU build and non-PAC code? | The Pi 5 is ARMv8.2, not Apple silicon | **Under QEMU's `cortex-a76`, to `bsd_init` (2026-12-05).** On the Pi 5: check for PAC/illegal-instruction faults |
| Q32 | What is `CTR_EL0` on the bench Pi 5? | The kernel hard-codes 64-byte cache lines for `BCM2712` (`MMU_CLINE 6`, patch 0015); QEMU's model answers `0x8444c004` | The loader prints `ctr:` on the first boot; if bits [19:16] or [3:0] are not 4, fix the board header **Answered 2026-12-06: `ctr: 0x9444c004`, 64-byte lines, as the kernel assumes (`docs/facts.md`, "Cache line and ID registers").** |
| Q33 | Does the kernel run Secure or Non-secure on the Pi 5, and does the timer's interrupt reach it? | The GICv2 driver (patch 0021) writes the same registers for both views, by the book; only the board can say which view it gets | First boot with `build/xnu-pi5/payload.step2.bin`: the kernel's GIC line, then whether the boot passes the points that wait on the timer. A timer taken as a FIQ would end in `sleh_fiq` |
| Q34 | Does the Pi 5's core report PAN (`ID_AA64MMFR1_EL1.PAN`)? | The kernel now declares it for `BCM2712` (patch 0030), from the Cortex-A76 manual and QEMU's model; if the core did not have it, every copy to or from a process would be wrong | The loader prints `mmfr1:` on the first boot: `ID_AA64MMFR1_EL1`, whose PAN field is bits [23:20] (0: not implemented, 1: PAN, 2: PAN with S1E1R and S1E1W); or boot `payload.step3.bin`: without PAN the first syscall of process 1 would hang as it did under QEMU before the patch **Answered 2026-12-06: `mmfr1: 0x0000000010212122`, PAN = 1 on the bench unit (same row).** |
| Q35 | Why does IOKit matching never complete on BCM2712? | Two 30 s waits per boot come back empty although the platform expert exists; no driver will match while this lasts | Breakpoints on `IOService::waitForMatchingService` and on the expert's `start`/`registerService` under QEMU; check what the matching dictionary asks for |

## P1 — first XNU bring-up

| ID | Question | Why it matters | How to answer |
|---|---|---|---|
| Q11 | Should the first interrupt path be `pe_gicv2.c` or the IOKit `BCM2712InterruptController`? | GIC/timer is the hardest early driver; the prior-art branch chose IOKit | Start with `pe_gicv2.c` for timer/console (ADR 0009), then evaluate the IOKit driver for SPI/userland. **The pexpert path is in (patch 0021: the timer, as an IRQ, under QEMU); the IOKit controller remains to be done for the SPIs** |
| Q12 | Is GIC INTID 27 (DT PPI 11) the virtual timer on the Pi 5? | XNU's rtclock needs it | Read `GICD_ISENABLER`/timer; test timer ticks; verify `CNTFRQ_EL0`. **Under QEMU, yes: deadlines of 10 and 20 ms are served on time (2026-12-05). On the Pi 5: see Q33** |
| Q13 | Does PSCI `CPU_ON` work through the Pi 5 TF-A? **Closed 2026-12-08: yes.** With `cpus=4` the kernel's `DtvCPU` (step 1e) starts the cores at MPIDR `0x100`, `0x200` and `0x300` by `smc` (`0xC4000003`), each call answering 0 (`logs/uart_20261208-221402.log`, `-222653.log`; `docs/facts.md`, "PSCI CPU_ON on the board"). | SMP is deferred, but needed later | `smc` call test from the loader; start secondary cores **2026-12-06:** xnu-on-pi starts the secondary CPUs of the Pi 5 through PSCI, from a trampoline its loader installs (the same notes, the commits `2699f75` to `f41618e`). A fact of their board: a lead for ours until the bench shows it. |
| Q14 | Does the PL011 console work on the Pi 5 with the firmware's divisor? | The console is the primary debug channel | **Under QEMU `virt`, yes (patch 0014, 2026-12-05).** On the Pi 5: serial banner; test RX |
| Q15 | What is the correct `arm-io/ranges` and `soc` base for the ADT? | The serial/GIC nodes are offsets from it | **The rule is settled (2026-12-05): XNU adds the parent address of `/arm-io` (second word of `ranges`) to every `reg`; `docs/facts.md`, "SoC base".** On the Pi 5: `0x107c000000` from the DTS, confirmed by the banner on the UART |
| Q16 | Which of the two Linux SD behaviours does the Pi 5 SD slot need? **Partly answered 2026-12-06:** `cfg` is the second `reg` region of `sdio1`, `0x10_00fff400` (0x200); `busisol` and `lcpll` were `reg-names` of the `rpi-6.6.y` node and are gone from the branch that built the firmware DTB (`lcpll` survives only in the SD Express path, which the Pi 5 tree cannot reach); the driver is `sdhci-brcmstb.c`, not `sdhci-of-dwcmshc.c`; it writes four `cfg` registers (`docs/research/2026-12-06-pi5-storage-pcie-rp1.md`, sections 6.2 and 6.6) | The microSD root depends on it | On hardware, with the SDHCI patches (0049 and 0050: the row 0049 of `docs/patches.md`): read the capabilities register at `0x10_00fff040`, apply the four `cfg` writes of section 6.2, and compare with mainline v7.3 on a Pi 5, which runs the slot without the clock callback and the command-queue write. **Read on the board on 2026-12-06 at 10:16, with the DarwinTV card in the slot (`logs/uart_20261206-101548.log`):** `SDHCI_CAPABILITIES` `0x55eec832`, `SDHCI_PRESENT_STATE` `0x1fff0000`, `SDHCI_HOST_CONTROL` `0x2`, `SDHCI_POWER_CONTROL` `0xf`, `SDHCI_CLOCK_CONTROL` `0x207`, `SDHCI_INT_ENABLE` `0x77ff003f`, `SDHCI_SIGNAL_ENABLE` 0, `SDHCI_HOST_VERSION` `0x1002`, `SDIO_CFG_CTRL` `0x40003c03` and the three other `cfg` registers zero (`docs/facts.md`, "microSD controller as the firmware leaves it"); nothing is signalled, and the SD clock runs at 12.5 MHz (`CLOCK_CONTROL` `0x207`: **corrected on 2026-12-07**, the bits had been numbered from 1, which read the clock as disabled); the driver sets its own clock (Q67, Q68) |
| Q17 | Does the firmware framebuffer mailbox path work under XNU? | The tvOS UI needs a framebuffer | Mailbox `FB_ALLOCATE`/`FB_GET_INFO`; test a solid color |
| Q18 | What is the exact `/product` identity of `AppleTV5,3`? | `MobileGestalt`/`PineBoard` need it | Extract `DeviceTree.j42dap.im4p`, decompress the ADT, read `/product` **2026-12-06: the records of `DeviceTree.j42dap.im4p` are decoded (`docs/ipsw.md`): `target-type` `J42d`, `target-sub-type` `J42dAP`, `compatible` `J42dAP`, `AppleTV5,3`, `AppleARM`, `model` `AppleTV5,3`; `board-id` and `chip-id` are empty in the file (`0x34` and `0x7000` per `Restore.plist`). `/product` is not in the file: it is built at boot.** |
| Q40 | What tvOS 16.6's first setup asks, and its activation | A question of the tvOS route: it stays in DarwinTV, where the tvOS route is archived. macOS 13.5 on this board has no activation step to ask about. | — |
| Q49 | What entropy can the Pi 5 give the kernel's PRNG? | The seed is worth what `/chosen/random-seed` and the timer samples are worth; nothing measures them on this board. **Read 2026-12-06 11:20: the firmware's tree carries `/chosen/rng-seed` (64 bytes) and `kaslr-seed` (8 bytes)** | Measure the jitter of `CNTVCT_EL0` samples from the loader; find the hardware RNG of the SoC in the firmware device tree before citing any address |

## P2 — tvOS and long tail

| ID | Question | Why it matters | How to answer |
|---|---|---|---|
| Q19 | Is the tvOS 16.6 userland arm64 or arm64e? | PAC would fault on A76 | Inspect the dyld shared cache and a few binaries with `otool`/`lief`/`ipsw` |
| Q20 | What are the APFS volumes inside `096-56462-077.dmg`? | The HFS+ root build needs the system/data layout | Decompress the UDIF; `apfs-fuse`; list volumes |
| Q21 | What does `PineBoard` require from IOKit (display, HID, keybag)? | The UI will crash-loop without them | `launchd` logs, `dyld` traces, `ios-sweet`/HakiOS analogues |
| Q22 | Which daemons must be disabled for the Pi 5? | Avoid crash loops and slow boot | Compare `ios-sweet` `sweet-root-tweaks.py`; test |
| Q23 | What is the RP1/PCIe topology for USB/Ethernet/GPIO? **Partly answered 2026-12-06:** RP1 is PCI device `1de4:0001` on `pcie2` (`0x10_00120000`); its peripherals are at CPU `0x1f_00000000` plus their RP1 offset (USB0 `+0x200000`, USB1 `+0x300000`, Ethernet `+0x100000`, GPIO `+0xd0000`); its 61 interrupts are MSI-X writes to `mip0` (`0x10_00130000`), which raises GIC SPIs 128 to 191 (`docs/research/2026-12-06-pi5-storage-pcie-rp1.md`) **2026-12-08:** with `pciex4_reset=0` in `config.txt` the bootloader leaves the link to RP1 up and PERST# released at the handoff (`docs/facts.md`, "PCIe 2 with `pciex4_reset=0`"), so a kernel can inherit the link instead of training it; RP1's configuration space, BAR1 and `mip0` are not read yet (ADR 0014). | M6 input/network | On a Linux Pi 5: `sudo lspci -vv` for the bus and device numbers, the BAR sizes and the MSI-X table, `dmesg` for "link up", and `/proc/interrupts` for the SPI of each RP1 interrupt. From the loader on hardware: read `0x10_00124068` to learn whether the firmware leaves the link up. **Read on the board on 2026-12-06 at 10:16:** `PCIE_MISC_PCIE_STATUS` `0x1e080`: root complex mode, `DL_ACTIVE` and `PHYLINKUP` clear, so the link is down and `PERSTB` is clear; the windows the firmware left are not those Linux programs (`docs/facts.md`, "PCIe 2 as the firmware leaves it"). Our driver does the whole setup |
| Q24 | Is V3D/VideoCore VII feasible under XNU? | GPU acceleration | Mesa V3D driver, Linux DRM; long-term |
| Q25 | What is the legal boundary for the tvOS userland? | Avoid distributing Apple files | `NOTICE`, `THIRD_PARTY_LICENSES.md`, `docs/tvos.md`; not legal advice |
| Q26 | Can PSCI `CPU_ON` start cores that the loader parked in `wfe`? **Closed 2026-12-08:** the question does not arise: the secondaries never enter the loader (`secondaries entered: 0`); the firmware's TF-A holds them, and `CPU_ON` starts them at the kernel's entry (`docs/facts.md`, "PSCI CPU_ON on the board"). | SMP is deferred, but the parked-core model may block it | Test on QEMU/Pi 5; compare with TF-A held state; update `docs/boot-flow.md` **Read on the board 2026-12-06 10:58:** `/psci` says `smc` (`arm,psci-1.0 arm,psci-0.2`), the cores are `0x0`, `0x100`, `0x200`, `0x300`, and no secondary enters the loader (`secondaries entered: 0`). |
| Q27 | Which closed kexts/services are required by tvOS (AMFI, Sandbox, AppleKeyStore, etc.)? | The plan stubs security, but the exact dependency set is unverified | Read `launchd`/`dyld` failures, `ios-sweet`/HakiOS stubs; add to `docs/open-questions.md` and patches |
| Q28 | Should the BCM2712 port be backported to `xnu-8796.141.3` or repin to `xnu-on-pi`? | The prior branch diverges (merge base .101.5), uses 4K and IOKit GIC. Correction 2026-12-05: `xnu-on-pi` is 23 commits on top of `xnu-12377.121.6` (the "33 ahead" counts 10 release snapshots), so a backport carries every hunk across one kernel generation | ADR 0009 chose backport; revisit only if backport cost is prohibitive |
| Q29 | What is the ARM generic timer frequency (`CNTFRQ_EL0`)? | The DTS has no timer frequency; the ADT currently assumes 54 MHz | The loader prints it as `cntfrq:` (commit e71bbcd) and patches `timebase-frequency` from it (commit 71ec6ec); run it on the board, then update `facts.md` and the ADT/payload **Answered 2026-12-06: `cntfrq: 0x337f980`, 54 MHz (`docs/facts.md`, "Timer frequency").** |
| Q30 | Does Pi 5 TFTP firmware load `bcm2712-rpi-5-b.dtb` from the TFTP tree? | The loader needs the firmware DTB for `/memory` | Add the DTB to the TFTP tree; `tcpdump`; serial `dtb:` pointer **2026-12-06: yes. With the PXE vendor option in the DHCP offer, the firmware fetched `bcm2712-rpi-5-b.dtb`, `config.txt`, `pieeprom.sig`, `kernel8.img` and `payload.bin` from the PiKVM (`HIL_JOURNAL.md`, entry of 2026-12-05 23:20).** |
| Q31 | What is the measured TFTP time for a 15 MB payload? | Stop-and-wait TFTP is not line-rate; current docs have no measurement | Measure after the first network boot; update `docs/network-boot.md` and `docs/facts.md` **2026-12-06: `payload.bin` of 10,269,552 bytes took 2.94 s over the direct Ethernet link (same entry).** |

## P3 — the root for tvOS: the gates of Road B (2026-12-06)

Road B prelinks the kexts of the IPSW's kernelcache and boots the system volume as it is; the
gates are those of [ADR 0011](decisions/0011-the-root-for-tvos-two-roads.md), the measurements
those of [the study](research/2026-12-06-tvos-root-two-roads.md). Gates B0 and B1 were run on
2026-12-06: `docs/patches.md`, "The kit on the host" and "Under QEMU (gate B1)".

| ID | Question | Why it matters | How to answer |
|---|---|---|---|
| Q41 | Does a kernel prelinked with this cache start on BCM2712? | Decides the road | B0 on the host, then B1 under QEMU |
| Q42 | Do kexts built on `xnu-8796.143.1` agree with the structures of our `141.3`? | The source of 143.1 is not published | Only a boot: a fault in a path of `com.apple.kpi.private` closes Road B |
| Q43 | What does APFS do without a root hash, and with `UF_COMPRESSED` files? | B2 | A block driver under QEMU, the raw system image, the serial log |
| Q44 | Does `AppleARMPE` (`IONameMatch` `AppleARM`) take the expert from ours? | The closure of AMFI brings it | Drop its personalities, boot |
| Q45 | Does the closed AMFI run anything outside the trust caches? | Our helper programs cannot be signed | Boot with the four trust caches of the IPSW |
| Q46 | Is the HFS+ of ios-sweet and of Inokinoki case-sensitive only? | The root image of Road A | Read ios-sweet 0026 and Inokinoki 0035 |
| Q47 | Which name passed to `hdiutil create` gives a journaled, case-sensitive HFS+? | ios-sweet journals its root | Try the names; `diskutil info` |
| Q48 | Does `/private/var` need a data volume? | The system volume holds a skeleton | Read `096-56456-077.dmg` (Q20) |
| Q51 | Which root sets beyond APFS can the kit emit? | Road B needs AMFI, sandbox and AppleKeyStore, and every set with `AppleSEPKeyStore`, `IOMobileGraphicsFamily` or `AppleARMPlatform` stops in `com.apple.kec.Libm` | Read `instruction_inventory()` and its list of known inline data in `emit_prelink.py` at `com.apple.kec.Libm` `__TEXT_EXEC+0x11cc`; add the range in a fork or upstream; run the ten-root set again |
| Q52 | Does a prelinked image of the kit boot, and does a kext of the cache run on our kernel? | Gate B1 of ADR 0011; the kernelcache is built from `xnu-8796.143.1` | **2026-12-06:** yes since patch 0040 (12:10: the shell was reached and every kext refused; 12:34: a kext runs its module start). The gate then stopped on four demands of `/chosen` in a row, three answered from the tree of the IPSW; the fourth is Q53 |
| Q54 | **Answered 2026-12-26: the bench's chip is a D0, whose line is 120, and only the overlay `bcm2712d0.dtbo` says so (`docs/facts.md`, "The interrupt of the console UART on the board"). Left: `Board.uart_spi` is the D0's for every board, so a Pi 5 rev 1.0 has its console polled.** Why do the trees give the console UART SPI 121 where the board answers at 120, and what does Linux count there? | A driver of the console follows the board today (`Board.uart_spi`); the other numbers of the trees (SDHCI 273, the display 97) rest on the same trust | On the same board, under Raspberry Pi OS: `cat /proc/interrupts` before and after typing on the serial line. The line of `uart-pl011` carries the GIC ID: 153 says the trees are right under Linux, and the firmware routes the line otherwise for a bare kernel (then find how); 152, or no count, says the trees are wrong for this board revision, and every number of a tree is read on the board before a driver trusts it |
| Q55 | Is the kernel in the Secure state on the bench? | Decides whether a write of `GICD_IGROUPR` can move an SPI to Group 1, and how a driver of IOKit will take one | In the kernel, at the end of `pe_gicv2_init()`: write 1 in bit 1 of `GICD_CTLR` (`EnableGrp1`, writable from Secure only: ignored from Non-secure, where the bit reads 0) and read it back: 1 says Secure. Print the answer with the line of the controller |
| Q56 | Is the GPU of the bench alive at the clock the EEPROM bootloader leaves, with no `start4.elf`? **Closed 2026-12-08: yes.** The firmware of the EEPROM answers the mailbox with no `start4.elf`; it leaves the power domain up and the reset deasserted, the clock reported off at 500 MHz (about 1,150 MHz measured); after `SET_CLOCK_STATE {5, 1}` and the SMS, the GPU answers: version 71 (`docs/facts.md`, "The GPU of the bench as the firmware leaves it") | Its clock is a clock of the firmware (`firmware_clocks` 5), and the network boot loads no firmware: the answer decides whether a driver of the GPU needs `start4.elf` and a change of the boot path | From the loader, where a fault costs one cycle and never the kernel: read the identification registers of the hub (`0x10_02000000`), once, after checking that the PM block powers the domain by default. Then time one job at that clock, and again after a boot that loads `start4.elf` (`docs/research/2026-12-06-gpu-through-mesa.md`) |
| Q57 | Are the two interrupts of the GPU where the tree puts them, SPI 250 and 249? **Closed 2026-12-08: yes.** The core's is SPI 249 (INTID 281), read pending at the end of a render on the board; the hub's is SPI 250 (INTID 282), read pending after a job of the TFU at 20:08 (`docs/facts.md`, "The interrupts of the GPU") | The first driver of the GPU; the trees were wrong for the console (Q54) | With a job that ends by interrupt: read the pending bits of INTIDs 282 and 281 at the Distributor before the handler acknowledges, and type the numbers as the console's were read |
| Q58 | Does a device of the Pi 5 reach the RAM at its physical address through the IOMMU, or must it be mapped? **Answered for the GPU 2026-12-08: it reaches the RAM at its physical address, through its own MMU only** (it read its lists and page table and wrote the HDMI framebuffer where the processor put them; `docs/facts.md`, "The GPU's path to memory, on the board"). Other devices are not read | The GPU reads the surfaces that the processor wrote; a driver that assumes one answer and gets the other corrupts memory | Under Linux on the card: the IOMMU group and the domains of `v3d` (`/sys/kernel/iommu_groups`). From our kernel: the GPU reads a pattern the processor wrote and returns its checksum |

## P2 — Apple's launchd and the daemons of tvOS (2026-12-06, night)

Gate G1a is passed under QEMU (`docs/patches.md`, "Apple's launchd on a root of tvOS"), and gate
G1b on the Pi 5 (2026-12-07: `docs/facts.md`, "The root of tvOS from the card"). What the boot
still shows, in the order in which it stops things:

| ID | Question | Why it matters | How to answer |
|---|---|---|---|
| Q60 | Who makes the root with root's account? **Answered for an image on 2026-12-07, night:** `tools/tvosroot/hfsowners.py` writes the owners of the system volume into the catalog of an unmounted image, as a plain user (`docs/facts.md`, "The owners of the system volume written into an image by a plain user"); the card needs the same pass on its raw device, which asks for root's account on the Mac | Every file of the present root belongs to the user who copied it; the kernel reports them all as root's (patch 0046), so `mobile` has no file of its own, and tvOS keeps its data under `/private/var/mobile` | Build the image once with root's account on the Mac (`chown -R 0:0` in the mount, then the owners of the volume): the rule of 0046 stays unused, since the root directory is root's |
| Q61 | What do `PineBoard` and `backboardd` need to stay up and to draw, and why do `locationd`, `mediaserverd` and `bluetoothuserd` crash in loops? | They draw the interface of tvOS (G1c). With the sandbox policy (0048) the first two start under QEMU and do not stay; the others crash 80, 52 and 28 times in five minutes | The crash reports in the kernel (ios-sweet 0043, 0044, 0051, 0066) to learn why they leave, then `IOSurface` and `IOMobileFramebuffer` in software (ios-sweet 0046, 0056; the rows 0047 and 0052 of the plan). `Setup.app`, `mobileactivationd` and `PineBoard` are read, never written to: Q40 asks before any local state |
| Q62 | The watchdog: a store of ours, or nothing? **Closed on 2026-12-08: patch 0068, an `IOWatchdog` of ours that arms nothing; under QEMU `watchdogd` no longer dies** | `watchdogd` finds no kext `IOWatchdog` and leaves, 29 times in five minutes; it no longer stops the boot, its key `_PanicOnCrash` being renamed in the root, but it will ask again as soon as a root keeps its key. **2026-12-07, night:** booted with `launchd_unsecure_cache=1`, `launchd` reads the job cache `System/Library/xpc/launchd.plist`, where the key stayed: the third death of `watchdogd` panicked the kernel (`logs/qemu_20261207-s4c-g-unsecure-cache.log`); `nopanic.py` renames it there too, and `wdt_test=no_user_checkin` does not help (`watchdogd` looks for its service first: `-s4c-h-wdt-test.log`). **The store landed on 2026-12-07 as patch 0062** (ios-sweet 0038, MIT): it says on the console that it is software, and userland takes it; the watchdog remains | ios-sweet has 0040 (an `IOWatchdog` with no hardware behind it) and 0045. The board has no watchdog in the tree that we know: a store of ours must say so, as theirs does; nothing may claim a hardware watchdog (`AGENTS.md`). **Since 2026-12-07:** the data migration of tvOS stops at `KeychainMigrator` for want of a key store (Q76), so the store comes first: ios-sweet 0038 (MIT) is being ported as patch 0062; a second stand-in, with a whitelist of callers, is read in the OnePlus Pad 2 Pro port (BSD-2-Clause-Patent) |
| Q63 | What does `launchd` lack in `assertion failed: 99Z999: launchd + 66148 …: 0xffffffffffffffff`, and in `Unable to record system event. Result: -1 errno: 1`? | Neither stops the boot; the second follows each boot task, and may be the audit of the kernel refusing an event | `launchd + 66148` from the UUID of `launchd` in the shared cache (`dyld_shared_cache_arm64`), disassembled; the second by stopping the kernel on the entry points of the audit (`bsd/kern/kern_audit.c`) under QEMU and reading the error they return |
| Q65 | Which image does `xpcproxy` execute that no load command names? | The root that boots the board is 616 MiB, and the firmware reads it in 29.5 s: within half a second of what it allows over TFTP (Q66). A root by ranged stubs would be 250 MiB, with room for the files over 1 MiB that were left out and for more of tvOS; but with eight subcaches keeping the header of every image, the images of 64 KiB or less and 92 images of the closures of `launchd`, `xpcproxy`, `libcryptex_trampoline`, `libcryptex` and ten daemons, every `xpcproxy` dies at once on a page of text put to zero (`logs/qemu_20261207-g1b-ranged-c.log`) | The address of the page is in the log (`cs_invalid_page(0x…)`), but the slide of the cache changes at each boot and nothing prints it: (a) print the base of the shared region once from the kernel (a line of ours, beside `vm_shared_region_start_address()`), then name the image with the table of the images of the cache (`cachemap.py images`, beside the IPSW); or (b) bisect under QEMU, keeping the whole text of one half of the images of each subcache at a time. Then rebuild with `tools/tvosroot/dyldstub.py --keep`, and boot the board |
| Q66 | Does the firmware end a read from the card at 30 s, as it ends one over TFTP? **And does it take a `ramfsfile` of 2.5 GiB?** | The read of `payload.bin` of 682,967,040 bytes took 29.5 s and 29.4 s in two boots, 0.5 s under the limit seen over TFTP. If the limit holds there too, the root cannot grow by this route on this card, and a slower card would not boot. Under QEMU a root of the interface of 1,935 MiB (the whole cache, the applications, the frameworks) runs `PineBoard` and `backboardd` and 76 services: if the firmware reads 2.5 GiB from the card, about 110 s at the 23 MB/s measured, the interface comes by the ramdisk and G1c does not wait for the driver of the card | **Closed 2026-12-07 (fourth session), without a boot: the second part cannot be.** The ramdisk of the firmware has 653 MiB of room at `ramfsaddr=0x06000000`, under its device tree at `0x2efec200` (`docs/facts.md`, "The ramdisk of the firmware cannot hold the root of the interface"): a payload of 2.5 GiB would run over it, whatever the size of `BOOT`. The root of the interface comes by the card (Q70). The first part, the 30 s, stays unanswered: it matters only for a payload over 653 MiB, which this card cannot carry |
| Q68 | In which state does the firmware leave the card, and does CMD0 return it to the default speed? **Partly answered 2026-12-07 (13:46):** after CMD0 the card answers CMD8 and ACMD41 and reads at 25 MHz with no error | The firmware reads 682 MB in 29.5 s, 23 MB/s: the default speed by its rate. The driver resets the card by CMD0 and sets 25 MHz; a card left in the timing of the high speed by a CMD6 of the firmware would show CRC errors on CMD8 or ACMD41 | The first boots on the board (`dtv_sdhci:` lines); if errors show, a CMD6 to the default function, with M4 |
| Q70 | How does a boot go on when its root is on a block device? | `launchd` then runs `/sbin/mount -P 1` as pid 3, and a non-zero exit panics the kernel, 0.3 s after `hello` (`docs/facts.md`, "The disk of DarwinTV and its driver"). Three knobs were each found by a boot: (1) `/chosen/boot-manifest-hash`, 48 bytes, a property of Apple's that we do not have: a stand-in of ours would be the SHA-384 of a sentence of ours, as the local `BNCH` is (ADR 0012); (2) the two directories `/private/preboot/<HEX>/usr/standalone/firmware` and `/usr/standalone/firmware` on the root; (3) the update of `/` read-write, which the kernel refuses: it would have to accept it read-only for a disk of ours, or `mount` would have to read an `fstab` node saying `ro` (its format in Apple's tree is unknown: not invented) | **The author chose the fourth way on 2026-12-07.** tvOS 16.6 has no shell, so it is one program of ours, signed ad hoc `com.apple.mount`, in place of `/sbin/mount` beside Apple's `mount.real` (`tools/init/shim_mount.c`, `scripts/tvosroot-mount-shim.sh`; `docs/facts.md`, "The program of DarwinTV is taken for Apple's mount"). Under QEMU, on the root of a disk, the boot goes on through ten boot tasks to `keybag`: Q94. **On the board (2026-12-07 at 19:39), taken:** `dtv shim: mount -P answers 0` at boot +64.25 s and +72.77 s (`logs/uart_20261207-193858.log`; `docs/facts.md`, "The boot tasks on the board"): Q70 is answered; the boot stops at `keybag` |
| Q71 | Why does `backboardd` get no shared system container while `containermanagerd` is up, and why does the daemon leave after each of its crashes? **Answered in part 2026-12-07:** on a RAM root that userland can write to (patch 0057), the daemon answers and stands, and `backboardd` goes on to the display | Under QEMU, with the services of the display (ios-sweet 0046, ported in a checkout of their own), `backboardd` aborts 17 times in 421 s on `-[NSURL initFileURLWithPath:]: nil string parameter`, thrown in BaseBoard after `Error getting shared system container`; the daemon is up when it asks and exits 0.1 to 1.1 s after each crash (`exit(0)`, "a dirty state"). `PineBoard` runs and waits. So the next wall of G1c is the container, not the display | A root that userland can write (row 0047: ios-sweet 0029, 0031, 0052): whether the daemon then answers and stands. The crash reports of ReportCrash and the store of `logd`, read from the RAM of the guest; the entitlement `com.apple.security.system-container` read in the signature of `backboardd`; a boot where `backboardd` is not started |
| Q72 | What does `backboardd` ask of the service of the display on tvOS 16.6, and is the service's guess right? **Partly answered 2026-12-07:** under QEMU it asks 16 selectors of the framebuffer and 5 of the surface root, creates four surfaces 1920x1080 BGRA and swaps, and does not crash in 1,000 s; the dot pitch, the swap record and the properties were accepted, not read. On the board (14:42) the pattern of the service is on HDMI with its colours and its order: the pixel word is `A R G B` in little-endian there too | The dot pitch (selector 28: 55, a guess), the swap record (0x46c bytes, taken from iOS 16.7), the properties `AppleTV`, `dfr` and `external`, and the order of the bytes of a surface (blue, green, red, alpha on the guest of QEMU) were not exercised: `backboardd` stopped before | The first `dtv fb: backboardd sel …` lines once `backboardd` reaches the display; on the board, `dtvfb_pattern=1` and the capture of the HDMI output |
| Q73 | Is `amfid` loaded on a root of tvOS? | No line of `launchd` names it in 421 s, and a daemon that evaluates the entitlements of a client may need it (Q71) | Its job under `/System/Library/LaunchDaemons` of the root, and its state under a `logd` that stands |
| Q74 | What is the value of `display-scale` on a device of Apple's? | The layout of the interface, in points against pixels. Ours is 1: at 0, `backboardd` dies on a display mode at a scale of 0; the tree of the IPSW carries the property with four zero bytes that iBoot fills | The layout at 1x on 1920x1080 points is the documented one for tvOS; on the bench, whether `backboardd` accepts the mode with 1 |
| Q75 | Why does the recovery of the journal of `lsd` take six minutes under QEMU? | Six minutes lost before the front end starts, on every boot: `lsd` sits in `performJournalRecovery` and `PineBoard` in `getServerStoreBlockingWithCompletionHandler:`. It is the first plugin of the migration: `com.apple.-0LaunchServicesMigrator`, of which `datamigrator` takes a precautionary stackshot after two minutes (`docs/facts.md`, "Why the data migration does not end") | The logs of `lsd` (a longer boot, so that `logd` writes its store), and the sampler of 0060 on `lsd` at a finer interval |
| Q76 | The data migration: how does `PineBoard` go past `checkInAndWaitForDataMigration:`? | `backboardd` holds the check-in of `PineBoard` until the migration ends, and it does not end in seventeen minutes under QEMU; `com.apple.datamigrator` dies 17 times in a boot. So nothing is drawn. ios-sweet stopped it by writing `LastSystemVersion` into the image and `/chosen/unique-chip-id` and `chip-id` into its ADT (the kernel derives the IOPlatform UUID from them, and every preference "of the current host" fails without it). **Those are states of ours written into a root of tvOS: the author decides (Q40)**. **With the key store (0062), 16:04 to 17:48:** the same NO of the KeychainMigrator, which makes no call to the store (Q87); the migration then waits on `tccd`, which dies for a mode lost by the image of QEMU; that mode restored, it waits on `accountsd` (Q88, Q89) | Read `com.apple.datamigrator` and `migrationpluginwrapper` (their heaps with `dtvcrashscan`, their threads with `dtvsample`); a boot of an hour. Then the decision. **Answered in part 2026-12-07, 15:25:** the guest says it itself, in the stack reports of `datamigrator` (`docs/facts.md`, "Why the data migration does not end"): the migration of an erase install fails at `KeychainMigrator`, which answers NO. A platform identity alone changes nothing (twenty minutes, the same loop). The cause held: no key store in the kernel (Q62). **Done 2026-12-07, 16:04 to 17:48:** the store is ported as 0062; the NO stays, for a reason not read (Q87), and the stops of the migration moved to `tccd` and `accountsd` (Q88, Q89) |
| Q77 | Why is the frame black? | The first present is reached, but nothing is drawn on tvOS while the migration runs | The surface of `backboardd` read at a present (a sum of its bytes in the log); a boot after the migration |
| Q78 | Does Security read the XML blob when `csops` for the DER blob gives nothing? | With patch 0059 that is what every entitled process gets; nothing asked the DER blob in 1,000 s | `SecTaskCopyValueForEntitlement` in Security of the cache, or a probe in the guest |
| Q79 | The daemons that crash in loops: `tccd`, `watchdogd`, `accountsd` 95 times in 1,000 s, `triald` 89, `contextstored` 83, `assistantd` 79, `mobileactivationd` 78 | None stops the display today; they take the CPU. **Since the key store (2026-12-07, evening):** `tccd` 112 times on the image of QEMU (none with the modes of the full root), `accountsd` 107, `installcoordinatord` 90, `cloudd` 55, `profiled` and `dmd` (Q88, Q91) | One at a time in `dtvcrashscan` |
| Q80 | Is patch 0058 (the swap of two files) needed? | It is in the series with no line to show it | Log the exchange; look for `/private/var/keybags` on a RAM root after a boot |
| Q81 | Why does ReportCrash write no report for `backboardd` ("Too many corpses being created")? | `logd`, `watchdogd`, `contextstored` and `assistantd` have one | The limit of corpses and the rate of the crashes |
| Q82 | What is the CID of the card of the bench as another host prints it? | The driver reads `6f0303434241445310aa00041f0169`: MID `0x6f`, OID `0x0303`, PNM `CBADS`, which look odd for a 16 GB card | Linux on a reader that holds the card: `cat /sys/block/mmcblk0/device/cid` |
| Q83 | What is at the offset `0x200` of the host registers of the controller? | The first two boots of the driver wrote `0x0200` there eleven times, with no effect seen; Linux maps the registers of its command queue there | Read `0x200` to `0x25f` after the reset and compare with what Linux expects |
| Q84 | Does the slot detect its card by itself? | The driver forces the presence of the card in the `cfg` control register, as Linux does for a slot it polls; the tree of the board names a `cd-gpios` | A boot with `sdhcicfg=0` and the Card Inserted bit of the Present State read |
| Q85 | Where do the 122 us of a block go, and does the card take the high speed? | The line is used at a third of its capacity at 25 MHz (about 41 us a block); the rest is per-block cost. CMD6 was never sent, and the controller announces the high speed | A boot with `sdhciconfig=1 sdhstrate=64`; then M4 (blocks by several, SDMA or ADMA2, the high speed) and the same measure |
| Q86 | Why does a block fail its CRC at 25 MHz, at the read that follows block 0, in the two boots that carried the patches of the display (2026-12-07, 14:42 and 17:57)? | The four boots that read at 25 MHz without those patches had no error (262,144 blocks in two of them); the driver fell back to 12.5 MHz each time and lost 7.6 s to `hello` | Ten boots with `sdhstrate=64` on the kernel through 0062, and the same on the kernel of 0050 alone: whether the display is in the cause; the error counter of the driver read after each |
| Q87 | Why does `SecKeychainForceUpgradeIfNeeded()` return nonzero? | It is what makes the KeychainMigrator answer NO, with and without the key store, on an erase install | Read the method of `/usr/libexec/securityd` that answers `secKeychainForceUpgradeIfNeeded:`, or the line `Failed to perform keychain migration: %d` of the guest, once the store of `logd` holds it: it has the status |
| Q88 | Why does `accountsd` die, and does the migration end once it stays up? **Answered in part on 2026-12-07, night: it cannot write its home (Q60). Closed 2026-12-08: with the owners of the IPSW written into the card (`scripts/tvosroot-card-owners.sh`, by the author), the migration ends on the board and `PineBoard` launches `Setup`** | With `tccd` up, the migration of the profiles waits on `profiled`, which waits for `accountsd`: an exception under CoreData, in a process of `mobile` that owns no file (Q60) | Read the exception (`AccountsDaemon+0x9af4`, `CoreData+0xae324`); then a root where `mobile` has its directories, a boot of 3,000 s, the reports of `datamigrator` |
| Q89 | Where does the builder of the image of QEMU lose the modes of `/private/var/tmp` and `/private/var/run`? | The image of the display has `0755` where the system volume of the IPSW has `1777` and `0775`: `tccd`, `dmd` and `assistantd` die of it. **The root of the card had lost them too**: it was copied by `ditto` from the full root, which had itself lost the write bits of the group and of the others | `ls -ld` on the staging directory of the builder and on its volume before the copy of the cache; then the image built again. **Answered 2026-12-07 (fourth session): in two copies.** The full root was made without its modes (`/private/var/tmp` `1755`, `/private/var/run` `0755`: the umask of the Mac at the creation), and `ditto --hfsCompression`, run by a plain user, drops the set-user-ID, the set-group-ID and the sticky bit of every entry it creates. The builder of the display (`scripts/mktvosroot-display.sh`) ends with a pass of `tools/tvosroot/tvosroot_display.py`, which takes each mode from the system volume where it has the entry, then from the full root: `tvos-root-display-d3.img`, 0 of 102,769 shared entries differing. The same pass on the card, on 2026-12-07 at 19:29: 5,999 entries changed, 0 differing after (`docs/facts.md`, "Where the modes are lost", "The root of the card had lost the modes too"). What rests: a boot of d3 under QEMU and one of the card on the board, to see `tccd` stay up | |
| Q90 | What does `mobile` still lack? | Its files are root's (the limit written in the commit of 0046), so its daemons may fail after their temporary directory | The `dtv crash:` of each daemon that still dies on an image that keeps the modes |
| Q91 | Why do `watchdogd`, `mobileactivationd` and `installcoordinatord` die? | `watchdogd` wants the kext of a watchdog (Q62); `mobileactivationd` traps at `mh+0x1b8b5c` from `main+0x4a648`; `installcoordinatord` aborts on `Failed to create data directory … Code=45` | `dtvcrashscan` for each, one at a time |
| Q92 | Is the platform identity needed for the migration to be recorded as done? | ios-sweet writes that its migration ran again at each boot for lack of a `ByHost` preference (`LastSystemVersion`); here no `ByHost` directory exists after 3,000 s | Look for `private/var/mobile/Library/Preferences/ByHost` on a root where the migration ended; the author decides of the identity |
| Q93 | Why does the first present of `backboardd` come at +5:31 in one boot and at +1:27 in another, the same payload and root? | In the first its layers are made at +1:25, as in the second, and the first swap waits four minutes | Boots of 400 s with `dtvsample=backboardd,PineBoard`, a few times; the thread that presents in the stackshot of +2:59 |
| Q94 | How does a boot on a root of a disk go past the boot task `keybag`? **Answered on 2026-12-07 at 21:42, on the board** | `keybagd --init` needs `/private/var/keybags/systembag.kb` and a SEP, which the Pi 5 has not: it asks for a reboot into recovery, and the kernel panics (`docs/facts.md`, "The wall after `mount`"). On a RAM root `launchd` skips the boot tasks: it finds `rd=md0` anywhere in the boot arguments (`strstr`, read in `/sbin/launchd`) and prints `Restore environment starting.`. Three roads, the author decides: (1) `rd=md0` first and `rd=disk0s2` last in the command line: the kernel roots the last `rd=` (`PE_parse_boot_argn_internal`, `pexpert/gen/bootargs.c`), `launchd` finds the first wherever it stands; the card boots as every boot under QEMU has, nothing replaced, no state written; (2) a program of ours in place of `keybagd --init`, signed `com.apple.keybagd`, then whichever boot task stops next; (3) a system keybag of ours in the image, as ios-sweet does: a state of security written into the root. **The author chose (3) on 2026-12-07**, after the question was put to him with that warning. Done so far: under QEMU (`logs/qemu_20261207-s4q-d-disk-keybag.log`), on a copy of the image of the display with the file and the program of Q70, the boot task passes with the FILE ALONE (the tree of the guest holds no `/defaults`); `launchd` runs six tasks more and stops at `tzinit`, which cannot create its symlink on a read-only root (exit 30: the kernel panics). The property `/defaults/no-effaceable-storage` is carried as the reference does (`tools.payload pack --no-effaceable-storage`) and `scripts/tvosroot-keybag.sh` writes the file; the road (1) stays as a reading only (`logs/qemu_20261207-s4q-c2-disk-restore.log`: the disk is the root, the tasks are skipped). Nothing of it is on the card yet | Done. Under QEMU, on a root of a disk writable over the layer of 0063 and 0064, `tzinit` passes too, then `launchd_cache_loader` asks for `launchd_unsecure_cache=1` (`docs/facts.md`, "The root of the card writable in memory"). On the board at 21:42, the file on `TVOS` and the property in the tree: `MKB_INIT: System Keybag loaded`, every boot task passes, `Early boot complete` (`logs/uart_20261207-214048.log`). Which of the file and the property the board needs is not separated: a boot without the property would say |
| Q95 | Why does the kernel abort on a NULL parent in `IODTResolveAddressCell`, once in five boots? | `Kernel data abort` at `IODTGetCellCounts+0x28`, called from `IODTResolveAddressCell+0x158` (`IODTPlatformExpert::getNubResources`), before the line of the framebuffer service: one boot of five under QEMU on 2026-12-07 (`logs/qemu_20261207-s4q-a3-disk-shims.log`, line 112), none in thirteen before | Read the loop (`copyParentEntry` unchecked), name the node, fix the cause and the dereference in one patch; ten boots under QEMU with the fix |

Road B keeps its reserve questions above; two readings of 2026-12-06 sharpen them: by its code,
`AppleImage4` cannot finish its start without a node `/options` that carries the NVRAM variable
`40A0DDD2-77F8-4392-B4A3-1E7304206516:nonce-seeds`, which is where boot p7 stood; and the APFS of
the cache has a path of its own for `rd=mdX` ("boot from ramdisk"), so Road B may not need a block
driver under QEMU (`docs/facts.md`, the rows of the two readings).

## P2 — the frame of tvOS and the scaler (2026-12-08, G1c, under QEMU)

From the study `docs/archive/2026-12-08-setup-black-frame.md`. **Q77 ("Why is the frame black?")
is answered there, under QEMU:** CoreAnimation draws every frame with the processor, and QuartzCore
moves it to the page of the display through the scaler `AppleM2ScalerCSCDriver`, which our kernel
did not have; with a scaler of ours the boot screen of tvOS is on the framebuffer of QEMU
(`docs/facts.md`, "The frame of tvOS under QEMU"). The numbers below follow Q95; another session
may number at the same time.

| ID | Question | Why it matters | How to answer |
|---|---|---|---|
| Q96 | Does `Setup` draw its first screen on the board once its frames reach HDMI? | On the board `Setup` idles in its run loop (2026-12-08, 01:38), where under QEMU its main thread waits on `lockdownd`; the black of the board has the cause measured under QEMU, the kernel being the same. If it draws, G1c is passed on the board | A boot of the board (the bench of G2b, the author decides) with the kernel through 0068 and the scaler, the card with its owners, `dtvfb_hold` off: the lines `dtv scaler: backboardd opened the scaler` and `transform …`, the swaps on surfaces 3 and 5, and the capture of HDMI |
| Q97 | Why does `Setup` wait in `lockdown_enable_wireless_pairing` under QEMU and not on the board? | It decides whether QEMU can show the screen of the first setup at all. The wait itself is on `lockdownd` and FairPlay, outside this work (Q40); what differs before the call is not | The samples of `Setup` on the board read again with the offsets of QEMU; the path of `Setup` (`+0x4c40c`, from `TVServices`) to the call, read without touching `lockdownd` |
| Q98 | What makes the IOMFB display of tvOS render into a surface of its own and move it, where iOS 16.7 renders into the page? | The scaler copies 8 MiB a frame by the processor; on the board that is time taken from everything else. `framebuffer_needs_intermediate()` answers false for equal sizes, so the reason is elsewhere (a property of the display our service gives or lacks, the detached layers, the HDR path) | `IOMFBDisplay::finish_update` and the creation of its surfaces (`allocate_surface`, the 10 and 11 keys of the surfaces, logged as a dictionary by the IOSurface of the kernel) |
| Q99 | Are the rectangles of a transform read right? | The scaler of ours takes the source rectangle in 16.16 at 0x28 and the destination at 0x58 of the request; QuartzCore sent zeros (whole surfaces) in every transform of boot `sf-c`, so a non-zero rectangle has not been seen | A boot where the display scales (another size of the framebuffer) or a detached layer; the first eight transforms are logged |
| Q100 | What keeps the boot logo on the board once `Setup` is up: the main thread of `PineBoard` held under `MediaExperience`, or its wait on `lockdownd`? | **Q96 answered in part on 2026-12-08 at 08:26:** with the scaler, the boot screen of tvOS is on the HDMI of the Pi 5, then the logo alone from the launch of `Setup` to the end; `Setup` idles in its run loop, the main thread of `PineBoard` waits on a lock of `MediaExperience` (from `SiriActivation`) while `mediaserverd` dies 87 times (Q61), and a queue of `PineBoard` waits on `lockdownd` (`docs/facts.md`, "The scaler of ours on the board"). The first does not touch FairPlay | A boot of the board, the same kernel, with `mediaserverd` up: the road ios-sweet proposed and marked untested, `/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin` moved out of that directory on the card (a change of the root: the author decides, the card in the reader). Then the samples of `PineBoard`: whether its main thread goes on, and whether the logo goes. **Answered 2026-12-08 at 08:54: the lock is the media server's, and the logo stays for `lockdownd`.** With the plug-in moved (`docs/facts.md`, "With `VirtualAudio.plugin` out of the HAL directory"), `mediaserverd` stays up, the main thread of `PineBoard` runs, and `Setup` then waits on `lockdownd` (and FairPlay) as under QEMU, killed by FrontBoard every 20 s: outside this work (Q40) |

## P2 — the clock of the board (2026-12-10)

From a reading of ProjectMalum's tree (2026-12-10). The kernel publishes no
`IORTC` (patch 0018 skips the wait for one), so the userland of tvOS and of macOS boots without a
date.

| ID | Question | Why it matters | How to answer |
|---|---|---|---|
| Q101 | Does the firmware's RTC answer our loader and our kernel, and what does the bench's RTC hold? | Certificates, `launchd`'s calendar jobs and the logs want a date; under Linux the bench's RTC read 55 s at boot +1.46 s, so it counts from the PiKVM's power-on (`docs/facts.md`, "The RTC of the bench"). A driver of ours is worth writing only if the firmware answers without Linux, and it gives a date only with a battery or a date set at each boot | From the loader's mailbox stub, as for Q56: `GET_RTC_REG` `TIME` twice, 5 s apart (it must advance by 5), and `BBAT_VOLTS`; then `SET_RTC_REG` `TIME` to the bench Mac's date, a warm reboot, and a read; then a cycle by `hil-power` and a read. A refused tag (status `0x80000001`, as `GET_BOARD_MODEL` in Q56) closes the question for this boot path |

Since patch 0118 (2026-12-13) the kernel starts the calendar at `/chosen/dtv-boot-utc` when the payload
carries it (`--host-time`), so neither macOS nor tvOS boots in 1970; Q101, a real clock on the board, stays
open.

Since `d4de5b4` and `1a4c116` (2026-12-15) the payload carries `/chosen/boot-uuid` when it is asked
(`tools.payload pack --boot-uuid UUID|new`, `tools.qemuboot --boot-uuid [UUID|new]`), which XNU serves as
`sysctl kern.bootuuid`: `AppSSODaemon` of 27.2.1 aborts without it (Q152). The option goes to
`tools.qemuboot`, which packs the payload of every boot; asked from the card alone it reaches nothing booted.

Since 2026-12-17 the payload carries `/defaults/kern.maxvnodes` when it is asked (`tools.payload pack
--max-vnodes N`, `tools.qemuboot ... --max-vnodes N`): `unix_startup.c` reads `PE_get_default("kern.maxvnodes")`
first when it sizes the vnode pool, so the argument raises the cap of the `xsmall` board configuration
(`CONFIG_VNODES=1024`, inherited from tvOS) — a macOS with 8 GiB aims at 132 096 ((memory / 64 KiB) + 1024) —
and vnode jetsam stops killing daemons (`m27-mu-30`: 388 `OS_REASON_JETSAM` code 3 `JETSAM_REASON_VNODE`;
`m27-mu-31` with `--max-vnodes 132096`: 0; Q168's chain). Like the options above, it goes to
`tools.qemuboot`, which packs the payload of every boot.

## Answered questions

Move answered items here with a one-line answer and a link to the fact row. Do not delete the
history; it is how the next agent knows what was already tried.

- **Q89 — where are the modes of `/private/var/tmp` lost?** In two copies: the full root was made
  without its modes, and `ditto` by a plain user drops the special bits. The builder of the display now
  ends with a pass that takes each mode from the system volume of the IPSW, and the card received the
  same pass on 2026-12-07. `docs/facts.md`, "Where the modes are lost".
- **Q66 — does the firmware take a `ramfsfile` of 2.5 GiB?** It cannot: its ramdisk has 653 MiB of
  room under its device tree at `0x2efec200`, refused anywhere higher. Closed without a boot on
  2026-12-07: the root of the interface comes by the card. `docs/facts.md`, "The ramdisk of the
  firmware cannot hold the root of the interface".
- **Q59 — how does a root of tvOS reach the Pi 5 for G1b?** In the file the firmware reads from
  the card: `payload.bin` is the kernel, then a root of tvOS pruned to 616 MiB
  (`scripts/mktvosroot-g1b.sh`); the firmware reads the 651 MiB from the FAT partition in 29.5 s,
  with no driver of ours (`logs/uart_20261207-075924.log`). Over TFTP the same file is refused:
  the firmware ends a read 30 s after its request. The driver of the card (SDHCI, the row 0049 of
  the plan) stays needed for G1c, whose daemons link the whole cache (1.59 GiB), more than the
  ramdisk can carry. Closed on 2026-12-07. See `docs/facts.md`, "The root of tvOS from the card".
- **Q64 — can the cache of dyld be made to fit the lower bank?** Yes, at 607 MiB for the root:
  the kernel prelinked with Apple's `AppleFSCompressionTypeZlib` reads the files stored
  compressed by `ditto --hfsCompression`; nine text subcaches, `.25` and `.26` whole and
  compressed make 524 MiB; `.07`, `.11` and `.19` as stubs of their first 224 KiB and their
  signature. The seven others cannot be stubs: `xpcproxy` imports weakly the trampoline of the
  cryptexes, whose closure stands in eight subcaches. No daemon links `.01` and `.09` alone: the
  closure of `launchd` is in `.01` and `.23`. What the firmware takes from the card: 682,967,040
  bytes (Q66 asks for more). Closed on 2026-12-07. See `docs/facts.md`, "The root of tvOS from
  the card".
- **Q53 — what answers AppleImage4's demand for `BNCH`, the boot nonce hash?** A value of our
  own, decided by the author ([ADR 0012](decisions/0012-resume-behind-two-gates.md), point 4): 48
  bytes, the SHA-384 of one sentence of ours, written in the node
  `/chosen/manifest-properties`. Not in `/chosen`: the first boot with it there, on 2026-12-06
  at 21:19, panicked as before (`failed to read boot nonce hash: secure boot level = 0: 2`), and
  the code of the kext reads it in the handle of that node, a length of 48 in and out. The next
  boot, at 21:22, passed it and stopped on the next demand, the node `/product`
  (`docs/patches.md`, "Under QEMU (gate B1)"). Closed on 2026-12-06. See `docs/facts.md`, "Where
  AppleImage4 reads `BNCH`".
- **Q50 — is the bootloader's framebuffer always at the end of the first bank?** Yes in three
  boots: `0x3f400000` over the network at 32 bpp, `0x3f800000` from the card and over the
  network at 16 bpp; the firmware ends the first bank where its framebuffer starts and keeps 4 MiB
  above it. The loader does not need the rule: it reads the framebuffer in the log of the
  bootloader (`/chosen/log`), and followed it to 16 bpp at 14:10. Closed on 2026-12-06. See
  `docs/facts.md`, "The framebuffer the bootloader sets" and "The log of the bootloader".
- **Q37 — how is the upper bank of the Pi 5 given to the kernel?** As one window: the
  payload carries `/chosen/reserved-ranges` (empty, as a mark) and the loader widens the
  window to the top of the highest `/memory` bank, then fills the property with the ranges
  of the tree inside it (here the 12 MiB hole between the banks, which XNU could never
  cross: its pages are numbered by index). Patch 0039 keeps those pages out of the free
  lists. Closed on 2026-12-06 at 12:50: `mem 0xfd000000`, `ram end 0x100000000`, 255,606
  free pages on the board (60,779 before), `reserved ranges: 1, 768 pages withheld`, the
  shell answering. See `docs/facts.md`, "Memory the kernel is given" and "The hole
  between the banks is withheld", `docs/patches.md` (0039) and `HIL_JOURNAL.md`, entry of
  12:50.
- **Q39 — the reservation printed above the range handed to XNU:** no contradiction. The
  reservation of 55 bytes lies above the first bank, in the hole below `0x40000000`
  (`0x3fd23240` over the network, `0x3fd233a0` from the card), and the range never covered it.
  The reader of `/reserved-memory` did take its cells from defaults and not from the parent
  nodes: a real defect on other trees, fixed (cells are inherited; `tests/test_loader_fdt.py`,
  83 tests). Closed on 2026-12-06 at 10:58: the loader prints `cells root 2/2 memory 2/2
  reserved 2/2` on the board. See `docs/facts.md`, "The firmware's 55-byte reservation", and
  `HIL_JOURNAL.md`, entry of 10:58.
- **Q36 — exit of process 1 on the Pi 5:** a SIGBUS. The kernel leaves `sp` at `argc`, eight
  bytes off a multiple of 16, and it checks the alignment of the stack pointer; the first
  SP-relative access of `dtv-init` faulted, which is where its line was cut. Closed on
  2026-12-06 at 09:41 by the entry point of `tools/init` (`dtv_start.S`, shared by `init.c`
  since); the shell `dtv# ` on the board at 09:43. See `docs/facts.md`, "Stack alignment
  check" and "Initial stack of a process", and `HIL_JOURNAL.md`, entry of 09:20.
- **Q38 — can the bench type into the Pi 5's console?** Yes: the wire from the adapter's TX to
  the RX pin was already in place, and `hil-uart --send TEXT --at SEC` types through the
  capture (which holds the port). Closed on 2026-12-06 at 10:07: `dtv-fork` and `dtv-echo`
  typed at the prompt ran on the board, the DUT's line 200 ms after the write. See
  `docs/facts.md`, "Serial input of the bench", and `HIL_JOURNAL.md`, entry of 09:45.
- **Q5 — `GICD_PIDR2`, `GICD_TYPER`, `GICC_IIDR` on the Pi 5:** `0x2b`, `0xfc69`, `0x0202143b`,
  read on the board on 2026-12-06 at 10:16 by the probe payload (`GICD_IIDR` `0x0200143b`): 320
  interrupts, 4 CPU interfaces, the Security Extensions, the distributor and the CPU interface
  both disabled as the firmware leaves them. See `docs/facts.md`, "GIC-400 as the firmware leaves
  it", and `HIL_JOURNAL.md`, entry of 10:15.

- **Q3 — Pi 5 RAM/revision:** first recorded as 8 GB, board revision `d04171` (rev 1.1, Sony UK):
  another unit than the bench. The bench unit measured on 2026-12-05 is `c04171`, rev 1.1,
  **4 GB**, Sony UK (`total-size: 32Gbit`). See `docs/facts.md` ("The bench unit") and
  `docs/hardware/test-rig.md`.
- **Q6 — microSD controller:** `sdio1`; the Pi 5 board DTS says "SDIO1 is used to drive the SD
  card" and "SDIO2 drives the WLAN interface". See `docs/facts.md`.
- **Boot contract of `deviceTreeP` (was an open point of
  `docs/research/2026-12-05-xnu-8796-boot-contract.md`):** the pointer is a kernel virtual
  address, `virtBase + (ADT - physBase)`. With a physical address the kernel is silent; with the
  kernel address it boots to its banner (QEMU, 2026-12-05). See `docs/facts.md`,
  "`boot_args.deviceTreeP`".

- **Q16 (part), SD quirk names:** `cfg`, `busisol` and `lcpll` are `reg-names` of the `sdio1` node on
  `rpi-6.6.y`; only `cfg` (`0x10_00fff400`) remains on the branch that built the firmware DTB, and the
  driver of the slot is `sdhci-brcmstb.c`. See `docs/facts.md`, "microSD `cfg` writes".
- **Q23 (part), RP1 topology:** RP1 is `1de4:0001` behind `pcie2`, addressed at `0x1f_00000000` plus
  offset, with 61 MSI-X interrupts through `mip0` on GIC SPIs 128 to 191. See `docs/facts.md`, "RP1".
- **Q67 — the interrupt of the controller `sdio1`:** the tree of the firmware is right: SPI 273,
  INTID 305. On the board, 2026-12-07 at 14:15 (`logs/uart_20261207-141537.log`), the handler of
  the driver found the status of the controller at each of its 262,123 interrupts and 0 times
  anything else. See `docs/facts.md`, "The card read by its driver on the board".
- **Q69 — the rate of the reads of the driver:** 4.01 MiB/s as the driver is (one block by
  CMD17, through the Buffer Data Port register, four bits at 25 MHz): 64 MiB in 15.955 s, 121.7 us
  a block. The same capture. M4 is not started (Q85).

- **Q102 — does the Pi 5's A76 have SHA-512 (and SHA-3)?** Answered (2026-12-22, `m27-hw-140`): no, macOS reports 0 for both; `libcorecrypto` does without, and patches 0133 and 0224 serve the programs that do not ask. The question as it was: the QEMU `cortex-a76` model reports
  `ID_AA64ISAR0.SHA2 = 1` (SHA-256 only) and `SHA3 = 0`, and its `sha512h` and `eor3` take a
  synchronous exception (`tools/bench/instruction-probe/`). A SHA-384/512 digest through the asm of
  `libcorecrypto` — 144 words of the `0xCE` class in each of its two images — would therefore be a
  SIGILL there. The board is the only place to answer it: read `ID_AA64ISAR0_EL1` on the Pi 5 (one
  line in the loader's banner, or `mrs` in a probe payload) and compare the fields. Test: `make
  testpayload BOARD=pi5 VARIANT=probe` with the register added, one boot, the banner.
- **Q103 — which range does `fipspost_post_integrity` hash?** Nothing measures it yet: the M2
  experiment that was said to rule the three corecrypto images out restored them in the cache
  directory while the booted images still carried the rewritten cache, so it observed nothing
  (retracted 2026-12-10). Test, no boot needed: `otool -tv /usr/libexec/cc_fips_test` and `nm` of the
  cache's `libcorecrypto` for `cc_fips_IntegrityCheck` / the `FIPS_POST` table, then read which
  addresses are fed to the digest; one session, and it decides whether the FIPS wall is the rewrite
  at all.
- **Q105 — what does the Pi 5's A76 execute, and what does it trap on?** Everything this repository
  knows about the board's instruction set comes from its feature registers, and the QEMU model of the
  same core has now been measured (`docs/facts.md`, "What QEMU 11.1's `cortex-a76` model executes"):
  the two can differ, and a class the board executes without help is a class the fallback need not
  carry. Test: `tools/bench/instruction-probe/probe.S` on the board, as a payload of its own
  (`make testpayload BOARD=pi5` with the probe's two UART writes replaced by the loader's console, one
  boot), then compare the line with `out-cortex-a76.txt`. Confidence in the board's answer today: C.
- **Q104 — why does `/dev/rmd0` read zeros while `md0` serves the mount?** `fsck_hfs -n /dev/rmd0`
  prints `volumeType is 0` and exits 8; the same device read through `mdevstrategy()` mounts and
  serves every file. Test: a program of `tools/init` that reads block 0 and the volume header through
  the character node and prints them, run under QEMU (a few minutes) and on the board.

- **Q106 — why does no character reach the guest's console any more? Closed 2026-12-10: the console
  input was never switched on — `serial=` is a mask, and `serial=1` has bit 1 clear.** The argument
  is read once, in `osfmk/arm/arm_init.c:534`, and its bits are `SERIALMODE_OUTPUT` 0x01 and
  `SERIALMODE_INPUT` 0x02 (`osfmk/console/serial_protos.h`): bit 0 puts `printf` on the port, bit 1
  starts `serial_keyboard_init()`, which returns at its first line without it
  (`osfmk/console/serial_general.c:57`) and so never polls the PL011. Every payload of M2r carries
  `serial=1`, which is the default of `tools.payload pack`; the outputs were right all along and the
  input was off. Two boots on this bench, same root (`root-mac-m3.img`, the six pristine corecrypto
  digests), same payload, same line but for that bit: with `serial=1` two commands typed at 150 s and
  180 s leave no echo and no output (`~/dev/scratch/m3/work/m3-q106-serial1.log`); with `serial=3` the
  same commands are echoed and answered (`…/m3-q106-serial3b.log`: `S3-TYPED-AT-75`, `S3_42_OK`). The
  addressed nine boots of M2r are the same experiment, unread: `rev-s3m1.log`, `rev-pan2.log` and
  `rev-s3m2rb.log` type with `serial=3`, `rev-inputC.log` and `rev-poll.log` do not with `serial=1`.
  The default line of the bench is now `serial=3` (`tools/adt/adt.py`, `tools/payload/payload.py`),
  and no experiment needs to be written as a program installed in the image any more.
- **Q107 — `EndpointSecurityDriver`: which of the three roads? Decided 2026-12-10: road (1), the
  author's word, and road (2) is forbidden for the rest of the macOS route.** `endpointsecurityd`
  fails its boot task because our kernel has no `EndpointSecurityDriver`, and `launchd` panics on a
  required boot task. (1) Prelink Apple's `EndpointSecurity` kext as `com.apple.filesystems.hfs.kext`
  is prelinked: more of Apple's kernel in ours, no stand-in, untested for an `IOService` with a user
  client. (2) A stand-in service that answers and enforces nothing: a third security-subsystem
  stand-in, which is where the mission's stop-wire sits — **forbidden here**. (3) Stop the macOS
  route at fifteen boot tasks and go to W3. The test of (1) is one prelink and one boot; what it
  gave is in `docs/research/2026-12-11-m3-macos-card.md`.
  **Measured 2026-12-11, 06:20: the road is gated, not closed.** The kext's closure is 11 kexts and
  its pointer graph terminates (8,267 sites internal, 9,821 into `com.apple.kernel`, none elsewhere);
  the 9,821 name **1,087** kernel symbols, of which our kernel exports **919**. The 168 it does not
  are 151 libkern/IOKit **vtable-padding slots** (`_RESERVED*`) and 17 **macOS-platform** entry
  points (`_csfg_get_supplement_*`, `_csproc_*`, `_csr_check`, `_bufattr_delayidlesleep`,
  `_cs_vm_supports_4k_translations`, `_kalloc`, `_kfree`), fifteen of which are in
  `config/Private.arm64.MacOSX.exports` and in no embedded export list. The fileset geometry is a
  second, avoidable matter (our image is not a fileset, so the old `__PLK_*` path applies).
  **Corrected 2026-12-11 (review of M3): the cause of the 151 slots, the cost of the road, and the
  wall of the build were wrong.** What stood here said the slots were dropped by LTO and could be
  kept alive with a keep-list, that road (a) needed `PLATFORM=MacOSX`, and that this build could not
  start on the bench for want of `availability.pl`. Each is corrected below.
  - **The slots are an ABI, not a symbol list.** `APPLE_KEXT_VTABLE_PADDING` is 0 whenever
    `XNU_TARGET_OS_OSX` is not set (`libkern/libkern/c++/OSMetaClass.h:165-169`): our kernel's
    classes are declared without padding, and so is every class of Apple's tvOS kernelcache, which
    is why neither carries a `_RESERVED*` name. `OSMetaClassBase` itself has eight padding slots on
    macOS arm64 (`OSMetaClass.h:935-947`), so every virtual method of every `OSObject` subclass sits
    at another vtable index in a macOS kext than in our kernel. A keep-list cannot repair that, and a
    count of symbols cannot see it: the kext's virtual calls into kernel objects are offsets compiled
    into its code, not fixups. Road (a) as first written would have loaded the kext and then called
    the wrong methods.
  - **Padding moves the containers too.** `APPLE_KEXT_ALIGN_CONTAINERS` is 1 on macOS arm64 and
    `(0 == APPLE_KEXT_VTABLE_PADDING)` elsewhere (`OSMetaClass.h:184-189`): padding forced on in an
    embedded build would drop it to 0 and change the layout of `OSString`, `OSNumber`, `OSSet` and
    `OSData`. The two must be set together. Apple ships exactly that pair on arm64 in every
    Apple-silicon Mac, so a kernel of ours built with both is a configuration the sources support,
    without `PLATFORM=MacOSX`.
  - **The seventeen entry points are an export patch and two shims.** Fifteen are already compiled
    into our objects without a platform gate (`bsd/kern/kern_cs.c`, `bsd/kern/kern_csr.c`,
    `bsd/vfs/vfs_bio.c`) and are dropped only because no embedded export list names them. `_kalloc`
    and `_kfree` are aliases of `kalloc_external` and `kfree_external`
    (`config/Unsupported.arm64.MacOSX.exports:42-43`), which `osfmk/kern/kalloc.c:2503-2512` compiles
    only under `XNU_PLATFORM_MacOSX`.
  - **The HFS+ of the macOS route has to change with it.** The macOS card prelinks the HFS+ of the
    tvOS 16.6 kernelcache (`m3-hfs5`, `docs/research/2026-12-10-m1-shared-cache-and-launchd.md`),
    an embedded-ABI kext that a padded kernel can no longer host. The macOS collection
    (`kc-mac14g.bin`) carries `com.apple.filesystems.hfs.kext`, its encodings and
    `AppleFSCompressionTypeZlib` beside `EndpointSecurity`: the macOS route takes them from there,
    and the tvOS route keeps the embedded build.
  - **The build wall was not one.** `availability.pl` is in the bench's own overlay SDK,
    `third_party/xnu-deps/sdk/iPhoneOS.xnu.sdk/usr/local/libexec/availability.pl` (from
    `AvailabilityVersions`, `docs/facts.md`), and that overlay is the macOS SDK plus `usr/local`
    (`third_party/xnu-deps/NOTES.md`); the build of 2026-12-11 pointed `SDKROOT` at the bare Command
    Line Tools SDK. No network was needed. `PLATFORM=MacOSX` itself was tried on 2026-12-05 and stops
    on real drift — the board's `MASTER` configuration is embedded (`docs/facts.md`) — which is why
    the corrected road does not use it.
  **Q107 now reads:** (a′) a kernel of ours with vtable padding and aligned containers, the seventeen
  exports, macOS's own HFS+ and decompressor prelinked into `__PLK_*` by a prelinker of ours (the
  address→name inversion of the closure is done), then the `EndpointSecurity` closure the same way;
  (b) stop the macOS route at twenty boot tasks; (c) a local neutralisation of the `EndpointSecurity`
  boot task, which switches a security subsystem off and is **not** covered by the decision of
  2026-12-10 — the author's to allow, as a one-boot diagnostic of how far the next walls are, or as a
  road. Mission M4 takes (a′); (c) waits on the author's written word.
  **Decided 2026-12-11: (c) is allowed as a local workaround, and (a′) stays the durable road**
  ([ADR 0015](decisions/0015-endpointsecurity-boot-task-neutralised-locally.md)). Only the boot
  task is neutralised — no stand-in, no AMFI or Sandbox loaded or made permissive — by a
  reversible step of the image's recipe, said in every log that runs it; it is removed once the
  rest of the boot to a desktop is understood and the closure can take its place.
  **M4, 2026-12-11: step (a′) is half done, and the half that was measured says the ABI was the
  right diagnosis.** [VERIFIED: patches 0095 and 0096, `docs/research/2026-12-11-m4-macos-kext-abi.md`]
  The kernel now has a build variant at the macOS kext vtable ABI (`DTV_KEXT_ABI_MACOSX=1`:
  padding 1, containers aligned 1, `XNU_TARGET_OS_OSX` untouched), and the variant's export list
  carries the 394 `_RESERVED*` names of Apple's own arm64 macOS lists plus all seventeen entry
  points: `nm` of the padded kernel shows 427 `_RESERVED*` globals and the seventeen names, the
  embedded build keeps its 5,815 exported names (diff empty), and the padded kernel boots under
  QEMU to process 1 and to a shell. What remains of (a′) is the prelinker of ours and the macOS
  HFS+ through it: its specification is written down, and the gate is the card of macOS under
  QEMU with that HFS+ mounted (`tools/prelink/`, palier 4 of the mission).
  **M5, 2026-12-11 (QEMU only): step (a′) is done for HFS+, and stops for the security kexts at a kernel
  self-test.** [VERIFIED: `docs/research/2026-12-11-m5-macos-beyond-endpointsecurity.md`] macOS's own
  HFS+ mounts the root on the padded kernel (patches 0098 and following, `tools/prelink` with shared
  `__LINKEDIT`, PAC rewrite and 5,156 retargeted direct branches). With (c) applied (one boolean,
  `RequireSuccess`), the boot runs 57 services and holds ten minutes. The closure of `EndpointSecurity`
  (14 modules with HFS+) panics at `FIPS Kernel POST Failed (-2074)` in corecrypto's own kext, which every
  security kext depends on; **AMFI and Sandbox never run, so the cdhash/trust-cache/entitlement question
  is not asked yet.** See Q109 and Q110.
- **Q108 — why does the tvOS card's first boot task now end the boot? Closed 2026-12-11: it is not
  the first boot task, and it is not the command line's `launchd` flags either.** [VERIFIED:
  `logs/uart_20261211-052110.log`, `logs/uart_20261208-223921.log`] After `fsck` prints `not booting
  main or diagnostic OS. Skipping fsck on OS container` the boot goes on through `mount-phase-1`,
  `data-protection`, `finish-obliteration`, `detect-installed-roots`, `commit-boot-mode`,
  `restore-datapartition`, `mount-phase-2`, `init-with-data-volume`, `MSUEarlyBootTask` and reaches
  `keybag`, where `MKB_INIT` rejects `/private/var/keybags/systembag.kb` (`missing wipeID`,
  `Failed to validate keybag file: -1, 0`, `Can't open …systembag.kb.writing`) and asks a reboot into
  recovery: `REBOOTING INTO RECOVERY MODE`, `MACH Reboot`, and the port's `Halt/Restart Timed Out`.
  The mount's flags on that boot are `NO CPROTECT:0x480d001` — `MNT_RDONLY` set — and the boot of
  2026-12-08, which ran 160 services, has `0x480d000`; the arguments that mount the root read-write
  are `dtv_cow=1 dtv_root_rw=1`, and they are the ones the line of 2026-12-11 dropped. Measured
  under QEMU: with the pair the root is `mounted read-write` and the `fsck` boot task is **absent**
  from the list; without it the root is read-only and `fsck` runs (`m4-q108-a`, `-a4`, `-ro`, `-rw`,
  `~/dev/scratch/m4/work/`). `launchd_unsecure_cache=1` is not the decider. The line for the next
  tvOS card is in `docs/facts.md`; what the fix leaves is Q94's wall (the keybag is a state of
  security the author decides on). Confidence: A for the mount and for the two board boots.
- **Q109 — `launchd` refuses the event streams of every service of the macOS root: what makes a service
  "system"? Open, and it asks the author (2026-12-11, M5).** [VERIFIED: `m5-mu-v13.log`] `Non-system
  service tried to claim event stream com.apple.notifyd.matching` (16 services, 21 lines); `notifyd` dies
  180 times in ten minutes on `BUG IN LIBNOTIFY: Event publisher error`, and every process that reaches
  `libsystem_notify` blocks in `mach_msg` (`WindowServer` through `getpwuid`; `dtvsample`,
  `m5-mu-v14b.log`). The tvOS boot of 2026-12-08 has no such line. The probe `dtv-rootless-check`
  (`rootless_check_trusted`, `rootless_check_trusted_fd`) answers `1`, `errno 78` (`ENOSYS`) on every
  path, with or without the `restricted` flag. [SPECULATION: the answer is the `Sandbox` MAC policy's;
  `launchd`'s own test of "system" combines it with other things not yet read] Test that would decide:
  boot with the `Sandbox` kext present (blocked by Q110) and see whether the line disappears.
  **Decision for the author:** (i) none of the shortcuts (an answer of ours to `rootless_check_trusted`,
  a SIP configuration that makes the files trusted, an ioctl that makes the volume the "system volume") is
  taken: each turns a security subsystem down or stands in for it; (ii) say which of them, if any, may be
  taken as a local, reversible, written workaround like ADR 0015 — a *faithful* one is conceivable (a kernel
  that answers `rootless_check_trusted` true only for a file with `SF_RESTRICTED`, which the recipe would
  then have to set on Apple's files: the flag cannot be written from this Mac without `sudo`, it can be set
  in the guest by `chflags`), but it is still a stand-in for the policy; or (iii) wait for road (a′).
- **Q110 — the kernel FIPS self-test of corecrypto's kext, in a prelinked kernel. Open (2026-12-11, M5); since ADR 0019
  (2026-12-12) the self-test may be skipped under the permissive profile, a row of `docs/security-debt.md`, the cause
  still to find before it is raised.**
  [VERIFIED: `m5-es-closure3.log`, `m5-cc-only.log`] `panic: "FIPS Kernel POST Failed (-2074)!"
  @corecrypto_kext.c:343` with `com.apple.kec.corecrypto` alone beside the HFS+ kexts. [SPECULATION, strong:
  -2074 is -74 less 2000, and -74 is the code of the userland's failed integrity test; the kext's bytes are
  not Apple's after the PAC rewrite and the 1,274 relocated branches] The kext prints none of its `FIPSPOST_KEXT` lines first. Test: read which POST returns
  -2074 (an instrumented boot, or the kext's disassembly at the call). **Decision for the author:** the
  only ways past are a bypass of a self-test or a recomputed sealed value, both outside ADR 0015.
- **Q111 — what does `WindowServer` need once `notifyd` runs? Open (2026-12-11, M5).** Read in the cache,
  not yet observed: `IOMobileFramebuffer` with `IODeviceTree:/arm-io` children `display-subsystem`,
  `ext-display-subsystem`, `display-presentation`; `IOAccelerator` (not `IOAcceleratorES`) and a Metal
  plugin bundle on the macOS side; `IOHIDSystem`. Test: after Q109, run `com.apple.WindowServer` with
  `dtvsample` and `--fb`, and compare what it opens with the list.
  **2026-12-12:** after Q109 (ADR 0017), `com.apple.WindowServer` is started by Apple's own plist
  (`launchctl kickstart`) and stays `running` ten minutes, but it never reaches the display: it waits in
  `mbr_uid_to_uuid` for `opendirectoryd` (Q113). ADR 0018 chose Apple's families for the display; Q112 is what
  that choice costs. The device tree already has `/arm-io/disp0` with `device_type` `display-subsystem`
  (`tools/adt`).
- **Q112 — ADR 0018's families bring Apple's AMFI, and with it the FIPS wall. Partly answered (2026-12-12): (i), "IOSurface
  seul d'abord"; the two other families still ask the author (2026-12-11). Since ADR 0019 (2026-12-12) options (ii) and
  (iii) are allowed under the permissive profile: no longer a decision for the author.** [VERIFIED: `kc-vma2.bin`'s `__PRELINK_INFO`; `tools.prelink` on the variant kernel 0102]
  `com.apple.iokit.IOGPUFamily` and `com.apple.iokit.IOMobileGraphicsFamily` both list
  `com.apple.driver.AppleMobileFileIntegrity` among their `OSBundleLibraries`; the closure of the three
  families is 27 kexts with `AppleMobileFileIntegrity`, `com.apple.kec.corecrypto`, `CoreTrust` and
  `AppleImage4` in it (0 names unresolved). `com.apple.iokit.IOSurface` alone is one kext and needs nothing
  else. Q110 measured the kernel FIPS self-test of that corecrypto panicking (`-2074`), and a loaded AMFI
  enforces code signing on a userland that is rewritten and signed ad hoc (M3, M4). ADR 0018, point 5, says
  the work stops there. **Decision for the author:** (i) prelink `IOSurface` alone now (allowed by ADR 0018,
  no stop condition), and for the two others either (ii) let the kernel answer the AMFI library interface those
  two families call (a stand-in for AMFI's kext interface, not allowed so far), (iii) take road (a′) as a
  whole (Q110 first), or (iv) go back to option A for the display and the accelerator. **Answer to (i), applied:**
  `IOSurface` prelinked alone (0 unresolved); in the guest Apple's `IOSurfaceRoot` is `registered, matched, active`,
  no client yet since `WindowServer` waits on Q113 (`m5-v18a`, ADR 0018's amendment). (ii) to (iv) remain open.
- **Q113 — why does `opendirectoryd`'s `SystemCache` module hold every libinfo and membership request for a user
  other than root? Cause found (2026-12-12); a decision for the author: the machine identifier on the macOS route.**
  **Cause** [VERIFIED: `m5-v18c`, `m5-v18d`, `m5-v18e`]: one of `opendirectoryd`'s threads waits in `gethostuuid`, the
  others queue behind it in `dispatch_sync`; the kernel answers `gethostuuid` only once `IOPlatformUUID` is published,
  and derives it only from `/chosen/unique-chip-id` and `chip-id`, which our ADT carries only when asked (the tvOS
  route's decision of 2026-12-07, `tools/adt/adt.py`, `MACHINE_UNIQUE_CHIP_ID`). With the identifier of ours
  (`tools.qemuboot --machine-identifier`, measured only, nothing made default): no request waits and `WindowServer`
  goes on, to a new exit (below). **Decided by ADR 0019 (2026-12-12):** the machine identifier of ours may be carried on
  the macOS route under the permissive profile (a row of `docs/security-debt.md`); `scripts/mkcard-macos.sh` does not
  carry it yet. **That wall is now read (2026-12-12, the mission of `docs/research/2026-12-12-macos-boot-mission.md`):
  Q114, Q115 and Q116 below.** It was `WindowServer` exiting with status 1 every ten seconds from `main`
  (frames binary `+0x3680` ← `+0x33b0`, `dtvexit=WindowServer`, `m5-v18f`), the same site as the exits of
  `m5-v16e`: the set-up of `_SLXServer` failing, one wall at a time.
  History of the search: [VERIFIED: `m5-v16w`, `m5-v16y`, `m5-v16z`, typed on
  the guest's console shell] The directory itself answers: `dscl . -read /Users/_windowserver` gives `UniqueID: 88`,
  `dscl . -search /Users UniqueID 88` and `/Search` answer, `odutil show all` lists the five modules (`PlistFile`,
  `SystemCache`, `legacy`, `search`, the external `dspluginhelperd`) and the local users. But `dscacheutil -q user -a
  name _windowserver` never answers (root's does), `dscacheutil -statistics` gives `Unable to get details from the
  cache node`, and `odutil` shows `getpwnam`, `getgrnam` and `mbr_identifier_translate` requests waiting 150 s and more
  with `Current Module: SystemCache`, `WindowServer`'s among them: that is what keeps `WindowServer` in
  `confstr` → `_dirhelper` → `mbr_uid_to_uuid`. The module's strings carry `maximum number of libinfo calls are
  already in flight`. **Refuted:** a race at boot (after `launchctl kickstart -k system/com.apple.opendirectoryd` on a
  settled system, the new requests wait the same way, `m5-v17b`) and a cache in a bad state (`dscacheutil -flushcache`
  changes nothing, `m5-v17c`). Next: `opendirectoryd`'s own `os_log`. `logd` runs and stores the guest's messages
  (`/var/db/diagnostics/Persist/0000000000000001.tracev3`), but `log show` from the console shell composes none of
  them (`<compose failure [shared UUID]>`, processes shown by UUID, `m5-v17d`, `m5-v17e`): `/var/db/uuidtext`, where
  `logd` keeps the format strings of each binary and of the shared cache (`dsc/`), is empty, and Apple's data template
  has none. Making it (or reading the format strings from the cache on the host) is the step before the cause. No
  decision needed.
- **Q114 — answered (2026-12-12, mission 3, `m5-v22b`): not the display; the kernel refused `WindowServer` its own role. Question as asked (supervisor: the same crash without any display service, `m5-v20a`, so not our display's answers) — why does `WindowServer` die inside `_SLXServer`'s display set-up with a small value used as an object
  pointer? Open (2026-12-12, QEMU, `m5-v19n`/`m5-v19p`).** With the port guard lifted (`ipc_control_port_options=0`,
  Q115) and the work-interval privilege granted (Q116), the process opens our display (59 times over a boot), drives
  `DtvFramebuffer`'s user client (509 `dtv fb:` lines) and then faults at `SkyLight+0x319a28` with `far 0x4b`,
  `x0 == 0x33`: the caller (`SkyLight+0x1ac934`) takes `[[[[0x1d8c4d490]+0x20]+0xf8]+0x198]` for an object and the
  callee reads `[x0+0x18]`. 21 of the 25 crash reports are this one fault; the others are `SIGBUS` at the same
  address plus four bytes. It does not move when the selectors our driver does not implement answer
  `kIOReturnUnsupported` instead of success with zeroed buffers, so the zeros of the user client are not the cause.
  **How to answer:** name the object graph — `0x1d8c4d490` is a global of SkyLight, its `+0x20`, `+0xf8` and `+0x198`
  fields are walked without a class name in the cache; the next step is the initialisation of that global (who
  writes it, and what fills `+0x198` on a Mac), from the callers of the global in SkyLight's text or from a debugged
  guest, and it may be that what fills it is the display user client's answer 79 (a 1 580-byte structure) or 74
  (64 bytes), which our driver does not implement (Q117). **State after mission 2 (2026-12-12, evening):** the
  families route (`docs/research/2026-12-12-macos-display-mission.md`) shows the crash is the same with the families
  loaded and with none (`m5-v21a`), and explains why no display can appear there yet: `IOGPUFamily` and
  `IOMobileGraphicsFamily` are loaded and **never started** because no personality of theirs matches a service this
  board publishes (`dtvkexts=1`, `m5-v21i`), so their classes are never registered; starting them by hand from
  `bsd_init` (`dtvkextspike=1`, `m5-v21l`) answered `kOSKextReturnInvalidArgument` and no metaclass for
  `IOMobileFramebufferLegacy` (Q118). The next step for Q114 is therefore Q118's. **Answer (2026-12-12, mission 3).** Read statically in SkyLight 13.5
  (`docs/research/2026-12-12-macos-display-supervisor.md`): `0x1d8c4d490` (unslid) is SkyLight's session table, a heap
  block; its `+0x20` is the current session. The session constructor makes its new session current, runs a block that
  constructs two Mach ports, and on failure frees the session **without clearing the current-session pointer**; the
  server set-up ignores the error and later walks the freed, reused memory (`+0xc0`: the display preferences, fault 1;
  `+0xf8 → +0x198`, fault 2). The second port asks `MPO_TG_BLOCK_TRACKING`, which `mach_port_construct()` grants only to
  a task whose role is `TASK_GRAPHICS_SERVER`; `WindowServer` sets that role on itself, and this kernel, built as an
  embedded kernel, refused a task its own role (`task_policy_set`, `KERN_INVALID_ARGUMENT`). Patch 0111 answers as macOS
  does in the macOS variant; `m5-v22b` never reaches the site again (`WindowServer` lives 30–40 s per launch and stops
  further on: a `libdispatch` over-release while an IOHID session closes, and an `abort()` in SkyLight's display and
  Metal set-up — the walls after Q114).
- **Q115 — is the virtual-memory guard that killed the boot's daemons a fault of ours? Open (2026-12-12).** The kills
  are `EXC_GUARD`, namespace 23, `kGUARD_EXC_IMMOVABLE`, target `0x203`, and they stop once the boot carries
  `ipc_control_port_options=0`: so the task arms them itself (macOS's default) and something in our kernel hands out
  ports the guard then finds immovable *and* the traffic that trips it. **How to answer:** instrument
  `ipc_control_port_options` and the code that sets `IKOT_...`/`MACH_PORT_...` options the guard reads
  (`ipc_control_port_options` of the task, `osfmk/ipc/mach_port.c`), find which port the target `0x203` is, and
  compare with a Mac's boot of the same daemon. The relaxation is a row of `docs/security-debt.md` and is raised when
  a boot with the default value reaches the same point.
- **Q116 — what else does a non-root daemon of macOS ask of the kernel that only an entitlement grants? Open, with the
  log line that answers it (2026-12-12).** `PRIV_WORK_INTERVAL` was the first (Q110's plan row 0064); the static AMFI
  now answers `mpo_priv_grant` from the entitlement of the calling process and prints `dtv: privilege <n> granted to
  <name> by <entitlement>` when it grants one, and `dtv: privilege <n> denied to <name> and no entitlement grants it`
  once for any other privilege it is denied. Both boots of `m5-v19p` grant 1008 and deny nothing else, so the list is
  empty today. **How to answer:** read that line in the next boot that stops, and add the pair to the table of
  `bsd/kern/amfi_static.c`.
- **Q117 — which selectors does macOS 13.5's display user client have? Open (2026-12-12).** `WindowServer` sends 83,
  79, 74, 57, 33, 29, 28, 22, 15, 12, 8, 7, 72, 17 and 0; our `DtvFramebuffer` implements 3, 4, 5, 6, 7, 8, 18, 28,
  52 and 72, so only the small ones the two sides share are answered (7 ID, 8 size, 28 dot pitch, 72 notifications).
  79 asks for a 1 580-byte structure out (and a 40-byte one later), 74 for 64 bytes, with one scalar in each.
  **How to answer:** read the caller in SkyLight 13.5 — its `IOConnectCallMethod` sites name the selector in a register
  and parse the structure the driver fills — or Apple's display kext in the collection (`AppleCLCD2`'s user client in
  `kc-mac14g.bin`), never a guess: the numbers of ios-sweet's ABI (our table) are not these.

- **Q118 — how does a display of ours become an `IOMobileFramebufferLegacy` when the family that carries the class never
  starts? Open (2026-12-12, mission 2, QEMU).** The class's vtable is read out of `kc-vma2.bin`: 447 slots, the
  Legacy class's own from 275, **nine pure virtuals at 317, 319, 349, 350, 401, 402, 430, 431, 437**, and its own
  `newUserClient` and swap queue (Q117). A kernel class cannot name it as superclass — the metaclass is a symbol only
  the kext registers — and the kext does not start (`m5-v21l`). **Cause of the load wall found (2026-12-12, `m5-v21o`):**
  forcing the load (`dtvkextforce=1`) loads and starts `IOGraphicsFamily` (`0x0`), then panics on
  `com.apple.driver.AppleM2ScalerCSCDriver` — `OSMetaClass` duplicate, "kext __kernel__ already has a class by that
  name" — because this kernel compiles the tvOS stand-ins of those names (patch 0074's `AppleM2ScalerCSCDriver`,
  patch 0071's `IOMobileFramebuffer`). **Before anything else:** the macOS variant must exclude the tvOS display
  drivers and the personalities of `KernelConfigTables.cpp` that name them. Two shapes remain: (i) make the family start — publish
  the `arm-io` nodes its personalities match (`display-subsystem`, `ext-display-subsystem`, `display-presentation`) and
  let IOKit's matching pass reach it, then start it by hand from `bsd_init` once it *is* loaded; (ii) give
  `tools.prelink` a way to place an external `MH_KEXT_BUNDLE` (layout, fixups against the kernel's exports and the
  closure's, `__kmod_info`, `__PRELINK_INFO` entry) and write the subclass as that kext, which is the shape ADR 0018,
  point 2 assumes. **How to answer:** a boot in which `dtvkexts=1` lists `com.apple.iokit.IOMobileGraphicsFamily` as
  (loaded and) started, or in which `dtvkextspike=1` prints a non-zero `IOMobileFramebufferLegacy` metaclass. **Half answered (2026-12-12, mission 3):**
  with the stand-ins out of the macOS variant (patch 0110), `dtvkextforce=1` loads and starts `IOMobileGraphicsFamily`,
  `IOGPUFamily` and every kext they depend on (`0x0`), and `IOMobileFramebufferLegacy`, `IOMobileFramebuffer` and `IOGPU`
  have non-zero metaclasses (`m5-v22a`). Shape (ii) is the one taken (ADR 0020): our subclass is an external kext that
  `tools.prelink` places, and its `OSBundleLibraries` load the families without any `arm-io` display node.

- **Q119 — what Metal device does macOS 13.5's `WindowServer` need on this board? Answered (2026-12-12, mission 3,
  `m5-v22s`): ours, `DtvMetal.bundle` over Mesa `softpipe`, under an `IOAccelerator` subclass of ours.** Past Q114, every respawn of `WindowServer` dies 60 s after it starts, in a `dispatch_once` initialiser of
  SkyLight (`SL+0x330ae4`) that calls `MTLCopyAllDevicesWithObserver`, waits 30 s for a device or a
  `MTLDeviceWasAdded` notification, then logs "No suitable Metal devices present after 30 seconds." and aborts: there
  is no software fallback on that path (static read). macOS 13.5's Metal matches services that conform to
  `IOAccelerator` and reads `MetalPluginName` / `MetalPluginClassName`; this kernel publishes only the tvOS route's
  `IOAcceleratorES` (a plain `IOService`), so no device is ever found. ADR 0018, point 2 plans the answer (an
  accelerator of ours under Apple's `IOGPU` or `IOAccelerator`, naming our Metal plug-in; ADR 0013's device).
  **How to answer:** read what macOS 13.5's Metal requires of the service and of the plug-in's class, publish an
  `IOAccelerator`-conforming service of ours with the plug-in's names, and boot until `WindowServer` passes the 30 s
  wait.
- **Q120 — why does `WindowServer` lose `CS_VALID` at spawn, and what does it cost? Answered (2026-12-13, mission 3,
  `m5-v22b`, `m5-v23w`, `m5-v24j`).** The first `WindowServer` of a boot dies about 32 s in on a `libdispatch` over-release trap: its own
  in-process `IOHIDEventSystem` refuses an Admin client for want of `com.apple.private.hid.client.admin` (which the
  binary carries) on a path that releases the event system once too often. The entitlement reads empty because
  `csops_audittoken(CS_OPS_DER_ENTITLEMENTS_BLOB)` answers `EINVAL` to a process with neither `CS_VALID` nor
  `CS_DEBUGGED` (`bsd/kern/kern_proc.c`), and the process lost `CS_VALID` on a page of the shared cache that
  `tools/pacstrip` rewrote: the cache's own page hashes are stale (`cs_invalid_page … remove VALID`). Respawns hit the
  same `EINVAL` but reach Q119's deadline first. **How to answer:** either recompute the page hashes of the rewritten
  cache's code signature so its pages validate again (no relaxation), or, if the kernel cannot accept a re-signed
  cache, a relaxation under ADR 0019 that keeps `CS_VALID` for shared-cache page failures, with its row in
  `docs/security-debt.md`. **Relaxed, not answered (2026-12-12, patch 0112, `m5-v22e`):** once our display existed every
  launch died there (`m5-v22d`); under `dtv_permissive=1` `csops` now answers the entitlement blobs of a process
  without `CS_VALID` (row in `docs/security-debt.md`), and `WindowServer` lives. **Answered (2026-12-13, mission 3):**
  `tools.pacstrip.codesign` (new, `tests/test_pacstrip_codesign.py`, 16 tests) recomputes, in place, the code-slot
  hashes of every CodeDirectory of each cache file after `tools.pacstrip.cache` and `tools.rootimage.corecrypto`:
  on macOS 13.5's cache, 65,471 of 97,002 slots of the main file and 42,470 of 111,685 of `.01` were stale (one
  SHA-256 CodeDirectory per file, 16 KiB pages). The kernel accepts the re-hashed cache (the AMFI stand-in signs off
  any root-file-system signature) and no process loses `CS_VALID` any more: 0 `cs_invalid_page` in `m5-v23w`
  (image `root-mac-v35.img`), against 162–273 per boot before; 0112 no longer fires (`m5-v24j`).
  `scripts/mkroot-macos.sh` runs it after corecrypto.

- **Q121 — what makes loginwindow show its panel after WindowServer's boot progress screen? Answered (2026-12-13, mission 3,
  `m5-v22s` to `m5-v24n`).** WindowServer draws the boot progress screen and stays alive; loginwindow runs, `SecurityAgent` no longer
  dies (`libobjc-trampolines.dylib` added), but no login panel reached the frame in that boot. **How to answer:** read the
  log of a longer boot for loginwindow's and SecurityAgent's next failures (the `dtvcrash` lines, launchd's lookups), and
  compare with DarwinKMS's file-only account (`docs/research/prior-art.yaml`, PA-140: a `dslocal` user, `/etc/passwd`,
  a home, SetupAssistant preferences). **Update (2026-12-13, mission 3, `m5-v22y` to `m5-v24j`):** what was in the way after
  the boot progress screen, in order, and what moved it:
  1. **Quarantine (patch 0115).** Every `__mac_syscall("Quarantine", …)` answered `ENOPOLICY`, so `iconservicesagent`
     exited 1 at every launch (call 84 first thing in `main`, `m5-v22y`), SecurityAgent's main thread waited on
     IconServices, authd on SecurityAgent, loginwindow on authd; and `xpcproxy` asserted on `responsibility_init`'s
     error (call 181), so `com.apple.ColorSyncXPCAgent` never ran and seven `WindowServer` display threads waited on
     ColorSync (`m5-v23o`, `m5-v23p`). Image `root-mac-v28.img` also gained `/System/Library/CoreServices/CoreTypes.bundle`
     (SecurityAgent aborted in `NSISIconImageRepGetCGImage`, assertion `result`, without it: `m5-v22z`).
  2. **Ownership.** The image is written by a plain user: every catalog record carries 501:20, and patch 0046 then
     reports every file of the root as root:wheel, also to processes that are not root; `chown` "works" but cannot be
     seen. `trustd` (uid 282) could not write `/private/var/protected/trustd` and exited 1 at every launch (`m5-v23i`;
     a probe daemon running as `_trustd` saw a directory it had just created as 0:0, `m5-v23m`).
     `tools.rootimage.owners` writes Apple's owners and modes into the image (root folder 0:0, everything else 0:0
     unless Apple's volume or its data template `System/Library/Templates/Data` gives another owner; 401,595 manifest
     entries, 109 not 0:0), which turns 0046's rewrite off. `trustd` stays up (`m5-v23n`, `root-mac-v34.img`).
  3. **SecurityAgent accepts authd's requests only when authd's code-signing status has `CS_VALID` and
     `CS_PLATFORM_BINARY` (`(status & 0xc000001) == 0x4000001`), or when `csr_check(CSR_ALLOW_APPLE_INTERNAL)` passes;**
     otherwise it runs a modal `NSAlert` "Unapproved caller. SecurityAgent may only be invoked by Apple software." on
     its main queue, and the next mechanism's `dispatch_sync` to the main queue deadlocks (static read of
     `-[AgentDispatch processRequestCreateOnMainThread:withXpcObject:]`; `m5-v23v`: authd `final status 0x22000000`
     after a rewritten cache page). Moved by the cache re-hash (Q120).
  4. **`ReportCrash` took 6 min 22 s of the single CPU symbolicating 186 crashes of three crash-looping daemons
     (Q123) and starved the login processes (`m5-v23y`).** Moved by launchd's disabled database,
     `configs/macos-root/private/var/db/com.apple.xpc.launchd/disabled.plist` with `com.apple.ReportCrash.Root`
     (the kernel's `dtvcrash` lines already record crashes) (`m5-v23z`, `root-mac-v36.img`).
  5. **loginwindow ran 18 authorization mechanisms through authd;** the third, `loginwindow:login`, runs in
     `SecurityAgentHelper-arm64` and aborted twice: AvatarKit without its resources
     (`-[NSURL initFileURLWithPath:]: nil string parameter`, `m5-v24d`) — fixed by `AvatarKit.framework`,
     `AvatarKitContent.framework`, `AvatarPersistence.framework` (`root-mac-v37.img`); then
     `-[LUI2PasswordViewController viewDidLoad]` → `+[NSButton buttonWithImage:…]` with a nil image
     ("Invalid parameter not satisfying: image != nil", `m5-v24f`) — fixed by `SFSymbols.framework` and the
     `CoreGlyphs.bundle`/`CoreGlyphsPrivate.bundle` links in `/System/Library/CoreServices` (`root-mac-v38.img`).
     authd logged "Evaluate returned -60008" and loginwindow "AuthorizationRef doesn't have a username. Exiting"
     for each abort, then started again (`m5-v24c`).
  6. **The login UI then came up in the helper** (two `LUI2Window`s ordered front, "UIShown notification was
     received", `m5-v24g`), but loginwindow never heard of it: the image had no `/System/Library/LaunchAgents` at all,
     so no per-user `distnoted` agent (`com.apple.distributed_notifications@Uv3`, session type Background) carried the
     helper's `com.apple.SecurityAgent.consoleLogin.UIShown` distributed notification. Fixed by
     `com.apple.distnoted.xpc.agent.plist` and `com.apple.cfprefsd.xpc.agent.plist` (`root-mac-v39.img`).
     loginwindow then logs "Security Agents UI Shown notification received", login state `LoginwindowUIShown`, completes
     its progress phase, tears its transition down and posts session ready; "Installer Progress" orders its windows
     out and quits (`m5-v24i`, `m5-v24j`).

  7. **The retire timer of `DtvMobileFramebuffer`.** The frame still kept the boot progress picture: `WindowServer`
     swapped only in its first minute (6 to 21 swaps, `m5-v24k`, `m5-v24l`) and then logged "[ Watchdog ] display 1 has
     become stuck after 10.00015s of unreadiness (45494 failures)" (`m5-v24m`). Our `swap_begin_gated` (383)
     cancelled its 16 ms retire timer on entry, before testing for a swap in flight; the family calls 383 from
     `on_swap_queued` for every swap queued, so a swap queued within 16 ms of the previous one left that one in flight
     for ever (`0x1320` set, every later swap refused). The timer now stays armed while a swap is in flight.

  **Answered (2026-12-13, `m5-v24n`):** loginwindow's panel is on screen — black background (the image has no desktop
  picture), the name field with its insertion point, the password field, the menu bar clock — with one
  `WindowServer`, one loginwindow, no crash and 14,820 presents in ten minutes (kernel `kext-0137e.macho`, image
  `root-mac-v39.img`; the PNG stays outside the repository, it holds Apple's artwork). Still open at that
  boot: the fields' placeholder text is not drawn (Q126); there was no account to log in with (PA-140) —
  answered by Q124.
- **Q122 — does the default build carry the 32-bit page shift of patch 0113? Open (2026-12-12).** The same
  `pmap_sync_page_attributes_phys()` line is compiled into the default (tvOS) build, where patch 0113 left it as it was so
  that build does not change. A Pi 5 with 8 GiB has pages above 4 GiB; any object with non-default cache attributes
  faulted in there would flush a truncated address. **How to answer:** the same fix in the default build, with the
  author's go-ahead (the default build is kept unchanged by rule), tested on the board or under QEMU with more than 4 GiB.
- **Q123 — why do three daemons crash-loop on every boot of the macOS route? Answered (2026-12-13, mission 3,
  `m5-v26v` to `m5-v26z`).** Each had its own missing file in the image, and each stopped with that file added
  (image changes only, listed in the path file `paths-login.txt`, outside the repository).
  **mDNSResponder** aborted (SIGABRT) on an assertion in `liblangid.dylib`'s `langid_env_create`, reached from
  `CFStringTokenizerCreate` through CoreNLP and called by OSServices' `createPosixNameFromString` (the local
  host name made from the computer name): `/usr/share/langid/langid.inv` was missing, added: no crash
  (`m5-v26w` onward). **analyticsd** (user `_analyticsd`, uid 263) crashed (SIGSEGV, `strlen(NULL)`) building a
  `std::string` from `[[[OSASystemConfiguration sharedInstance] pathCATasking] fileSystemRepresentation]`,
  `pathCATasking` being nil because OSAnalytics' `ensureUsablePath:component:options:` could not create
  `/Library/CoreAnalytics` (errno=13, read with `log stream`, `m5-v26x`): the directory of Apple's Data
  template (root:wheel, 0755) was added, no crash (`m5-v26y` onward). **coreduetd** aborted (SIGABRT) on an
  uncaught `NSInvalidArgumentException`, "-[NSURL initFileURLWithPath:]: nil string parameter", right after
  its log line "Duet: com.apple.coreduet.people.CDPeopleDaemon": the People daemon's initializer sets up
  PeopleSuggester's objects (`_PSSuggester`, `_PSSuggesterConfiguration`, `_PSEnsembleModel`, ...), and
  `PeopleSuggester.framework` (64 files) was absent from the image, so a resource path was nil; with the
  framework tree added (and `/private/var/db/CoreDuet`, root:wheel 0755, for its store): no crash (`m5-v26z`).
  **Result (`m5-v26z`, 15 minutes):** no crash of the three (64, 61 and 56 crash lines in 18 minutes in
  `m5-v26v`; about 60 crashes each in 25 minutes in `m5-v23y`), one crash of UpdateSettingsTool, no panic.
  **A fourth daemon of the same family, geod** (`com.apple.geod`, user 205), trapped (SIGTRAP) at launch in
  `libsystem_secinit.dylib` (+8724), under libSystem's initializer: a sandboxed app
  (`com.apple.security.app-sandbox`), libsecinit asks `com.apple.secinitd` for its profile in the process's own
  launchd domain and stops the process on purpose when the lookup or the reply fails; Apple ships
  `com.apple.secinitd` twice (a LaunchDaemon and a LaunchAgent, session types Background and
  CryptexContainer) and the image had only the LaunchDaemon; with the LaunchAgents `com.apple.secinitd` and
  `com.apple.containermanagerd` added: no trap (`m5-v26w` onward; 12 traps in 18 minutes in `m5-v26v`).
  **Still seen in `m5-v26z`:** jetsam kills daemons and the Dock in loops under memory pressure — Q130.
- **Q124 — why does the login stop after the panel once there is an account? Answered (2026-12-13, mission 3,
  `m5-v25a` to `m5-v25u`).** The account (PA-140) is made only of files: the dslocal record
  `/private/var/db/dslocal/nodes/Default/users/dtv.plist` (uid 501, gid 20, `ShadowHash`
  `SALTED-SHA512-PBKDF2`), the home folder `/Users/dtv` with its first-run SetupAssistant preferences, and
  automatic login (`autoLoginUser`/`autoLoginUserUID` in `/Library/Preferences/com.apple.loginwindow.plist` plus
  `/private/etc/kcpassword`, the password XORed with loginwindow's 11-byte key, padded to 12-byte blocks),
  written by `tools.rootimage.account` from `configs/macos-account.conf` (`scripts/mkroot-macos.sh --account`).
  The lab account is `dtv` / `darwintv`, a guest-only test credential (row in `docs/security-debt.md`). Who
  decides the automatic login: the `loginwindow:login` mechanism, in SecurityAgentHelper, before any UI (static
  read of `loginwindow.bundle`, above); probe `m5-v25b` read every skip condition as passing. With the account,
  four walls stood between the panel and the session, each measured:
  1. **Open Directory refuses every authentication without the AccountPolicy helper** (`m5-v25c`):
     `ODRecordAuthenticationAllowed` returns 5301 "Disallowed by account policy", effective policies
     `isDisabled = 1`, even with an `accountPolicyData` attribute; opendirectoryd logs the XPC connection to
     `com.apple.AccountPolicyHelper` invalid and "Policy evaluation unavailable, denying by default". The
     service is the XPC bundle of `/System/Library/PrivateFrameworks/AccountPolicy.framework`, whose code is in
     the dyld cache but whose bundle tree the image lacked. With the framework's tree in the image
     (`m5-v25d`): authentication allowed, password verified, `authorizationhost` starts.
  2. **securityd aborts at start, and the login waits for it** (`m5-v25e`): after "Installing MDS",
     "load cssm failed: -2147414013/-1" (`CSSMERR_DL_MDS_ERROR`) and an abort — it had done so on every boot so
     far. Cause (debug log stream, probes `m5-v25f` to `m5-v25m`): MDS's `DbCreate` of
     `/private/var/db/mds/system/mdsObject.db` fails because `AtomicTempFile::create` gets NULL from
     `_amkrtemp()`, which names every atomic-replace temporary file `path + sentinel + "-XXXXXX"` with the
     sentinel of the string sysctl `security.mac.sandbox.sentinel` that only Apple's Sandbox.kext publishes;
     without it `_amkrtemp` returns NULL with ENOENT, so every atomic write of Security.framework fails
     (`O_EXLOCK`, `flock`, POSIX `F_SETLKW`, `fsync`, `F_FULLFSYNC`, `rename`, hard links all work on the
     guest's root). **Patch 0116** publishes the sentinel (`.sb-64747600`): 0 securityd crashes (`m5-v25n`).
  3. **The system keychain check** (`m5-v25o`): `authorizationhost` still stopped at "System keychain … does
     not exist. Continuing as if it does..."; `systemkeychain -d` (launchd socket
     `/var/run/systemkeychaincheck.socket`) answers by running `/usr/libexec/security-checksystem`, a bash
     script that uses `/usr/bin/security`, `/usr/bin/logger`, `/usr/bin/grep` and `systemkeychain -C` — the
     image had none of the four, so systemkeychain exited 71 every ten seconds and the keychain call never
     returned. With them (`m5-v25p`): systemkeychain exits 0, the keychain writes commit.
  4. **PAM** (`m5-v25p`): "Auto-login performing PAM auth", then "no pam_deny.so found" and "pam_start failed:
     4" — the image lacked `/usr/lib/pam/*.so.2` and `/private/etc/pam.d/*` (the latter is in Apple's Data
     template `System/Library/Templates/Data`, not on the OS volume); `scripts/mkroot-macos.sh` now reads the
     template as a source after the OS volume.

  **The session (`m5-v25q`):** PAM verifies the credentials, launchd creates `user/501` at 16:03:01 and
  `gui/501` at 16:03:03, the SecurityAgent services leave the session, loginwindow then looks up
  `com.apple.dock.fullscreen` (it waits for the Dock); the frame is black with the cursor. **The desktop
  (`m5-v25r` to `m5-v25u`):** with the LaunchAgents and bundles of Dock, Finder, SystemUIServer,
  ControlCenter, CoreServicesUIAgent, pboard, lsd, iconservicesagent and sharedfilelistd, the default desktop
  picture and `TimelineUI.framework` (Finder's one library outside the cache) — after the root was copied into
  a 5.75 GB volume, the 5 GB one leaving lsd's data vault 28 "No space left on device" with 130 MB free
  (`m5-v25s`) — the user `dtv` is logged in and the frame shows the Finder's menu bar, the startup volume's
  label "DarwinTV" on the desktop and a Finder alert (PNG outside the repository,
  `~/dev/darwintv-apple/m5/work/m5-v25u-full.png`). Still open: Q126, Q123 (Q125 answered).
- **Q125 — why do Dock and ControlCenter trap (SIGTRAP) in a loop in the user session? Answered (2026-12-13, mission 3, `m5-v25u` to `m5-v25y`).**
  In the open session of `m5-v25u`, Dock and ControlCenter looped on SIGTRAP, relaunched by launchd every
  ~10 s; no wallpaper and no menu extras came of it. **The Dock:** its trap at `Dock+0x25ff28` is a
  `brk #1` after `Bundle(url:)` returned nil for `/System/Library/LocationBundles/TimeZone.bundle`, which its
  `LocationManager` force-unwraps (static read of `Dock`); with that bundle in the image (`root-mac-v53.img`,
  `m5-v25v`) the Dock lives. **The first wall once the Dock lives — `WindowServer` aborts (`m5-v25v`):** with
  the Dock alive, `WindowServer` aborts (signal 6); symbolised against the 13.5 cache, the backtrace is
  `abort` ← `MTLReportFailure` (Metal) ← `MPSDevice::GetLibrary(MPSLibraryInfo const*)` + 632 ←
  `MPSDevice::GetMPSLibrary_DoNotUse` (MPSCore) ← MPSImage ←
  `desktop_window_effects_update(CGXWindow*, bool)` + 1736 ← `run_timer_pass` ← `CGXRunOneServicesPass`
  (SkyLight); the failing call site is
  `[[<MPS class> alloc] initWithDevice:]` in `desktop_window_effects_update` (SkyLight weak-imports
  `MPSImageGaussianBlur`, `MPSImageIntegral` and `MPSImageScreenTelemetry`; which one is allocated there was
  not resolved). Cause: the image had neither `MPSCore.framework` nor `MPSImage.framework` on disk (their code
  is in the dyld cache, but their `Resources/default.metallib` is not), so `MPSDevice::GetLibrary` reports a
  failure of type 0, which aborts; Apple's OS volume has the whole
  `System/Library/Frameworks/MetalPerformanceShaders.framework` tree (seven `default.metallib`, 34 MB
  compressed). With that tree in the image, owners root:wheel (`root-mac-v54.img`, `m5-v25x`), the abort is
  gone. **The second wall — `WindowServer` SIGSEGVs (`m5-v25x`):** `WindowServer` now dies of SIGSEGV at
  `far 0x18` in `MPSAutoCache::MPSAutoCache(id<MTLCommandBuffer>, id<MTLTexture>)` + 164 (MPSCore,
  0x18a72ed64), called from MPSImage and `desktop_window_effects_update` + 1832; each later `WindowServer`
  exits with `exit(0)` about every 23 s. Cause: `MPSAutoCache`'s constructor takes the command buffer's
  `MPSCommandBufferImageCache` from `[commandBuffer userDictionary]`, or makes one with
  `-[MPSCommandBufferImageCache initWithCommandBuffer:]` (0x18a72e044), and reads +0x18 of the result without
  checking it; that init answers nil when `[commandBuffer conformsToProtocol:@protocol(MTLCommandBuffer)]` is
  NO (it reports a failure of type 1, which the window server's error mode ignores, so nothing is logged).
  `_MTLCommandBuffer` declares no protocol: `class_copyProtocolList` gives 0 for `_MTLCommandBuffer`,
  `_MTLCommandEncoder`, `_MTLCommandQueue` and `_MTLDevice` (measured on the host's Metal, macOS 27; the same
  pattern as `_MTLDevice` on 13.5, for which `DtvMetal.bundle` already declares `MTLDeviceSPI` at run time).
  MPSCore's only protocol references are `MTLTexture`, `MTLBuffer` and `MTLCommandBuffer`; MPSImage has none;
  `DtvMetal.bundle` already declared the first two; `-userDictionary` itself is fine (`_MTLCommandBuffer`
  creates it on demand). **The fix:** `+[DtvMetalCommandBuffer load]` declares `MTLCommandBuffer` with
  `class_addProtocol`, like `DtvMetalTexture` and `DtvMetalBuffer` already do for their protocols; the bundle
  was rebuilt with `scripts/build-metal-macos.sh`, then installed in the image as the earlier one was
  (`python -m tools.pacstrip` on `Contents/MacOS/DtvMetal`, then `codesign -f -s -` on the bundle).
  **The result (`m5-v25y`):** no `WindowServer` crash and no `WindowServer` exit in 7 minutes, 10,020 presents;
  Dock, ControlCenter, SystemUIServer and Finder each spawned once and never exited; the frame shows the
  Finder's menu bar, ControlCenter's clock in the menu bar (16:05), the mouse pointer, and the Dock — the
  Finder's icon with its running-indicator dot, the Trash, and "?" placeholders for the default Dock apps,
  which are not in the image; the desktop is black (Q127). PNG outside the repository,
  `~/dev/darwintv-apple/m5/work/m5-v25y-full.png`. **ControlCenter:** its trap of `m5-v25u` (inside the dyld
  cache) is not seen in `m5-v25y`; which change removed it (the `TimeZone.bundle` or the MPS tree) was not
  measured. Still crash-looping as before: `coreduetd`, `mDNSResponder`, `analyticsd` (Q123).
- **Q126 — why are the texts of the login panel's placeholders and of the Finder's alert not drawn, while the menu bar's titles and the desktop label are? Partly answered (2026-12-13, mission 3).**
  In `m5-v24n` the login panel's name and password fields show their insertion points but not their placeholder
  text; in `m5-v25u` the Finder alert's text and button title are not drawn (same family as the panel's missing
  text), while the menu bar's titles (Apple, Finder, File, Edit, View, Go, Window, Help) and the desktop
  label "DarwinTV" are. From `m5-v26o` on (patch 0117), the Finder alert's text and icon are drawn (`m5-v26p`,
  `m5-v26q`, `m5-v26u`); the login panel's placeholders were not looked at again. **How to answer:** the font
  or glyph path those texts take (a missing font resource or a failed glyph lookup), read against the binaries
  of the 13.5 cache, with a boot that adds the suspected resource.
- **Q127 — why is the desktop picture not drawn (the desktop stays black) in the open session? Answered (2026-12-13, mission 3, `m5-v26e` to `m5-v26u`).**
  1. **Who draws it.** macOS 13.5 has no WallpaperAgent; the Dock draws the desktop picture. A probe listing
     WindowServer's windows from the user session (`launchctl asuser 501`) shows a Dock window named
     "Desktop Picture - DefaultDesktop.heic", at the desktop level (layer -2147483624), 1280x800, on screen, but
     black (`m5-v26f`). The Dock's `desktoppicture.db` (dumped in the guest, `m5-v26e`) holds one display (UUID
     8859EB0C-36F6-F4E0-AFA3-E966A6EEC245), one space (empty UUID, the main space) and no picture preference,
     so the default `/System/Library/CoreServices/DefaultDesktop.heic` (a link to `Ventura Graphic.heic`, a
     dynamic HEIC of five 6016x6016 images; the Dock's solar index 5 maps to image 0) is used.
  2. **How the Dock loads it (static read).** On a background queue,
     `CGImageSourceCreateThumbnailAtIndex` (from the image always, with transform, max pixel size about the
     screen's, no cache), then CoreGraphics draws it into an `mmap`ped bitmap and `CARenderImageNewMipmapped`
     makes a render image that WindowServer's CoreAnimation server draws.
  3. **The decode was black.** A probe doing the Dock's call in the guest got a 1280x1280 thumbnail of image
     0 that was all black, while a PNG decoded right (`m5-v26g`, `m5-v26h`). The image had no
     `/System/Library/Video/Plug-Ins` at all; the software HEVC decoder of macOS is `VCPHEVC.bundle`
     ("VCP HEVC Decoder", arm64e slice; `AppleVideoDecoder.bundle` is the hardware decoder AVD, absent under
     QEMU). With `VCPHEVC.bundle` added, `VTDecompressionSessionCreate` still answered -12906
     (`kVTCouldNotFindVideoDecoderErr`) for a 64x64 HEVC sample (`m5-v26i`).
  4. **Why: no code signature of the root validated.** `SecStaticCodeCheckValidity` answered 100014 (EFAULT)
     for every Apple binary tried (VCPHEVC, Dock, Finder, TimelineUI, trustd) whenever the executable is
     validated, and 0 with `kSecCSDoNotValidateExecutable` (`m5-v26j`, `m5-v26l`). The kernel's syscall tracer
     (`dtvtrace=dtvsig`) showed the failing call: Security opens the executable, sets `F_NOCACHE` (fcntl 48),
     and a `read` of 4096 bytes at a 16 KiB-aligned file offset returns EFAULT (`m5-v26m`). A probe reproduced
     it on its own: any uncached read that misses the page cache fails with EFAULT, whatever the buffer
     (fresh `mmap`, `vm_allocate`, after `madvise`) (`m5-v26n`); a first probe had wrongly concluded the
     opposite, because it read the file without `F_NOCACHE` first (`m5-v26k`).
  5. **The cause, patch 0117.** `dtv_disk_strategy()` took the cluster layer's direct transfer (B_PHYS on a
     B_CLUSTER buffer with a UPL and a data pointer of 0) for a raw transfer of a process and sent the blocks
     to `copyout()` at address 0; now only a buffer without a UPL takes the bounce path. Kernel variant
     0141, prelinked `kext-0141a.macho`; the default build (0142) is checked: 5,815 exported names, empty diff
     against `kernel.default-0140`, 0 warnings, 0 profile strings, same size (10,461,064 bytes).
  6. **With 0117 (`m5-v26o`).** Uncached reads work, `VCPHEVC.bundle` validates (`anchor apple`), VideoToolbox
     decodes the HEVC sample in software (plane mean 124.2, as on the host), and the HEIC thumbnail has its
     colours (mean 198 140 89) after 115 s of software decoding under emulation. Also visible from then on:
     the Finder alert's text and icon, and the translucent menu bar and Dock background (`m5-v26p`, `m5-v26q`).
  7. **Still black in the Dock, two more walls.** (a) The per-user `com.apple.trustd.agent` LaunchAgent was
     missing from the image (the Dock logged "Failed to talk to trustd"; root processes use the system
     `com.apple.trustd` daemon): added, Apple's plist (`m5-v26q`). (b) Jetsam killed the Dock again and again
     while it decoded, with `JETSAM_REASON_MEMORY_HIGHWATER` (ten Dock exits in 18 minutes, `m5-v26t`;
     `dtvsample=Dock` showed a Dock thread in the decoder's code just before): the Dock's soft memory limit is
     260 MB in `com.apple.jetsamproperties.Mac.plist` and the guest is under memory pressure (the RAM disk takes
     about 6 GB of its 10 GiB; jetsam kills idle daemons in loops), so the limit was raised to 1024 MB in the
     image's copy of that plist.
  8. **A display check with a fast picture.** With `DefaultDesktop.heic` pointed for one boot at Apple's
     `Solid Colors/Electric Blue.png`, the desktop was blue, with the translucent menu bar, alert and Dock
     over it (`m5-v26r`; the link was then put back to `Ventura Graphic.heic`).
  9. **The result (`m5-v26u`, kernel `kext-0141a.macho`, image `root-mac-v54.img`).** The Ventura desktop
     picture on screen about eight minutes after boot, with the translucent menu bar tinted by it, the Finder
     alert with its text, the Dock with its icons ("?" for the default apps the image lacks) and its
     translucent bar, ControlCenter's menu extras and clock; no panic in 18 minutes. Still seen:
     ControlCenter traps (SIGTRAP) in a loop and is relaunched — the trap is in `libswiftCore.dylib`
     (+225328), called from ControlCenter's own code (ControlCenter+0x31db44), a Swift runtime stop (Q129);
     the Dock was killed once by jetsam near the end, after the picture was up; `coreduetd`, `mDNSResponder`,
     `analyticsd` crash-loop (Q123). PNG outside the repository:
     `~/dev/darwintv-apple/m5/work/m5-v26u-full.png`.
- **Q128 — why does the kernel panic when powerd puts the system to sleep? Answered (2026-12-13, mission 3, `m5-v26d` to `m5-v26v`).**
  Every boot longer than about ten minutes ended with powerd putting the system to sleep and the kernel
  panicking in the sleep path ("IOCPUSleepKernel enter", then "Kernel data abort", far 0), and `qemuboot`
  stops on "panic(" (`m5-v23v`, `m5-v23y`, `m5-v25a` to `m5-v25c`, `m5-v26b`, `m5-v26c`; `m5-v26d` already at
  97 s). Apple's `/Library/Preferences/SystemConfiguration/com.apple.PowerManagement.plist` with
  `SleepDisabled` and the AC Power timers at 0 keeps the boots alive (`m5-v26e`: 12 minutes, no sleep, no
  panic; every later boot too). **The cause:** the panic is at `IOCPUSleepKernel()` + 440 (pc
  0xfffffff00781de78 of `kernel.variant-0139`, no slide on these boots) — the instruction right after
  `stop_watchdog_timer()` loads through a null pointer, `bootCPU->haltCPU()` with `bootCPU` null.
  `IOCPUSleepKernel()` looks in `gIOCPUs` for the `IOCPU` of the boot CPU, to halt it last; there is none,
  because the prelinker drops the `AppleARMPlatform:AppleARMCPU` personalities (the prelink recipe passes
  `--drop-personality com.apple.driver.AppleARMPlatform:AppleARMCPU`), so these boards have no `IOCPU`
  object and cannot sleep. Apple's way to say so is the device-tree property `/defaults/sleep-disabled`,
  which `IOPMrootDomain` reads with `PE_get_default("sleep-disabled", ...)` when the boot completes (into
  `gSleepDisabledFlag`); `checkSystemSleepAllowed()` then refuses every system sleep, idle and demand, as
  its first check, before anything is powered down. **The fix:** the tools write the property on request
  (`build_adt(sleep_disabled=True)`, `tools.payload pack --sleep-disabled`, `tools.qemuboot ...
  --sleep-disabled`, `scripts/mkcard-macos.sh --sleep-disabled`), off by default, trees without the option
  byte for byte as before; `/defaults` is now one node (it was two when `no_effaceable_storage` was asked,
  and lookups by path found only the first). **Verified (`m5-v26v`):** image `root-mac-v54.img` without the
  power-management plist of the previous workaround (removed for this boot), 18 minutes — no
  "IOCPUSleepKernel", no "PM notification timeout", no panic. The plist (`SleepDisabled` in
  `/Library/Preferences/SystemConfiguration/com.apple.PowerManagement.plist`) was the workaround of
  `m5-v26e` to `m5-v26u`; the device tree replaces it.
- **Q129 — why does ControlCenter trap in libswiftCore in the open session? Answered (2026-12-13, mission 3, `m5-v26u` to `m5-v26v`).**
  In `m5-v26u`, ControlCenter traps (SIGTRAP) in a loop and is relaunched: the trap is in `libswiftCore.dylib`
  (+225328), called from ControlCenter's own code (ControlCenter+0x31db44), a Swift runtime stop.
  **The trap:** the trapping code is the `body` of `ControlCenterApp.WiFiScanningAnimationView` (type name
  read from the Swift reflection metadata; fields `frames`, `interval`, `_timer`, `_index`) — it reads
  `frames[index]` (`Array.subscript(_:)`, `$sSayxSicig`, the call before ControlCenter+0x31db44), and Swift
  stops the process when the index is out of range (the trap in `libswiftCore.dylib`); the frames are
  SwiftUI images `wifi.menu.scanning.1` to `.3`, present in ControlCenter's `Assets.car`. The index is
  computed on each timer tick (ControlCenter+0x31d5a4) as
  `Int(Date.timeIntervalSinceReferenceDate / interval) % frames.count`: the reference date is 2001-01-01,
  so before 2001 the quotient is negative, Swift's `%` keeps the sign, and the index is negative. The
  guest's clock was at 1969-12-31: the kernel publishes no `IORTC` (patch 0018 skips the wait for one), so
  the calendar starts at the epoch (Q101). **The fix, patch 0118:** on these boards `IOKitInitializeTime()`
  reads `/chosen/dtv-boot-utc` (64-bit little-endian seconds since the Unix epoch) and never starts the
  calendar before it; nothing changes without the property. The tools write it on request
  (`build_adt(utc_time=...)`, `tools.payload pack --utc-time SECONDS|now`, `tools.qemuboot ... --host-time`
  — the host's time at packing, right before the boot — and `scripts/mkcard-macos.sh --host-time`, on the
  board at least the day the card was made). **Verified (`m5-v26v`, kernel `kext-0143a.macho` = variant
  0143, patches up to 0118, booted with `--sleep-disabled --host-time`):** the serial line shows "dtv clock:
  no RTC, the calendar starts at the payload's time 1797177078", launchd's log lines are dated 2026-12-13,
  the menu bar's clock reads 08:02 (the host's time in the guest's time zone, America/Los_Angeles), and
  ControlCenter did not trap once in 18 minutes (it trapped 50 times in `m5-v26u`); the desktop picture, the
  Finder alert with its text and the Dock are on screen, as in `m5-v26u` (PNG outside the repository,
  `~/dev/darwintv-apple/m5/work/m5-v26v-full.png`). **Still seen in `m5-v26v`:** `com.apple.geod` (user 205)
  traps 12 times; jetsam killed the Dock 7 times (reason code 5, memory pressure; the picture came back each
  time); `coreduetd`, `mDNSResponder`, `analyticsd` crash-loop (Q123).
- **Q130 — why does jetsam kill daemons and the Dock in loops in the open session? Open (2026-12-13, mission 3).**
  In `m5-v26z` (15 minutes): coreduetd 4 exits, mDNSResponder 4, geod 5, the Dock several (each Dock respawn
  decodes the desktop picture again, about two minutes, so the desktop is black for a while); the guest has
  10 GiB, the card's RAM disk takes about 6 GB of it, and jetsam reasons 4 and 5 (`OS_REASON_JETSAM`) dominate
  the exits. **How to answer:** read the memory statistics at a kill — `memory_pressure` or `vm_stat` from the
  console shell, `kern.memorystatus_level` — and weigh the RAM disk against the guest's RAM: a smaller root, a
  larger guest, or the root on a virtual disk instead of in RAM.

## The macOS 27 route (2026-12-13, branch `macos-27`)

- **Q131 — which entitlement names does `xnu-12377` check for a web browser engine? Open (2026-12-13).**
  `bsd/kern/kern_exec.c` and `bsd/net/necp_client.c` use `kCSWebBrowserHostEntitlement`,
  `kCSWebBrowserGPUEntitlement`, `kCSWebBrowserNetworkEntitlement` and `kCSWebBrowserWebContentEntitlement`
  from the KDK's `CodeSignature/Entitlements.h`, which is not published. `scripts/xnu/deps.sh` stands the
  header in with BrowserEngineKit's documented entitlements (`com.apple.developer.web-browser-engine.host`,
  `.rendering` for the GPU constant, `.networking`, `.webcontent`); the mapping is our reading. A wrong name
  only means the kernel does not take that process for a browser engine (no `hardened_browser` bits at exec,
  necp's privilege check instead). **How to answer:** a KDK's header, or the strings of Apple's own kernel
  of the same release next to the code that calls `encode_HR_entitlement`.
- **Q132 — may the AEA key of macOS 27.2.1's system volume and SystemOS cryptex be fetched from Apple? Answered
  (2026-12-13): yes, by the author, for one request of that key, no identifier sent.** Both volumes of
  `UniversalMac_27.2.1_26B131_Restore.ipsw` are Apple Encrypted Archives (profile 1) whose header names one key
  URL on `wkms-public.apple.com/fcs-keys/`; the server redirects to Apple's CDN with the same path, which
  serves the private key. It opens each archive's `fcs-response` (HPKE, P-256, HKDF-SHA256, AES-256-GCM), and
  `aea decrypt` writes the two disk images. The key and the images stay outside the repository
  ([the first-kernel note](research/2026-12-13-macos-27-first-kernel.md)).
- **Q133 — does 8 GiB of shared region hold macOS 27.2.1's cache? Answered (2026-12-13, `m27-b3`).** 27.2.1's
  cache asks for `0x1CBB28000` bytes and slides up to `0x20000000` (7.68 GiB in all; 27.0.1's, 7.40 GiB): 8 GiB
  holds it with 0.32 GiB to spare (`python -m tools.pacstrip.cache --layout` on the cryptex). With patch 0125
  (the variant's region 8 GiB) `dyld` maps it: "dyld cache mapped system-wide: development, auth GOTs: mapped"
  (`m27-b3`, slide `0x1cae8000`), and patch 0127 makes its authenticated pointers usable without ptrauth.
- **Q134 — why did a 4 GiB guest fault reading its own card? Answered (2026-12-13, `m27-a2`).** The kernel
  faulted in `dtv_disk_mock_read()` (`memcpy` from the physical aperture, far `0xfffffff0c8d75000`, physical
  `0x102D71000`): the card lies at `RAMDISK_BASE` (`0x90000000`), 2.2 GB long, and the kernel's window
  ended at `0x100000000` although the guest's RAM goes to `0x140000000`. `tools.qemuboot`'s `mem_size_arg()`
  subtracted the absolute physical base (`0x41000000`) from the guest's size instead of its distance from
  the RAM's base (`0x40000000`), so every boot left the top GiB of the guest out of the window — invisible
  with 10 GiB. **Fixed (2026-12-13):** the window now ends at the end of the guest's RAM (below the frame
  with `--fb`), `tests/test_qemuboot.py` checks it; `m27-a7` boots with 4 GiB.
- **Q135 — why does a prelinked image of 69 MB not start under QEMU, where 44 MB does? Answered (2026-12-13,
  `m27-a6` to `m27-a6c`).** With 27.2.1's `com.apple.filesystems.tmpfs` added to the HFS+ closure (`tmpfs` is
  a kext on macOS 27; `xnu-12377` has none built in, and the restore RAM disk's `restored_external` runs
  `/sbin/mount_tmpfs`), the prelinked image is 69,271,552 bytes and the payload 69,280,704. Run by hand,
  QEMU's serial line shows the loader's answer: "no valid payload at 0x0000000048000000" — the loader caps
  a payload at 64 MiB (`PAYLOAD_MAX_SIZE 0x04000000`, `bootloader/include/payload.h`). The log of
  `tools.qemuboot` had nothing because QEMU started the guest before the runner connected to its serial
  socket (`wait=off`), and the loader stops after that line; `tools.qemuboot` now asks QEMU to wait for it
  (`wait=on`), and `m27-a6c` shows the refusal. The closure grows by 25 MB for one small kext because the
  prelinker moves each family of segments in one piece ([ADR 0020](decisions/0020-our-kexts-linked-at-their-final-addresses.md)):
  `__PLK_TEXT_EXEC` takes the gap between HFS+ and `tmpfs` in the collection (10.5 MB to 26.7 MB). **What
  is left:** a larger cap in the loader for QEMU (the payload QEMU places at `0x48000000` must also stay
  above the kernel's span from `0x41000000`, which `tools.qemuboot card --phys-base 0x50000000` gives), or a
  prelink that packs the closure's modules. The loader's change (`PAYLOAD_MAX_SIZE` 256 MiB for
  `BOARD_QEMU_VIRT_DTB` only) was written and not kept: this host has no `aarch64-linux-gnu-gcc` (the
  `make loader` toolchain), so it could not be built.
- **Q136 — what does the restore RAM disk's userland wait for after `launchd`? Open (2026-12-13, `m27-a5`).**
  `restored_external` waits for an `IONVRAM` resource ("NVRAM access is not currently available"), then
  runs `/sbin/mount_tmpfs /mnt5` and stops there (no `tmpfs` in the kernel: Q135); `syslogd` and it look up
  `com.apple.system.notification_center` in vain (the RAM disk has no `notifyd`); `launchd` says "No
  task-access server configured! The system will not get very far." A restore environment then waits for
  a host on USB. **How to answer:** this root is a stand-in for 27.2.1's system volume (Q132); the next
  boots move to that volume, or to a RAM disk root that carries `notifyd` and a `tmpfs`, as the 13.5
  route's recipe did.
- **Q137 — what must the root of macOS 27 carry beyond `launchd` and ten daemons? Partly answered (2026-12-13,
  `m27-b19`).** The root of `m27-b11` carried the programs of ten daemons: the others exited with 78 and
  `endpointsecurityd` restarted eleven times in 15 minutes. The first increment of the recipe (lot L8):
  `tools.rootimage.closure` lists the programs and bundles of the 425 plists of
  `/System/Library/LaunchDaemons` (406 programs, 102 bundles, 1.38 GB), with `configs/macos-27/paths-core.txt`
  and `include-trees.txt`. With that root (`m27-b19`, 15 minutes): 69 services run, 10 still exit with 78
  (`locationd`, `timed`, `iconservicesd`, `distnoted`, `corespeechd`, `softwareupdated`, `appstored`, `uarpd`,
  `uarpassetmanagerd`, `accessoryupdaterd`), `endpointsecurityd` runs 268 s before it exits with 35 (ADR
  0015's boot task is still neutralised), and `loginwindow` and `centaurid` crash in a loop (15 each).
  **Second increment (2026-12-13, `m27-b22` to `m27-b24`):** the ten had one cause, `getpwnam` failing for
  their accounts (even `id root` answered "no such user"; not Q113: with our machine identifier,
  `IOPlatformUUID` published, nothing changed). With `/usr/share/icu`, a reconstructed `/etc/master.passwd` and
  `AccountPolicy.framework` in the root (added together, the one that mattered not isolated), every lookup
  answers and no service exits with 78 (`m27-b24`); seven of the ten stay up, three exit with 1 after minutes
  of running. `loginwindow` lacked `/usr/lib/libLaunchServicesSupport.dylib`, a file of the cryptex outside its
  cache: with it, it stays up (`m27-b22` on), and `centaurid` no longer aborts (`m27-b24`).
  `tools.rootimage.closure --also-root --cache` finds such files.
  **Third increment (2026-12-13, `m27-b27`):** the root is made by the repository's tools alone
  (`tools.rootimage.closure`, and `tools.rootimage.datatemplate` for the Data template, the reconstructed node
  and `master.passwd`, Q139) and carries 20 LaunchAgents (`configs/macos-27/launchagents.txt`, 127 MiB); it
  behaves as `m27-b24`. The agents do not run: no session exists while `WindowServer` exits.
  **Still open:** `WindowServer` (exit 1 at each launch, the next wall), then the session that runs the
  agents (an account, as the 13.5 route's), `opendirectoryd`'s API path (`odutil` "Connection interrupted",
  `dscl` silent), and re-signing a bundle whose x86-64 subcomponent is empty (`Dock`, `ManagedClient`).
- **Q138 — what blocks with preemption disabled? Answered (2026-12-13, `m27-b18`); fixed in patch 0036.** The
  panic "thread_invoke: preemption_level 1, possible cause: blocking while holding a spinlock, or within
  interrupt context" came back in five boots of eleven (`m27-b7`, `-b10`, `-b12`, `-b17`, `-b18`). With patch
  0128 (the panic path prints the panicking thread's backtrace) it showed: `mach_vm_map()` →
  `vm_map_locate_space_anywhere()` → `vm_guard_object_find_space_anywhere()`, which draws a random number
  with preemption disabled → `crypto_random_uniform()` → `builtin_prng_generate()`, our generator of patch
  0036, serialized by a mutex → `lck_mtx_lock_contended()` → `thread_block`. The generator now takes a
  spinlock with interrupts masked. **Verified:** the root that had panicked twice in two boots (`m27-b17`,
  `m27-b18`, the L8 root) ran three long boots with the fix, 35 minutes in all (`m27-b19` 15 minutes, `m27-b20` and `m27-b21` 10 each), with no panic.
- **Q139 — may the root's local directory node be generated? Open (2026-12-13).** The Data template's
  `/private/var/db/dslocal/nodes/Default` is mode `0600`: a plain user cannot read it, even with the image
  mounted owners off, so the root of `m27-b9` on gets a node generated (a reconstruction: Apple's node has not been read) from the template's `/etc/passwd`
  and `/etc/group` (users and groups records, UUIDs by macOS's convention for built-in accounts;
  `~/dev/darwintv-apple/macos27/bin/mkroot-sys-inputs.py`). `opendirectoryd` opens it with
  `/System/Library/OpenDirectory` beside it. Since `m27-b24` the root also carries `/etc/master.passwd`
  generated the same way (Apple's is mode 0600 too): a reconstruction, not Apple's file. Both are made by
  `tools.rootimage.datatemplate` since `m27-b27`, which writes `/private/etc/dtv-dslocal-reconstructed` into the
  image to say so. **How to answer:** compare with Apple's node read as root (the
  records and attributes it holds that the generator does not write).
- **Q140 — why does `opendirectoryd` of 27.2.1 not answer its membership and API clients? Answered (2026-12-14,
  `m27-b57` to `m27-b60`): patch 0131.** The symptoms of `m27-b39` to `m27-b45` stand: `mbr_uid_to_uuid(88)` returned
  `EIO` (as root too), `dsmemberutil` said "memberd is not reachable" and `odutil` "Connection interrupted", while
  `getpwuid` and `id` answered through the `libinfo` service of the same daemon, and `launchctl print` showed every
  endpoint checked in (`membership`, `api` active). The cause was in the kernel, not in the daemon: every check-in
  to a launchd service goes through libxpc's `mach_port_is_connection_for_service()`, which `xnu-12377` answers
  `KERN_NOT_SUPPORTED` (46) while no Mach message filter is registered (the filter is the Sandbox kext's, which the
  macOS variant does not load), and libxpc takes that for a forged check-in ("Failed to verify check-in connection
  port was derived from the listener connection port (kr=46)", "Bogus check-in attempt. Ignoring.") — 192873 such
  lines in `m27-b57`, `opendirectoryd` among the servers, 91256 in `m27-b58` (`cfprefsd` 64023, `remoted` 13383,
  `powerd` 13352, `opendirectoryd` 179, `containermanagerd_system` 167, `runningboardd` 121, `tccd` 25), read
  from the log harvested after the boot (Q143). Patch 0131 (macOS variant, under `dtv_permissive=1`, ADR 0019, its
  row of `docs/security-debt.md`) answers as for a service port without a sandbox label: `m27-b60` (root v14c,
  without the membership workaround) shows 0 "memberd is not reachable", 0 bogus check-ins, and `WindowServer`
  passes its set-up (0 `exit(1)`, against 47 in `m27-b57`; `_dirhelper_update_tmpdir` answered). The recipe input
  `configs/macos-27/lab/membership-off.edits` is removed. **What stays open:** raising the security-debt row —
  Apple's Sandbox kext loaded and its filter registered, the daemons still accepting their clients.
- **Q141 — why does `IOTimeSyncClockManager` never register on our kernel? Answered (2026-12-14, cause `m27-b59`,
  fix `m27-b64`: `DtvNullEthernet`, an Ethernet controller of ours with no device behind it); `clocksyncd=OFF-LAB`
  still to be lifted.** The symptoms of `m27-b48` to `m27-b51` stand: `WindowServer` 27 asks TimeSync for a
  clock in a `dispatch_once` of its main thread, through `clocksyncd`, which waits forever for the IOKit service
  `IOTimeSyncDaemonService`; with `com.apple.iokit.IOTimeSyncFamily` prelinked (it brings `IONetworkingFamily` and
  `IOSkywalkFamily`), the family starts, `IOTimeSyncRootService` registers, and `IOTimeSyncClockManager` starts
  but stays `!registered, !matched`. Two causes, neither in the kernel (`m27-b59` `ioreg`, and a static reading of
  27.2.1's collection): (1) `IOTimeSyncDaemonService` is not in `IOTimeSyncFamily` but in its plug-in
  `com.apple.plugin.IOgPTPPlugin`, which the closure did not include — with `--root com.apple.plugin.IOgPTPPlugin`
  (33 modules, 0 unresolved) it is "registered, matched", its `start` publishing the resource and registering,
  depending on no NIC; (2) `IOTimeSyncClockManager::start` registers only once `findTimeSyncTimeClockID` finds an
  `IOEthernetInterface` or `TSNInterface` with an `IOMACAddress` (the clock ID is the MAC's OUI shifted left 40 plus
  24 random bits), otherwise it arms matching notifications on those two classes and returns true — QEMU runs
  with `-nic none` and nothing we load provides an Ethernet controller, so it stays "!registered". No property,
  device-tree entry or boot argument gates it (`-timesync_bringup` only replaces a `waitQuiet` by a 5 s sleep).
  Addresses (unslid, 27.2.1 KC): `start` 0xfffffe00096840dc, `findTimeSyncTimeClockID` 0xfffffe0009684574,
  `interfaceMatched` 0xfffffe0009685b10, `delayedClockIDLookup` 0xfffffe0009683db0, `IOTimeSyncDaemonService::start`
  0xfffffe00096ba3d4. **How to answer (the fix):** an Ethernet controller of ours — a small kext publishing a
  locally administered `IOMACAddress`; then the gPTP manager, which `clocksyncd` waits for after the daemon
  service and the clock manager (on this Mac's 27.0 `clocksyncd`). `clocksyncd=OFF-LAB` stays until then.
  **The fix, measured (`m27-b62`, `m27-b64`).** `kexts/DtvGraphics` carries a third class, `DtvNullEthernet` (an
  `IOEthernetController` matched on `IOResources`; one automatic medium, link valid and active; one interface,
  attached unregistered, given `IOBuiltin` and `IOMACAddress` 02:44:54:56:00:01 — `dtvether_mac=` overrides it — then
  registered; every packet dropped). Its first build stopped the boot at "cannot mount root, errno = 19"
  (`m27-b62`): `IONetworkController::start` (0xfffffe00094f2610) begins with `if (!(getFeatures() & 1))
  waitForService(resourceMatching("IOBSD"))`, and a controller matched on `IOResources` waits in IOResources'
  matching thread, which must start the HFS kext before `bsd_init` mounts the root and publishes IOBSD. Answering
  `getFeatures` with `kIONetworkFeatureNoBSDWait` (bit 0) removes the wait. With it (kernel `gfx-q141c`, root v14e,
  `m27-b64`): `IOTimeSyncClockManager … registered, matched, active` (`!registered, !matched` in `m27-b63`, the same
  root on `gfx-b59`), `IOTimeSyncDaemonService` registered, and the boot otherwise as `m27-b63` (0 crash records of
  `WindowServer` or `loginwindow`, presents to #16680). **Still open:** the root without
  `configs/macos-27/lab/clocksyncd-off.edits` — whether `clocksyncd` then answers, or waits for the gPTP manager.
- **Q142 — why does `runningboardd` refuse `WindowServer`'s handshake? Answered (2026-12-14, `m27-b58`,
  `m27-b59`): patch 0131, the check-in — not the entitlements.** The symptoms of `m27-b52`/`m27-b53` stand: past its
  set-up and TimeSync (with Q140's and Q141's lab workarounds), `WindowServer` opened our display, then its main
  thread waited on a `RunningBoardServices` queue whose holder retried the handshake with `runningboardd` in a
  `usleep` loop, and `runningboardd` ran and answered. The error, read from the log harvested after `m27-b58` (Q143):
  `loginwindow` "Handshake failed with error: <Error Domain=NSCocoaErrorDomain Code=4101>" — an invalid XPC reply,
  because `runningboardd` ignored the check-in (121 of the 91256 bogus check-ins of `m27-b58` were its). The cause is
  the same as Q140's: libxpc's `mach_port_is_connection_for_service()` got `KERN_NOT_SUPPORTED` (46) with no message
  filter registered. With patch 0131 (`m27-b59`, `m27-b60`): 0 bogus check-ins, 0 handshake failures, "Handshake
  successful with 105". The DER-entitlements hypothesis of the pause note is refuted by measurement: the probe
  `dtv-csprobe` (`csops` 0, 7, 16 on `logd`, `logd_helper`, `runningboardd`, `opendirectoryd`, `loginwindow`) got
  flags `0x26000001` and both blobs (XML `0xfade7171`, DER `0xfade7172`) for every one; on macOS 27 libxpc reads a
  peer's entitlements with `csops_audittoken` operation 16 (DER), read in this Mac's libxpc (`_xpc_copy_entitlements`
  → `_xpc_copy_entitlements_data` with 0x10, then `_xpc_create_from_ce_der`).
- **Q143 — how do we read the `os_log` of macOS 27's daemons on this route? Answered (2026-12-14, `m27-b57` to
  `m27-b59`): read the log after the boot, from QEMU's RAM file, decoded with a generated format-string store.**
  `log stream` received nothing (`diagnosticd` is never spawned) and `OS_ACTIVITY_DT_MODE=YES` wrote nothing to the
  daemons' stderr files (`m27-b54` to `m27-b56`). What works: patch 0130 (`dtv_mock_rw=1`, QEMU only) makes the disk
  write the RAM disk in place, in QEMU's RAM file; `scripts/harvest-boot.sh` with `python -m tools.qemuboot
  harvest|logarchive` carves partition 2 of the card out of that file (sparse), mounts it read-only through a
  shadow file (the journal replayed into the shadow), copies chosen guest paths out, and lays the guest's log
  store out as a `.logarchive` the host's `/usr/bin/log show --archive` reads (the `Info.plist` the host's `log`
  accepts was found by trial on this Mac, macOS 27.0.1: `OSArchiveVersion` 4, `ArchiveIdentifier`, `EndTimeRef` and
  the five `*Metadata` dicts with `OldestTimeRef`); the lab's `boot-card.sh` runs it with `HARVEST=1`.
  `python -m tools.uuidtext build|lookup` generates the format-string store from macOS's own files (per-image
  `uuidtext/XX/…`, magic `0x66778899` version 2.1; the shared cache's `uuidtext/dsc/<cache UUID>`, magic
  `0x64736368` version 2, 24-byte ranges, 32-byte UUID descriptors; for 27.2.1, 10176 per-image files and one dsc of
  187 MB — 6685 ranges, 4115 images — 357 MB in all, kept outside the repository), merged with
  `harvest-boot.sh --uuidtext`. On `m27-b57`'s archive the messages that could not be composed fell from 735738 to
  1928 (the rest are our kernel's own, pid 0). Why the guest's own store stayed empty in `m27-b57`: `logd` could
  not reach `logd_helper` ("Error connecting to logd_helper: Connection interrupted") — the same check-in wall as
  Q140/Q142; with patch 0131 (`m27-b59`) `logd_helper` wrote 156 `uuidtext` entries itself, and the boot's log is
  34738 lines instead of 400000 to 800000. **What stays open:** why `diagnosticd` is never spawned for `log stream`;
  no longer needed for reading a boot.
- **Q144 — why does `WindowServer` abort after its four `swap_begin_gated` calls, and why is no swap submitted?
  Answered (2026-12-14, `m27-b61`): QuartzCore's `default.metallib` was not in the root; with it, and with the
  13.5 route's `dtvmetal_software=1`, `WindowServer` presents frames and no longer aborts.** (Asked on `m27-b59`,
  `m27-b60`.) With patch 0131, `WindowServer` reaches "initialization complete" and
  "Metal compositor activated" (our `DtvMetal`) and calls `swap_begin_gated` four times — the first swaps of the
  route — but submits none; the frame still shows the kernel's early console. It then aborts (SIGABRT, 16 times in
  the boot, respawned by launchd) after five faults of BoardServices: "domain=BKSHIDServices service=<…
  BKTouchEvents> : no listener at automatic bootstrap deadline" (and `BKHIDEventDeliveryManager`, `BKTouchStream`,
  `BKTouchDeliveryObservation`, `BKHIDEventDeliveryObserver`), preceded by "unable to register bootstrap port
  com.apple.CARenderServer: 44f". `WindowServer`'s own launchd plist declares the Mach service
  `com.apple.backboard.hid-services.xpc` (`_ExperimentalNonLaunching`): the listener it waits for is its own HID
  services, which did not check in. **How to answer:** which of the HID services should check in to
  `com.apple.backboard.hid-services.xpc` and why none does (a probe of the bootstrap namespace at the deadline,
  `launchctl print` of the `BKSHIDServices` domain, the log harvested after the boot); then the first submitted swap
  and the first frame.
  **The cause (2026-12-14, the kernel's crash record of `m27-b60` read against 27.2.1's dyld cache): not
  BoardServices — QuartzCore cannot find its shaders.** The record (`dtv crash: WindowServer[107] sig 6`, the same
  for all 16) placed with `python -m tools.dyldcache place … --names`: `__pthread_kill` ← `abort` ← libsystem_c (the
  noreturn call at the end of `__assert_rtn`) ← QuartzCore+0x264e38 ← QuartzCore `CARenderOGLNew_`+0x24 ← SkyLight
  (×9, `_SLXServer`+0x72c at the root). The instruction before QuartzCore+0x264e38 is `bl __assert_rtn` with
  "MetalContext", "ogl_metal.mm", line 4076 (0xfec) and "metallib_url != nil": CoreAnimation's Metal context asks
  QuartzCore's bundle for `default.metallib` and asserts when the URL is nil. The root has no
  `/System/Library/Frameworks/QuartzCore.framework` at all (QuartzCore's code is in the dyld cache;
  `tools.rootimage.closure` follows Mach-O dependencies, not a framework's resources), so `URLForResource:` answers
  nil. The assertion's message goes to `WindowServer`'s stderr, which nothing reads, and the `os_log` store kept no
  line of it; the abort comes 2.3 s after "automatic bootstrapping is complete". **What the other signs were:** the
  five BoardServices faults are faults, not the abort — `WindowServer` logs "automatic bootstrapping is complete"
  right after them and goes on; whether a Mac logs them too is not measured (this Mac's log no longer holds its
  boot). "unable to register bootstrap port com.apple.CARenderServer: 44f" is `BOOTSTRAP_SERVICE_ACTIVE` (launchd:
  "failed activation … error = 37: Operation already in progress", requestor `WindowServer` itself) and is not fatal
  either ("initialization complete" follows). The four `swap_begin_gated` are not swaps of `WindowServer`'s: each is
  logged right after a crash record ("Process[107] crashed: WindowServer"), the family's teardown of the dead
  process's user client, with an empty queue. **The fix, in the recipe:** `configs/macos-27/include-trees.txt`
  carries `QuartzCore.framework/` (the volume's `default.metallib`, 187.9 MB, a fat file of 21 slices whose AIR slice,
  cputype 0x1000017, 2782044 bytes, is the cryptex copy's too and the one `libdtv-air` compiles) and
  `MetalPerformanceShaders.framework/` (the 13.5 route's `m5-v25v`). The lab line also needs the 13.5 route's
  `dtvmetal_software=1 dtvmetal_generic=1 dtvmetal_fc=1`: without the first, `libdtv-air` (a build without the V3D
  driver) opens no device ("this build of the library has no GPU driver in it, only software rasterisation") and
  `DtvMetal` refuses every texture, state and pipeline ("a depth/stencil state needs the compiler library",
  `m27-b60`).
  **Measured (`m27-b61`, root v14d, kernel `gfx-b59`, tag `metal=SOFTPIPE-QEMU`):** "the compiler library
  softpipe"; `DtvMobileFramebuffer: present #1 format 0x42475241 1280x800` about 105 s after launchd's first line,
  then presents to #18900 at the end of the 660 s; one `WindowServer` for the whole boot, 0 crash records. The frame
  read at the end is uniformly black — the early console overwritten by frames that hold nothing, since no client
  draws: `loginwindow` aborts (16 SIGABRT) on "Critical error: required built-in appearance SystemAppearance not
  found" (`+[NSAppearance _initializeCoreUI]`), the root having no `SystemAppearance.bundle`.
- **Q145 — why does `loginwindow` of macOS 27.2.1 draw nothing after its set-up? Answered in its causes (2026-12-14,
  `m27-b64` to `m27-b66`): three walls stacked before any UI, each lifted by the recipe; the session that does not
  open is Q146.**
  With AppKit's appearances in the root (`SystemAppearance.bundle`, the recipe's `include-trees.txt`), `loginwindow`
  no longer aborts (0 crash records against 16 in `m27-b61`) and one `loginwindow` lives for the whole boot; it checks
  in to the process manager ("Registered, pid=106"), reads the system appearance, then libMobileGestalt waits for a
  SysCfg service and gives up ("giving up waiting for match - runloop result is 3", "copySyscfgDictionary …
  enumeration … failed"); after that line, 2.5 min after its spawn, it logs nothing for the 7 minutes left.
  `WindowServer` presents all along (#16920) and the frame stays black. During set-up it also tries the language
  chooser, as without `.AppleSetupDone` (`m27-b64`: `shouldRunLanguageChooser`: "appleSetupDonePresent:0 …
  returning: 1", then "do_language_chooser_check: Unable to spawn /System/Library/CoreServices/Language
  Chooser.app/Contents/MacOS/Language Chooser"), and `pboard` is not running ("Connection to 'pboard' server had an
  error"). The sample of `m27-b65` (`dtvsample=loginwindow`) and the boot's log name three
  causes, each upstream of the next; the SysCfg wait is none of them (bounded to 5.5 s, on a side thread):
  1. **The Setup Assistant's path.** The root had no regular user (root, the service accounts and `_mbsetupuser`
     only) and no `/private/var/db/.AppleSetupDone`: "No local users found" (`m27-b64`), and the main thread goes
     `SetupAssistantFramework` → `SystemAdministration` (samples 3 to 5 of `m27-b65`).
  2. **CoreFoundation's directory.** `/System/Library/Frameworks/CoreFoundation.framework/` was not in the root:
     `lsd` (21 times), `systemstatusd` (2) and `UVCAssistant` (12) die of SIGSEGV in `_CFBundleGetInfoDictionary`
     under `_CFBundleCopyBundleLocalizations` at every boot (the 13.5 route's `m5-v25`), and `lsd` cannot register
     `CoreTypes.bundle` ("Error -43"), absent too.
  3. **The synchronous wait.** Samples 6 to 16 of `m27-b65`: the main thread waits 11 minutes on an
     `os_unfair_lock` of CoreServicesInternal (`FSURLCopyResourcePropertyForKey`, under AppKit's `NSApplicationMain`),
     behind a thread in a synchronous LaunchServices request.
  With the account of `configs/macos-27/lab/` (the dslocal record, `kcpassword`, `.AppleSetupDone`, `.skipbuddy`),
  CoreFoundation's directory and `CoreTypes.bundle` (`m27-b66`), the main thread reaches its event loop 4.5 min
  after launchd and `lsd` stops crashing; the frame stays black because no session opens (Q146).
- **Q146 — why does the authentication of `dtv` never start on macOS 27.2.1? Answered (2026-12-14, `m27-b67`, proven
  `m27-b68`: the bundle directory of `DiskManagement.framework` was not in the root — `190ab93`).**
  The symptoms of `m27-b66` stand, read with the format strings right (the store of `tools.uuidtext` was wrong for fat
  images until `7af6663`): `loginwindow` attempts no automatic login — its log has no "autologin" — and takes the path of
  a login window that waits for a password; its authentication thread, detached at 14:29:52, waits in `dispatch_once`
  under `+[UserInfo sharedUserInfo]` for the thread that initialises the singleton, itself in a synchronous XPC call of
  `DiskManagement.framework` to `com.apple.storagekitd.dm` since 14:29:23; `storagekitd[201]` logs "Creating session for
  direct daemon access" and "Initializing DM Manager", connects to its own endpoint and to `authd`, and says nothing
  more. In `m27-b67` the kernel's samples hold the same client frames (`xpc_connection_send_message_with_reply_sync`
  under DiskManagement+0x42990, +0x42b08, +0x42bc4, +0xba6c, +0xb9d0, +0x42f7c) in the daemon itself, in `authd` and in
  `loginwindow`: the server is stuck too, the kernel is not in fault. The cause was read in the dyld cache of 27.2.1 and
  compared with the journal of a 27.0.1 host, which writes "Cocoa framework supported: YES" and "DM Manager
  initialization done" 32 ms after "Initializing DM Manager" and never connects to `storagekitd.dm`: inside
  `storagekitd`, `-[DMManager initWithSK_DM_Delegate:]` (DiskManagement+0x42d80) keeps its direct session only when
  `getUserCurrentLocalization()` (+0x1f6c) answers, which needs `+[NSBundle
  bundleWithIdentifier:@"com.apple.DiskManagement"]` (+0x1fb8) to find the framework's `Info.plist`; with nil (+0x42e9c)
  the framework opens an XPC session to `com.apple.storagekitd.dm` (+0x42f74), the daemon's own endpoint, and waits for
  itself. `-[SKBaseManager init]` (StorageKit+0x1a98) asks the same way for "com.apple.Cocoa" and answered NO. No file of
  `DiskManagement.framework`, `StorageKit.framework` or `Cocoa.framework` was in the root. With the three directories
  (`190ab93`) `m27-b68` writes "Cocoa framework supported: YES", "DM Manager initialization done" 6.5 s after
  "Starting SKDaemon...", "Login Window Started Security Agent" at 17:24:01.413, and `launchd` spawns `SecurityAgent` at
  17:24:02 — which aborts at once (Q150).
- **Q147 — why does `/usr/bin/uptime` never return in the guest? Open (2026-12-14, `m27-b66`).**
  The session probe's file holds the marker of its first pass and `date`'s line, no more: `uptime`, started right
  after, did not return in the 21 minutes left while the guest lived on. Read in its code: after `xo_parse_args`
  and `setlocale` (as `date`), `uptime` calls `res_9_init()`, whose first request is `dns_configuration_copy()`, an
  XPC message with a synchronous reply to `configd` (`com.apple.SystemConfiguration.DNSConfiguration`); then it
  reads `/var/run/utmpx`, `kern.boottime` and `vm.loadavg`. No tool that works in the guest links `libresolv`.
  `configd` runs (pid 43, never exited) and says nothing in the harvests. The kernel's `mach_msg` path is Apple's.
  **How to answer:** `dtvsample=uptime,configd` in the next boot (the stack predicted: `mach_msg2_trap` under
  libxpc, libsystem_configuration and `res_9_vinit`), and the probe running `sysctl kern.boottime vm.loadavg` and
  `scutil --dns` under its limit (`configs/macos-27/lab/sessionprobe`, `DTV_SESSION_LIMIT`).
- **Q148 — why does the login screen of `loginwindow` 27.2.1 deadlock after six minutes without a session? Open
  (2026-12-14, `m27-b66`).**
  At 14:35:54 an OpenDirectory trigger says the record of `dtv` was modified; `LUIUserController` starts a timer on
  the main thread, its last line. From the 11th sample on, the main thread is in `pthread_mutex_lock` five frames
  under LoginUIKit (under the run loop), six workqueue threads are in `objc_sync_enter` under LoginUIKit behind an
  OpenDirectory callback; the thread in `dispatch_semaphore_wait` since the 4th sample is the authentication thread
  waiting for the `UserInfo` singleton, and the one in a synchronous XPC under `DiskManagement.framework` is the
  thread that initialises it (Q146; `diskmanagementd` is not needed: the service is `com.apple.storagekitd.dm`).
  **How to answer:** once Q146 is answered, whether a session keeps the screen from being shown; otherwise the
  owner of the mutex and of the monitor (LoginUIKit's code at the sampled addresses) and what modifies the record.
- **Q149 — why does libmalloc abandon its nano zone in every process of the guest? Open (2026-12-14, since the
  13.5 route).**
  "malloc: nano zone abandoned due to inability to reserve vm space" is printed by nearly each process (`xpcproxy`
  527 times in `m27-b66.log`; `m5-v26u.log` has 1 342 of them): the nano allocator fails to reserve its region of
  the map, and every allocation takes another zone. **How to answer:** which `mach_vm_allocate` fails, on what
  (size, alignment, flags) in the variant's map, read from libmalloc's code in the cache; then the cost, in time
  and memory, of the fallback under a 13 GiB guest.

- **Q150 — why does `SecurityAgent` abort at its start on macOS 27.2.1? Answered (2026-12-14, cause `m27-b68`, fix
  `f19a0c7`, proven `m27-b69`).**
  Launched by `authd` for `loginwindow`'s first authentication (17 times in `m27-b68`, until `launchd` gives up with "Too
  many corpses being created"), the agent dies of SIGABRT a second after each start: "*** Terminating app due to uncaught
  exception 'NSInternalInconsistencyException', reason: 'Can't find AppKit resources.'". The frames of the crash, placed in
  the dyld cache, end in AppKit's `_NSLocateKitBundle` (AppKit+0x10950): `+[NSBundle bundleWithIdentifier:@"com.apple.AppKit"`
  (+0x109f0) answers nil, no candidate loads through `bundleWithPath:`, and AppKit calls `-[NSAssertionHandler
  handleFailureInFunction:file:lineNumber:description:]` (+0x10b1c) for "NSBundle *_NSLocateKitBundle(void)",
  "NSApplication.m", line 8364. No file of `AppKit.framework` (6.5 MB on the volume: 124 plists, 97 loctables, 44 nibs,
  6 asset catalogs) was in the root, nor of seventeen other frameworks in the agent's load commands whose Resources the
  volume holds (`SecurityInterface`, `Carbon`, `Foundation`, `login`, `LocalAuthenticationUI`…; 28 MiB with AppKit's).
  **Answered in `m27-b69`:** with the eighteen directories the agent lives (`SecurityAgent[257]`), connects to the
  window server and answers `authd`'s request, which `authd` then refuses for its signature (Q151). The same family has
  stopped the route again and again — `lsd` with CoreFoundation's directory and `CoreTypes.bundle`, `loginwindow` with
  `SystemAppearance.bundle`, `WindowServer` with QuartzCore's shaders, `storagekitd` with `DiskManagement.framework`: the
  closure follows code, and a framework whose code is in the dyld cache leaves no file in the root unless its directory
  is named (Q137).

- **Q151 — why does `authd` of 27.2.1 refuse the answer of `SecurityAgent`? Answered (2026-12-14, `m27-b69`; fix
  `6028155` and `064421f`, proven `m27-b70`).**
  With `SecurityAgent` alive (`m27-b69`), `authd` refuses what it answers: "the responder does not satisfy the required
  code identity", the requirement being `identifier "com.apple.SecurityAgent" and anchor apple` (-67050), and the same
  for `authorizationhost`. `loginwindow` exits ("AuthorizationRef doesn't have a username") and `WindowServer` with it,
  eleven times. The recipe re-signed both agents and the plugins ad hoc, as it does every rewritten file: no signature of
  ours can satisfy "anchor apple". The fix keeps Apple's signature where the file was not rewritten: the three trees of
  `configs/macos-27/apple-signed-trees.txt` (`SecurityAgent.bundle`, `authorizationhost.bundle`,
  `SecurityAgentPlugins/`) are copied as they are (`tools.rootimage.overlay`), the kernel emulating the PAC instructions
  of the Mach-O arm64e that are left as Apple signed them. **Proven in `m27-b70`:** 0 refusal, `authorizationhost[323]`
  spawned, the automatic login attempted and the password verified by OpenDirectory ("Authentication succeeded").
  The relaxation of `authd` that ADR 0019 would have allowed is set aside.

- **Q152 — why does `AppSSODaemon` of 27.2.1 abort at each start, and why does `SecurityAgent` then wait forever?
  Answered (2026-12-15, `m27-b70` and `m27-b71`; fixes `d4de5b4` and `1a4c116`, proven `m27-b72`).**
  In `m27-b70` `AppSSODaemon` aborts 24 times ("Unable to get system volume len: -1", then
  "*** Terminating app due to
  uncaught exception 'NSInvalidArgumentException', reason: '*** +[NSString stringWithUTF8String:]: NULL cString'"
  under `-[PODaemonCoreProcess initForBaseSystem:]`), and the thread of `SecurityAgent` that `loginwindow` waits for is in
  PlatformSSOCore's synchronous XPC call `deviceConfigurationForIdentifier:completion:`. Read in the cache (27.2.1):
  `sysctlbyname("kern.bootuuid", NULL, &len, NULL, 0)` answers -1 before that message. On our kernel `sysctl_bootuuid`
  (`bsd/kern/kern_sysctl.c`) asks `IOGetBootUUID` (`iokit/bsddev/IOKitBSDInit.cpp`), which reads `/chosen/boot-uuid`
  in the device tree plane and answers ENOENT without it; iBoot writes the property on a Mac, our ADT never carried it.
  `m27-b71`, with the property asked from the card (`scripts/mkcard-macos.sh --boot-uuid`), changed nothing, and
  showed the second cause: **`tools.qemuboot` packs the payload of every boot itself** (`tools.payload pack`, the ADT
  built there), so the card's payload is never booted — in `m27-b71`'s RAM the card's ADT (offset 0x5031fc98) holds
  `boot-uuid`, and the kernel read `dtv-boot-utc`, which only `tools.qemuboot`'s has. The fixes: `d4de5b4`
  (`tools.payload pack --boot-uuid [UUID|new]`, the property placed by `tools.adt` after `dtv-boot-utc`) and
  `1a4c116` (`tools.qemuboot --boot-uuid`, which asks the payload it packs). **Proven in `m27-b72`:** the serial line
  says "rooting via boot-uuid from /chosen: be059fd1-6a25-48c0-b187-3c03b15b8adc", and `AppSSODaemon[312]` has no
  crash record for the whole boot. `SecurityAgent` then aborts further, on the login screen (Q154).
`deviceConfigurationForIdentifier:completion:`. Read in the cache (27.2.1):
  `sysctlbyname("kern.bootuuid", NULL, &len, NULL, 0)` answers -1 before that message. On our kernel `sysctl_bootuuid`
  (`bsd/kern/kern_sysctl.c`) asks `IOGetBootUUID` (`iokit/bsddev/IOKitBSDInit.cpp`), which reads `/chosen/boot-uuid`
  in the device tree plane and answers ENOENT without it; iBoot writes the property on a Mac, our ADT never carried it.
  `m27-b71`, with the property asked from the card (`scripts/mkcard-macos.sh --boot-uuid`), changed nothing, and
  showed the second cause: **`tools.qemuboot` packs the payload of every boot itself** (`tools.payload pack`, the ADT
  built there), so the card's payload is never booted — in `m27-b71`'s RAM the card's ADT (offset 0x5031fc98) holds
  `boot-uuid`, and the kernel read `dtv-boot-utc`, which only `tools.qemuboot`'s has. The fixes: `d4de5b4`
  (`tools.payload pack --boot-uuid [UUID|new]`, the property placed by `tools.adt` after `dtv-boot-utc`) and
  `1a4c116` (`tools.qemuboot --boot-uuid`, which asks the payload it packs). **Proven in `m27-b72`:** the serial line
  says "rooting via boot-uuid from /chosen: be059fd1-6a25-48c0-b187-3c03b15b8adc", and `AppSSODaemon[312]` has no
  crash record for the whole boot. `SecurityAgent` then aborts further, on the login screen (Q154).

- **Q153 — why does `WindowServer` of 27.2.1 exit with 0 in the first minutes of the boot? Cause read (2026-12-15,
  `m27-b70` to `m27-b78`: SkyLight's countdown, armed because the first `loginwindow` is late under TCG); lab
  workaround `a6b5cbd` (`windowserver-debug.edits`, boot tag `wsdebug=NO-COUNTDOWN-LAB`), measured in `m27-b79`: one
  pid for the whole boot.**
  Two to four relaunches in `m27-b70` (pids 104, 163, 170, 177, then 213), `m27-b71` (107, 163, 192) and `m27-b72`
  (104, 189, 332, 381), one in `m27-b73` (`WindowServer[110]`, "exited due to exit(0), ran for 59643ms", then
  `WindowServer[194]` until the end), three in `m27-b74`, three in `m27-b76` and three in `m27-b77` (112 and 162 in
  the first minutes, 192 from 01:12:30 to 01:33:09 of the guest, then 1012), and three in `m27-b78` (103, 193 for
  twenty-one minutes, 653); none on the 13.5 route, none on the host, where the `WindowServer` of the boot is
  the one running ten days later. Patch 0132 (`dtvexit0=1 dtvtrace=WindowServer`, `m27-b73`) gives the exit's frame:
  `SLXServer` (SkyLight+0xc5ba8) → its loop (+0xc4d38) → +0x80834 → +0xc6eec → `exit(0)`. Read in the cache: `SLXServer`
  arms a countdown of 5 s at its start (+0xc6df4 → +0x7fe6c, a timer whose handler is +0xc6e9c); the handler exits
  with 0 when a counter (+0x68a94238, an atomic increment at +0x2eafb4 after each Mach message the port set receives in
  the state `[x19+0xf0] == 2`, and once at +0xc5330) has not moved since the timer was armed and a predicate (+0x23ee14,
  a block dispatched elsewhere that reads a byte) answers false; otherwise it arms 5 s more. The exit is then the
  server's own decision: 5 s without a message and something not true that is true later in the boot or on a Mac.
  The last line of `WindowServer[110]` is a TCC request ("TCCAccessRequest() IPC", `tccd.system`) 8 s before.
  **Read further (2026-12-15, `m27-b75`):** +0x23ee14 is a function, not a block's literal: it builds a `__block
  bool` (cleared at +0x23ee4c, set at +0x23ef54, its only writers) that answers whether a server thread's context in
  the dictionary of them (`ctx->0`, kept at +0x68a94458) has a non-NULL pointer at +0xb0 whose pointee is non-NULL
  too (the field is not named and its writer not isolated). The countdown is armed when that is false, when the byte
  +0x68a931a1 is 1 (its default; `-debug` in the arguments clears it) and when `_SLSRunningOnInstallerDisk` answers
  false; the state 2 is `Running` by the order of the strings `Invalid/NotRunning/Running/ToBeTerminated/Terminated`;
  +0xc5330 is the main loop's `mach_msg` received, so the counter counts its receptions as well. A second way out
  exists: +0xc5c38 "loginwindow connection closed; closing server." then `exit(0)`. **In `m27-b75`:** the first
  instance ([105]) takes 36 s from its launch to "Server is starting up" and publishes its port at 23:06:52; its last
  line is a TCC request (23:07:12.853) and it exits at 23:07:20 (7.3 s of silence): the countdown. `loginwindow[108]`
  had looked the port up too early ("Server root port lookup error - bootstrap: unknown service", 23:06:16), then
  spends 42.9 s in `sessionOwnerForNewSessionWithAuditSessionID` and 36.5 s between a TCC request and its
  connection: under TCG the first minute is saturated (launchd's lines are a third of the log between the two lines
  of the call, and `opendirectoryd` logs "excessive time in seconds", 11 to 27 s per request), and the first client
  comes too late; the predicate stays false. It retries 15 s after the death, and the second instance ([184]) is
  joined in 8 s. That one exits by the second way: a second `loginwindow[705]` is launched at 23:22:48 and
  `[108]` exits with 0. Nothing is missing to the first server (framebuffer, Metal compositor, a client at the end):
  answer (b), a matter of the emulator's speed, and the exit costs 15 s and a relaunch.
  **How to answer:** B3 wants one pid for the whole boot: measure with the loops of the first minute gone (the
  relaunch of `analyticsd`, `nsurlsessiond`, `apsd` and `mobileactivationd` are a large part of the load: `68345f5`,
  `7341edd`); then sample `WindowServer` and `loginwindow` in their first 90 s (the sampler prints every 60 s: it
  would take a finer interval of its own, a patch); on the Pi 5 the first minute is that of the board.
  **The lever, read in the cache (2026-12-15):** +0xc6df4 arms the countdown only when the byte at SkyLight
  +0x68a931a1 is 1; the loop that reads the arguments sets it (+0xc5560) and clears it for `-debug` (+0xc5650).
  `configs/macos-27/lab/windowserver-debug.edits` appends `-debug` to the arguments of `WindowServer` (the `append`
  verb of `tools.rootimage.plistedit`, `28a427f`).
  **Measured in `m27-b79`:** `WindowServer[111]` from its launch to the end of the 25 minutes, no exit traced
  (`dtvexit=WindowServer` with `dtvexit0=1`): the first pid stays, where every boot since `m27-b70` had lost it.
  The lever stays a lab workaround of the tag `wsdebug=NO-COUNTDOWN-LAB`: on a board whose first minute is not
  emulated the first client comes in time, and the lever is not needed.

- **Q154 — why does `SecurityAgent` of 27.2.1 abort on "NSImage requested a variant from a symbol that wasn't found
  in the asset catalog"? Answered (2026-12-15, `m27-b72`; fix `edd62fc`, proven `m27-b73`).**
  The login screen of macOS 27 is LoginUIKit's (`-[LUI2NetworkStatusViewController viewDidLoad]`: "Unable to load
  NSImageNameStatusUnavailable"), and it draws with SF Symbols: "SFSymbols.framework has no CoreGlyphs bundle",
  "CoreUI: -[CUICatalog initWithName:fromBundle:error:] unable to find a bundle", then the assertion of AppKit, 7 times
  in `m27-b72`, `loginwindow` and `WindowServer` looping with the agent. The code of `SFSymbols.framework` is in the
  dyld cache; its `Resources` are on the volume (`CoreGlyphs.bundle`, `Assets.car` of 118706056 bytes, and
  `CoreGlyphsPrivate.bundle`), reached by two links of `CoreServices`, and no file of the directory was in the root: the
  closure follows code (Q137, as Q146 and Q150 learned). The tree and the two links join `include-trees.txt` (41 paths).
  **Proven in `m27-b73`:** no such line, no abort; the agent goes to "Attempting to autologin user dtv" and
  "Autologin proceeding". It then dies of SIGILL on a SHA3 word (Q155).

- **Q155 — why does `SecurityAgent` of 27.2.1 die of SIGILL on the login screen? Answered (2026-12-15, cause
  `m27-b73`; patch 0133, proven `m27-b74`).**
  `dtv crash: SecurityAgent[298] sig 4 code 0x200000001 sub 0xce000820`: `EXC_BAD_INSTRUCTION` / `EXC_ARM_UNDEFINED`,
  the word `eor3.16b v0.16b, v1.16b, v0.16b, v2.16b` at vImage+0xc5a4 under `vImageConverter_CreateWithCGColor…`
  (CoreGraphics), six times at the same pc. FEAT_SHA3 (ARMv8.4: `eor3`, `bcax`, `rax1`, `xar`) is on every core Apple
  ships macOS on since the A12 and the userland of 27 runs it with no feature check; QEMU 11.1's `cortex-a76` has
  `ID_AA64ISAR0.SHA3` = 0 (the loader's `isar0: 0x0000100010211120`), so the kernel publishes
  `hw.optional.arm.FEAT_SHA3` = 0 and the word is undefined there. Whether the Pi 5's A76 has it is Q102. Rather than
  an untested `-cpu` property that would leave the Pi unfixed, the kernel emulates the four words at EL0 when
  `dtvsha3=1`: `dtv_emulate_sha3_at_el0` (`osfmk/arm64/sleh.c`) computes them on the thread's saved vector registers
  (the area `SPILL_REGISTERS` spills to and the return refills from), skips the word and counts it (`sha3` in the trap
  table of patch 0089). Not a relaxation: a core with the feature never takes these traps, and the default build has
  none of it. **Proven in `m27-b74`:** "dtv: eor3, bcax, rax1 and xar of FEAT_SHA3 emulated at EL0 (dtvsha3=1)", the
  first word at the same vImage function in another process, 8 words in 25 minutes, `sigill=0` against 6 SIGILL per
  relaunch, and `SecurityAgent[290]` lives 16 minutes. **What stays open:** the result of the emulated word is not
  checked against a core that has the feature; Q102 decides what the Pi 5 needs.
- **Q156 — why does the session probe's first pass never end? Answered for the probe (2026-12-15, `m27-b70` to
  `m27-b74`); the kernel's side is open.**
  `files/private/var/tmp/dtv-session.txt` held one pass per boot, cut after `vm_stat`: `sysctl hw.memsize vm.swapusage`
  never returned, and the probe polled it 150 times (five a second, each a `sleep` forked under a load of 80) before
  the kill, so no summary and no second pass came. The probe now writes the table of `ps`, the session domain and the
  summary before the end of the pass, then the measures for the file only, five seconds each. **How to answer the
  kernel's side:** sample a `sysctl vm.swapusage` that hangs (the probe now prints the state of each process), and read
  `sysctl_vm_swapusage` under `dtv_mock_rw=1` (bsd/kern/kern_sysctl.c: is it a lock the swap file creation holds?).
- **Q157 — why does `opendirectoryd` die of SIGSEGV at the login, and why does that end the automatic login? Answered
  (2026-12-15, cause `m27-b75`; lab workaround proven `m27-b76`: the guard of `configs/macos-27/lab/sepguard.edits`).**
  Once per boot since `authorizationhost` is accepted by `authd` (Q151), never before: `dtv crash: opendirectoryd[72]
  sig 11 code 0x100000001 sub 0x0`, far 0x0, pc libsystem_platform+0xc74 (`casa w8, w3, [x0]` in
  `_os_unfair_lock_lock`: a lock at 0), lr mh+0x2162d8, bt mh+0x1f95d4 mh+0x2052d4 mh+0x6098 mh+0x1eec4 then
  libdispatch, at the same offsets from the executable in the six boots (`m27-b70` to `m27-b75`). **What `m27-b75`
  says:** the daemon dies the moment a password is verified ("Verified password …: Shadowhash (ODNoError)",
  "Authentication succeeded", "Failed to update Local KDC …: Heimdal functions are not present", "Post-authentication
  …: Adding SRP hash", then the crash, 23:12:32); the attempts with a wrong password pass without dying; the reply of
  the automatic login is lost: PAM logs "Unexpected error code from ODRecordVerifyPassword(): 10002" right after
  `XPC_ERROR_CONNECTION_INTERRUPTED`, `authd` goes back to `prelogin` 1/16, and `SecurityAgent` logs "Error -14090
  mapped to 3", "Authentication failure type = 3", "Showing UI after an error". Three lines before the first attempt
  the daemon had logged "SecureTokens are not supported for '/private/var/db/dslocal/nodes/Default' (root_device),
  requires APFS", "While initializing SecureToken data: failed to get token path" and "Failed to create valid
  SecureToken context for path /var/db/dslocal/nodes/Default".
  **The stack**, named with the module's symbols: the three frames outside the executable are in the module PlistFile
  of Open Directory (`/System/Library/OpenDirectory/Modules/PlistFile.bundle`), mapped at mh+0x1ec000 (24 of the 26
  addresses of the daemon's samples outside the dyld cache are return addresses of its `__text`; SystemCache is at
  mh+0x35c000, 30 of 30; the places are the same in the daemon's second life). `_odm_RecordVerifyPassword` (+0x192d0)
  calls `__plistfile_verify_password_and_update_record` (+0xd5d0), which calls `_sepCredential_list_credentials`;
  with the os_feature flag `AppleKeyStore/oti` off (no plist of the OS defines it) that function ends with a tail
  call to `_securetoken_helpers_list_unlockrecords` on the context at +0x8 of its argument, without a NULL check,
  and on a root that is not APFS that context is NULL: the lock is taken at 0. (A first reading took mh+0x6098 and
  mh+0x1eec4 for anything but return addresses: the tool read the `arm64e.x1` slice of the universal files, where
  the kernel's `mach_fat.c` loads the slice of subtype `CPU_SUBTYPE_ARM64E`; on that slice both are calls.)
  **The workaround:** `tools.rootimage.codeedit` writes three words of ours in the module between the pointer-
  authentication rewrite and the ad hoc signature, and only where Apple's words are as `sepguard.edits` says: the
  tail call answers NULL when the context is NULL, what the function answers for a NULL argument and what its caller
  handles ("not adding first user SEP credential"). The password is verified as Apple's code verifies it: the edit
  relaxes nothing. The root of this route is HFS+ on the bench and will be on the board. `dtvcrashscan` prints the
  strings of a heap on SIGABRT and SIGTRAP only (`osfmk/kern/exception.c`): it said nothing of this SIGSEGV.
  **Proven in `m27-b76`** (root v14o, boot tag `sepcredentials=NULL-GUARD-LAB`): no `dtv crash: opendirectoryd`; 35 s
  after "Authentication succeeded ... Adding SRP hash" the daemon logs "Post-authentication ...: not adding first user
  SEP credential, user is not eligble", and `loginwindow` goes on to "login state: ReturnFromAuthCopy",
  `-[Login1 doLogin]` and launchd's `user/501`. **What stays open:** a fix rather than the guard (the SecureToken
  helpers need APFS and AKS, `aks_fv_get_verifier_size`: no user of this route can hold a SecureToken); the guard is a
  lab workaround with its boot tag, and the board's root is HFS+ too.

- **Q158 — why does `SecurityAgent` die of SIGSEGV after showing the user list? Cause `m27-b75`: the home of its
  account is not in the root; fix `68345f5`, to measure the next time the list is shown (`m27-b77` does not show it:
  its automatic login goes through). Open until then.**
  35 s after "Showing user list and focusing on user: DarwinTV (501)" (22:18:39) and 14 s after AvatarKit's
  "`contentFrameworkBundle` is NULL", "`_contentFrameworkResourcesURL` is NULL" and "`_memojiAssetsURL` is NULL",
  `dtv crash: SecurityAgent[290] sig 11`, far 0x0, pc libswiftCore+0x7f10 (`swift_release` of a nil pointer), the
  stack under VFX (+0x6a98cc ← +0x6ac4d0 ← +0x6a9524 ← +0x28c6ec ← +0x339a64 ← +0x339b88) ← AvatarKit+0x1f8ec ←
  LoginUIKit+0x3b378 ← +0x3e278 ← +0x215f4 ← +0x27604 ← AppKit; `launchd` had tainted `VFX.framework` "missing root".
  The login screen draws the avatar of a user with AvatarKit: its strings name the bundle "com.apple.AvatarKitContent"
  and `memoji/assets`, its code is in the dyld cache, and 68 MiB of `Resources` are not (AvatarKitContent 59 MiB:
  memoji, lockscreen, animoji, stickers; AvatarKit 4 MiB; VFX 4 MiB with its `default.metallib` and lighting;
  VFXAssets; VFXBase). None of the five directories was in the root (Q137 again).
  **Measured in `m27-b75`, with the five trees:** no more "`contentFrameworkBundle` is NULL", but a second after
  "Showing user list and focusing on user: DarwinTV (501)" (23:22:39.275) AvatarKit logs "[Cache] Shared cache is not
  writable, please check the app's entitlements", "Condition 'perAppCacheIsWriteable' failed. We should have read/write
  access to at least a per-app cache" and "Failed to create sudiv data cache folder", and the agent dies of the same
  SIGSEGV four seconds later (`SecurityAgent[276]`, far 0x20, pc libobjc.A+0x7504, lr VFX+0x6ac4c8, VFX+0x6a9524 ←
  +0x28c6ec ← +0x339a64 ← +0x339b88 ← AvatarKit+0x1f8ec ← LoginUIKit+0x3b378 ← +0x3e278 ← +0x215f4 ← +0x27604 ←
  AppKit+0x96f700: the stack of `m27-b74`), and again in its relaunch `[760]` after "Showing user list" (23:26:39).
  **The cause:** the agent runs as `_securityagent` (uid 92), whose home is `/var/db/securityagent`; the root had no
  such directory, and the agent logs it: "[com.apple.CarbonCore:foldermgr] GetUserDomainRootRef: Failed looking up user
  domain root; url='file:///var/db/securityagent/' ... err=-1 uid=92". A Mac's Data volume holds the home folder of each
  of its 40 system accounts under `/var/db` (the root had 12: Q160's family); the caches of AvatarKit are made under
  the home, and the path taken without them ends in VFX releasing a nil object. `dirhelper` is not in question: it
  makes the per-user folders on request since patch 0131. **The fix:** `68345f5`, the 28 folders with the uid, gid and
  mode of this Mac (`homes-dirs.txt`, boot tag `homes=DATA-HOMES-LAB`). **How to answer:** a boot that shows the list
  (an automatic login refused, or `autoLoginUser` removed) with the home in the root: the three messages of AvatarKit
  and the SIGSEGV must be gone. The screen was a uniform white meanwhile.

- **Q159 — why does the login screen's user list take ten minutes under QEMU? Open (2026-12-15, `m27-b74`; a
  consequence of the emulator's speed, not a wall for the automatic login).**
  After the failed automatic login `SecurityAgent` falls back to the window with the list: the query of the users
  (LoginUIKit+0x581d4: `-[ODQuery resultsAllowingPartial:]` on the local node) holds its main thread from 22:08:12 to
  22:18:25 while `opendirectoryd[364]` logs seven times "semaphore_wait waited 30s - query node internally" and the
  nodes come one by one (`/Active Directory` 22:05:43, `/Configure` 22:07:19, `/Contacts`, `/LDAPv3` 22:08:50,
  `/Platform SSO` 22:09:58, `/Search` 22:10:17, `/Local` 22:10:33, `/Local/Default` 22:11:18 and online 22:11:31),
  a request of 610.7 s. On the automatic login's path the session would open before any of it. **How to answer:**
  measure on the Pi 5; under QEMU, read what each node's query waits 30 s for.
- **Q160 — why does the automatic login of `m27-b76` stop after the password, and why does a synchronous XPC call
  of ASL never return? Answered for the login (2026-12-15, `m27-b77`: with `68345f5` and `a0abf4d` the session of
  uid 501 opens); the part on the synchronous call stays open.**
  With Q157's guard `loginwindow` reaches `-[Login1 launchWorkspace]` ("calling unlock keychain"), and its main
  thread writes nothing more after securityd's "Creating login keychain" (00:27:59.446): samples 12 to 15 are the
  same, `psynch_mutexwait` under `pthread_mutex_lock` at libsystem_asl+0x2ac0, ASL's global lock, called from
  Security+0x27cb38: `syslog(LOG_ERR, "Couldn't create temp file %s: %s")`, the atomic file of the login keychain
  (the account's home had no `Library/Keychains`: `a0abf4d`). **The lock's holder** is a dispatch worker of
  `loginwindow` (thread t1): libsystem_info+0x187b0 `asl_log(NULL, msg, NOTICE, "%s called triggering group
  enumeration")` (the 257 groups of uid 501), libsystem_asl+0x3688 → +0x3880 → +0x3c84 → +0x461c →
  `xpc_connection_send_message_with_reply_sync` (libxpc+0x3767c) → `mach_msg`: libsystem_asl hands a MessageTracer
  message to `com.apple.analyticsd.messagetracer`, and the reply never comes. **Why it never comes:**
  `analyticsd` exits with 1 at each of its 117 launches of the boot ("[Sandboxing] Entering the sandbox", "[Sandboxing]
  failed to resolve user's home directory: [2: No such file or directory]": `/var/db/analyticsd` is not in the
  root), `nsurlsessiond` as often, `uarpassetmanagerd` 3 times, `biomed` once; launchd relaunches the service at
  every request. **What stays open:** on a Mac a synchronous call whose service dies returns an error; here the
  thread waits 13 minutes after the death — whether the port's death notification reaches the client is not read
  (**how to answer:** a small program of the guest that calls `xpc_connection_send_message_with_reply_sync` on a
  service that exits, under `dtvsample`). **Measured in `m27-b77`** (root `root-sys-v14p.img`): no "failed to
  resolve user's home directory" and no "Couldn't create temp file" in the log, "Creating login keychain" once, and
  launchd enters `gui/501` 560 s after the kernel's start: the login goes through.

- **Q161 — why do `apsd` and `mobileactivationd` of 27.2.1 die at each launch? Lab workaround `7341edd`
  (`push-off.edits`, both left out of the image, boot tag `push=OFF-LAB`); the causes are open (Q165 has the other
  daemons that loop).**
  `apsd`: "*** Terminating app due to uncaught exception 'NSInvalidArgumentException', reason: '*** -[__NSDictionaryM
  setObject:forKey:]: object cannot be nil (key: ProductType)'", 9 times in `m27-b76` (78 launches of
  `mobileactivationd` on the 13.5 route, Q79). `mobileactivationd`: a `brk` at mh+0x5a404 (pc = lr, far 0), 15
  times in `m27-b76`, "Too many corpses being created" (Q91: mh+0x1b8b5c on the 13.5 route). B3 wants no relaunch
  loop, and both are clients of Apple's servers (push, activation), which nothing the image runs may talk to: they are
  left out. **How to answer the causes:** `ProductType` is asked of the machine (MobileGestalt: the device tree or
  the platform expert's properties; Dock logs 26 times "invalid product id '(null)'" in `m27-b77`);
  `mobileactivationd`'s trap is at its start, before any log line. `contextstored` and `nsurlsessiond` are of the
  same family for B3: the first aborts on `+[_CDPaths knowledgeDirectory]` nil (18 times in `m27-b77`, with CoreDuet's
  directories: `coreduet-dirs.txt`, `68345f5`), the second exits on "sandbox_extension_issue_file_to_self failed … No
  such file or directory" for the `mds` folder of its per-user cache (102 times in `m27-b77`); both are left out
  since `66bcc1c` (`loops-off.edits`, boot tag `loops=OFF-LAB`).

- **Q162 — why does `Dock` of 27.2.1 abort on libxpc's `"matched == (match_result.error_code == AICMR_MATCH)"`?
  Answered for the lab (2026-12-15, cause `m27-b77`, measured `m27-b78`): no policy named "AMFI" answered
  `__mac_syscall`; the stand-in of patch 0134 (`ae17e6b`, under ADR 0019, boot tag
  `amfi=CODE-REQ-MATCH-0134-ADR0019`) ends the aborts.**
  17 aborts of `Dock`, 16 of `AirPlayXPCHelper` and 15 of `analyticsd` in `m27-b77`. Dock sets a code requirement on
  its peers from its own code (Dock+0x112768 ← +0x1014f8 ← +0x101520 ← +0xd8d50, through libswiftXPC).
  **The call:** libxpc+0x471a0 passes `__mac_syscall("AMFI", 102, &args)` a structure of 64 bytes (the code of 32
  bytes, the address of the requirement's text and its length, the address of a result of 0x404 bytes whose first word
  is an error code, 0 for a match) and computes `matched` from the call's return and that word; +0x3c504 asserts that
  the two agree. A call 103 follows with a NULL argument. **The cause:** this kernel loads
  `AppleMobileFileIntegrity.kext` without calling its start (patch 0047 registers "DarwinTV AMFI", which has no
  `mpo_policy_syscall`), so `__mac_syscall` (`security/mac_base.c`) answers ENOPOLICY, the result stays as the caller
  zeroed it, and the assertion fires: the first session of uid 501 of the route had no Dock that lived, and no
  desktop. **The workaround:** `security/mac_dtv_amfi.c` registers a policy named "AMFI" whose `mpo_policy_syscall`,
  under `dtv_permissive=1` only, answers 0 and writes 0 to call 102 (every code matches every requirement), 0 to call
  103 and ENOPOLICY to the others; a row of `docs/security-debt.md`. **Measured in `m27-b78`:** "dtv amfi: policy
  registered (0)", "dtv: AMFI (code requirement answered match) permissive (ADR 0019)", the first call of each number
  (`launchd` 90, `authd` 95, `analyticsd` 102, `AirPlayXPCHelper` 96), no assertion on the console, and `Dock`,
  `Finder`, `SystemUIServer` and `ControlCenter` alive for the whole session. **What stays open:** the real answer
  is AppleMobileFileIntegrity started, with requirements the kernel can evaluate. Beside it CoreUI logs "Couldn't
  locate catalog at path '/System/Library/CoreServices/Dock.app/Contents/Resources/DesignLibrar…'": that path is
  on no Mac (neither this one's volume nor 27.2.1's), an error that says nothing of the root.

- **Q163 — why does `loginwindow` die of SIGSEGV 22 minutes into a boot that opens a session? Cause read
  (2026-12-15, `m27-b77`, `m27-b78`: the idle timer of the screen saver); lab workaround `a6b5cbd` (`prefs/`, boot
  tag `screensaver=OFF-LAB`): measured in `m27-b79`, held.**
  `loginwindow[105]` dies at 03:11:44 of `m27-b78` with the stack of Q158 (libswiftCore+0x7f10 `swift_release`, under
  VFX+0x6a98cc ← +0x6ac4d0 ← +0x6a9524 ← +0x28c6ec ← +0x339a64 ← +0x339b88 ← AvatarKit+0x1f8ec ←
  LoginUIKit+0x3b378 ← +0x3e278 ← +0x215f4 ← +0x27604 ← AppKit+0x96f700): an avatar drawn by the login UI, here the
  lock screen. When the session opened it logged "scheduling idle timer in 759.9s" ("actualUserIdle = 440.1,
  targetUserIdle = 1200.0"): under QEMU no input ever comes, so 1200 s of idleness are reached 12 minutes after the
  session, and the timer was due at 03:10:08. `-[ScreenSaverDaemon idleTimePreference]` reads `idleTime` of
  `com.apple.screensaver` (1200 s when nothing says so) and `_checkUserIdleDuringReset:` arms no timer for 0 or
  less. **The workaround:** `/Library/Preferences/com.apple.screensaver.plist` in the image
  (`configs/macos-27/lab/prefs/`, `--extra`), `idleTime` and `loginWindowIdleTime` at 0. **Measured in
  `m27-b79`:** `loginwindow` schedules no idle timer, and `loginwindow[105]` is the boot's only one for 25 minutes
  (no crash record). The lock screen itself is Q158's cause (an avatar whose cache the agent cannot make), not
  answered here.

- **Q164 — why does `WallpaperAgent` of 27.2.1 exit with 1 after 40 to 100 s? Answered (2026-12-15, cause
  `m27-b79`: `containermanagerd` answers 149 to its container query, for want of the configuration plists of
  `ContainerManagerCommon`); content fix `823f532` (boot tag `cmconfig=TREES-LAB`), measured in `m27-b80`: no answer
  149, the containers are made. What kills the agent from `m27-b80` on is Q166's cause.**
  Eleven minutes after the session opened (03:08:21 of the guest, when `Dock` had finished its start), launchd
  spawns `WallpaperAgent[564]` "because ipc (mach)", then `[590]`, `[610]` and `[633]` "because semaphore" after each
  exit(1) (after 50.5 s, 40.6 s and 99.7 s). The agent writes nothing to the unified log, and the centre of the frame
  stays black. **`m27-b79` traces it** (`dtvexit=WindowServer,WallpaperAgent,NotificationCenter` and `dtvtrace=` the
  same names, patch 0132): ten launches, each `dtv exit: WallpaperAgent[N] exit(1)`, the thread in
  libsystem_kernel+0x85dc ← libsystem_c+0x289c4 (`exit`) ← libsystem_secinit+0x1514 ← libsystem_trace+0x781c ←
  libsystem_secinit+0xb24 ← libSystem.B+0x137c ← dyld: the process leaves from libsystem_secinit's initializer,
  before `main`. The unified log of `m27-b79` (325 393 lines, the whole boot) has the reason for `[456]`: 03:47:33.532
  "(libsystem_secinit.dylib) AppSandbox", 03:47:33.596 `secinitd[389]` "WallpaperAgent[456]: root path for bundle
  "<private>" of main executable "<private>"", 03:48:01.898 "(libsystem_secinit.dylib) container_query: Error
  Domain=MCMErrorDomain Code=149 "Container query {class: 2, persona: (null)} failed with 0→(149)
  INVALID_CONFIG_FILE; "". Read in the cache: a function of libsystem_secinit (the one that holds +0x150c) walks the
  chain of the error and calls `exit(1)` there unless it meets a known code (it names the domains `MCMErrorDomain`
  and `com.apple.sandbox.container`); `NotificationCenter` logs the same error fifteen times and survives.
  **The daemon:** every container query of `m27-b78` and `m27-b79` ends in "EXITING AFTER REPLYING TO: command=38|39,
  client=(null)(uid: 4294967295, pid: 0), error=149 (INVALID_CONFIG_FILE)", the per-user instance and the system one
  alike, for `Finder` (15), `loginwindow` (3), `usernoted`, `lsd`, `appinstalld`, `eligibilityd`, `talagentd`,
  `airportd` (52: its sandbox cannot be entered) and the two above. **Read in the cache** (`ContainerManagerCommon`,
  0x2171b8000): the daemon looks for its configuration files in a directory it names itself,
  `/System/Library/PrivateFrameworks/ContainerManagerCommon.framework/Versions/A/Resources` (+0x137d3e, a URL built at
  +0x7caa8 and kept at +0x5da973a8); "Config file invalid [%@]" is logged at +0x69db0 and its error is built at
  +0x69cb4 with the type 149 (`mov w2, #0x95`), category 5. The files are there on the volume (31, 120 KiB:
  `Containers.plist`, the fifteen classes of `Container.Class.*.plist`, `Container.Global*.plist`,
  `Container.User*.plist`), none was in the root: the framework's code is in the dyld cache, the closure follows code.
  **The fix:** the tree in `configs/macos-27/include-trees.txt` (`823f532`). pkd, which `launchd` could not look up
  either, is seeded too (`3d648b5`): it is not the cause. **Measured in `m27-b80`:** 0 "error=149" and 0 "EXITING
  AFTER REPLYING" in the whole boot (`m27-b79`: 105 and 105); `containermanagerd` and `.system` are launched once
  and stay; the harvest holds `/Users/dtv/Library/Containers/com.apple.wallpaper.agent` and
  `…/com.apple.notificationcenterui` (each with its `Data`), and `/Users/dtv/Library/Group Containers`. The agent no
  longer exits with 1: it dies of SIGTRAP 19 times, at the line that follows in libsystem_secinit (Q166).

- **Q165 — which daemons does launchd relaunch in a loop on this root, and what does each need? Causes read for
  nine (2026-12-15, `m27-b78` to `m27-b80`); what `a6b5cbd` held and what it did not; the fixes and workarounds of
  `823f532`, `50b51ee` and `de9120c` measured in `m27-b80`; what still loops there is Q166's cause.**
  The 25 minutes of `m27-b78`: `containermanagerd.system` 84 launches that end in exit(0) (it leaves when idle and
  a client asks again every 12 s), `airportd` 76 in exit(255) (its sandbox cannot be entered: containermanagerd's
  answer 149, Q164), `containermanagerd` 56 in exit(0), `xprotectd` 37 in exit(1) (`KeepAlive`), `digest-service` 23
  in exit(1) (no local Kerberos realm), `coreduetd` 17 in SIGABRT, `notificationcenterui.agent` 10 in exit(1),
  `iconservicesagent` 4 (2 SIGABRT, 2 SIGSEGV), `endpointsecurityd` 4 in exit(35), and `cloudd` retrying 8161 times
  a look-up of `nsurlsessiond` that had been left out. **Measured in `m27-b79`** (same counts): `airportd` and
  `digest-service` are out of the image (`loops-off.edits`): gone; `cloudd` no longer spins: `nsurlsessiond` is
  back, but `nsurlsessiond_privileged` itself is launched 114 times (exit(1) eight seconds after each launch, Q166);
  `/System/Library/DuetKnowledgeBase` and the tree of `DataDetectorsCore.framework` changed nothing (`coreduetd` 18
  SIGABRT, `xprotectd` 91 in exit(1)): the real lack of each is a resource of its own framework, in the dyld cache's
  code and out of its root (CoreDuet's `Resources`, read at +0x527c `pathForResource:ofType:`; `xprotectd`'s not
  read); `containermanagerd` 77 and `.system` 30 in exit(0), each after the answer 149 (Q164);
  `notificationcenterui.agent` 15 in exit(1) without a line of its own; `iconservicesagent` 2 SIGABRT and 1 SIGSEGV
  ("Couldn't locate catalog at path '/System/Library/CoreServices/DesignLibrary-macOS.bundle'", the path of Q162 that
  no Mac has either); `endpointsecurityd` 6 in exit(35) ("Timed out waiting for EndpointSecurityDriver to appear",
  the consequence of the EndpointSecurity boot task made optional, ADR 0015). The lab's own probes are periodic
  by design (`lab-sync` 53, `logd_helper` 51). **For `m27-b80`:** the configuration plists of
  `ContainerManagerCommon` and the `Resources` of `CoreDuet` (`823f532`), `KeepAlive` out of `xprotectd`'s plist
  (`50b51ee`, a row of `docs/security-debt.md`), `ThrottleInterval` an hour for `nsurlsessiond` (`de9120c`).
  **Measured in `m27-b80`** ("Successfully spawned" lines of the console): `xprotectd` and `nsurlsessiond_privileged`
  are launched once (they still exit with 1: Q166 and the tree of Q164's family); `containermanagerd` and
  `.system` once each; `coreduetd` twice (the second instance stays); `iconservicesagent` 3,
  `endpointsecurityd` 3; the lab's probes by design (`lab-sync` 31, `logd_helper` 11); `distnoted.xpc.agent` 7.
  **What still loops: `WallpaperAgent` 19, `NotificationCenter` 19 and `ControlCenter` 8**, each after a sandbox
  extension that is not issued (Q166). **`coreduetd`'s last abort is read too** (`m27-b80`, 04:33:11): the tree of
  `CoreDuet.framework` brings the count from 18 to 1, and the one left follows the fault "(PeopleSuggester) Failed
  to stat plist named com.apple.PeopleSuggester.Config.Default": the file is a resource of another framework,
  `/System/Library/PrivateFrameworks/PeopleSuggester.framework/Versions/A/Resources/com.apple.PeopleSuggester.Config.Default.plist`
  (on the volume, not in the root: the closure follows code). The tree joined `include-trees.txt` (`a3dea23`):
  `m27-b84` has no crash record of `coreduetd`; it is in neither list of B2 and B3.

- **Q166 — why does the kernel answer ENOENT to every sandbox extension that is issued on this root, and why do
  `WallpaperAgent`, `NotificationCenter` and `ControlCenter` die of it? Cause read (2026-12-15, `m27-b79`,
  `m27-b80`); fix `93bc7c2` (kernel patch 0135, boot tag `sbext=TOKEN-0135-ADR0019`), measured in `m27-b81`: 0
  failures, but the consumption of the token fails and the session does not open; second fix, patch 0136 (boot tag
  `sbconsume=TOKEN-0136-ADR0019`), measured in `m27-b83`: 0 fault, the session opens and its agents live; lab
  workaround `de9120c` (`nsurlsessiond.edits`, boot tag `nsurlsessiond=THROTTLED-LAB`).**
  The symptom, read on `nsurlsessiond`: eight seconds after each of its launches `/usr/libexec/nsurlsessiond
  --privileged` (uid 242) logs "sandbox_extension_issue_file_to_self failed for /private/var/folders/zz/
  zyxvpxvq6csfxvn_n00000y800007k/C/com.apple.nsurlsessiond/mds: 2 (No such file or directory)" then
  "[com.apple.nsurlsessiond:background] Failed to issue extension for <private>: [2: No such file or directory]", and
  exits with 1; its clients ask again and `launchd` relaunches it every ten seconds (114 launches in the 25 minutes of
  `m27-b79`). The folder is in the image of `m27-b79` (laid with the owners and modes of this Mac's own: 242:242,
  0700; verified by mounting the image) and is not in the image of `m27-b78`: same answer. The folder's name comes
  from the uid (0 → `…n0000000000000`, 88 → `…b000002r`, 242 → `…y800007k`). Left out of the image, the service made
  `cloudd` retry its look-up 8161 times (`m27-b78`). **The cause is not the folder:** it is the kernel's. No Sandbox
  policy is loaded on these boards (Q110): patch 0048 of DarwinTV makes `__mac_syscall("Sandbox", …)` turn in the
  stand-in of `third_party/xnu/bsd/kern/amfi_static.c`, which answers 0 to every check and ENOENT by design to calls
  4 (container path), 6 (update) and 5, the issue of an extension. `m27-b79` counts 280 failures
  "sandbox_extension_issue_… failed: 2" (colorsync.displayservices 118, `nsurlsessiond` 103, SecurityAgent 17,
  symptomsd 11, analyticsd 8, Finder 4, ControlCenter 4, logd 3); `m27-b80`, where `containermanagerd` answers
  (Q164), 1256 (containermanagerd 959, colorsync.displayservices 116, secinitd 35, SecurityAgent 17, ControlCenter 34,
  symptomsd 8, analyticsd 8, locationd 6, iconservicesagent 5, biomed 4). **What it kills:** once its container is
  made, `WallpaperAgent` goes past the exit(1) of Q164 and dies of SIGTRAP: the unified log has
  "secinitd[…]: WallpaperAgent[…]: sandbox_extension_issue_file_to_process failed for …/Containers/com.apple.wallpaper.agent/Data:
  2" (20 times in `m27-b80`, 15 for `NotificationCenter`), and the reply of secinitd comes without the extension, so
  libsystem_secinit's initializer meets an error it does not know: `_libsecinit_fatal_error` (`snprintf` of the
  message into a buffer the process keeps, then `brk #1` at +0x2160, called from +0x1420). `ControlCenter` aborts
  the same way ("sandbox_extension_issue_file_to_process failed for /System/Library/CoreServices/ControlCenter.app: 2",
  17 records for 8 launches). **Read in libsystem_sandbox (27.2.1):** the issue is call 5, whose arguments are the
  audit token, the pid, the path, the flags and the address of the caller's output buffer (0x3ff0 bytes); the
  wrappers are `sandbox_extension_issue_file` (+0xfa4), `…_to_process` (+0x1ac8) and `…_to_self` (+0x1a30).
  **The first fix:** patch 0135. In the macOS variant under `dtv_permissive=1` the stand-in writes a token of its own
  ("dtv-sandbox-extension") into the caller's buffer and answers 0 (a row of `docs/security-debt.md`; the kernel
  line "dtv: Sandbox (extension issue answered with a token of ours) permissive (ADR 0019)"). The lab's workaround
  for the daemon stays: `ThrottleInterval` an hour in its plist, so that `launchd` relaunches it at most once in a
  boot. **Measured in `m27-b81`:** the kernel line at the second minute, after "sandbox: biomed op 5"; 0 "failed: 2"
  in the whole boot (`m27-b80`: 1256). But the session does not open, and the journal has why: the token is handed
  to its consumers, and `cfprefsd`, which consumes the extension a client issues for the folder of its preferences,
  answers "Unable to consume sandbox extension" ("sandbox_extension_consume failed: 2") for each; CFPreferences
  faults ("cfprefsd has failed to consume a sandbox extension. Bailing out.") and asks again: 1,529 times for
  `SecurityAgent` between 05:16:21 and 05:21:08, and after `authorizationhost` has verified the password the agent
  goes no further. **Read again:** the consumption is call 6 (`sandbox_extension_consume`, +0x1124: `mov w1, #6` at
  +0x1174, the error string at +0x1198; its argument is a word table whose first word is the address of the token's
  text, +0x1150), which the stand-in answered `ENOENT` like every call that must return data; call 3, which the
  stand-in's comment took for the consumption, is a wrapper without a name here, and no process called it in
  `m27-b80` or `m27-b81`. **The second fix:** patch 0136. Under the profile call 6 answers 0 when the token is ours,
  and `ENOENT` for any other text (a row of `docs/security-debt.md`; the kernel line "dtv: Sandbox (a token of ours
  is consumed) permissive (ADR 0019)"). **Measured in `m27-b83`:** the kernel line at the third minute, right after
  "sandbox: cfprefsd op 6"; 0 "failed to consume" in the boot; `authorizationhost` is asked 54 s after `SecurityAgent`
  (`m27-b81`: 4 min 39 s); the session of uid 501 opens, and launchd spawns once each `Dock`, `Finder`,
  `SystemUIServer`, `ControlCenter` and `NotificationCenter`, none with a crash record before the end of the boot;
  0 "sandbox_extension_… failed: 2". `WallpaperAgent` is not launched in that boot, and nothing is drawn: Q168.
  **What stays open:** nothing is verified on this route until Apple's policy is loaded: the token carries no path
  and no right (the boot that raises the two rows).

- **Q168 — why is nothing drawn while the session of `m27-b83` lives, and why does the unified log of that boot stop
  13 s before `Dock` starts? The log answered in `m27-b84` (it held to the root's free space); the desktop is not
  drawn yet: the wallpaper's agent is never asked for, the Dock's first request for an icon aborts `iconservicesagent`,
  and under QEMU the first pixels come at T+21 min; lab workaround `80b44ea` for the agent, to measure in `m27-b85`.**
  In `m27-b83` (root v14t, the kernel of patches 0135 and 0136) the automatic login completes: the per-user domain
  opens at 06:01:45 and launchd spawns, once each, `Dock[302]` (06:01:57), `ControlCenter[303]`, `Finder[306]`,
  `SystemUIServer`, `NotificationCenter`, WindowManager, pboard, CoreServicesUIAgent, UserEventAgent, talagentd and
  usernoted; none of them has a crash record before the end of the boot, `WindowServer[102]` keeps its pid and
  `loginwindow[105]` lives. `com.apple.wallpaper.agent` is never asked for. The frame stays black from start to end
  (`tools.qemufb check`: `not-desktop`; the watcher keeps one image only, the boot's early one, 20 pixels in rows 4
  to 12). **Three things keep the cause from being read.** (1) The unified log stops at 06:01:44.133, after 50 103
  lines (`m27-b80`: 156 455 lines, to the end of the boot), while logd's own log goes on to 06:08; the minute before
  is a normal 60 to 130 lines a second. logd logged "Time zone changed, updating file headers" twice at 05:59:53,
  after the password was verified ("=== system wallclock time adjusted"), where every other boot logs it once, at
  start. The persisted file holds 1 002 264 bytes (`m27-b80`: 3 427 576) and `Special/` 0 (`m27-b81`: 72 728). (2)
  The root holds 367 MiB free at its mount (`hfs: set VeryLowDisk … freeblks:93994`, blocks of 4096 bytes:
  `--size 9900m` for 9 533 MiB of files), and nothing says how much is left once a session runs. (3) The session
  probe never gets past its first pass: from `m27-b78` to `m27-b83` its file ends at "dtv session: measure 1:
  od_images", so no table of `ps` has shown a session. **For `m27-b84`** (root v14u, same kernel): the probe's plist
  sets `DTV_SESSION_ODIMAGES=0` and each pass prints `df -k /` (boot tag `odimages=OFF-DF-LAB`), so that B2 and B3
  are read from the console; the volume is 500 MiB larger (`--size 10400m`, `rootsize=10400M-LAB`); the tree of
  `PeopleSuggester.framework` is in the root for coreduetd's last abort (Q165, `peoplesuggester=TREES-LAB`).
  **How to answer:** the last passes (who lives, under which uid, for how long); the free space over the boot; the
  unified log's last timestamp; the verifier on the two images. **Measured in `m27-b84`:** the unified log runs to the
  end of the boot (98 894 lines, the last at 07:07:56), so the cut of `m27-b83` held to the root's free space (367 MiB
  at rest; here 735 MiB free at T+10 min: `root_device 10649600 9896184 753492`, 134 MB taken by the boot), not to
  logd's "updating file headers". `coreduetd` no longer aborts (Q165). The session probe made one pass, in 422 s, and no
  second one: a command of the pass costs minutes under the load. **What the whole log says of the session:**
  `loginwindow` goes to the end of the login (keychain and keybag unlocked, persona login, `continueLaunchWorkspace`,
  "transition already complete" at 06:56:12) and kickstarts WindowManager, the Dock, ControlCenter and MenuBarAgent;
  `Dock[280]` is spawned at 06:55:56, blocked from 06:57:45 while the per-user `lsd` seeds its database, logs
  "Bypassing wallpaper window creation in the Dock" at 06:58:30, connects to `com.apple.iconservices` at 06:58:39 and
  to `com.apple.iconservices.store` at 06:59:27, is "ready" for `loginwindow` at 07:00:01, and logs nothing more.
  `iconservicesagent`, spawned at 06:58:47, answers the Dock's connection at 06:59:27, logs "Failed to find named
  image" at 06:59:30 and aborts of SIGABRT on a Foundation exception (pc 0x183368650, the frames 0x1999a5a2c to
  0x199962aa18) after 06:59:33; launchd relaunches it six times, and it ends twice in SIGSEGV at 0x19a7ae200 (`far`
  0x28). `com.apple.wallpaper.agent` is not asked for. The frame is black at 07:00:30 and holds 225 pixels at 07:04:
  a line of white and grey text, rows 51 to 57 and columns 568 to 614 of the half-size image (the top right, under
  the menu bar's place). **What lives:** one pid each for `Dock`, `Finder`, `SystemUIServer`, `ControlCenter`,
  `WindowServer` and `loginwindow`, with no exit, crash or kill line in the boot (`NotificationCenter` is relaunched
  3 times without a crash record). **For `m27-b85`** (root v14v = v14u plus `wallpaperagent.edits`, `RunAtLoad` true
  in the agent's LaunchAgent, boot tag `wallpaperagent=RUNATLOAD-LAB`; 2100 s): the agent runs from the session's
  start and the wallpaper is drawn (B2, B1); ten more minutes let the Dock's bar and the menu bar be drawn under TCG;
  the crash reports of `iconservicesagent` are harvested (`/Users/dtv/Library/Logs/DiagnosticReports`).
  **Measured in `m27-b85`** (2100 s): the agent is spawned at 07:34:28 ("because speculative", 73 s after the
  session), passes `secinitd` ("AppSandbox request successful"), talks to `com.apple.windowmanager.server` through
  BoardServices at 07:43:59, and dies of SIGABRT at 07:53:31 on a Swift cast: "(libswiftCore.dylib) Could not cast
  value of type '_NSXPCDistantObject' (…) to 'ExtensionFoundation._EXDiscoveryServiceProtocol'", ten minutes after
  launchd answered "No such process" to `com.apple.linkd.autoShortcut` (07:43:46): launchd registers the XPC
  services of a bundle only when the bundle is in the root, and `ExtensionFoundation.framework`'s directory is not.
  Three launches, three aborts; no wallpaper is drawn. `ControlCenter[292]` aborts once (SIGABRT, the frames of
  libxpc) and is relaunched. The frame holds the same 225 pixels as `m27-b84` from T+31 min, and at the end the first
  grey rows of the Dock's band at the bottom (rows to 390, values of 1). No crash report is written on this root.
  **Read on the console:** the Dock asks for `com.apple.dmd.policy` and
  `com.apple.coreservices.lsbestappsuggestionmanager.xpc`, Finder for `com.apple.FileProvider` (69 retries of its
  listing of providers in twelve minutes), the Dock and ControlCenter for `com.apple.fonts`: "No such process" each
  time, and the Dock logs "Couldn't locate catalog at path '/System/Library/CoreServices/DesignLibrary-macOS.bundle'"
  (Q162's path): the catalogue is `CoreUI.framework`'s own resource, on the volume and not in the root.
  **For `m27-b86`** (root v14w = v14v plus the trees of `CoreUI.framework` and `ExtensionFoundation.framework`,
  `59d404e`, boot tag `designlib=TREES-LAB`, and five LaunchAgents, `e767510`: linkd, useractivityd, dmd, FileProvider
  and the user agent of fontd, boot tag `agents=LINKD-USERACTIVITYD-DMD-FILEPROVIDER-FONTD-LAB`; 2100 s): the agent
  lives and the wallpaper is drawn; the Dock finds its catalogue and `iconservicesagent` no longer aborts; the
  lookups succeed.
  **Measured in `m27-b86`** (2100 s): the lookups succeed (`linkd`, `dmd`, `fileproviderd` and `fontd` are spawned on
  demand, and the four names are gone from launchd's "No such process" lines), no bundle is "tainted with reason
  missing root" any more, `WallpaperAgent[365]` lives from 08:23:57 to the end of the boot, and the Dock no longer
  looks for its catalogue. But nothing else is drawn: the frame holds the Dock's band and nothing else (2265 pixels
  not black, rows 370 to 392 of the 400, from T+27 min), and three new facts name what the root still lacks, all of
  them data the closure does not follow:
  - **No font.** The root holds no font file at all. Without `fontd` the session went on; launched, `fontd` answers
    an error to Finder and CoreText ends it: "*** Terminating app due to uncaught exception
    'NSInvalidArgumentException', reason: '*** -[__NSDictionaryM __setObject:forKey:]: object cannot be nil (key:
    NSLocalizedFailureReason)'" under `-[NSFont bestMatchingFontForCharacters:length:attributes:actualCoveredLength:]`
    (08:29:54, then at each relaunch: four SIGABRT). The volume's `/System/Library/Fonts` weighs 564 MiB, and the
    root is a RAM disk wired whole: 10.5 GiB of the guest's 12.96 GiB, 9 % free (`vm_stat` and `memory_pressure` in
    the probe's file).
  - **No extension point.** `WallpaperAgent` connects to ExtensionFoundation's discovery service at 08:33:47, and
    answers "Found 0 Wallpaper extensions at initialization time" at 08:37:27 after "The connection to service with
    pid -1 named (null) was invalidated": `WallpaperImageExtension.appex` is in the root and is never launched, and
    the root holds none of the 67 descriptors of ExtensionKit's extension points (`.appexpt`,
    `/System/Library/ExtensionKit/ExtensionPoints`).
  - `dmd` ends on each of its requests with SIGABRT, "CoreData: Cannot load NSManagedObjectModel. nil is an illegal
    URL parameter": its two models are resources of `DeviceManagement.framework`. And `iconservicesagent` still
    aborts at the Dock's first icon, right after "[IconRendering:ICREnvironment] Could not retrieve bundle version
    for IconRendering!": the directories of `IconRendering`, `RenderBox` (its metallibs), `IconFoundation` and
    `IconServices` are not in the root.
  **For `m27-b87`** (root v14y = v14w plus `configs/macos-27/fonts.txt`, 33 fonts of a Latin desktop, 48 MiB,
  `3660c0c`, boot tag `fonts=LATIN-33-LAB`; the trees of `ExtensionPoints` and `DeviceManagement.framework`,
  `appexpt=TREES-LAB` and `dmd=TREES-LAB`; the four frameworks of the icons, `5e30efc`, `icons=TREES-LAB`; 2100 s):
  Finder lives and the menu bar's text is drawn; `WallpaperImageExtension` is launched and the wallpaper drawn; `dmd`
  and `iconservicesagent` live.
  **Measured in `m27-b87`** (2100 s): three of the four hold and none is contradicted. `Finder[371]` lives from
  09:22:52 to the end of the boot without one exception; `dmd` no longer aborts (two pids, the first an idle exit);
  `iconservicesagent` is launched and leaves on an idle exit, but the Dock asks it for no icon in this boot, so the
  precondition of RenderBox is not exercised; `WallpaperAgent[378]` lives. One pid and no crash for `Dock`, `Finder`,
  `SystemUIServer`, `ControlCenter`, `WallpaperAgent`, `WindowServer` and `loginwindow`: B2 holds and B3 holds for
  its named processes. **Nothing is drawn:** the last frame is black, and the only frame of the watch that is not
  black holds the pointer at the top left (20 pixels, T+12). The session was slower than `m27-b86`'s: opened at
  T+15 min (T+13), the Dock's last line at T+23 (no request for an icon, where `m27-b86`'s asked at T+19 and drew
  its band at T+27), `WallpaperAgent`'s last line at T+27, before "Resolving which store to use", which comes nine
  minutes after its launch in `m27-b86`; the unified log holds 84890 lines, the last at 09:36:37 (T+29); 666 MiB
  free on the root at the probe's first pass. Whether the `.appexpt` files let the agent find the extension is
  therefore not measured yet.
  **The work is paused here (the author, 2026-12-15).** The first boot of a resumption: the same root, the same kernel
  and the same line, longer (3000 s), to learn whether the agents only are slower; the commands are in
  `NEXT_TASK.md`.
  **Answered on the APFS route (2026-12-17, `m27-mu-37`): the desktop of macOS 27.2.1 is visible** — the Finder's
  menu bar, the « Macintosh HD » label and the Dock with the Finder and the Trash at T+55 min
  (`work/m27-mu-37-t055.png`, bench tree, outside the repository) — through the chain of causes found and fixed,
  each measured in one boot: (1) **vnodes and jetsam** — the `xsmall` board configuration caps the pool at
  `CONFIG_VNODES=1024` and `Initiating vnode jetsam : 1024 desired, 1950 numvnodes` killed daemons in a loop
  (388 `OS_REASON_JETSAM` code 3 in `m27-mu-30`); `/defaults/kern.maxvnodes 132096` (`tools.qemuboot --max-vnodes
  132096`) gives 0 jetsam (`m27-mu-31`); (2) **`UserAccountUpdater` waited forever** — `loginwindow` spawns it at
  the session switch and waits with `waitpid()` + `dispatch_semaphore_wait(DISPATCH_TIME_FOREVER)`
  (`reports/q168b`/`q168c`); on the APFS System volume the binary exists and never returns, its main thread asleep
  in a `mach_msg2` receive in its last plug-in (`m27-mu-33` dump with patch 0158, `reports/q168d`); `dtvhidepath=`
  (patch 0159, ADR 0019, row of `docs/security-debt.md`) answers `ENOENT` and the Dock starts (`m27-mu-34`);
  (3) **WindowServer looped at ~50 Hz on the color matrix** — `IOMFB was not able to set accessibility matrix`
  (30 195 lines in `m27-mu-33`): slot 343 `swap_set_color_matrix` answered `kIOReturnUnsupported`, which
  `AppleParavirtDisplay` answers success for; the rebuilt kext answers success (prelink `g1-x`): 5 lines and 567
  presents in 60 min (`m27-mu-35`); (4) **`loginwindow` crashed twice with Metal** (VFX/AvatarKit, `m27-mu-35`);
  `dtvmetal_procs=WindowServer` gives 0 crashes (`m27-mu-36`); (5) **the display went to sleep** (`Will Dim`/
  `Will Sleep` in `m27-mu-36`, `reports/q168f`): the lab preferences on Data of the `gpu3` base keep it awake
  (`m27-mu-37`: 0 `Will Dim`/`Will Sleep`). What remains open is below: Q179 (the wallpaper), Q180 (the Dock's
  background and the disk icon), Q181 (one core). The recipe is in `configs/macos-27/lab/README.md`.

- **Q167 — why is the last frame of every boot black since the session's agents register? Answered (2026-12-15,
  cause `m27-b79` and `m27-b80`: SkyLight's display power policy puts the display to sleep after ten minutes
  without input); lab workaround `5e51490` (boot tag `displaysleep=OFF-LAB`), measured in `m27-b81`: the timer is 0
  and the display is not put to sleep.**
  The end of `m27-b78`, `m27-b79` and `m27-b80` is a black frame (640×400, 824 bytes), and `tools.qemufb check`
  answers `not-desktop`; the frame the watcher keeps earlier is not black (`m27-b79`: 351 pixels, a bar; `m27-b80`:
  20 pixels in rows 4 to 12, columns 5 to 9). The unified log of `m27-b80` has the cause: powerd starts with "Sleep
  timer 1 display timer 10" (04:28:03: the default of a volume without
  `/Library/Preferences/com.apple.PowerManagement.plist`); at 04:40:52 WindowServer logs the new policy
  "[ Display:Power ] S-I: ffffffff, P: 3:2, C: 0, T: 10.00", then "Broadcast: Will Dim", "Did Dim", and at 04:41:16
  "Broadcast: Will Sleep", "Display 1 set power state 0" (`m27-b79`: 03:46:51, the same lines). No input ever
  comes under QEMU, so the idle timer is over its limit as soon as the policy is published, four minutes after the
  session's agents registered. **The workaround:** the plist of a Mac whose display never sleeps, "Display Sleep
  Timer" 0 and "Display Sleep Uses Timer" false for the three power sources (what `pmset displaysleep 0` writes;
  `configs/macos-27/lab/prefs/`), which powerd reads at its start. **Measured in `m27-b81`:** powerd starts with "Sleep
  timer 1 display timer 0" (05:07:59), the policy WindowServer publishes is "T: 0.00", and the boot has 0 "Will Dim"
  and 0 "Will Sleep". The last frame is black for another reason in that boot (the session does not open, Q166).
  **On the APFS route (2026-12-16 evening, kernel `w18`, no G3), the priority now:** the path of the pixels works
  (`swap_begin_gated` → `dtvPresent` copies the surface to `0x23f000000`, 16 020 frames in `m27-mu-22`), and the mode
  `16383 x 16383` WindowServer reads is harmless (the HFS route, which drew, read the same). A 35-minute boot
  (`m27-mu-28`) ends black with no session and no display sleep (`set power state 1` only); `SecurityAgent` starts
  around T+7 min but WindowServer refuses it the front ("not in the list of permittedFrontASNs"). With `dtvPresent`
  measuring (prelink `g1-u`), `m27-mu-29` presents 11 160 frames, **all `nonblack 0/1024`**, and `DtvMetal` reports
  its surface written back opaque black: the black is in what CoreAnimation renders. **Next test:** whether
  CoreAnimation has layers to draw (the window of `SecurityAgent` kept out of the front) or `DtvMetal` loses its
  draws (`work/mission-apfs/reports/q168/RAPPORT.md`, bench tree).

## The APFS turn of ADR 0023 (2026-12-16, branch `macos-27`)

- **Q169 — what does `apfs_boot_mount` walk in the IORegistry before `mount-phase-1` can finish, and why does it
  report a container of no volume?** **Answered (2026-12-16, relaunch).** The diagnostic is the disassembly of
  27.2.1's own `apfs_boot_util` (the binary `/sbin/mount -P 1` names in the serial log), not of the split dyld
  cache: `mount_phase_one` mounts xART (role `0x100`, `/System/Volumes/xarts`) **unconditionally** and abandons
  if it fails; FactoryLogs, iSC Preboot and Hardware are **ignored** when missing. The iSC is found as an
  `AppleAPFSContainer` on a GPT partition of type `69646961-6700-11AA-AA11-00306543ECAC`. Answer: a GPT disk,
  p1 the iSC with one volume of role xART, p2 our container (`m27-isc-01`, `m27-mu-04`): the kernel reads the
  GPT (`Got boot device = …/IOGUIDPartitionScheme/Container@2/…`), the guest sees the iSC volume's `"Role" =
  ("xART")`, `"RoleValue" = 256`, and `mount-phase-1` completes (`m27-mu-04`: `Mounting /dev/disk1s1 on
  /System/Volumes/xarts`, `mount-complete volume xART`, iSC Preboot and Hardware ignored, then
  `mount-phase-2`: `Mounting /dev/disk2s2 on /System/Volumes/Data`). The role is set **offline** by
  `tools.rootimage.apfsrole` (`apfsrole set`), not by `newfs_apfs -s xart`; `diskutil` shows `(xART)` after the
  write. `dtv-apfsvg` cannot find the container from `disk0s1` (search depth): no effect, the role is set
  offline.
- **Q170 — what is the iSC of `mount_by_role:409`, and can a board whose boot disk is a virtio-blk device satisfy
  the xART step?** **Answered (2026-12-16, relaunch).** The iSC is Apple's **iBoot System Container** (not an
  "internal storage controller" copy): a GPT partition of type `69646961-6700-11AA-AA11-00306543ECAC` holding an
  APFS container whose xART volume carries role `0x100`. Yes, a virtio-blk boot disk satisfies the step, with a
  two-partition GPT image: p1 the iSC (a 512 MiB container `B0AAC194-…` with a volume `xART`, role set offline),
  p2 our container (`base-27.2.1-gpt.img`, built by `tools.rootimage.gptdisk.py`, `gptdisk check` 0). Proved by
  `m27-isc-01` (the role is seen in the guest) and `m27-mu-04` (the xART wall is crossed).
- **Q171 — which input does AppleImage4's start read, and why does it fault instead of answering the ENODEV of
  Q110?** **Answered (2026-12-16, relaunch, `reports/q171`, `reports/q171b`).** The EL2 expert chosen is the
  first of a static list (`del2`), and `__plat4+0x10` = `fromPath("/options")` — a node every iBoot device tree
  has and our ADT does not; `darwin_el2_init` does not test it for null and `darwin_el2_read_storage` dereferences
  it, hence the null read at `pc 0xfffffff008fdd6a0` (`m27-g3-02`). The generic variant tests the null and answers
  ENOENT (2). With `/options` (with `boot-args`) and the NVRAM image (`/chosen/nvram-*`, `tools/adt/nvram.py`) in
  the ADT, AppleImage4 starts and the boot continues (`m27-g3-09`, `dtvapplesec=2`): `Security policy loaded:
  AppleImage4 hooks`, `AppleImage4: no legacy blob present`, `magazine[…]: failed to read nonce slot data: 2`
  (a clean ENOENT), no panic. Side fact: from `/options` XNU creates its NVRAM and requires
  `/chosen/nvram-proxy-data`, so without the ADT NVRAM image the boot panics `IONVRAMCHRPHandler creation failed`
  (`m27-g3-06`, `m27-g3-07`).
- **Q172 — Apple's AppleMobileFileIntegrity start still faults in the kernel's static region; what writes, and
  when?** **State (2026-12-16, relaunch, `reports/q172`).** What writes is read: the IOService start of the kext
  (`AppleMobileFileIntegrity::start` → `_initializeAppleMobileFileIntegrity+0x6c`) writes
  `_overrideUnrestrictedDebugging` in the kext's `__DATA_CONST`, which the prelinker merges into
  `__PLK_DATA_CONST`, and its zone creation writes `zone_security_array` in the kernel's own `__DATA_CONST` —
  both after the RNX of `arm_vm_prot_finalize()` (`m27-g3-05`: `Unexpected fault in kernel static region at pc
  _zone_create_ext+0x374`, `far _zone_security_array+0x34`). The start runs after the lockdown even on Apple:
  the AMFI personality waits `IOResourceMatch = IOBSD`; the VMA2 kernelcache assumes the SPTM owns the static
  region, which this kernel does not have. Measured fix under bit 8 of `dtvapplesec=`: the RNX of both segments is
  deferred and `bsdinit_task()` waits (at most 30 s) for the policy named "AMFI" / "Apple Mobile File
  Integrity" before `launchd` and locks both segments again — `m27-g3-11` (kernel w9): `Security policy loaded:
  Apple Mobile File Integrity (AMFI)`, `registered before launchd: yes after 0 ms`, `__PLK_DATA_CONST and
  __DATA_CONST read-only now, before launchd`, with our `mac_dtv_amfi` stand-in off under the same bit (it would
  collide on the name "AMFI": `AMFI mac policy could not be registered!`, `m27-g3-08`). What remains is the
  trust cache query of that start, Q173.
- **Q173 — can the trust cache's runtime be brought up on this board at all?** **Answered (2026-12-16,
  relaunch, kernels `w13` and `w15`, patch 0156).** The bits chain 2 → 4 → 8: bit 4 alone panics
  `image4 interface not available @kern_trustcache.c:584` (`m27-g3-04`); mask 6 panics `amfi interface is stale:
  0 @kern_trustcache.c:591` and mask 14 `amfi interface not available @kern_trustcache.c:589` (`m27-g3-12`,
  `m27-g3-13`), because `trust_cache_runtime_init()` ran in `kernel_bootstrap_thread()` while Apple's AMFI
  registers its interface only in its IOService start, after `IOBSD`. With the runtime moved to
  `bsdinit_task()`, after the wait for Apple's AMFI (`dtvapplesec=14`, kernel w10, `m27-g3-14`): `the trust cache
  runtime waits for Apple's AMFI` → `Security policy loaded: Apple Mobile File Integrity (AMFI)` → `the trust
  cache runtime starts now` → `attempting to load 1 external trust cache modules`, then a data abort **in the
  AMFI kext** (`pc` coll `0xfffffe00086319c8` = `_searchChainForUUID+0x24`, `far 0x33000009`, `x0 0x33000000`):
  it reads a field of our trust cache as a pointer — our `TrustCache` headers are copied from xnu-8796
  (`reports/q173b`). The answer came from the query path, not the cache layout: with the runtime created empty
  and locked early (`w13`) and **query types 0 to 3 passed to Apple's AMFI** in `bsd/kern/kern_trustcache.c` and
  `osfmk/arm/pmap/pmap.c` (`w15`) — the AMFI of 27.2.1 asks a **type 3**, which the KDK header ignores —
  `m27-g3-22` (kernel `w16`, `dtvapplesec=14`) prints `loaded external trust cache module: 0`,
  `__PLK_DATA_CONST and __DATA_CONST read-only now, before launchd`, and, at `launchd`'s first query,
  `dtv: trust cache query type 3 passed to Apple's AMFI (ADR 0023)`; with `w13` alone the kernel itself answered
  `unable to query trust cache: invalid query type: 3` (`m27-g3-19` to `m27-g3-21`). The runtime comes up on this
  board; the static cache loads 0 external modules, and the type-3 query is Apple's AMFI's to answer.
- **Q174 — why does `libignition` block when AppleImage4 runs?** **Answered (2026-12-16, relaunch,
  `reports/q174`, bench tree, not in the repository).** With bit 2 alone and AppleImage4 started (`m27-g3-10`,
  200 s), `libignition` (the OS cryptex's activation, run by pid 1) prints its arguments and then blocks until
  the end of the budget; without AppleImage4 (`m27-g3-01`) it chains `cryptex1 sniff: … ignition failed: 8` and
  the boot continues. The report reads it in the 27.2.1 cache and the prelinked kernel: `libignition` is **linked
  into `/usr/lib/dyld`** (no `libignition*` image in the cache, no `ignition` string in `launchd`), and before its
  first step it makes a single `sysctlbyname("security.mac.img4.ignition_blob")` (132-byte buffer, `newp = NULL`).
  AppleImage4 registers the OID but publishes the 132-byte blob only with an iBoot manifest; its `start` stops at
  `AppleImage4: root power domain not yet available: 19`, and its handler then waits forever (`lck_mtx_gate_wait`
  with `deadline = 0`, then `while (!flag) IOSleep(1)`) — the silence of `m27-g3-19` after
  `halt after stage : n/a`, with no panic. **The ADR 0019 relaxation** (kernel `w16`, `bsd/kern/kern_newsysctl.c`,
  `name2oid()`, patch 0154): under `dtv_permissive=1` and `dtvignitionblob=0` (the default), this one
  name answers `ENOENT`, as on the boot that passes, and prints `dtv: security.mac.img4.ignition_blob hidden: …`.
  Measured `m27-g3-22` (kernel `w16`, mask 14): the hidden line, then `libignition: 1: ignition blob not available`,
  and the boot goes on to `*** Single-user boot ***`. Row of `docs/security-debt.md`; raised by a real img4/iBoot
  manifest, or by AppleImage4's `start` publishing the blob.
- **Q175 — why does 27.2.1's Metal ignore our `DtvMetalAccelerator`?** **Answered (2026-12-16, relaunch, M4
  proved in `m27-mu-12` and reproduced in `m27-mu-13`).** SkyLight previously logged `Metal device initially
  absent.`, waited 30 s, then `No suitable Metal devices present after 30 seconds.` and `abort()`ed in a loop
  (`WindowServer` SIGABRT every ~34 s, 11 launches; the first held 139 s with `--fb 1280x800`, `m27-mu-07`).
  Discovery in Metal 27.2.1 runs `IOServiceMatching("IOAccelerator")` → property `MetalPluginName` →
  `_gpu_bundle_find_trusted`, which looks in `/Library/GPUBundles/<name>.bundle` then `/System/Library/Extensions`.
  The path must pass `rootless_check_trusted_class(path, "KernelExtensionManagement")`, which calls
  `__mac_syscall("Sandbox", 2)`, served here by `security/mac_dtv_rootless.c`. Our "not trusted" answer was
  silent, so Metal never even tried the bundle (way A, `/Library/Extensions`, `m27-mu-08`; way B,
  `MetalPluginName` path traversal, `m27-mu-09`). **Fix (kernel `w12`, patch 0151, row in
  `docs/security-debt.md`):** under `dtv_permissive_on()`, for class `KernelExtensionManagement` and a
  `vn_getpath` path under `/Library/GPUBundles/` or `/System/Volumes/Data/Library/GPUBundles/`, the check answers
  trusted and prints `dtv: rootless KernelExtensionManagement answered trusted for /Library/GPUBundles (ADR 0019)`.
  **Measured in `m27-mu-12`** (kernel `w12`, `base-27.2.1-gpt-gpu2.img`: `DtvMetal.bundle` in
  `/Library/GPUBundles`, `libdtv-air` in `/usr/local/lib`, framebuffer 1280×800, `dtvmetal_software=1
  dtvmetal_generic=1 dtvmetal_fc=1`): the trust line appears; `DtvMetal` loads in `WindowServer`
  (`dtvmetal[WindowServer 108]`, then `[WindowServer 206]`: 315 lines) and compiles CoreAnimation pipelines on
  softpipe (`com.apple.coreanimation.PBGRA_…`: `fixed_vert_lph_*` + `fixed_frag_lph_cpf`, specialised).
  `WindowServer[108]` exits via `exit(0)` after 59 s (the clientless countdown of Q153); `WindowServer[206]`
  lives 11 min 05 s to `launchd`'s last line and `loginwindow[105]` 13 min 32 s, with no exit and no `dtv crash`.
  **Reproduced in `m27-mu-13`** (same configuration, 18 min): `WindowServer[108]` then `[233]` (90 `dtvmetal`
  lines each); probe pass `20261216T182428Z`: `loginwindow` pid 104 `etime 07:07`, `WindowServer` pid 233
  `etime 03:59`; at `launchd`'s last line, `WindowServer[233]` has lived 12 min 22 s and `loginwindow[104]`
  15 min 32 s, with no exit and no crash. **What stays open:** the screen remains **black** — the framebuffer
  read at the right RAM-file offset (`0x23f000000 − 0x40000000 = 0x1ff000000`) holds only zeroes; nothing is
  composited onto the simple-framebuffer yet, so **Q168 remains open**.
- **Q176 — why does `qemufb read` read the wrong offset with `--mem 8`?** **Partially answered (2026-12-16,
  relaunch), open for the tool fix.** In `m27-mu-07` it reads offset `0x80000000` (memory noise) because it
  assumes a RAM size other than the 8 GiB the multiuser boots use. The right offset in QEMU's RAM file is the
  framebuffer address minus the RAM base (`0x40000000`), e.g. `0x23f000000 − 0x40000000 = 0x1ff000000` (used to
  read the black framebuffer of `m27-mu-12`/`m27-mu-13`). **`qemufb read` is not fixed yet.** **How to close:**
  make `qemufb read` compute the offset from the framebuffer address and RAM base / `--mem` (host tooling, no
  guest effect).
- **Q177 — why do part of the G3 boots panic `Failed to mount root device` while the others mount the root?**
  Opened (2026-12-16, relaunch). In `m27-g3-16/17/18` and `m27-mu-14/15`, Apple's AMFI registers
  (`calling mpo_policy_init/initbsd for AMFI`, `Security policy loaded: Apple Mobile File Integrity (AMFI)`)
  during the iSC container's mount (`disk0s1`), APFS prints nothing after
  `nx_mount:1533: disk0s1 stable checkpoint indices` (no `apfs_sysctl_register`), `disk0s2` is never attached, and
  the boot panics `Failed to mount root device @IOKitBSDInit.cpp:954`. In `m27-g3-19` to `m27-g3-22`, `m27-mu-16`
  and `m27-mu-17`, `disk0s2` is attached (`apfs_sysctl_register: done`, `dev_init disk0s2`) before the AMFI start
  completes, and the boot passes.
  **Answered (2026-12-16, relaunch; `dtvpanicall=1` dump of `m27-mu-19`, 50 threads, patch 0153 in
  kernel `w17`; `reports/q177/RAPPORT.md`, bench tree, not in the repository).** It is a deadlock in the `IOBSD`
  matching pass. APFS's `is_arv_enabled()`, at the iSC container's start, waits
  `resourceMatching("IOBSD")` **with no timeout** (`waitForMatchingService(dict, UINT64_MAX)`) **while holding
  APFS's global mutex**; the `IOResources` pass that `IOBSD` triggers starts its candidates — all of null probe
  score, so in catalog order — `AppleMobileFileIntegrity`, then `com_apple_filesystems_apfs` (whose `start` →
  `apfs_sysctl_register` takes that same mutex), `IOSurfaceRoot`, `AppleImage4`… Under G3, Apple's AMFI and
  AppleImage4 lengthen the pass; if the container takes the mutex before APFS's `start`, the cycle closes:
  `!BSD`, `Still waiting for root device`, panic. `DtvMobileFramebuffer` (via
  `IOMobileFramebufferLegacy::start`) waits `IOSurfaceRoot`, from the same pass: consequence, not cause. Without
  G3 the pass is fast: never seen. **Fix, without touching Apple's kext:** the order of the pass — the new
  `tools.prelink --probe-score BUNDLE_ID:IOClass=N` poses `IOProbeScore` in one personality (IOKit then sorts the
  candidates by descending score). Prelink `g1-t` = `g1-s` + `--probe-score
  com.apple.filesystems.apfs:com_apple_filesystems_apfs=1000`. **Measured:** before, 4 G3 multiuser boots of 8
  blocked (`m27-mu-14`, `15`, `19`, `21`; `16`, `17`, `18`, `22` passed); after, `m27-mu-23` to `m27-mu-27`:
  root mounted **5 of 5**, and in all five `apfs_sysctl_register` precedes `is_arv_enabled`; 4 reach `loginwindow`
  with the grant and `DtvMetal`. The fifth (`m27-mu-24`) panicked **after** the root mount on `Non-monotonic
  time: last_dispatch … @sched_prim.c:813` — a first in all the lab's logs, while the host was running a
  prelink and tests: **Q178 opened.** No kernel patch for Q177: it is a prelink setting (`docs/patches.md` 0153
  for the diagnostic, the fix is in `tools/prelink`). `docs/facts.md`, "The APFS turn of ADR 0023".
- **Q178 — why did `m27-mu-24` panic `Non-monotonic time: last_dispatch … @sched_prim.c:813` after the root mount,
  a first in all the lab's logs?** Opened (2026-12-16, relaunch). The panic came **after** the root mount, in a
  G3 multiuser boot with prelink `g1-t`, while the host was running a prelink and tests at the same time; the
  lab boots with `-smp 4`. Hypothesis: host load (the scheduler's `last_dispatch` going backwards under
  contention), not the boot's configuration. **How to answer:** re-run the `g1-t` boot with the host quiet and,
  if it reproduces, with `-smp 2`; read `sched_prim.c:813` in `third_party/xnu` to see what invariant the line
  checks, and count the occurrences over ten `g1-t` boots before writing any code.
- **Q179 — why does the desktop background stay black although the desktop is drawn (`m27-mu-37`)?** Opened
  (2026-12-17, Q168's chain). The three wallpaper extensions `WallpaperAerials`, `WallpaperDynamic` and
  `WallpaperGradient` each die once of `SIGTRAP` in `libxpc _xpc_main+0x450` (`far 0x0`, `code 0x600000001`
  `EXC_BREAKPOINT`), right after `BoardServices … initializing domain XPCService` (`reports/q168f`, boot
  `m27-mu-36`). **Answered (2026-12-17, the full desktop mission, `reports/desk-b`, bench tree):** the assertion
  is `Configuration error: XPC service requested sandbox, but is not sandboxed!` — `_xpc_main` asks
  `sandbox_check(getpid(), NULL, 1)` (Sandbox call 2, the request `{verdict, pid, operation}`) before running an
  `XPC!` service whose configuration demands a sandbox, and traps on `brk #1` when the verdict word stays 0,
  which is the stand-in's answer (success, nothing written; no `Sandbox` policy is loaded on this kernel).
  **Fix, uncommitted (patch 0160, kernel `w22` and later; the ADR 0019 row is already in
  `docs/security-debt.md`):** `dtvsbcheck=1` (under `dtv_permissive=1`) answers verdict 1 only for a process that is
  both entitled `com.apple.security.app-sandbox` and whose executable path holds `.appex/` or `/XPCServices/`
  — the unrestricted verdict told the pre-session helper `com.apple.AmbientDisplayAgent` it was sandboxed, its
  libsystem_secinit `AppSandbox` call pended 16m48s instead of 4m19s, WindowServer waited on it and the session
  came at T+49 instead of T+16 (`m27-mu-40` against `m27-mu-38`, `reports/desk-r`). **Measured in `m27-mu-40`:**
  one `dtv: sandbox_check answered 1 … (permissive, ADR 0019)` line and 0 `dtv crash: Wallpaper*` (8 in
  `m27-mu-37`). The `gpu4` base staged a still picture (`Index.plist` → `Mac Blue.heic`), but `m27-mu-47` showed
  the agent decodes `Files[0]` as a dictionary, not a string (`DecodingError.typeMismatch … Files[0] … Expected
  … Dictionary`), and the one-time Sonoma migration then rewrote the store to `Provider = default` (the aerials
  video, which draws nothing without a Metal device). The `gpu5` base — store with `Files` as dictionaries,
  `relative` = `file:///System/Library/Desktop%20Pictures/Mac%20Blue.heic`, plus `com.apple.wallpaper.plist` with
  the migration done — is accepted in `m27-mu-49` (0 `Unable to read Index`; the store kept with
  `Provider = com.apple.wallpaper.choice.image`), but the desktop stays black: the agent's catalog walk
  (`Extension View Model Query`, one per provider, aerials first) fails with `WallpaperExtensionError (3)` after
  2–4 min while a 7 s watchdog (`Watchdog timeout during Coordinator-initialize`) has already fired, and the
  image extension [775] never receives a content request — no desktop window is created (`reports/desk-b`,
  « m27-mu-49 »). **Next experiment:** one guest pass laying `/Library/Managed Preferences/com.apple.desktop.plist`
  (root:wheel 0644) with `override-picture-path = /System/Library/Desktop Pictures/Mac Blue.heic` — the agent
  already probes that key (`force-overrides [key 'override-picture-path'/'com.apple.desktop'] … IS NOT forced`);
  proof: `IS forced` / `Found override` and a `present #N … nonblack` in the hundreds.
  **State (2026-12-18, the usable desktop mission, `reports/night-b8`, `night-q`, `night-b10`, bench tree):**
  the managed preference was laid (the `gpu6` base: the any-host and the `dtv` copy, root:wheel 0644), but in
  `m27-mu-51` WallpaperAgent waited 13 min 50 s in `TCCAccessLaunchDisclosurePromptIfNeeded` (6 min 16 s in
  `m27-mu-49`) and never probed the key before the boot ended (0 `override-picture-path`).
  tccd could not attribute the request: `responsibility_get_responsible_audit_token_for_audit_token() … (#103) Policy
  not found`, 302 times from 67 processes in `m27-mu-52`.
  **TCC attribution:** the `#103` is our own Quarantine stand-in (patch 0115) answering `ENOPOLICY` to call 182 —
  libquarantine's `__mac_syscall("Quarantine", 182, …)` — not a missing policy; Apple's Quarantine kext cannot take
  its place (it needs Apple's Sandbox, and both would panic on `mac_policy_register failed: 17` against our
  stand-ins, `reports/night-q`).
  Patch 0172 (kernel `w28`, ADR 0019, the Quarantine row of `docs/security-debt.md`) answers calls 182 and 180 with
  the process itself under `dtv_permissive=1`: in `m27-mu-54` `dtv: Quarantine (responsibility answered self)
  permissive (ADR 0019)`, tccd's `#103` 302 → 206 (the 206 left are not explained by the reports), and
  WallpaperAgent goes on past TCC: `Resolving which store …` (21:20:21), the probe, `Found 11 Wallpaper extensions
  at initialization time` (21:22:49), `Watchdog timeout during Coordinator-initialize`, four `Extension View Model
  Query` that never end.
  **Managed preferences:** not seen as forced — the probe answers `IS NOT forced` because ManagedClient never
  populates the MCX layer (`MCX_ConfigCoreData.managedObjectContext sourceMetadata returned 260`: no source); on
  27.2.1 a loose file in `/Library/Managed Preferences` does not count, the forced layer comes from ManagedClient's
  own (profile) records (`reports/night-b10`). The `gpu6` files are inert and stay.
  **Extension catalog:** the agent launches its eleven extensions one after the other, 1 min 35 s to 3 min 45 s each
  (the launch and `secinitd`'s AppSandbox), and the boot ended with six launched and none asked anything
  (`provideSettingsViewModels` 0, no content request, no `WallpaperExtensionError`); no wallpaper window exists.
  **Still open. Next, one boot each:** (1) the agent's own in-process fallback —
  `/Users/dtv/Library/Preferences/com.apple.wallpaper.plist` (501:20 0644) with `EnableDebugFallbackBehavior` and
  `EnableDebugBackgrounds` = true, two keys the agent registers at startup (staged in `reports/night-b10/stage/`, not
  booted); proof: `type=inprocess` or the `system default wallpaper as fallback` line, then a near-full-screen
  `present #N … nonblack`, and no `com.apple.wallpaper.extension.*` spawn; (2) failing that, a boot long enough for
  the eleven launches (≈ 80 min); proof: an `Extension View Model Query` that ends without `ERROR`, followed by the
  first `[com.apple.wallpaper.extension.image]` proxy line.
  `m27-mu-58` (the cursor plane, no starved vCPU) repeats it: tccd `#103` 229, `IS NOT forced` ×2, `Found 11
  Wallpaper extensions`, and no wallpaper; its `deskcheck` a=56 % from t045 is a white Finder-like window (median
  `#ffffff`), not a wallpaper.
  **On the Pi 5 (2026-12-18, `m27-desk-3`, `m27-desk-4`):** the same `gpu7c` image with the same plug-in shows a
  wallpaper drawn by macOS — a still Apple wallpaper, a Golden Gate photograph, likely the Aerials still — held 19 and 23 min (`logs/screen_desk3_t36.jpg`; `configs/macos-27/lab/README.md`, « The desktop
  on the Pi 5 »). The board was not harvested: which provider drew it, and whether the extension walk ended, is not
  read. It points at the speed of the QEMU guest rather than at the image (an inference); a harvest of the SSD after a
  board run would settle it (`scripts/harvest-apfs.sh` on the SSD's image, read-only).
- **Q180 — why are the Dock's background and the disk icon missing from the `m27-mu-37` frame, where the menu bar,
  the « Macintosh HD » label and the Dock's Finder and Trash icons are drawn?** **Answered (2026-12-20,
  `m27-hw-42`):** the disk's icon is there, after a restart too. The picture macOS looks for is in a kext that
  `kernelmanagerd` cannot place on our kernel; it is now given where macOS keeps a picture of the user's
  (`tools/guest-update/volume-icon.sh`). The Dock's background had followed the wallpaper. What was tried before: Opened (2026-12-17, Q168's chain).
  In `m27-mu-36` the disk icon appeared at T+25 min and disappeared with the display sleep (`reports/q168f`:
  the icon does not vanish, the screen sleeps); on the `gpu3` base of `m27-mu-37` the screen stays awake and the
  icon is absent from the T+55 frame; the Dock never connects to the window server's backdrop and loops on its
  tiles (`reports/q168f`: the icon store is cold, `Failed to open store index with errno: 2`, and
  `~/Library/Application Support/Dock/` was absent on the earlier bases — the `gpu3` pass lays it, with
  `static-only` in the Dock's preferences). **Answered in part (2026-12-17, `reports/desk-c`):** the Dock's
  background is WindowServer's glass backdrop (the `PBGRABsov_*` pipelines compile) which samples the desktop
  behind the Dock — black while Q179's extensions die, so the Dock's glass follows the wallpaper fix. The disk
  icon was drawn once (T+30, 3353 non-black px) then lost at `nil client storage texture from buffer: … w:64 h:64`:
  the selector is `-[DtvMetalDevice newTiledTextureWithBytesNoCopy:length:descriptor:offset:bytesPerRow:]`, which
  until now reached only the tolerant forwarder and answered nil. **Fix, uncommitted:**
  `tools/gpu/metal/DtvMetalDevice.m:2339-2367` serves it over a no-copy buffer of the caller's pages; the
  per-user icon-store directories are laid by the same `gpu4` pass (the `errno: 2` store opens did not drop:
  they persist in `m27-mu-47`). **Status (2026-12-17, `m27-mu-47`/`m27-mu-49`):** the texture fix works — 0
  `nil client storage texture` (2 in `m27-mu-37`) and `client storage texture 256x1 bpr 2048: …` — and the disk
  icon's image showed at T+35 (`d=img 2837/label 481`) but was lost at T+40 at the window-11 recompose: the
  sampled hash of `copyFromBuffer:` missed the 64×64 update, so the texture kept an empty first copy
  (`reports/desk-c`, « m27-mu-47 »); the full-word hash (`rw_bytes_hash_all`, uncommitted, bundle C3 of the `gpu5`
  base) is staged for the next boot. In `m27-mu-49` the label is drawn without the image. **Still open** —
  proof next boot: `deskcheck.py` `d=img > 0` at t040 and beyond on the `gpu5` base; if it still drops,
  `dtvmetal_sync=1` + `dtvpanicall=1 dtvpanicname=WindowServer dtvpanicafter=N` around the recompose. The Dock
  band stays black outside the icons because the glass samples the black wallpaper (Q179).
  **State (2026-12-18, the usable desktop mission, `reports/night-c`, bench tree):**
  **(1) the Dock's tiles:** the two icons were the only tiles created — `static-only = true`, laid by the `gpu3`
  pass, shows the running apps only (Finder, Trash); the `gpu7c` base sets `static-only = false` with System
  Settings, Terminal and TextEdit as `persistent-apps`, and the Dock shows **5 tiles** in `m27-mu-52` (T+50, T+55;
  `deskcheck` icons=5), in `m27-mu-53` from T+40 to T+55 and in `m27-mu-58` (t040 icons=5, the label without its
  image). The band still shows no background: the glass samples
  the black wallpaper (Q179).
  **(2) the Finder's tile is half black:** its icon is RGBA16Float extended sRGB (the store's
  `3213E54A-….isdata.tmp`: blue `(-0.293, 0.716, 1.028, 1)`, 6 096 of 10 168 opaque pixels with a component below 0),
  and every pixel with a negative component comes out black whole, not clipped — the mask matches the capture
  (`reports/night-c/cmp_finder.png`), the signature of a NaN (a `pow`/`log` of a negative component in the
  compositor's colour conversion — `air.pow` is `nir_fpow`, `tools/gpu/air/air_intrinsics.c:493-496` — spread by the
  3×3 matrix). `dtvmetal_xrclamp=1` (commit `23599ff`) takes the negative half floats of an RGBA16Float upload as 0:
  in `m27-mu-52` it fired once (`an RGBA16Float image 128x128 from the caller's memory holds 156 negative and 0 NaN
  components of 65536 …: taken in as 0`) and the Finder's tile is still half black, so the NaN is made further down,
  in the shader, or the Finder's pixels come by another path (156 negative components against the store's 6 096
  negative pixels: not settled).
  **(3) the disk icon's image is still lost** in every boot of the night (the label alone: `d=img 0/label 481` in
  `m27-mu-51`). `night-c` found the client-storage texture of `newTiledTextureWithBytesNoCopy:` frozen at the
  caller's pages as they were at its creation (`copyFromBuffer:` read the buffer's copy, refreshed only in
  `-mesaBuffer`), fixed in `23599ff` with `didModifyData` implemented; with that bundle (`gpu7c`, from `m27-mu-52`
  on) the image is still lost, so the frozen texture was not the whole cause. The other reading stands: an
  icon-store unit never committed (iconservicesd's `.isdata.tmp` never renamed on the one starved core; in
  `m27-mu-51` one unit of three was committed), the Finder's desktop window recomposing before the first desktop
  capture (window 12 at 13:03:35 in `m27-mu-49`, window 11 in the same second as its entry in the space in
  `m27-mu-51`). The Dock's `errno: 2` is a first-boot race with `iconservicesagent`, not an owner problem.
  **Still open. How to answer:** (2) one boot with a guard in `air.pow` (`max(x, 0)` behind a boot-arg) or a
  softpipe count of NaN outputs for the `…_IsrcN3Oc3mtc4nlnlnl` pipeline; proof: the Finder's tile whole in the
  `-dock` crop (`reports/night-c/expected_clamped_finder.png`); (3) without a boot, read
  `/Library/Caches/com.apple.iconservices.store/` on the `mu-53` image (`scripts/harvest-apfs.sh`, read-only): only
  `.isdata.tmp` convicts the store; then `d=img > 0` at every capture after the Finder's `order window: <n> op: 1`.
  **On the Pi 5 (2026-12-18, `m27-desk-3`, `m27-desk-4`):** with the same image and plug-in the Finder's Dock tile is
  drawn whole (`logs/screen_desk3_t36.jpg`) — the half-black tile is seen under QEMU only, not explained — and the
  disk icon's image is still missing (the label alone).
  **(3) answered for the most part on the Pi 5 (2026-12-19, `m27-hw-16` to `m27-hw-20`):** the picture is empty before it
  reaches a window. AppKit itself gives a program 0 drawn pixels of 1024 for `/`, for the Data volume and for a folder, and
  682 for an application, whose icon is an image of its own. Folders and disks are drawn by `iconservicesagent` with
  RenderBox and Core Image, and it had no Metal ("No Metal renderer available"). With
  `dtvmetal_procs=WindowServer,iconservicesagent` three faults of ours came one after the other: no `Stencil8` (V3D has no
  stencil alone), no thread group above 64 (Mesa patch 0017), and a kernel's image never written back to its IOSurface.
  `/Applications` then gives 705 pixels and `Internal.icns` 560, what a Mac gives. **Still open:** `/` and the Data volume
  give 0. A Mac finds their picture by `DAMediaIcon`, then the path of `com.apple.iokit.IOStorageFamily`. That path is
  `kernelmanagerd`'s to give (`KextManagerCreateURLForBundleIdentifier`), which reads it in the kernel file Apple booted: even
  running (`m27-hw-24`, `hw.use_kernelmanagerd` made 1) it answers "not found". A medium that names no icon gets the standard
  one, so the kext took `IOMediaIcon` off the media of our disks (`DtvMediaIcon.cpp`, gone since: Q187). In `m27-hw-26` the
  Data volume has a picture (635 pixels), but it is the blank document's, not a disk's; `/` still has none. macOS 27 draws both as
  `com.apple.storage-internal`, whose picture is in `IOStorageFamily.kext` too (`m27-hw-30`): every way leads to that path.
  Tried without success (`m27-hw-33`, `-34`): the collection of the kexts, with our kernel's identifier, at
  `kern.bootobjectspath` on our own Preboot volume; `kernelmanagerd` still has no "kernel collection content". **How to go
  on:** read in `kernelmanagerd` where it looks for the collection (its message "Could not find kernel cache with UUID").
- **Q181 — why does the guest run on one core although QEMU starts four?** Opened (2026-12-17, `reports/q168e`).
  The loader's DTB (`machine-8g-fb23f000000.dtb`) describes only a `cpu@0` (`secondaries entered: 0`), so patch
  0081's `DtvCPU` has one core to start, while the lab boots with `-smp 4`; all of Q168's chain was measured on
  that one core (≈ 3 970 s of software rendering in a 3 600 s boot, `reports/q168e`). **Answered in part
  (2026-12-17, the full desktop mission, `reports/desk-a`):** the new `tools.qemuboot --dtb-cpus N`
  (uncommitted) dumps the machine DTB with `-cpu cortex-a76 -smp N` (files `-cN`) and sets `cpus=N` on the kernel
  line — the ADT `QEMU_VIRT` already describes four cores and `/psci` hvc, and the loader copies it unchanged.
  With it, `m27-mu-41`/`45`/`46` print `DtvCPU: 4 of 4 CPUs running`, after the three SMP panics were fixed in
  `iokit/Kernel/arm/DtvCPU.cpp` (uncommitted, macOS variant only, `unifdef`-identical to `HEAD` otherwise):
  `m27-mu-39` `processor_start failed: 5` (on BCM2712 `ml_processor_register()` already boots the core and
  `processor_start()` from a kext is the no-op alias returning KERN_FAILURE — `startAll()` no longer calls it and
  skips the cores that did not come up, `w23`); `m27-mu-42`/`43` `the device tree names no PSCI conduit` (each
  `DtvCPU` instance starts its core in its own `start()`, in any order — the conduit is now looked up lazily
  and atomically, `dtv_psci_conduit_get()`, `w24`); `m27-mu-41` `Ticket spinlock … timeout after 4347000 ticks`
  (not a `DtvCPU` bug: the kernel's `ticket-lock` machine timeout, 0.125 s by default, under TCG — raised with
  `ml-timeout-lock-scale=100 ml-timeout-ticket-lock-scale=100`, boot-args of `osfmk/kern/machine.c`, values in
  picoseconds, scales integer multipliers). **Still open:** on four cores the first WindowServer never exits and
  renders nothing (the softpipe `rw_pipe_lock` stall) — Q183. On the card, the firmware's own DTB names the four
  cores (Q13, Q26).
- **Q182 — why is the right of the menu bar empty (no clock, no Control Center) although the bar itself is
  drawn?** Opened (2026-12-17, the full desktop mission, `reports/desk-d`). `MenuBarAgent` hosts the trailing
  items and refuses all 26 Control Center items with `Unknown Display ID '8859EB0C-36F6-F4E0-AFA3-E966A6EEC245'`
  (52 per boot, two boots, same count). That uuid is CoreAnimation's own fallback, computed when the framebuffer
  publishes no `IOMFBUUID` (`kern_CopyProperty key : IOMFBUUID not found`, then `Display 1 uuid set`), stable
  across the eleven boots `m27-mu-28` to `m27-mu-40` whatever the `ProductAttributes` say (`ProductID`/
  `SerialNumber` 1 in `m27-mu-40` changed nothing); the space model's identifier is the keyword `Main`, so the
  two namespaces never meet. **Fix tried (uncommitted kext change):** publish `IOMFBUUID` (16 bytes,
  `d77d15b0-0001-4000-8000-000000000001`, ours and never to change) under `dtvfbuuid=1` and `DisplayContainerID`
  (the same value as a string) under `dtvfbcontainer=1` (prelinks `g1-z3` and later); **side effect:** with both,
  WindowServer disables the panel (`Display 1 setEnabled:0`) and brings up a 1920×1080 virtual display instead
  (`m27-mu-44`/`45`), while `m27-mu-46` without `dtvfbuuid` keeps 1280×800. **Answered negatively for
  `IOMFBUUID` (2026-12-17, `m27-mu-48`):** with the two properties split (`g1-z6`), `dtvfbuuid=1` **alone** still
  disables the panel — 36 lines at 1920×1080, console frozen to T+30 — so the `IOMFBUUID` route is dropped and
  this question stays open. **How to answer (remaining):** publish a 128-byte `DisplayEDID` (vendor `DTV`,
  product 1, serial 1, a 1280×800@60 detailed timing) so CoreDisplay derives one identity for both namespaces
  (CoreAnimation and the packages model) in the documented way, on a boot that reaches the desktop; proof:
  `Display 1 uuid set` + `active display changed to <our uuid>` + `Unknown Display ID` count 0 +
  `trailingItems.count` > 0 + content between x=382 and x=1237 in the T+55 capture;
  `dtvpanicall=1 dtvpanicname=MenuBarAgent dtvpanicafter=N` (patch 0158) inside the refusal burst to read the
  lookup itself.
  **State (2026-12-18, the usable desktop mission, `reports/night-b`, `night-b9`, bench tree):** the identity is
  now published two ways, each behind a boot-arg of the kext (commit `dae51cf`).
  `dtvfbpid=1` (`ProductID` as the 64-bit number `0x3141`, « A1 », the form SkyLight decodes for a built-in panel)
  removes WindowServer's Gestalt fallback — `Using Gestalt Model ID` 3 → 0 in `m27-mu-52`; in `m27-mu-49` that
  fallback then failed on `Failed to copyDeviceTreeProperty(IODeviceTree:/arm-io soc-generation)` — but the display
  stays `(primary, Unknown)` and MenuBarAgent refuses its 26 items twice (`Unknown Display ID '8859EB0C-…'` ×52).
  `dtvfbuuid=2` (`IOMFBUUID` as the 36-character string `D77D15B0-0001-4000-8000-000000000001` plus a 128-byte
  `IODisplayEDID`) **keeps the panel** (`m27-mu-53`: 0 lines at 1920×1080, where the 16-byte form of `dtvfbuuid=1`
  disabled it): CoreAnimation takes our uuid as is (`IOMFBUUID not found` 0), WindowManager adds space 1 on
  `D77D15B0-…`, NotificationCenter sees it and ControlCenter persists it (`LastSelectedDisplayUUID`) — and
  MenuBarAgent refuses it the same way (`Unknown Display ID 'D77D15B0-…'` ×52). So the refused id is the one
  everybody else uses; the agent's own table (`MenuBarCore.DisplayModelController`, built from `NSScreen`) prints
  nothing, and empty, late or keyed otherwise cannot be told apart from the logs.
  The refusal alone does not empty the right side: in `m27-mu-52` the 26 refusals come at 19:22:17 and the bar still
  draws an item two minutes later (campo's Spotlight loupe, 19:24:24). **Spotlight lost** in `m27-mu-53`: the
  session's MenuBarAgent was ready only at 20:14:59 (T+38.8), 15 min after the Dock, and `campo` (Siri AI, the
  loupe's owner, spawned at T+27.5) never connected to it before the harvest ended at T+50.5 — a late agent, not the
  identity. `dtvfbuuid=2` left the recipe after `m27-mu-54`; `dtvfbpid=1` stays.
  **Still open. How to answer, one boot each** (`reports/night-b9`, staged in `mission-apfs/b9/`, not booted):
  (1) a Data-only pass with a LaunchAgent that restarts ControlCenter once after MenuBarAgent appears
  (`launchctl kickstart -k gui/501/com.apple.controlcenter`) and one that writes what a session app sees
  (`NSScreen.screens`, the CG uuid); proof: a second `MenuBarItemServer received connection from pid:<ControlCenter>`
  followed by `Creating status item …`, not a new burst; a new burst of 26 means the table lacks our uuid, and then
  (2) `dtvfbcontainer=1` with `dtvfbuuid=2` (the pair never tried); proof: `DisplayContainerID not found` 0, the
  panel kept, `Unknown Display ID` 0.
  `m27-mu-58` (`dtvfbpid=1` alone) gives the same count: `Unknown Display ID` ×52.
  **Answered (2026-12-19, on the Pi 5, `m27-hw-5` to `m27-hw-12`): the identity was never the cause.** ControlCenter
  had not started. `sample` in the guest (`m27-hw-11`, `logs/uart_20261219-183119.log`) shows its main thread, in
  `NSApplicationMain`, in `+[AVOutputContext sharedSystemScreenContext]` → `FigXPCRemoteClientCreate`: a synchronous
  message to `com.apple.coremedia.routingcontext.xpc`, whose owner is `audiomxd` — which **our own boot argument**
  hid (`dtvhidepath=…,/usr/libexec/audiomxd`, Q185). `launchd` keeps the port and tries again every 5 s, so the
  message is never refused. With `audiomxd` back (`m27-hw-11b`), ControlCenter connects to MenuBarAgent, and in
  `m27-hw-12` the clock, the Control Center icon and the network's are in the menu bar
  (`trailingItems.count` 4, `logs/screen_hw12.jpg`). What was ruled out on the way: the identity shared by
  SkyLight and CoreAnimation (`dtvfbuuid=E1B1AA43-…`, `m27-hw-8b`) changes nothing; the 26 `Unknown Display ID` are
  written when the agent starts, whatever the identity, and say nothing about the clock; starting ControlCenter or
  MenuBarAgent again changes nothing while `audiomxd` is hidden (`m27-hw-9c`).
- **Q183 — why does the first WindowServer stall on four cores (no exit, nothing presented)?** Opened
  (2026-12-17, the full desktop mission, `reports/desk-a`, boots `m27-mu-41`/`45`/`46`). On one core the first
  instance exits by SkyLight's clientless countdown after 41 s (Q153) and the second draws the desktop; on four
  cores `loginwindow` connects to the first instance, then the render blocks: `timed out fence`, command buffers
  of 161 s and 288 s whose fragment shader took milliseconds with « the rest waiting » on `rw_pipe_lock`, the
  recursive lock that serializes all calls into the single Gallium softpipe context
  (`tools/gpu/metal/DtvMetalDevice.m:169-195`), and every `present` is black. **How to answer:** one four-core
  boot (`--dtb-cpus 4`) with `dtvpanicall=1 dtvpanicname=WindowServer dtvpanicafter=600` (patch 0158): a thread
  in `DtvMetal` `rw_pipe_enter`/`pthread_mutex_lock` (`DtvMetalDevice.m:187`) while another is inside the softpipe
  context convicts `rw_pipe_lock` — then serialize differently (a single queue on the commit side); if all the
  threads sit in `mach_msg`/CoreAnimation fence instead, the block is elsewhere (the SkyLight predicate or
  countdown).
  The same race shows on one core: in `m27-mu-50` (the reproduction of `m27-mu-49`, same recipe, new clone) the first
  instance did not exit early either, died of `SIGTRAP` at T+20, and no user session came (white screen from T+30):
  whether the first WindowServer takes its early exit decides the boot, on one core as on four.
  **Update (2026-12-18, the usable desktop mission, `reports/night-a`, `night-a2`, bench tree):** the one-core half
  is named. In `m27-mu-50` the first instance's initialization took 14 min 24 s instead of 34 s: 3 min 22 s waiting
  for `clocksyncd` to accept its `com.apple.timesync.expositor` connection, then 10 min 08 s while `audiomxd`,
  launched on demand meanwhile, ran its no-user loop on the one vCPU (939 216 of the 969 588 log lines of that
  window); the clientless countdown never fired on an empty server, loginwindow connected to it, and it died of a
  `brk` in CoreFoundation because the Metal plug-in's tolerant forwarder set a return value for
  `-[DtvMetalTexture didModifyData]`, a `void` method (fixed in `23599ff`). The swap accounting is innocent (Apple's
  `swap_wait_gated` answers swap by swap, and our queue never fills under TCG). Hiding `audiomxd` is Q185; with it the
  first two WindowServers of `m27-mu-54` exited early. The four-core stall itself (`rw_pipe_lock`) is unchanged: no
  four-core boot was run.
  **Answered in part (2026-12-18, logs only, `reports/smp-q183`): neither a kernel SMP defect nor a starved lock
  holder, but the synchronous `-commit` of the Metal plug-in, and no stall.** The kernel side is sound: the four
  cores take their own timer and IPIs (`m27-mu-46`: `cpu 0 after 30 s: 3153 timer interrupts, 304 IPIs` … `cpu 3 …
  283, 31`); Inokinoki's two SMP defects (`claude/smp-self-ipi`, patches 0053 and 0054, Apache-2.0) are absent here —
  `DtvCPU::initCPU()` already sends the self-IPI that clears `SIGPdisabled` and `startAll()` waits for it, and the
  GICv2 of `pexpert/arm/pe_gicv2.c` serves the timer from `GICC_IAR` on purpose and disables only a SPI without a
  handler. Every four-core command buffer logs `after waiting 0 ms for the context`: the commit holds
  `rw_pipe_lock`, the « rest waiting » lines are pipeline creations queued behind it, and the same lines exist on one
  core (`m27-mu-40`, `m27-mu-58`). The login screen's 4-draw frame (its blurred background) takes 30 to 60 s on four
  cores against 119 to 165 s on one. What holds is the commit itself: it runs the whole frame on CoreAnimation's
  WindowServer thread (`WindowServer[102:33d]`, whose `Timer delayed by N s` repeats every command buffer's time to
  the second), SkyLight's main thread is silent during each commit, and SecurityAgent's login steps resume each time
  a commit ends — the login advances one step per frame. It was advancing when the boot was cut (`Autologin
  proceeding` 10:40:29, `Login Window login proceeding` 10:41:16, home-directory mechanism 10:42:47; harvest at
  10:45, 30 min; `m27-mu-45` ran 15 min), while on one core the Dock comes at T+24 and the desktop at T+40-45; and
  `m27-mu-45`/`46` predate the `audiomxd` lever (Q185: 791 531 lines of its no-user loop in `m27-mu-46`). At four
  cores loginwindow reaches the first WindowServer in time (56 s against 10 min 45 s), so the clientless countdown
  does not fire: the normal path, not a fault. **Lever (uncommitted, opt-in):** `dtvmetal_async=1|2` in
  `tools/gpu/metal/DtvMetalDevice.m` runs command buffers on one serial submission thread, in commit order, under
  `rw_pipe_lock`, and `-commit` returns at once (2: `-waitUntilScheduled` also waits for the run, so a present that
  follows it copies a finished surface); the surfaces a buffer writes back are in use until then. Staged as
  `mission-apfs/gpu8` (base `gpu7c` → `gpu8`), not booted. **How to answer:** one four-core boot (`--dtb-cpus 4`,
  60 min, `audiomxd` hidden) with `dtvmetal_async=2`; proof: `the first -waitUntilScheduled comes from thread …`
  (or its absence: then mode 2 is mode 1), slow command buffers on `thread … dtvmetal.submit`, `Timer delayed by` on
  the CoreAnimation thread down to seconds, SecurityAgent's gaps no longer aligned on command buffer ends,
  `ReturnFromAuthCopy` then the Dock; a present of a surface before its run's `written back` line convicts the
  missing display-side wait.
  **On the Pi 5 (2026-12-18, `m27-desk-4`, `HIL_JOURNAL.md`):** four cores under the same kernel and the plug-in as
  committed (synchronous `-commit`), with `cpus=4 ml-timeout-lock-scale=100 ml-timeout-ticket-lock-scale=100` and
  `audiomxd` hidden: `DtvCPU: 4 of 4 CPUs running` at +87.9 s, 0 panic over 40 min, the first WindowServer keeps the
  session and draws (no early exit, the normal path the report describes), the Dock 5 min 00.7 s after its spawn
  against 8 min 55.6 s on one core (`m27-desk-3`), and the desktop on HDMI from the capture 12 min 17 s after the
  run's start to its end (`logs/screen_desk4_t40.jpg`; `configs/macos-27/lab/README.md`, « The desktop on the Pi 5 »).
  The four-core run is the SSD's second boot, so the first login's work was not redone in it. Under QEMU, the
  four-vCPU boot with `dtvmetal_async=2` (`m27-mu-60`, base `gpu8`, prelink `g1-hq4`, no `--input`): 0 panic, `DtvCPU` 4 of 4, the first WindowServer exits early after 39 s; the Dock 35 min 54 s after the first WindowServer's spawn (one vCPU, `m27-mu-58`: about 24 min) and the desktop forming at T+55 (menu bar, Dock with 5 icons); `dtvmetal_async=2` runs without deadlock, but command buffers run up to 554 s after their commit (`a command buffer of 4 draws … took 27568 ms … 554545 ms after`): the submission queue builds a backlog and nothing is gained under TCG — the mode stays opt-in, and the real GPU (V3D) on the Pi 5 is the lever.
- **Q184 — why does a pointer device make WindowServer present full frames in a storm, and does a cursor plane end
  it?** Opened (2026-12-18, the usable desktop mission, `reports/night-a`, « m27-mu-54 », bench tree).
  **Answered (2026-12-18, `m27-mu-58`):** a cursor plane ends it — details below.
  Its reproduction (`m27-mu-59`): **not reproduced**: 0 panic and the plane accepted at first (`cursor surface 6 set 128x128`), but WindowServer[207] logged `Cursor disabled: failed set_cursor_surface` at 00:01:10 and 00:15:36 and stayed on the software cursor: 23 040 full-frame swaps by T+45 (`layers 0x1`), the desktop never drew (black at T+40 and T+45); `m27-mu-58` had the same failure twice but WindowServer took the plane back. The cursor plane's acceptance is a race (Q184); reopened: the next test is a boot where WindowServer never logs `failed set_cursor_surface` (the cursor swap completed before QuartzCore's check).
  In `m27-mu-54`, the first boot whose pointer driver attached (`DtvUSBHIDPointer started on unit 1`), WindowServer
  showed a cursor (the wait cursor at (0,0)) and presented **42 060 swaps** (≈ 925 a minute over 46 min;
  `m27-mu-51` 11 880, `m27-mu-52` 4 620, `m27-mu-53` 240), nearly all full frames on layer 0 (722 `layers 0x1`
  against 1 `0x2` in the logged `swap #` lines; `m27-mu-51`: 173 against 46), each rendered by the software Metal and
  copied by the kext; the storm comes before any injected movement, and the desktop was never drawn.
  QuartzCore logs `Cursor disabled: failed set_cursor_surface` and falls back to `CADisplay use SW compositing
  cursor` (also 1 to 4 times in each of `m27-mu-50` to `m27-mu-53`); IOMobileGraphicsFamily 27.2.1 has no cursor
  code of its own, and Apple's paravirtual display programs the cursor from layer 1 of a swap (surface at
  `req+0xb88`, origin at `req+0x61`/`+0x65`, `program_hardware_cursor_gated`), which our kext ignored, holding each
  cursor swap 16 ms. `m27-mu-54` also had `dtvfbpid=1`, `dtvfbuuid=2` and `dtvswapexact=2`: a confounder.
  **The fix (commit `78ab3af`, prelink `g1-hq4`):** `dtvfbcursor=1` publishes `CursorPlane` = 1, completes a
  cursor-only swap at once (and a presented frame early when a cursor swap waits behind it), and blends layer 1's
  BGRA image over the console frame at macOS's position, with a save-under; every access to the console in this path
  is one aligned 32-bit load or store.
  **The first form panicked** (`m27-mu-56`, prelink `g1-hq3`, `dtvfbuuid=2` off): macOS took the plane (`cursor
  surface 6 set 128x128`, `cursor at (5, 5)`), then right after swap #2 the kernel died of `Unaligned kernel data
  abort` (esr `0x96000021`) in the `memcpy` of the pixels under the cursor to the console — device memory, at an
  unaligned address.
  **Measured with the fix** (`m27-mu-58`, the same recipe on `g1-hq4`): 0 panic, ~9 400 swaps at T+30, almost all
  cursor-only and completed at once (against the 42 060 full frames of `m27-mu-54`), the desktop drawn at T+40, and on
  the captures macOS's cursor follows the injected move (`m27-mu-58-e1-moved.png`) and a hover over the Finder in the
  Dock shows its label (`m27-mu-58-e6-typed.png`). The keyboard's reports reach `handleReport` (0x0) in the same boot
  without a visible effect: not this question.
- **Q185 — `audiomxd`'s no-user loop starves the first WindowServer on one core: is hiding it the right lever, and
  what does the session lose?** Opened (2026-12-18, the usable desktop mission, `reports/night-a`, `night-a2`, bench
  tree). `audiomxd` is launched on demand by a lookup of `com.apple.airplay.agent.services` from `AirPlayXPCHelper`,
  itself woken by `coreaudiod`'s reload of the `AirPlay.driver` HAL plug-in (an inference from timing, 235 to 632 ms
  between the lookup and the spawn, and from the name's only vendor; who wakes `coreaudiod` is not logged).
  Before a console user exists, `BTAudioRoutingRequest` cannot create its XPC to the user's
  `com.apple.BluetoothServices` (`### UpdateAudioState failed to start XPC: kUnexpectedErr (No user logged in)`), the
  invalidation is read as `audioaccessoryd died`, `MXSessionManager` resyncs and the request is made again: 8 lines a
  turn, 1 to 10 ms, no backoff (366 738 turns in `m27-mu-50`, 50 756 in `m27-mu-49`, 0 in `m27-mu-51`, where
  `audiomxd` came after the session). It stops only at login. When it starts during the first WindowServer's
  initialization it eats the clientless countdown's margin (36.1 s under the loop against 13.6 to 16.3 s without)
  and decides the boot (Q183).
  **Lever in the recipe since `m27-mu-54`:**
  `dtvhidepath=/System/Library/CoreServices/UserAccountUpdater,/usr/libexec/audiomxd` (patch 0159: up to 8 exact
  paths, `dtv_permissive=1` only): `audiomxd` answered `ENOENT`, and the first two WindowServers exited early. The
  cost: no audio daemon — `com.apple.audio.AudioSession`, `com.apple.mediaexperience.endpoint.xpc` and
  `com.apple.coremedia.systemcontroller.xpc` have no server, and ControlCenter, MenuBarAgent and `corespeechd` lose
  the volume and the AV session. The `dtvhidepath` row of `docs/security-debt.md` names `UserAccountUpdater` only.
  **How to answer:** (1) over the boots with the lever (`m27-mu-54`, `m27-mu-58`, `m27-mu-59`), count 0
  `Successfully spawned audiomxd`, the first WindowServer's `exit(0)` before loginwindow connects, and any client
  stalled on one of the three names (a new wait in ControlCenter or MenuBarAgent); (2) the cleaner lever, one boot:
  `launchctl disable system/com.apple.audiomxd` written by a guest pass on Data
  (`/private/var/db/com.apple.xpc.launchd/disabled.0.plist`, name and format to be read back by the pass: not proved
  yet); proof: no `audiomxd` pid, and `launchctl print-disabled system` printing it; (3) if the boot-arg lever stays,
  the `dtvhidepath` row of `docs/security-debt.md` names `audiomxd` too.
  **Answered (2026-12-19): no. It cost the menu bar's clock and Control Center (Q182)**, which wait for `audiomxd`
  without end. The reason to hide it was one vCPU under QEMU; on the Pi 5's four cores it runs beside the first
  WindowServer and the desktop comes as before (`m27-hw-11b`, `m27-hw-12`). `dtvhidepath=` names
  `UserAccountUpdater` alone again. With nothing hidden (`m27-hw-13`, `logs/uart_20261219-190645.log`)
  `UserAccountUpdater` still does not return in 5 min and the Dock never starts. It no longer waits in
  `com.apple.controlcenter.updater` but in `ScreenTimeUAU`, in `-[NSTask waitUntilExit]`: a program that plug-in
  starts does not end, or its end is not told. Which one it is, is what to look at next.
- **Q186 — does the Pi 5 mount the macOS 27.2.1 root from the USB SSD, and how far does the boot go?** Opened
  (2026-12-18, the usable desktop mission, `reports/night-f`, `HIL_JOURNAL.md`). On the board the macOS 27 kernel
  boots from the network set (`m27-desk-1`: the XNU banner at +71.0 s, the console on HDMI), and with the PCIe node
  in the ADT (`m27-desk-2`, `--pcie-brcm`) PCIe2, RP1, both DWC3 xHCI, a USB keyboard and the SSD are found
  (`docs/facts.md`, « The macOS 27.2.1 set on the bench unit »); the boot ends on `Still waiting for root device`
  because the SSD does not hold the image. The step left is the author's: writing the `gpu7c` image on the SSD
  (`work/mission-apfs/pi5/WRITE-SSD.md`, bench tree; `configs/macos-27/lab/README.md` gives the command shape).
  What follows is unmeasured on the board: 4 GB of RAM where QEMU had 8 (Q130), a 1920×1080 framebuffer where QEMU
  had 1280×800, one core (`cpus=1`).
  **How to answer:** after the write and its checks (`fsck_apfs -n`, the hash of both sides), a set of the current
  prelink with `mk-pi5-set.sh`, then `hil run --timeout 480 --wait-sd 0 --expect 'dtv usb-disk: unit 0'`; proof, in
  order: `Got boot device = IOService:/IOResources/DtvUSBBlock/…/IOGUIDPartitionScheme/…`, `apfs: mountroot called!`,
  `handle_mount: … mounted RO and is the system volume of a volume group`, then `launchd`, `loginwindow`,
  `WindowServer` and `dtvmetal[WindowServer …]`; then the 60-minute run (`--no-stop`) with `hil-screen` captures. A
  stop at `Still waiting for root device` after `dtv usb-disk: unit 0` means the SSD's volume group is not the one the
  payload names (`368C57E1-…`).
  **Answered (2026-12-18, `m27-desk-3` and `m27-desk-4`, `HIL_JOURNAL.md`):** yes — the board mounts the root from the
  SSD and draws the desktop. The author wrote the SSD at 09:30Z (`dd` of `apfs/ssd-27.2.1-gpu7c.img`, 69 258 444 800
  bytes, at 390 MB/s; whether the `fsck_apfs -n` and hash checks were run is not recorded). `m27-desk-3` (prelink
  `g1-hq4`, the line of QEMU's `m27-mu-58`, `cpus=1`): `Got boot device = IOService:/IOResources/DtvUSBBlock/…/USB USB
  HIKVISION PSSD Media/IOGUIDPartitionScheme/Container@2/…/Macintosh HD@1`, `apfs: mountroot called!`, the System
  volume mounted as the root of its volume group, `/sbin/launchd` at +85.0 s of the capture; the first WindowServer
  takes its early exit after 27.2 s and the Dock comes 8 min 55.6 s after its spawn (guest clock); 0 panic. On HDMI,
  from the capture 16 min 28 s after the run's start to the last one 19 min later, the same frame: a macOS desktop with
  a still Apple wallpaper drawn by macOS (a Golden Gate photograph, likely the Aerials still), the Finder's menu bar
  with Spotlight, the Dock with five icons (the Finder's whole), the « Macintosh HD » label without its icon, the cursor
  and the Keyboard Setup Assistant macOS opened for the USB keyboard (`logs/screen_desk3_t36.jpg`). On four cores
  (`m27-desk-4`, the SSD's second boot: `DtvCPU: 4 of 4 CPUs running`) the Dock comes 5 min 00.7 s after the first
  WindowServer's spawn and the same desktop is on screen from the capture 12 min 17 s after the start
  (`logs/screen_desk4_t40.jpg`). The 4 GB of RAM and the 1920×1080 framebuffer raised nothing visible in these two
  runs (no panic, no `dtv crash` of a desktop process). The recipe, the table and the criteria are in
  `configs/macos-27/lab/README.md`, « The desktop on the Pi 5 »; the facts in `docs/facts.md`. Left open elsewhere:
  the clock and Control Center (Q182), the disk icon's image (Q180), and Metal on the V3D instead of softpipe.
- **Q187 — why did `diskarbitrationd` know no disk?** **Answered (2026-12-20, `m27-hw-52`):** our own kext did it. `DtvMediaIcon` took
  `IOMediaIcon` off every medium of our disks, a first answer to Q180 that did not give the icon; the daemon makes no disk of a medium
  without that name. `diskutil` printed nothing, `DADiskCopyDescription()` was NULL for every volume, `filecoordinationd` read the path of
  a volume in that NULL and died in a loop. The code is gone: each volume has its description, macOS mounts what it finds, and the
  picture of "Macintosh HD" stays (`tools/guest-update/volume-icon.sh`). A disk with no picture of its own is drawn without one, as before Q180.
- **Q188 — a real Mac's security: what is left on the board?** Open (2026-12-22, `m27-hw-132`). (a) **Answered** (`m27-hw-149`): WebKit's GPU process maps our
  Metal plug-in by a narrow answer of the kernel (patch 0225, its row in `docs/security-debt.md`), and WebGL is drawn by the GPU at 57 to 59 images/s. The
  user client was allowed already; three calls of Mesa and of our library were not (`docs/facts.md`).
  (b) The cryptexes are copies, not the sealed images (patch 0222). (c) At the first login of a strict start, `opendirectoryd` answers nobody for 25 to 45 s, or our own job is held for a minute. The everyday profile does not
  do it. Its threads wait at the lowest priority; a larger share for them (patch 0221) did not help. Next: which programs take the processors then.
- **Q189 — why are the widgets of the desktop drawn with noise?** Answered (2026-12-22, `m27-hw-153`). The shader compiler
  read a pixel's colour from the tile buffer in several words, and a thread switch of a spill came between them: the
  second word was another thread's. Mesa patch 0026 keeps the switch out. The icons composed anew did not share the cause:
  they had two of their own, strips that were not cut at an index of all ones and a surface whose caches the kernel did
  not maintain (patch 0226); they are right since `m27-hw-161`.
- **Q190 — why have most icons of System Settings a colour and no symbol?** Answered (2026-12-27), seen right on the board
  (`m27-ssd-07`). At 52 pixels and under, CoreUI draws the symbol twice as large and CoreImage scales it down by two compute kernels. Its stitcher builds them on a function
  that returns by value a struct with a texture, a sampler and a pointer; our translator returned the numbers of a struct and left its pointers undefined, so the pipeline was
  refused, without a line in the log, and CoreImage gave an empty picture. Such a call is now translated in its place (`call_in_place`, `tools/gpu/air/air_to_nir.c`;
  `tests/test_air_returned_pointers.py`, `tests/test_metal_coreimage.py`), and a refused compute pipeline is printed. At least 24 of CoreImage's kernels were refused so; none is now.
  Not explained: on the board the symbols of several layers (`gear.badge`) were right before. **Open beside it:** RenderBox samples texels of new textures that nothing wrote,
  which may leave a dark band in an icon; 11 of CoreImage's filters differ from a Mac's (softpipe); `CIDepthBlurEffect` crashes on our device.
- **Q191 — why were some of Spotlight's icons coloured noise, or missing?** Answered (2026-12-28), seen right on the board
  (`m27-ssd-15`). It was every picture that a program leaves in its own memory and that is drawn at less than half its size;
  Spotlight has icons of 128 pixels at 30. QuartzCore asks the device `-supportsBufferlessClientStorageTexture`. Apple's
  devices say no (an M4's); `_MTLDevice` says yes for a class that does not answer, and ours did not. Told yes, QuartzCore asks
  for a texture of eight mipmap levels over the pixels of the first, and for nothing that makes the others: they were what the
  memory had held before, an older icon at times. Told no, it copies the picture in and has the levels made. The Finder's and
  the Dock's icons are drawn at their size, and Calendar's is a surface. Of the 365 answers without an argument that
  `_MTLDevice` has a default for, this is the only yes of ours that an M4 says no to, but for two about emulations that nothing
  here reaches. (Found with `CARenderer` in a program of our own, whose calls to the device were listed on a Mac and on the Pi.)
- **Q192 — why does the everyday profile keep the Wi-Fi off?** Open (`m27-ssd-14`). Twice out of twice
  `networksetup` says `Off (forced)` and « all AirPort network services are disabled », and macOS disables the interface at the
  start; the same disk in the strict profile joins by itself. The two command lines differ by `dtvapplesec=255`,
  `dtvsbcheck=1` and `ipc_control_port_options=0`. **Answered in part (`m27-ssd-16`):** with the strict
  profile's line and System Integrity Protection off, the Wi-Fi is joined. It is the stand-in for Apple's Sandbox and AMFI, not
  the missing protection. The installer has no such profile any more (`open` took its place, `m27-ssd-17`); the lab's `daily` has it still.
- **Q193 — why has a mounted disk image no icon on the desktop?** Open (`m27-ssd-15`). `NSWorkspace` gives an empty picture for
  the volume, before anything is drawn. Its `IOMediaIcon` is `Removable.icns` of `IOStorageFamily.kext`, which is there. The
  start disk has an icon file of its own (`tools/guest-update/volume-icon.sh`).
- **Q194 — why did `locationd` crash at more than half of the starts?** Answered (2026-12-28), mended and seen on the board
  (`m27-ssd-18`, patch 0257). A thread that waits in `dispatch_sync()` has its place in the queue on its own stack; the kernel
  let it go before its turn, the stack was used again, and the queue then ran what it found there. The libdispatch of macOS 27
  sends the kernel a guess of who runs a queue: a kevent of `EVFILT_WORKLOOP` whose `fflags` are 0x388, 0x200 of them unknown to
  the published kernel, whose `ident` is the guessed thread. Ours made it a wake given in advance. It is a race, so nothing but
  `locationd` had shown it; a program with two threads of different priorities and one serial queue fails within seconds.
  Macs were right in all these runs. (Found with a log of each `kevent_id()` of such a program, interposed.)
- **Q196 — does macOS lose a thread that was asked for?** Answered (2026-12-29): yes, macOS 27.0.1 on a Mac, each time
  `tests/guest/lost_request_guest.c` asks for a thread and gives the guess of Q194 in one call. The kernel takes the guess although
  a thread was asked for; the thread comes, is given nothing, for an owner is known, and leaves; the same request made again calls
  nobody. In programs it is a race of microseconds. Our kernel with macOS 27's own rule stopped a test program for ever in one run of
  a dozen; with "no guess beside a request" it did not in 14 (patch 0257). The words of macOS 27.2.1's kernel are the same at
  that place. The same test program was not stopped once in 484
  runs on a Mac (an M4, macOS 27.0.1).
  Since 2026-12-31 a program with public functions only does it on that Mac: `tests/mac/queue_stop.c`, 5 and 7 groups of queues of
  9 stopped in 60 s. Its queues stand on another queue: with one plain queue in each group, 37 million blocks and no stop. With the
  guess taken out between libdispatch and the kernel (`kevent_id()` interposed), 0 of 9, twice; with the same interposer and the
  guess left, 6 of 9 ([the page](articles/a-pi-found-a-bug-in-macos.md)).
- **Q195 — why does a restart take 16 seconds before the kernel's end?** Open (2026-12-28). `com.apple.fskit.msdos`, which macOS
  starts for the FAT volume of the start files, takes 5 seconds to end; launchd calls that a stall after 2, and has a report made
  of every process that is left, 14 seconds of work here. Nothing is lost.

- **Q197 — why did the Spotlight extension of Notes end at once on a new account?** Answered (2026-12-29), mended and seen on the board
  (`m27-ssd-20`, patch 0258). The daemon that asks it for the notes, `corespotlightd`, has no persona; `usermanagerd` gives it the user's by
  `mach_voucher_persona_for_originator()`, and our kernel answered `KERN_INVALID_ARGUMENT`. The extension runs under the system's persona (99),
  on a Mac too, and takes the user's from who asks: it had none, its group container was refused (`FAILED_TO_FETCH_CLIENT_LAUNCH_PERSONA`),
  and Notes ends a program that has no folder. `bank_task_is_persona_adoption_allowed()` lets an Apple program without a persona take one on a
  Mac only, under `XNU_TARGET_OS_OSX`, which our build does not define. (To see it again without a new account: put `CoreSpotlight` of
  `~/Library/Metadata` and the group container of Notes in the trash with the Finder, restart at once, open Notes.)
- **Q198 — why does `mds_stores` crash while the machine goes down?** Answered (2026-12-29): a fault of macOS's own, and a Mac has it too.
  Seen nineteen times since the evening of 28 December, in 75 restarts. The service is told to end while it opens the indexes of several
  volumes: `-[MDSSecureStore shutdown]` cancels its XPC connection, libxpc disposes of the connection's handler, and the block releases the
  store it holds, which is gone already (`_xpc_connection_event_handler_dispose`, `_Block_release`, `objc_release`). It needs no restart:
  with the index of a throwaway disk image of four volumes, stopped 0 to 60 ms after its start, 5 times in 42 on the Pi (macOS 27.2.1) and
  9 in 40 on a Mac (M4, macOS 27.0.1), by the same functions at the same offsets. A restart soon after a start meets it, for the indexes
  are still being opened. After a usual restart search answers; after dozens of such stops in a row macOS made the index anew. Nothing to
  mend in our kernel.

## Bluetooth on the macOS 27 route (2026-12-24)

| ID | Question | Why it matters | How to answer |
|---|---|---|---|
| Q102 | Are the C0 pin tables of the Bluetooth UART right (mux register 3, RTS as function 3, pad register 9)? | The bench's board is a D0; a C0 board with the wrong table would put the UART's lines nowhere | On a Pi 5 rev 1.0 (a C0): `dtvbt=1`, and `dtv-btprobe` answered in 10 s |
| Q103 | **Answered in part (`m27-hw-235`): a FIFO of 32 bytes, driven by its interrupt.** What does the UART of the bench answer: the FIFO's depth (64, 32 or 16), the automatic flow control's slack after RTS drops, the interrupt on GIC SPI 276? | The driver measures the depth and takes the interrupt at start; a chip that ignores RTS longer than the FIFO's slack loses bytes, and a line that never fires makes the thread poll | `dtvbt=1`: the line `UARTA at 107d50c000, FIFO N bytes` and `driven by its interrupt` or `polled`; then a 200,000-byte transfer (`ioreg -r -n BLTH -l`: `DtvBtStats`, `overruns`) |
| Q104 | **Answered: only as a root of the closure (`m27-hw-236`, `-237`).** Is `IOBluetoothFamily` started in our image, so that bluetoothd gets its heart beat? | bluetoothd waits for `IOBluetoothHCIController`; without it the menu stays off however good the port | `ioreg -l -w0 \| grep IOBluetoothHCIController`; if nothing, add `com.apple.iokit.IOBluetoothFamily` to the closure's roots (it needs `IOUSBHostFamily` and `IOReportFamily`) |
| Q105 | Which address does the Pi's own firmware give Bluetooth (`local-bd-address` of its tree), beside the one the driver derives (the Ethernet port's, plus two)? | The two systems on one board should agree on who the Pi is, for the pairings | Boot Raspberry Pi OS once: `hciconfig -a` or `bluetoothctl show`; compare with `ioreg -r -n bluetooth -l` under ours |
