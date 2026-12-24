# The Bluetooth half of the CYW43455: what the two that did it know, and what macOS asks for

2026-12-24. `kexts/DtvGraphics/dtv_bt.c` (core), `DtvBluetooth.cpp` (shell) and
`tools.payload pack --bluetooth` bring the Pi 5's Bluetooth half to a serial port macOS's own
`bluetoothd` can use. Nothing ran on a board: this note is what was read, where, and what stays
supposed until the board says otherwise. The host tests are `tests/bt_host.c`.

## What the neighbours do, and what was taken

Both run Apple's stock kernel image of macOS 27.2.1 with their kext injected into it; their
drivers speak to Apple's `IOSerialFamily` through hand-made vtables (`malum-kext/vma2_kpi.hpp`),
and take the UART's interrupt through a device-tree node and an EL2 relay. Ours subclasses the
family as the other classes of our kext do (the header `tools/kexthdr` generates from the
collection) and takes the interrupt through `dtv_platform_spi_irq` as the Wi-Fi does.

| What | Project Malum, commit `8bb9bed` (`malum-kext/`, MIT) | Ours |
|------|--------------------------------------------------------|------|
| The pins of the two steppings | `bluetooth_cyw43455.cpp:147-161` `configure_pinctrl`: D0 mux register 2 (`+0x08`) `0x00f0ffff` → `0x00004444`, pad register 5 (`+0x14`) `0x000ff000` → gpio25 and gpio27 pulled up; C0 mux register 3 (`+0x0c`) → `0x00004443` (RTS is function 3 there), pad register 9 (`+0x24`) | the same two tables in `dtv_bt.c`, read as the DTS reads: `uarta_24_pins` |
| BT_ON and its power cycle | `:163-171` `power_cycle_cyw43455`: GPIO 29 low 50 ms, high 150 ms | the same |
| The UART's registers and clock | `bt_uart.hpp:9-45`: a 16550A with 32-bit registers four bytes apart; `bluetooth_cyw43455.cpp:41` the clock of 96 MHz; `:173-194` `uarta_set_baud`: the divisor `(clock + baud·8) / (baud·16)`, the latch, FCR `0x87`, MCR `0x2a` | the same constants, each with the line of the firmware's tree it comes from |
| The FIFO's depth | `bt_uart.hpp:206-231` `probe_fifo`: the loopback of the UART, 64, 32 then 16 | the same |
| The download of the firmware | `bluetooth_cyw43455.cpp:355-461` `upload_cyw43455_firmware`: HCI_Reset at 115200 (six tries), 3 Mbaud for the download, the minidriver `0xfc2e`, each record of the `.hcd` as a command, 115200 again for the RAM firmware, the version, the address `0xfc01`, 3 Mbaud and a reset to prove it | the same order, the records checked against the size of the blob before the first goes out |
| The address | `bt_address.hpp:12-30`: the `local-bd-address` the Pi's firmware writes in *its* tree | the board's through the firmware's property channel, as the Wi-Fi takes its MAC: the Ethernet port's, its last 24 bits plus two (the Wi-Fi's is plus one) |
| The interrupt | `:743-758` `bt_uart_interrupt`, `:770-810` `start_uart_interrupt`: the node `/arm-io/bt-uart` of `malum-xlate/malum_pack.py:77-91` (`interrupts = <308 1>`: SPI 276 as an INTID), proven with one transmit-empty interrupt at start | the core's handler moves the FIFOs under the UART's spin lock and gives the GIC line back itself when the UART is quiet; the thread unmasks it otherwise |
| The wake and the thread | `:922-1010` `bt_io_worker`: a wake a packet (`bt_uart.hpp:61-85` `PacketEnd`), 512 bytes of a long one, and the time-constraint policy (commit `8525462`) | the same rule, and the real-time policy on the shell's thread |
| The port | `:1101-1158` `bt_acquire_port`, the twelve functions of `IOSerialStreamSync`'s protocol (`serial_stream.hpp`) | `DtvBluetooth.cpp`, the same twelve slots |
| A port closed while it opens | commit `92cb449`: an open resynchronises the chip without the lock; closed meanwhile, the next open waited | `dtv_bt_open()` is asked of the shell's thread; the client that gives up aborts it, and the next open loads the firmware again if the load was cut |
| A wait that is interrupted | commit `24dd0f7`: `THREAD_INTERRUPTED` is 2 | the shell's waits are `THREAD_INTERRUPTIBLE` and answer `Aborted` on `THREAD_INTERRUPTED` |
| The chip's number for BlueTool | `bt_h4.hpp:91-100`: the answer to `0xfc79` carries chip `0x5c`, or is replaced by the 13 bytes of that answer when the chip's failed | the same, on the stream as it comes |
| The voice route | `bt_hci.hpp:112-167` `ScoRoute::command_complete`: behind an HCI_Reset of macOS's the route command goes first and its answer is kept (commit `f32c378`, corrected by `5fd2dc0`) | the same state machine, with its tests |
| The shared GPIO lock | `radio_pins.cpp`: one `IOSimpleLock` for the words the Wi-Fi, Bluetooth and power-button drivers change (commit `08416d8`) | `DtvRadioPins.cpp`: one `IOLock`, made when the kernel starts the kext, taken by both cores around each read-modify-write |

Pectin's driver (`drivers/bluetooth/bluetooth_cyw43455.cpp`, commit `d5fc79d`: the UART on GIC
SPI 276 instead of polling) is the one Malum's is ported from; `kernel/pack.py:507-517` writes the
node `/arm-io/uarta` (`brcm,bcm7271-uart`, `reg = <0x7d50c000 0x20>`) for its interrupt, and
`docs/runtime.md:157` says its kernel reports `kern.hv_vmm_present` as 0 to the Bluetooth daemon.

