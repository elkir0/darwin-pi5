from tools.payload.macho import wrap_flat
from tools.payload.payload import build_payload, parse_macho


def test_wrap_flat_round_trips_through_the_kernel_parser() -> None:
    code = bytes.fromhex("000080d2c0035fd6") + bytes(4090)  # mov x0, #0 ; ret ; padding
    vmaddr = 0xFFFFFFF007004000
    entry = vmaddr + 0x40

    macho = wrap_flat(code, vmaddr=vmaddr, entry=entry)

    assert macho[:4] == bytes.fromhex("cffaedfe")  # MH_MAGIC_64, little-endian
    parsed = parse_macho(macho)
    assert parsed.entry == entry
    assert len(parsed.segments) == 1
    segment = parsed.segments[0]
    assert (segment.vmaddr, segment.vmsize, segment.file_size) == (vmaddr, len(code), len(code))
    # The bytes the bootloader will copy are the ones that were wrapped.
    assert macho[segment.source_offset : segment.source_offset + 4] == code[:4]


def test_wrap_flat_rejects_an_entry_outside_the_binary() -> None:
    try:
        wrap_flat(b"\x00" * 16, vmaddr=0x1000, entry=0x2000)
    except ValueError as exc:
        assert "outside" in str(exc)
    else:
        raise AssertionError("entry outside the binary must be rejected")


def test_payload_takes_virt_base_from_the_kernel_header() -> None:
    # XNU maps its image as VA = virtBase + (PA - physBase), so virt_base has to
    # be the kernel's own: the address of its lowest segment, which is the
    # header's unless kexts are prelinked below it.
    vmaddr = 0xFFFFFFF007004000  # ARM64_LINK_ADDR of xnu-8796
    macho = wrap_flat(bytes(64), vmaddr=vmaddr, entry=vmaddr)

    _, header = build_payload(macho, phys_base=0x03000000)

    assert header.virt_base == vmaddr
    assert header.entry_va == vmaddr
