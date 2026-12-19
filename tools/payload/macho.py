"""Minimal Mach-O 64 wrapper.

``tools.payload.pack`` takes a kernel Mach-O. This turns any flat AArch64
binary into that shape (one ``__TEXT`` segment, ``LC_UNIXTHREAD`` entry), so
a test stub can be packed exactly like a kernel and exercise the bootloader
handoff under QEMU before XNU exists.
"""

from __future__ import annotations

import struct

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
MH_EXECUTE = 2
LC_SEGMENT_64 = 0x19
LC_UNIXTHREAD = 0x5
ARM_THREAD_STATE64 = 6
ARM_THREAD_STATE64_COUNT = 68
VM_PROT_READ_WRITE_EXECUTE = 7

HEADER = struct.Struct("<IiiIIIII")
SEGMENT_64 = struct.Struct("<II16sQQQQiiII")
# cmd, cmdsize, flavor, count, then arm_thread_state64_t: x0-x28, fp, lr, sp, pc,
# cpsr and a pad word. tools.payload reads the pc at offset 272.
THREAD = struct.Struct("<IIII34Q")


def wrap_flat(binary: bytes, *, vmaddr: int, entry: int) -> bytes:
    """Wrap ``binary``, loaded at ``vmaddr``, as an executable Mach-O."""
    if not binary:
        raise ValueError("empty binary")
    if not vmaddr <= entry < vmaddr + len(binary):
        raise ValueError(f"entry 0x{entry:x} is outside [0x{vmaddr:x}, +0x{len(binary):x})")
    segment = SEGMENT_64.pack(
        LC_SEGMENT_64,
        SEGMENT_64.size,
        b"__TEXT",
        vmaddr,
        len(binary),
        HEADER.size + SEGMENT_64.size + THREAD.size,
        len(binary),
        VM_PROT_READ_WRITE_EXECUTE,
        VM_PROT_READ_WRITE_EXECUTE,
        0,
        0,
    )
    regs = [0] * 34
    regs[32] = entry
    thread = THREAD.pack(
        LC_UNIXTHREAD, THREAD.size, ARM_THREAD_STATE64, ARM_THREAD_STATE64_COUNT, *regs
    )
    header = HEADER.pack(
        MH_MAGIC_64,
        CPU_TYPE_ARM64,
        0,
        MH_EXECUTE,
        2,
        len(segment) + len(thread),
        0,
        0,
    )
    return header + segment + thread + binary