## The firmware's tree, read with `dtc` (2026-12-23)

`build/bcm2712-rpi-5-b.dtb`: `serial@7d50c000`, compatible `brcm,bcm7271-uart`, `reg =
<0x7d50c000 0x20>`, `reg-shift = <2>`, `reg-io-width = <4>`, `clocks = <&clk_sw_baud>`,
`clock-frequency = <96000000>`, `interrupts = <0 276 4>`, `auto-flow-control`,
`uart-has-rtscts`, `pinctrl-0 = <&uarta_24_pins &bt_shutdown_pins>`; its child `bluetooth`:
compatible `brcm,bcm43438-bt`, `max-speed = <3000000>`, `shutdown-gpios = <&gio 29 0>`,
`local-bd-address = [00 00 00 00 00 00]` (the firmware fills it). `uarta_24_pins`: gpio24 RTS
and gpio26 TXD in `uart0` with no bias, gpio25 CTS and gpio27 RXD pulled up. `gpio@7d508500`:
`brcm,brcmstb-gpio`, `reg = <0x7d508500 0x40>`, bank widths `<32 4>`; gpio28 is `WL_ON`, gpio29
`BT_ON`. The pinctrl node says `brcm,bcm2712c0-pinctrl`: this tree is the C0's; the board of the
bench is a D0 (`docs/facts.md`), and the stepping decides the table (M/`board_info.hpp`, as the
Wi-Fi core already does).

## What macOS's own programs look for

Read in the host's own copies, macOS 27.0.1 (26A434): `/usr/sbin/bluetoothd`, `/usr/sbin/BlueTool`
(the arm64e slices, with `strings -t x` and `otool -tV`) and the collection
`kc-vma2-27.2.1.bin`. 27.2.1's own copies were not read: `/private/tmp/m27os` was not mounted.

**The transport.** `bluetoothd`'s `FindTransportType` (`0x10016e2dc`) looks, in this order:

