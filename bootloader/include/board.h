#ifndef DARWINTV_BOARD_H
#define DARWINTV_BOARD_H

/*
 * Board-specific constants for the M1 hello-world loader.
 *
 * The Pi 5 debug UART is UART10, a PL011 on BCM2712 at 0x107d001000. It is
 * exposed on the 3-pin debug connector and is initialized by the firmware at
 * 115200 8N1. The 40-pin header UART is on RP1 and is deliberately not used.
 */
#if defined(BOARD_QEMU_RASPI4B)
#define BOARD_NAME "qemu-raspi4b"
#define PL011_BASE 0xfe201000UL
#define PAYLOAD_ADDR 0x08000000UL
#elif defined(BOARD_QEMU_VIRT)
#define BOARD_NAME "qemu-virt"
#define PL011_BASE 0x09000000UL
#define PAYLOAD_ADDR 0x48000000UL
#elif defined(BOARD_QEMU_VIRT_DTB)
/*
 * The same QEMU virt machine, booted the way the Pi firmware boots the Pi 5:
 * a raw image at a fixed address and a flattened device tree in x0
 * (scripts/run-qemu.sh passes the machine DTB). QEMU loads a raw kernel
 * 512 KiB above RAM base.
 */
#define BOARD_NAME "qemu-virt-dtb"
#define PL011_BASE 0x09000000UL
#define PAYLOAD_ADDR 0x48000000UL
#else
#define BOARD_NAME "raspberry-pi-5"
#define PL011_BASE 0x107d001000UL
#define PAYLOAD_ADDR 0x08000000UL
#endif

/*
 * The address the loader checks itself against. The build names it
 * (bootloader/Makefile, LOAD_ADDR); this is the Pi 5 default, 2 MiB, where
 * kernel_address=0x200000 puts it on the QEMU stand-in. The firmware of the
 * bench loads an arm64 kernel at 0x80000 when nothing says otherwise.
 */
#ifndef LOAD_ADDR
#define LOAD_ADDR 0x00200000UL
#endif

#endif /* DARWINTV_BOARD_H */
