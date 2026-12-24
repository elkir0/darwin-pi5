# Apple's own USB stack

With the boot argument `dtvusb=apple` the board's two USB controllers are driven by Apple's own stack, taken from macOS
27.2.1's kernel collection: hubs, disks and flash drives (Bulk-Only and UAS), keyboards, mice, gamepads, network adapters,
audio, whatever has a driver in macOS, plugged and unplugged at will. Without the argument nothing changes: our small stack
(`DtvXHCI`, `DtvUSBBlock`, `DtvUSBHID`: one Bulk-Only disk, keyboards and mice on the root ports, [usb-ssd-root.md](usb-ssd-root.md))
keeps the controllers.

State on 2026-12-24: it works on the board, and is not in the `daily` profile yet. `m27-hw-251`: macOS starts from the root SSD through
UAS with its streams, first picture at 13.2 s, the desktop, 158,263 interrupts in the first minute, none sent again, no I/O error;
200 MiB written and read back the same, `fsck_apfs` clean. In reads 300 MB/s by 1 MiB (as our stack), 183 by 64 KiB (ours 241), 20 by
4 KiB one at a time (ours 37). A keyboard receiver works beside it.

Not tried on the board: hubs, another disk, a Bulk-Only disk with the final window, audio, network and serial adapters, cameras,
gamepads, plugging and unplugging while macOS runs, sleep, a run of hours. The recipe is two arguments: `dtvusb=apple sbc=0x800`
([UNMAP is off](#unmap-is-off)).

## The pieces

| Piece | Whose | What it does |
|---|---|---|
| `iokit/Kernel/arm/DtvUSBHost.cpp` | ours, kernel | finds the controllers, takes them back from the firmware, serves their interrupts, and publishes them |
| `iokit/Kernel/arm/dtv_pci_bridge.c` | ours, kernel | on the Pi 5, the PCI configuration space of two functions that are not on a PCI bus |
| `iokit/Kernel/arm/dtv_xhci_handoff.c` | ours, kernel | halts and resets a controller the firmware left running, each wait bounded |
| `iokit/Kernel/arm/DtvDMAWindow.cpp`, `dtv_dma_window.c`, and a few lines of `IODMACommand.cpp` | ours, kernel | RP1's addresses and the caches, for these controllers only |
| `BCM2712PlatformExpert::PMRegisterDevice()` | ours, kernel | puts the devices of this stack in the power tree under their providers |
| `kexts/DtvGraphics/DtvPCIBridge.cpp` | ours, kext | a host bridge of IOPCIFamily over the first two |
| `IOPCIFamily`, `IOUSBHostFamily`, `AppleUSBXHCI`, `AppleUSBXHCIPCI`, `AppleUSBHub`, `AppleUSBHostCompositeDevice`, `IOUSBMassStorageDriver`, `IOSCSIArchitectureModelFamily`, `IOUSBHostHIDDevice`… | Apple's | the stack, from the collection, unpatched but for its barriers (below) |

The knowledge of what Apple's driver needs of RP1 is Project Malum's and Pectin's (`THIRD_PARTY_LICENSES.md`), who run it on
Apple's own kernel image by redirecting functions of it. Here the kernel is built from source, so what they hook is written
where it belongs, and Apple's code is not redirected anywhere.

## How a controller becomes a PCI device

`AppleUSBXHCIPCI` matches a PCI function of class `0x0c0330`. RP1 is one PCI function, with its two controllers behind BAR1 at
`0x200000` and `0x300000`. `DtvUSBHost` waits for `DtvPCIe`, puts each controller in host mode with the Raspberry Pi's quirks,
halts and resets it, and shows it as function `00:00.0` or `00:01.0` (`1de4:0001`, no capability, one BAR of 1 MiB). `IOPCIFamily`
places the two BARs in a window of bus addresses of our own (`0x40000000`); when it makes a memory descriptor of one,
`DtvPCIBridge` gives it the physical address behind it. Function *i* is controller *i* wherever its BAR is.

A controller that answers all ones, is in a reset, does not halt in 20 ms or does not come back in 500 ms is not shown; the
other goes on, and so does the boot.

Under QEMU the functions are real ones, on the generic ECAM host: the same bridge gives their configuration space, less the
capability list, and hides whatever is not an xHCI controller.

## Memory

RP1's masters see the RAM through a window of the root complex, at an offset the firmware chooses (0 on this board), and outside
the coherency of the processor's caches. Apple's controller
driver asks for the IOMMU of its device (`iommu-parent`) and hands the answer to every `IODMACommand` it makes. Ours answers
with a `DtvDMAWindow`: an `IOMapper` that maps nothing, which `IODMACommand` knows. With one, a command

- gives its client bus addresses, and refuses a segment outside the window;
- cleans the caches before the transfer, and invalidates them after it if the device wrote, whatever the client asked;
- copies, through whole pages of its own that it keeps for the next transfer, a buffer the device writes that does not begin and end on a cache line: the line is
  shared with other data, and cleaning it after the transfer would write the old bytes back over the new. A disk's transfers
  begin and end on pages: they are never copied.

A descriptor may be shortened after its command was prepared: `IOUSBHostFamily` prepares its rings on whole pages, then gives them
the size it was asked for with `setLength()`. An IOMMU's mapping still answers for the prepared length; a window has none, so the
descriptor is walked again and the walk ends at its new end. The first version did not, and `IODMACommand::genIOVMSegments()`
went round for ever in the start of the controller (`m27-hw-240`, `usb-emu-01`).

What the controller and the processor share for good (rings, contexts, the event ring) must not be cached at all.
`AppleUSBHostController` asks that by itself when the processor has uncached normal memory (`kHasUCNormalMemory`, on this board
since patch 0193): it allocates with `kIOMapRealTimeCache`, and this kernel, unlike Apple's for a coherent machine, changes the
mapping the driver writes through. `DtvUSBHost` measures it before anything else and refuses to go on otherwise.

`AppleUSBXHCI` orders its writes against the doorbell with inner-shareable barriers, which say nothing to a PCI Express master.
`tools/prelink --outer-shareable` widens them in the prelinked copy (one bit of each instruction).

## Interrupts

RP1 sends one message for each of its lines and, in its level mode, waits for an acknowledgement before the next. Each of the
four event rings of a controller has a line (31 to 34, 36 to 39). `DtvUSBInterrupts`, an `IOInterruptController`, makes them one
level-triggered interrupt. `IOInterruptEventSource` then disables it in the filter and enables it again once the driver has
emptied its rings, and that is where the acknowledgement goes.

QEMU's controller asserts its line for the first event ring alone, and Apple's driver uses several: there a thread looks at the
others every millisecond and makes the interrupt pending by hand. A rate measured under QEMU says nothing.

As a safety net, a thread looks at each controller every 100 ms, every second after a minute: an event that waited over two
looks is sent again by hand, counted and said in the log.

## The power tree

`IOPlatformExpert::PMRegisterDevice()` puts every device directly under the root domain. Apple's stack counts on the real tree:
a controller stays on because its ports want power, and they because their devices do. Under the root domain
`AppleUSBXHCI` turned its controller off as soon as it had made its ports (`usb-m2-04`). `BCM2712PlatformExpert` now looks for
the nearest provider in the power plane, as `AppleARMPE` does, for the devices behind `DtvUSBHost` only.

## Keyboards, mice, gamepads

On a Mac most HID interfaces are taken by a DriverKit driver, `AppleUserUSBHostHIDDevice`. The collection also has the in-kernel
class, `IOUSBHostHIDDevice`, with personalities for every HID interface in the kexts meant for a safe boot
(`IOUSBHostHIDDeviceSafeBoot`, `IOHIDEventDriver`, `IOHIDEventDriverSafeBoot`: property lists without code). They are in our prelink,
so a keyboard works before anything of user space runs, and needs neither `kernelmanagerd` nor `driverkitd`.

## Building

`tools/prelink` learned three things for this closure:

- a *codeless* kext (a property list, no executable) is followed and emitted;
- `--stand-in com.apple.driver.AppleSMC` leaves a library out when the kernel defines what its users bind. `IOUSBHostFamily`
  names one class of it, `AppleSMCFamily`, to ask whether a service is one; the kernel has an abstract class of that name and no
  instance. The kext would bring Apple's coprocessor drivers with it, and a class `AppleSMC` beside ours;
- `--outer-shareable com.apple.driver.usb.AppleUSBXHCI`.

The roots to add to the everyday closure:

```sh
--root com.apple.driver.usb.AppleUSBXHCIPCI --root com.apple.driver.usb.AppleUSBHub
--root com.apple.driver.usb.AppleUSBHostCompositeDevice
--root com.apple.iokit.IOUSBMassStorageDriver --root com.apple.iokit.IOSCSIBlockCommandsDevice
--root com.apple.iokit.IOSCSIReducedBlockCommandsDevice --root com.apple.driver.USBStorageDeviceSpecifics
--root com.apple.driver.usb.IOUSBHostHIDDevice --root com.apple.driver.usb.IOUSBHostHIDDeviceSafeBoot
--root com.apple.iokit.IOHIDEventDriver --root com.apple.iokit.IOHIDEventDriverSafeBoot
--root com.apple.iokit.IOSCSIMultimediaCommandsDevice --root com.apple.driver.AppleUSBODD
--root com.apple.driver.usb.cdc.ecm --root com.apple.driver.usb.cdc.ncm --root com.apple.driver.usb.ethernet.asix
--root com.apple.driver.AppleUSBAudio --root com.apple.UVCService --root com.apple.driver.driverkit.serial
--stand-in com.apple.driver.AppleSMC --outer-shareable com.apple.driver.usb.AppleUSBXHCI
```

## Boot arguments

| Argument | Effect |
|---|---|
| none | our own stack, as before; the kexts above are in the prelink and find nothing |
| `dtvusb=apple` | Apple's stack on every xHCI controller of the board |
| `dtvusb=apple-emu` | QEMU only: the Pi's way (emulated functions, hand-over, cache maintenance and copies) over QEMU's controller |
| `sbc=0x800` | Apple's own: no `UNMAP` to any SCSI disk ([UNMAP is off](#unmap-is-off)). Part of the recipe |
| `usb-stream-policy=0` | Apple's own, read by `AppleUSBHostController::registerService()`: no streams |
| `usb3-lpm-policy=0` | Apple's own, the same place: U1 and U2 never armed on a SuperSpeed port |
| `AppleUSBXHCIPCI-debug=0x4000ffff`, `AppleUSBHostPort-debug=0x4000ffff`… | Apple's own: `<class>-debug`, a mask; bit 30 sends the messages to the kernel's log, so to the serial console |

## Reading a boot log

In this order, as on the board (`m27-hw-243`):

1. `dtv xhci: off, the controllers are for Apple's USB stack (dtvusb=)`.
2. `dtv usbhost: ring memory has the attribute 0x44`. Another value is refused: rings that stay cached corrupt memory.
3. `dtv pcie: in[bar4] pcie 0x1000000000 -> cpu 0x0 …` and `dtv usbhost: DMA window 0x0 -> bus 0x1000000000`. `bus 0x0` on a board with more than
   2 GiB is [the fault below](#the-memory-rp1-cannot-reach). "no inbound window covers the RAM" stops here.
4. `dtv usbhost: hc0 @ 0x1c00200000 xHCI 1.10, 3 ports, 4 interrupters, USBSTS … -> 0x00000001 after its reset`, and `hc1 @ 0x1c00300000`.
   "refused (-60)": it did not halt or come back; (-16): it was in a reset or not ready; (-19): no controller.
5. Eight lines `dtv pcie: RP1 IRQ vec 31 (level/IACK)`, 31 to 34 and 36 to 39.
6. `dtv usbhost: ready for Apple's USB stack`, then `PCI configuration DtvUSBHost` and `bridges 1, devices 2`.
7. `dtv pcibridge: 00:00.0: its interrupt and its DMA window set (0)` and `BAR 0x10 at 0x40…, registers at 0x1c00200000`.
8. `dtv usbhost: t=3s hc0 USBCMD … PORTSC …, N interrupts, 0 sent again`. "an event waited 100 ms for its interrupt" is the
   interrupt's fault, not the driver's: the stack goes on, slowly. Bit 2 of USBSTS is a DMA address the bus refused.
9. After each of these lines, the controller's global registers (`GTXTHRCFG 0x22080000`, `GSBUSCFG1` with 7 in bits 11 to 8,
   `GUCTL1` with bits 15, 17 and 19, `GUSB3PIPECTL` with bit 28: a value lost to a reset shows here), and one line for each device:
   `hc0 slot 1 state 3, endpoints 1:1 3:1s 4:1s`, the number of the endpoint and its state (1 runs, 2 halted, 3 stopped, 4 error;
   `s`, with streams). A transfer that never ends on an endpoint that runs waits for the device; on a halted or stopped one, for
   the driver.
10. The `IOMedia` of the disk, and the root.

To see one device's fate, `AppleUSBHostPort-debug=0x4000ffff`; to see the bus, under QEMU,
`--qemu-extra "-D FILE -trace usb_xhci_*"` of `tools/qemuboot` writes every register access and every transfer.

## The memory RP1 cannot reach

The first boots ran for 4 to 6 s, then transfers failed, under UAS (`m27-hw-243`, `-249`) and under Bulk-Only (`-246`): the same few
buffers at every retry while others worked, and our own stack read the same blocks without an error.

The firmware's window shows RP1 the memory at its own addresses (bus = cpu), and the root port keeps `0x80000000` to `0xbfffffff` for
RP1's registers. What RP1 asks for there does not go up to the memory: a buffer between 2 and 3 GiB is out of reach. The device tree
shows the memory at `0x10_00000000` instead (`dma-ranges` of `pcie@1000120000`). `DtvPCIe` opens that window as RC_BAR4, and
`dtv_dma_window_from_brcm()` takes it first. With it alone changed, the failures are gone (`m27-hw-251`).

RP1 does not say that it could not read: neither `USBSTS` nor `GSTS` showed an error. A disk could then be given wrong bytes and answer
that all is well, so the files written to the Data volume in the three boots above are suspect (`fsck_apfs` reads metadata only).
`DtvUSBHost` therefore refuses the controllers if the memory still crosses the root port's window: "memory at bus 0x80000000 +
0x40000000 is behind the root port's own window".

Ruled out on the way: `UNMAP` (`m27-hw-249` fails without it), the burst registers (the same boot had them), U1 and U2 (the link stayed
in U0). `m27-hw-250` proves nothing either way: the high window was open and not used.

## The kernel stack

A page brought in by a file system goes down through APFS, IOStorage, SCSI, UAS, xHCI and our DMA window on one kernel stack. Of its
16 KiB, 2 were left where `IODMACommand` asked for a page for a small copy, and the allocator went on to the random generator:
two shutdowns panicked (`m27-hw-251`, `-256`), seen as a « Spinlock timeout » on the generator's lock, for the thread that held it had run
past the end of its stack. With `dtvusb=apple` the kernel's stacks are of 32 KiB (kernel patch 0241), and a command has its page from
the start.

## UNMAP is off

`sbc=0x800` belongs to the recipe. `sbc` is an argument of Apple's SCSI disk driver; with bit 11, `IOSCSIBlockCommandsDevice` does not ask
a disk whether it has the command, and APFS does not trim (`m27-hw-249`: no `spaceman_trim_free_blocks` line). Without it `DtvUSBHost` says
"UNMAP is on for USB disks and not proved here".

It stays off until the list of blocks an `UNMAP` carries is proved on this board: a wrong one erases data. For it: 312,730 files of the
System volume identical to Apple's image after three boots with trims. QEMU cannot settle it: its disk is trimmed by `WRITE SAME`, never
by `UNMAP`.