1. for a service named `marconi-bt` (`0x99ac54`) or `bluetooth` (`0x99ac64`), and reads
   `transport-encoding` (`0x99ac32`) from it in the plane `IODeviceTree` ("DeviceTree transport =
   0x%08x", `0x99ac45`): a service of that name decides everything;
2. else, for the name `bluetooth`, for a service `Bluetooth USB Host Controller` → 0; for `BLTH`
   (`0x99ac64`) or `USB-Serial (0001)` → 3, **UART** (`0x99ad74`); for `AppleBluetoothModule` → 7;
3. else two tables keyed by `board-id` (`0x100956518`, 14 entries → USB; `0x1009566d8`, 27 entries
   → UART), and PCIe by default (`0x99acf1`, `0x99ad99`).

A boot argument `bt-transport-override=N` (N under 13) sets the transport from `kern.bootargs`
(`0x99ab9c`, `0x10016dfc0-0x10016e158`). With a UART transport it opens `/dev/cu.BLTH`
(`0x980b13`, "UART open(%s) port failed to appear after 15 seconds" `0x980b20`), the transport is
named `H4BC` (`0x9810af`), and it reads with "BM3UART read failed" (`0x980bcc`) on an error. With
the PCIe one it looks for `bluetooth-pcie` ("bluetooth-pcie service not found" `0xa588d6`).

In the collection: `IOSerialFamily`'s `IOSerialBSDClient` matches `IOSerialStreamSync` with
`IOResourceMatch` `IOBSD` (score 1000) and makes the device of `IOTTYBaseName`;
`IOBluetoothFamily`'s `IOBluetoothHCIController` matches `IOResources`/`IOKit`, and bluetoothd waits
for its heart beat ("Did not receive heart beat notification from IOBluetoothFamily" `0x9fe989`).
Apple's own UART path names the device-tree node `bluetooth`: `AppleSerialShimUart` (an
`AppleARMIODevice` by name and properties) publishes an `AppleOnboardSerialSync` that
`AppleBluetoothModule_UART` matches with `IONameMatch` `bluetooth`, and `AppleBluetoothModule`
itself matches an `AppleARMIODevice` named `bluetooth`. Those personalities match Apple's classes
only: a node of ours named `bluetooth` (an `IOPlatformDevice`: XNU copies the node's name and
properties into the nub, `IORegistryEntry::init(old, plane)`) is what bluetoothd and BlueTool find
by name, and no Apple driver attaches to it.

**BlueTool.** It opens `/dev/cu.BLTH` (`0x398d7`, "Unable to open /dev/cu.BLTH" `0x411dc`).
`updateFirmwareInSerialFlash()` (`0x40227`, "only works for USB or UART Mac systems" `0x40245`)
ends with "Firmware update not needed" (`0x40a41`) for the chip number `0x5c`: the driver answers
`0xfc79` with that number in place of the chip's (M/`bt_h4.hpp`). It reads the node `bluetooth`
(`0x3e4e7`) in the plane `IODeviceTree` (`0x3e4f1`) for `transport-speed` (`0x3e4fe`, "DeviceTree
speed = %d" `0x4244d`) and `transport-encoding` (`0x3e50e`). The address of `-A` ("Set BDADDR
using devicetree" `0x37f36`) comes, in order (`0x100029100`), from the environment variable
`BT_DEVICE_ADDRESS` (17 characters, `0x3e56b`), from the caller's `btaddress` over XPC (`0x3ea42`,
"XPC Device address" `0x4251a`), from `local-mac-address` on the node `bluetooth` ("Failed to
retrieve address from devicetree." `0x3f421`), and else is random ("RANDOM address" `0x42550`):
the driver publishes `local-mac-address` on the nub once it knows the board's address, so the
pairings keep it across boots. Two files let a boot skip BlueTool's work, which don't exist on a
Mac by default: `/etc/bluetool/SkipBluetoothFirmwareBoot` (`0x398e4`) and
`/etc/bluetool/SkipBluetoothAutomaticFirmwareUpdate` (`0x39728`); `/etc/bluetool/MDfile.hex` and
`FWfile.hex` (`0x3990c`, `0x39925`) replace its mini-driver and firmware, and it loads
`/usr/share/firmware/bluetooth/*.hex` (`0x3a0d1`) by `board-id` (`IODeviceTree:/` `0x396cf`).

**launchd.** On the host, `/System/Library/LaunchDaemons/com.apple.bluetoothd.plist` runs
`/usr/sbin/bluetoothd` at load, kept alive while it exits badly, and owns
`com.apple.bluetooth.xpc` and `com.apple.server.bluetooth.*`; `com.apple.BlueTool.plist` runs
`/usr/sbin/BlueTool -R` on demand for the Mach service `com.apple.BlueTool`, which is how
bluetoothd starts it (`0x9e3913`): with the script named by `com.apple.bluetooth.bluetool.script`
(`0x9fed7b`) or the builtins of its list ("BlueTool timed out running %{public}s script!"
`0xa49502`). There is no `com.apple.BTFirmware.plist` in 27.0.1.

**Files, preferences, NVRAM.** The pairings are `/Library/Database/com.apple.bluetooth-restoration-v1.plist`
(`0x9e10b0`). bluetoothd sets `bluetoothExternalDongleFailed` and `bluetoothInternalControllerInfo`
on `IODeviceTree:/options` (`0x9b493c`), and reads the NVRAM key `bluetoothHostControllerSwitchBehavior`
(`0x9b4efc`). It writes "Unknown platform/chipset/manufacturer combination, restarting"
(`0x9fea62`) and "timed out booting the chip, restarting" (`0x9feac7`) when it cannot place the
controller: that is what a wrong chip number or a silent port looks like in its log.

**`kern.hv_vmm_present`.** The neighbours answer 0 to `bluetoothd` alone (M/
`malum_hv_vmm_present_hook`, `:1710-1727`) because their kernel is the VM one, which says 1. Ours
reads `/defaults/vmm-present` (`bsd/kern/hvg_sysctl.c:143`, `IODTGetDefault`), and nothing in the
packer writes it: every process reads 0. No hook, and no row in the security debt.

**Entitlements.** bluetoothd's strings carry `com.apple.developer.bluetooth-central-background`
(`0xa0752a`) and `com.apple.developer.bluetooth-central-screen-off-scanning` (`0xa0755b`): those
of its own signature, which Apple's binaries keep in our image; nothing of ours asks for one.
No Sandbox rule of ours is involved: the port is a device any user may open, as a Mac's.

## What the payload and the driver need

- `tools.payload pack --bluetooth` adds `/arm-io/bluetooth`: `compatible` `brcm,bcm43438-bt`,
  `reg` (the UART's registers, an offset into `/arm-io`), `interrupt-parent` and `interrupts`
  (SPI 276, level high), `clock-frequency` (96 MHz), `dtv-bt-on` (29), `transport-speed`
  (3 000 000) and `transport-encoding` (3: UART, taken from bluetoothd's own `BLTH` branch). The
  reason of each is beside it in `tools/adt/adt.py`.
- `--blob cyw43455-bt=BCM4345C0.hcd`: the firmware, the one Raspberry Pi OS ships with BlueZ
  (63,806 bytes; M/`radio_boot_data.hpp:13`). Not ours to give.
- The boot argument `dtvbt=1`. `IOSerialFamily` joins the closure by the kext's
  `OSBundleLibraries`; `com.apple.iokit.IOBluetoothFamily` and `com.apple.driver.IOBluetoothHIDDriver`
  have to be its roots (they bring `IOUSBHostFamily`): without them bluetoothd waits for
  `IOBluetoothHCIController` and the menu stays off (`m27-hw-235`).
- No kernel change: `dtv_platform_map`, `dtv_platform_spi_irq(276)` and
  `dtv_platform_spi_unmask` (patch 0178, 0188) are what the shell uses.

## On the board

```sh
python3 -m tools.payload pack ... --bluetooth --blob cyw43455-bt=/path/to/BCM4345C0.hcd --set dtvbt=1
```

1. The log: `dtv bt: started (dtvbt=1)`, `gpio24..27 muxed to uart0 (...), D0 pin table`,
   `the ROM ready: the download at 3000000 baud`, `firmware live (N records, N bytes): HCI …`,
   `address taken (the Ethernet port's, plus two): vendor …`, `voice route: …`,
   `the link at 3000000 baud 8N1`, `UARTA at 107d50c000, FIFO N bytes`, then
   `port BLTH published (/dev/cu.BLTH), driven by its interrupt`.
2. `ioreg -r -n bluetooth -l`: the node and its `transport-encoding` `<03 00 00 00>`, and
   `local-mac-address` once the driver published it. `ioreg -r -n BLTH -l`: `IOTTYBaseName`,
   `DtvBtFifo`, `DtvBtInterruptDriven`. `ioreg -l -w0 | grep IOBluetoothHCIController`: whether
   bluetoothd's heart beat is there.
3. `build/tools/dtv-btprobe` (`scripts/build-bt-tool.sh`): HCI_Reset and Read_Local_Version
   answered in 10 s, with the firmware's versions.
4. System Settings, Bluetooth: on, then a mouse, a keyboard and a headset.

If the port is not published: the log's one line says which step failed (`HCI_Reset is not
answered in the ROM (LSR=… MSR=…)` is BT_ON, the pins or the clock; `MSR=00` with the chip there
is CTS held; `record N … is not answered` is the firmware or the baud; `the firmware in RAM does
not answer HCI_Reset at 115200 baud` is the 115200 the RAM comes up at). If it is published and
the menu stays off: `log show --last 5m --predicate 'process == "bluetoothd"'` for
`FindTransportType`, and BlueTool's line `UART Bluetooth Host Controller 0x5c`.

## What the board said (2026-12-24)

- `m27-hw-235`: the firmware live in a second, 3 Mbaud, by interrupt, FIFO of 32 bytes; `dtv-btprobe`
  has its two answers; bluetoothd reads « DeviceTree transport = 0x00000003 », « H4BC ».
- `m27-hw-236`, with `IOBluetoothFamily`: bluetoothd finds `IOBluetoothHCIController` and runs BlueTool,
  and **BlueTool sets out to update the chip**: the number `0x5c` alone does not make it stop, it also
  reads the LMP subversion (`0x6119`, where a Mac's has `0x0086`) and says « Firmware Version v25 »,
  « Downloading and launching MiniDriver ... », « Erasing sectors ... ». Nothing answered it, and the
  driver loaded the chip's firmware anew. On this board that firmware is in RAM, but no program should
  be able to do this.
- The guard since then (`dtv_bt_client()`, after Malum's `handle_bluetool_tx_locked`, and stricter):
  BlueTool is answered by the driver and nothing of it reaches the chip; the commands that load or
  start code (`0xfc2e`, `0xfc4c`, `0xfc4e`) are refused to every client, with a line in the log.
- `m27-hw-237`: BlueTool ends with « result 0 », and macOS has its Bluetooth: `system_profiler
  SPBluetoothDataType` says « State: On », System Settings has the switch on and « This Mac is
  discoverable as "Raspberry Pi 5" », a scan of 30 s finds devices, no HCI error. bluetoothd is up 12 s
  after its start, 5 of them BlueTool's wait for the Wi-Fi chip of a Mac (`AppleOLYHAL`).

## What was assumed, and what could not be checked here

- The D0 pin table is Malum's, as its Wi-Fi's; the C0 table was tested by neither of us.
- The UART's FIFO: Malum measures it at start (64, 32 or 16) and the core does the same; which the
  bcm7271 has was not read.
- Automatic flow control holds the chip at the receive trigger. The fake holds four more bytes
  after RTS drops; the real chip's slack is not known. It is what makes a slow poll safe.
- `transport-encoding = 3` is the value bluetoothd's `BLTH` branch stores: read from its code,
  not from a tree of a Mac; the board's bluetoothd takes it (`m27-hw-235`).
- No device was paired yet: a mouse, a keyboard and a headset have to be tried by hand.
- The address the Pi's own firmware gives Bluetooth (`local-bd-address`) was not compared with
  the one the driver derives: the two systems on one board may disagree on who the Pi is.
