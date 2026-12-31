import hashlib
import struct
from collections.abc import Callable

import pytest

from tools.adt.adt import (
    APFS_CRYPTO_HASH_METHOD,
    ASMB_NODE,
    BCM2712_PCIE,
    BCM_PCIE_COMPATIBLE,
    BCM_PCIE_NODE,
    BNCH_SENTENCE,
    BOOT_MANIFEST_HASH_LEN,
    BOOT_MANIFEST_HASH_PROP,
    BOOT_UTC_PROP,
    BOOT_UUID_PROP,
    CHOSEN_OF_APPLE_KEXTS,
    CPU_COMPATIBLE,
    DISPLAY_COMPATIBLE,
    DISPLAY_HEIGHT,
    DISPLAY_SCALE,
    DISPLAY_WIDTH,
    LP_SIP0_PROP,
    LP_SIP1_PROP,
    MACHINE_CHIP_ID,
    MACHINE_UNIQUE_CHIP_ID,
    MANIFEST_PROPERTIES_OF_OURS,
    MANIFEST_PROPERTY_SLOTS,
    MAX_VNODES_PROP,
    OWNER_PREBOOT_UUID_PROP,
    PANIC_LOG_NODE,
    PANIC_LOG_PROP,
    PANIC_LOG_SIZE,
    PCIE_ECAM_COMPATIBLE,
    PCIE_ECAM_NODE,
    PI5,
    PSCI_COMPATIBLE,
    QEMU_PCIE_ECAM,
    QEMU_VIRT,
    ROOT_MATCHING_PROP,
    VIRTIO_MMIO_COMPATIBLE,
    VIRTIO_MMIO_NODE,
    Board,
    Node,
    asmb_sip,
    boot_utc,
    boot_uuid,
    boot_uuid_bytes,
    build_adt,
    has_boot_manifest_hash,
    has_brcm_pcie,
    has_machine_identifier,
    has_no_effaceable_storage,
    has_pcie_ecam,
    has_sleep_disabled,
    has_virtio_mmio,
    max_vnodes,
    owner_preboot_uuid,
    owner_preboot_uuid_bytes,
    pi5_adt,
    read_prop,
    root_matching,
    root_matching_bytes,
    trust_cache_range,
    u32,
    u64,
    virt_adt,
)


def test_empty_node_has_implicit_name_property() -> None:
    blob = Node("device-tree").build()
    nprops, nchildren = struct.unpack_from("<II", blob, 0)
    assert (nprops, nchildren) == (1, 0)


def test_property_name_is_padded_to_32_bytes() -> None:
    blob = Node("device-tree").build()
    assert blob[8:40].rstrip(b"\0") == b"name"


def test_u32_and_u64_are_little_endian() -> None:
    assert u32(0x01020304) == b"\x04\x03\x02\x01"
    assert u64(0x0102030405060708) == b"\x08\x07\x06\x05\x04\x03\x02\x01"


def test_property_name_must_fit() -> None:
    with pytest.raises(ValueError):
        Node("device-tree").prop("x" * 32, b"")


def test_pi5_adt_contains_required_nodes() -> None:
    blob = pi5_adt()
    assert b"brcm,bcm2712" in blob
    assert b"arm,pl011" in blob
    assert b"arm,gic-400" in blob
    assert b"arm,armv8-timer" in blob
    assert b"Raspberry Pi 5 Model B" in blob
    assert b"display-subsystem" in blob


def test_pi5_adt_is_deterministic() -> None:
    assert pi5_adt() == pi5_adt()


def test_pi5_adt_can_describe_a_ramdisk() -> None:
    blob = pi5_adt(ramdisk=(0x100000000, 0x100000))
    assert b"RAMDisk" in blob
    assert b"x0" not in blob  # sanity: no accidental textual address


# A parsed node: its properties by name, then its children by name.
Parsed = tuple[dict[str, bytes], dict[str, "Parsed"]]


def parse(blob: bytes, offset: int = 0) -> tuple[Parsed, int]:
    """Read the node at ``offset``; return it and where the next one starts."""
    nprops, nchildren = struct.unpack_from("<II", blob, offset)
    pos = offset + 8
    props: dict[str, bytes] = {}
    for _ in range(nprops):
        name = blob[pos : pos + 32].rstrip(b"\0").decode()
        (length,) = struct.unpack_from("<I", blob, pos + 32)
        props[name] = blob[pos + 36 : pos + 36 + length]
        pos += 36 + length + (-length & 3)
    children: dict[str, Parsed] = {}
    for _ in range(nchildren):
        child, pos = parse(blob, pos)
        children[child[0]["name"].rstrip(b"\0").decode()] = child
    return (props, children), pos


def parse_tree(blob: bytes) -> Parsed:
    root, end = parse(blob)
    assert end == len(blob)
    return root


def pairs(reg: bytes) -> list[tuple[int, int]]:
    """Split a ``reg`` property into its (offset, size) pairs."""
    words = struct.unpack(f"<{len(reg) // 8}Q", reg)
    return list(zip(words[::2], words[1::2], strict=True))


CONSOLES = [
    (
        pi5_adt,
        PI5,
        0x107D001000,
        [
            (0x107FFF9000, 0x1000),
            (0x107FFFA000, 0x2000),
            (0x107FFFC000, 0x2000),
            (0x107FFFE000, 0x2000),
        ],
    ),
    (virt_adt, QEMU_VIRT, 0x09000000, [(0x08000000, 0x10000), (0x08010000, 0x10000)]),
]


@pytest.mark.parametrize(("build", "board", "uart", "gic"), CONSOLES, ids=["pi5", "virt"])
def test_console_and_interrupt_controller_addresses(
    build: Callable[[], bytes], board: Board, uart: int, gic: list[tuple[int, int]]
) -> None:
    """XNU adds the parent address of /arm-io to every "reg" offset."""
    _, children = parse_tree(build())
    arm_io_props, arm_io = children["arm-io"]

    soc_base = struct.unpack("<3Q", arm_io_props["ranges"])[1]
    assert soc_base == board.soc_base
    assert soc_base != 0  # XNU reads a zero base as "no SoC" and then finds no console

    uart_props, _uart_children = arm_io["uart0"]
    assert uart_props["compatible"] == b"arm,pl011\0"
    assert [(soc_base + offset, size) for offset, size in pairs(uart_props["reg"])] == [
        (uart, board.uart_reg[1])
    ]

    gic_props, _gic_children = arm_io["gic"]
    assert gic_props["interrupt-controller"] == b"master\0"
    assert [(soc_base + offset, size) for offset, size in pairs(gic_props["reg"])] == gic


@pytest.mark.parametrize(("build", "board", "uart", "gic"), CONSOLES, ids=["pi5", "virt"])
def test_console_names_its_interrupt_in_the_cells_of_its_machine(
    build: Callable[[], bytes], board: Board, uart: int, gic: list[tuple[int, int]]
) -> None:
    """Without "interrupts" the kernel of 0042 polls the console."""
    _, children = parse_tree(build())
    arm_io_props, arm_io = children["arm-io"]
    uart_props, _uart_children = arm_io["uart0"]
    gic_props, _gic_children = arm_io["gic"]

    assert uart_props["interrupt-parent"] == gic_props["AAPL,phandle"]
    # A shared interrupt (0), the number the machine's tree gives, high level (4).
    assert struct.unpack("<3I", uart_props["interrupts"]) == (0, board.uart_spi, 4)
    assert 0 < board.uart_spi < 987  # the controller numbers it 32 + this, below 1019


# The SD Host Controller of the microSD slot of the Pi 5: its host registers, then
# the cfg block of the SoC (docs/facts.md, "microSD controller").
SDIO1 = [(0x1000FFF000, 0x260), (0x1000FFF400, 0x200)]


def test_pi5_tree_names_the_controller_of_the_card() -> None:
    """The driver of the card (patch 0050) finds the controller by what it is
    compatible with and takes the addresses of its two regions from the tree."""
    _, children = parse_tree(pi5_adt())
    _arm_io_props, arm_io = children["arm-io"]

    sdio1_props, _sdio1_children = arm_io["sdio1"]
    assert sdio1_props["compatible"] == b"brcm,bcm2712-sdhci\0"

    # The controller is below the window: its offsets from the base of the window are
    # negative, and the kernel adds two 64-bit words.
    (window,) = struct.unpack("<Q", sdio1_props["reg"][0:8])
    assert window == (SDIO1[0][0] - PI5.soc_base) % (1 << 64)
    assert [(offset + PI5.soc_base) % (1 << 64) for offset, _size in pairs(sdio1_props["reg"])] == [
        address for address, _size in SDIO1
    ]
    assert [size for _offset, size in pairs(sdio1_props["reg"])] == [0x260, 0x200]
    gic_props, _gic_children = arm_io["gic"]
    assert sdio1_props["interrupt-parent"] == gic_props["AAPL,phandle"]
    # What the firmware's tree says: a shared interrupt, number 273, high level (4).
    assert struct.unpack("<3I", sdio1_props["interrupts"]) == (0, 273, 4)


def test_virt_tree_names_no_controller_of_the_card() -> None:
    """QEMU models no SDHCI controller: with no node, the kernel asks the next host."""
    _, children = parse_tree(virt_adt())
    _arm_io_props, arm_io = children["arm-io"]
    assert "sdio1" not in arm_io


def test_pi5_tree_names_the_gpu_interrupts() -> None:
    """/arm-io/gpu carries the V3D 7.1 compatible string and hub-then-core SPIs."""
    _, children = parse_tree(pi5_adt())
    _arm_io_props, arm_io = children["arm-io"]

    gpu_props, gpu_children = arm_io["gpu"]
    assert gpu_children == {}
    assert gpu_props["compatible"] == b"brcm,2712-v3d\0"
    gic_props, _gic_children = arm_io["gic"]
    assert gpu_props["interrupt-parent"] == gic_props["AAPL,phandle"]
    assert gpu_props["interrupt-parent"] == u32(2)
    # Hub SPI 250 (INTID 282) first, then core 0 SPI 249 (INTID 281), high level (4).
    assert struct.unpack("<6I", gpu_props["interrupts"]) == (0, 250, 4, 0, 249, 4)


def test_virt_tree_names_no_gpu() -> None:
    """QEMU virt has no V3D GPU: the tree carries no /arm-io/gpu node."""
    _, children = parse_tree(virt_adt())
    _arm_io_props, arm_io = children["arm-io"]
    assert "gpu" not in arm_io


@pytest.mark.parametrize(("build", "board", "uart", "gic"), CONSOLES, ids=["pi5", "virt"])
def test_xnu_finds_what_it_panics_without(
    build: Callable[[], bytes], board: Board, uart: int, gic: list[tuple[int, int]]
) -> None:
    """/chosen with dram-base and dram-size; every /cpus child with state and reg, and
    one boot CPU (ml_is_boot_cpu(): the state "running"), the first."""
    _, children = parse_tree(build())
    chosen_props, _chosen_children = children["chosen"]
    assert len(chosen_props["dram-base"]) == 8
    assert len(chosen_props["dram-size"]) == 8
    assert len(chosen_props["random-seed"]) == 256  # the bootloader rewrites 256 bytes

    _, cpus = children["cpus"]
    assert cpus
    for cpu_props, _cpu_children in cpus.values():
        assert "state" in cpu_props
        assert "reg" in cpu_props
    states = [cpu_props["state"] for cpu_props, _ in cpus.values()]
    assert states[0] == b"running\0"
    assert states.count(b"running\0") == 1


@pytest.mark.parametrize(("build", "board", "uart", "gic"), CONSOLES, ids=["pi5", "virt"])
def test_arm_io_names_one_display(
    build: Callable[[], bytes], board: Board, uart: int, gic: list[tuple[int, int]]
) -> None:
    """/arm-io/disp0: what IOMobileFramebuffer.framework counts and reads (a child whose
    device_type is display-subsystem, with a canvas), and what the framebuffer of ours
    matches (its compatible string); one display, and no reg: the memory of the
    framebuffer is not in the tree."""
    _root_props, children = parse_tree(build())
    _arm_io_props, arm_io = children["arm-io"]
    display_props, display_children = arm_io["disp0"]
    assert display_children == {}
    assert display_props["device_type"] == b"display-subsystem\0"
    assert display_props["compatible"] == DISPLAY_COMPATIBLE.encode() + b"\0"
    assert display_props["canvas-width"] == u32(DISPLAY_WIDTH)
    assert display_props["canvas-height"] == u32(DISPLAY_HEIGHT)
    assert "reg" not in display_props
    assert [
        name
        for name, (props, _children) in arm_io.items()
        if props.get("device_type") == b"display-subsystem\0"
    ] == ["disp0"]
    assert (DISPLAY_WIDTH, DISPLAY_HEIGHT) == (1920, 1080)


def test_virt_adt_is_deterministic() -> None:
    assert virt_adt() == virt_adt()


def test_virt_adt_defaults_describe_the_qemu_virt_run() -> None:
    """2 GiB at 0x40000000, the kernel at the packer's --phys-base 0x43000000."""
    root_props, children = parse_tree(virt_adt())
    assert root_props["compatible"] == b"linux,dummy-virt\0"
    chosen_props, _chosen_children = children["chosen"]
    assert struct.unpack("<Q", chosen_props["dram-base"])[0] == 0x43000000
    assert struct.unpack("<Q", chosen_props["dram-size"])[0] == 0x7D000000


@pytest.mark.parametrize("build", [pi5_adt, virt_adt], ids=["pi5", "virt"])
def test_chosen_carries_what_apple_kexts_read(build: Callable[[], bytes]) -> None:
    """Every property of CHOSEN_OF_APPLE_KEXTS is in /chosen, as the IPSW's tree has it.

    com.apple.security.AppleImage4 panics "failed to get crypto algorithm: 2"
    without /chosen/crypto-hash-method, the digest of Image4, and "failed to get
    mix-n-match policy: 2" without /chosen/mix-n-match-prevention-status, whose first
    word it reads as "mix-n-match is permitted" when zero; the device tree of the IPSW
    (DeviceTree.j42dap, /chosen) has "sha1" and four zero bytes.
    """
    _, children = parse_tree(build())
    chosen_props, _chosen_children = children["chosen"]
    assert chosen_props
    for name, value in CHOSEN_OF_APPLE_KEXTS:
        expected = value if isinstance(value, bytes) else value.encode() + b"\0"
        assert chosen_props[name] == expected
        assert read_prop(build(), "/chosen", name) == expected
    assert read_prop(build(), "/chosen", "crypto-hash-method") == b"sha1\0"
    assert read_prop(build(), "/chosen", "mix-n-match-prevention-status") == bytes(4)


@pytest.mark.parametrize("build", [pi5_adt, virt_adt], ids=["pi5", "virt"])
def test_chosen_carries_the_scale_of_the_display(build: Callable[[], bytes]) -> None:
    """/chosen/display-scale: four bytes, DISPLAY_SCALE.

    libMobileGestalt reads it in /chosen for the scale of the main screen.  Without it,
    backboardd builds a display mode "infxinf@0x (1920x1080/0) 60Hz", FrontBoardServices
    refuses it and backboardd dies by SIGTRAP on each of its lives (under QEMU,
    2026-12-07, logs/qemu_20261207-s3d-d7-a.log).  The device tree of the IPSW
    (DeviceTree.j42dap, /chosen) has the property, four zero bytes that iBoot fills.
    """
    assert read_prop(build(), "/chosen", "display-scale") == u32(DISPLAY_SCALE)
    assert read_prop(build(), "/chosen", "display-scale") == b"\x01\x00\x00\x00"


@pytest.mark.parametrize("build", [pi5_adt, virt_adt], ids=["pi5", "virt"])
def test_chosen_carries_manifest_properties_as_the_ipsw_tree_has_it(
    build: Callable[[], bytes],
) -> None:
    """/chosen/manifest-properties: the 50 properties of MANIFEST_PROPERTY_SLOTS, zero.

    com.apple.security.AppleImage4 looks the node up and panics "failed to get manifest
    properties" without it; the device tree of the IPSW (DeviceTree.j42dap,
    /chosen/manifest-properties) carries 20 UnusedIntegerProperty of 8 zero bytes, 20
    UnusedBooleanProperty of 4 and 10 UnusedStringProperty of 64.
    """
    _, children = parse_tree(build())
    _props, chosen_children = children["chosen"]
    props, kids = chosen_children["manifest-properties"]
    assert props.pop("name") == b"manifest-properties\0"
    assert kids == {}
    placeholders = {
        f"Unused{kind}Property{index}"
        for kind, count, _size in MANIFEST_PROPERTY_SLOTS
        for index in range(count)
    }
    assert len(placeholders) == 50
    assert set(props) == placeholders | {name for name, _value in MANIFEST_PROPERTIES_OF_OURS}
    for kind, count, size in MANIFEST_PROPERTY_SLOTS:
        for index in range(count):
            assert props[f"Unused{kind}Property{index}"] == bytes(size)
    assert read_prop(build(), "/chosen/manifest-properties", "UnusedStringProperty9") == bytes(64)


@pytest.mark.parametrize("build", [pi5_adt, virt_adt], ids=["pi5", "virt"])
def test_manifest_properties_carry_a_boot_nonce_hash_of_our_own(build: Callable[[], bytes]) -> None:
    """/chosen/manifest-properties/BNCH: 48 bytes of our own, the same at every build.

    com.apple.security.AppleImage4 looks the node up with SecureDTLookupEntry() and
    reads BNCH in it, a length of 48 in and out; it panics "failed to read boot nonce
    hash: secure boot level = 0: 2" when the property is missing, which it tolerates
    only at a security level other than 0.  The device tree of the IPSW has only the
    placeholders there, and nothing of Apple's is the source of ours: the value is the
    SHA-384 of one sentence of ours, as the author accepted
    (docs/decisions/0012-resume-behind-two-gates.md, point 4).
    """
    value = read_prop(build(), "/chosen/manifest-properties", "BNCH")
    assert value is not None
    assert len(value) == 48
    assert value == hashlib.sha384(BNCH_SENTENCE).digest()
    assert dict(MANIFEST_PROPERTIES_OF_OURS) == {"BNCH": value}
    # Not a property of /chosen itself: the kext reads it in the node.
    assert read_prop(build(), "/chosen", "BNCH") is None


@pytest.mark.parametrize(
    ("build", "board"),
    [(pi5_adt, PI5), (virt_adt, QEMU_VIRT)],
    ids=["pi5", "virt"],
)
def test_tree_carries_a_product_node(build: Callable[[], bytes], board: Board) -> None:
    """/product: a node of its own, with the type of the machine in it.

    com.apple.security.AppleImage4 looks the node up by its path and stops with "failed to
    get ephemeral data mode property: 19" (ENODEV) without it; the property it reads there,
    ephemeral-data-mode, may be missing. On a device of Apple's the boot loader builds the
    node at each boot, and the tree of the IPSW keeps no trace of it (docs/ipsw.md).
    sub-product-type is what MobileGestalt answers to ProductTypeDescForAnalytics, without
    which apsd of macOS 27.2.1 aborts at each start; it is the board's own name.
    product-name and product-description are the name "About This Mac" shows on a Mac
    ("MacBook Pro (14-inch, Nov 2024)"), and product-soc-name its chip ("Apple M4"); the
    loader fills the "Rev 1.x" of the first two with the revision of the board, in place.
    """
    _props, children = parse_tree(build())
    product_props, product_children = children["product"]
    name = board.product_name.encode() + b"\0"
    assert product_props == {
        "name": b"product\0",
        "sub-product-type": board.model.encode() + b"\0",
        "product-name": name,
        "product-description": name,
        "product-soc-name": board.soc_name.encode() + b"\0",
    }
    assert product_children == {}
    blob = build()
    assert read_prop(blob, "/product", "product-name") == name
    assert read_prop(blob, "/product", "product-description") == name
    assert read_prop(blob, "/product", "product-soc-name") == board.soc_name.encode() + b"\0"
    # Nothing else of the machine's identity moves: compatible, model and
    # sub-product-type are what they were.
    assert read_prop(blob, "/", "compatible") == board.compatible.encode() + b"\0"
    assert read_prop(blob, "/", "model") == board.model.encode() + b"\0"
    assert read_prop(blob, "/product", "sub-product-type") == board.model.encode() + b"\0"


def test_the_pi5_product_name_carries_the_placeholder_the_loader_fills() -> None:
    """ "Rev 1.x" has the length of the revision the loader writes in place
    ("1.1"), so the property keeps its size and the tree its layout."""
    assert PI5.product_name == "Raspberry Pi 5 (Model B, Rev 1.x)"
    assert PI5.soc_name == "Broadcom BCM2712"
    placeholder = PI5.product_name.index("Rev 1.x")
    assert PI5.product_name[placeholder + 4 : placeholder + 7] == "1.x"
    assert len("1.x") == len("1.1")


OPTIONS_CMDLINE = "debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress options-probe=1"


@pytest.mark.parametrize(
    "build",
    [
        lambda: build_adt(PI5, cmdline=OPTIONS_CMDLINE),
        lambda: build_adt(QEMU_VIRT, cmdline=OPTIONS_CMDLINE),
        lambda: build_adt(QEMU_VIRT, cmdline=OPTIONS_CMDLINE, apfs_route=True),
    ],
    ids=["pi5", "virt", "virt-apfs"],
)
def test_tree_carries_the_options_node_of_iboot(build: Callable[[], bytes]) -> None:
    """/options: a node of the root, right after /chosen, carrying the command line.

    iBoot builds the node at each boot on the tree of a Mac, with at least boot-args, so
    every tree has it, on both routes.  com.apple.security.AppleImage4 of macOS 27.2.1
    looks it up with IORegistryEntry::fromPath("/options", gIODTPlane) in darwin_el2_init
    and does not test the result: darwin_el2_read_storage then reads the entry of a null
    node, and the kernel takes a data abort at far 0x0 (m27-g3-02,
    docs/open-questions.md, Q171).
    """
    blob = build()
    _root_props, children = parse_tree(blob)
    # The place of the node in the tree: the first child of the root that follows chosen.
    assert list(children)[:3] == ["product", "chosen", "options"]
    options_props, options_children = children["options"]
    assert options_children == {}
    assert set(options_props) == {"name", "boot-args"}
    # The bytes of /chosen/boot-args, its NUL included: one command line, not two.
    assert options_props["boot-args"] == read_prop(blob, "/chosen", "boot-args")
    assert options_props["boot-args"] == OPTIONS_CMDLINE.encode() + b"\0"
    assert read_prop(blob, "/options", "boot-args") == OPTIONS_CMDLINE.encode() + b"\0"


def test_tree_names_no_effaceable_storage_only_when_asked() -> None:
    """/defaults/no-effaceable-storage: only when a boot asks for it.

    ios-sweet carries it with its system keybag of the root. The property is Apple's; the
    author decided on 2026-12-07 to carry it (docs/open-questions.md, Q94). Under QEMU the
    file alone passed the boot task `keybag` (docs/facts.md, "The root of the interface by
    the card").
    """
    assert read_prop(pi5_adt(), "/defaults", "no-effaceable-storage") is None

    tree = build_adt(PI5, no_effaceable_storage=True)

    assert read_prop(tree, "/defaults", "no-effaceable-storage") == u32(1)
    assert has_no_effaceable_storage(tree)
    assert not has_no_effaceable_storage(pi5_adt())


@pytest.mark.parametrize(
    ("build", "board"), [(pi5_adt, PI5), (virt_adt, QEMU_VIRT)], ids=["pi5", "virt"]
)
def test_tree_carries_a_machine_identifier_of_ours_only_when_asked(
    build: Callable[[], bytes], board: Board
) -> None:
    """/chosen/unique-chip-id and /chosen/chip-id: only when a boot asks for them.

    XNU derives IOPlatformUUID only from these two properties (generatePlatformUUID(),
    iokit/Kernel/IOPlatformExpert.cpp); without them configd of tvOS waits forever in
    gethostuuid() (under QEMU, 2026-12-07). The 8 bytes are ours, made up, the identifier
    of no device; 0x7000 is the chip of the Apple TV of the IPSW (AppleTV5,3). The author
    decided on 2026-12-07 to carry them (docs/open-questions.md, Q92).
    """
    assert read_prop(build(), "/chosen", "unique-chip-id") is None
    assert read_prop(build(), "/chosen", "chip-id") is None
    assert not has_machine_identifier(build())

    tree = build_adt(board, machine_identifier=True)

    assert read_prop(tree, "/chosen", "unique-chip-id") == MACHINE_UNIQUE_CHIP_ID
    assert read_prop(tree, "/chosen", "unique-chip-id") == bytes.fromhex("d6410a22f39128ad")
    assert len(read_prop(tree, "/chosen", "unique-chip-id") or b"") == 8
    # chip-id: 4 bytes little-endian, as XNU reads it.
    assert read_prop(tree, "/chosen", "chip-id") == u32(MACHINE_CHIP_ID)
    assert read_prop(tree, "/chosen", "chip-id") == MACHINE_CHIP_ID.to_bytes(4, "little")
    assert read_prop(tree, "/chosen", "chip-id") == bytes.fromhex("00700000")
    assert has_machine_identifier(tree)
    # Without the option the tree is byte for byte as before.
    assert build_adt(board, machine_identifier=False) == build_adt(board)


def test_tree_names_sleep_disabled_only_when_asked() -> None:
    """/defaults/sleep-disabled: only when a boot asks for it.

    XNU's IOPMrootDomain reads the property with PE_get_default("sleep-disabled", ...)
    into gSleepDisabledFlag, and checkSystemSleepAllowed() then refuses every system
    sleep before anything is powered down.  On these boards there is no IOCPU object
    (the prelinker drops the AppleARMCPU personalities), so a sleep that went ahead
    would find no boot CPU in IOCPUSleepKernel() and call haltCPU() on a null pointer:
    a kernel data abort.
    """
    assert read_prop(pi5_adt(), "/defaults", "sleep-disabled") is None

    tree = build_adt(PI5, sleep_disabled=True)

    assert read_prop(tree, "/defaults", "sleep-disabled") == u32(1)
    assert has_sleep_disabled(tree)
    assert not has_sleep_disabled(pi5_adt())


@pytest.mark.parametrize("board", [PI5, QEMU_VIRT], ids=["pi5", "virt"])
def test_sleep_disabled_off_leaves_the_tree_as_before(board: Board) -> None:
    """Without the option the tree is byte for byte as before, on both boards."""
    assert build_adt(board, sleep_disabled=False) == build_adt(board)


def test_tree_names_max_vnodes_only_when_asked() -> None:
    """/defaults/kern.maxvnodes: only when a boot asks for it.

    XNU reads the property with PE_get_default("kern.maxvnodes", &desiredvnodes,
    sizeof(desiredvnodes)) when it sizes the vnode pool (bsd/dev/unix_startup.c:172),
    an int of 4 bytes looked up in the /defaults node (pexpert/gen/bootargs.c,
    PE_get_default).  Without it the xsmall configuration caps the pool at
    CONFIG_VNODES=1024: under QEMU macOS 27.2.1 then prints "Initiating vnode jetsam :
    1024 desired, 1950 numvnodes" in a loop while jetsam kills hundreds of processes
    (OS_REASON_JETSAM code 3, JETSAM_REASON_VNODE), sbd among them.  A macOS of 8 GiB
    aims at (memory / 64 KiB) + 1024 = 132096.
    """
    assert read_prop(pi5_adt(), "/defaults", "kern.maxvnodes") is None
    assert max_vnodes(pi5_adt()) is None

    tree = build_adt(PI5, max_vnodes=132096)

    assert read_prop(tree, "/defaults", "kern.maxvnodes") == u32(132096)
    assert read_prop(tree, "/defaults", MAX_VNODES_PROP) == u32(132096)
    assert read_prop(tree, "/defaults", MAX_VNODES_PROP) == bytes.fromhex("00040200")
    assert max_vnodes(tree) == 132096


@pytest.mark.parametrize("board", [PI5, QEMU_VIRT], ids=["pi5", "virt"])
def test_max_vnodes_off_leaves_the_tree_as_before(board: Board) -> None:
    """Without the option the tree is byte for byte as before, on both boards."""
    assert build_adt(board, max_vnodes=None) == build_adt(board)


@pytest.mark.parametrize("count", [0, -1, 2**32, 2**40])
def test_max_vnodes_refuses_what_is_not_a_positive_32_bit_count(count: int) -> None:
    with pytest.raises(ValueError, match="kern.maxvnodes"):
        build_adt(PI5, max_vnodes=count)


def test_max_vnodes_refuses_a_non_integer() -> None:
    for bad in ("132096", 1.5):
        with pytest.raises(ValueError, match="kern.maxvnodes"):
            build_adt(PI5, max_vnodes=bad)  # type: ignore[arg-type]


@pytest.mark.parametrize(
    ("build", "board"), [(pi5_adt, PI5), (virt_adt, QEMU_VIRT)], ids=["pi5", "virt"]
)
def test_tree_carries_the_boot_utc_time_only_when_asked(
    build: Callable[[], bytes], board: Board
) -> None:
    """/chosen/dtv-boot-utc: only when a boot asks for it.

    These boards have no RTC that XNU reads, so the calendar starts at 1970-01-01; XNU
    reads the property in IOKitInitializeTime() on these boards and never starts the
    calendar before it: seconds since the Unix epoch (UTC), 64 bits little-endian.
    """
    assert read_prop(build(), "/chosen", "dtv-boot-utc") is None
    assert boot_utc(build()) is None

    tree = build_adt(board, utc_time=1765600000)

    assert read_prop(tree, "/chosen", "dtv-boot-utc") == u64(1765600000)
    assert read_prop(tree, "/chosen", "dtv-boot-utc") == bytes.fromhex("00eb3c6900000000")
    assert read_prop(tree, "/chosen", BOOT_UTC_PROP) == u64(1765600000)
    assert boot_utc(tree) == 1765600000


@pytest.mark.parametrize("seconds", [0, 1, 978307200, 1765600000, 2**32, 2**64 - 1])
def test_boot_utc_time_round_trips(seconds: int) -> None:
    """What build_adt writes, boot_utc reads back, at both ends of 64 bits."""
    tree = build_adt(QEMU_VIRT, utc_time=seconds)

    assert boot_utc(tree) == seconds
    assert read_prop(tree, "/chosen", "dtv-boot-utc") == seconds.to_bytes(8, "little")


@pytest.mark.parametrize("board", [PI5, QEMU_VIRT], ids=["pi5", "virt"])
def test_boot_utc_time_off_leaves_the_tree_as_before(board: Board) -> None:
    """Without the option the tree is byte for byte as before, on both boards, with
    sleep_disabled or without."""
    assert build_adt(board, utc_time=None) == build_adt(board)
    assert build_adt(board, utc_time=None, sleep_disabled=True) == build_adt(
        board, sleep_disabled=True
    )


@pytest.mark.parametrize("seconds", [-1, -1765600000, 2**64, 2**80])
def test_boot_utc_time_refuses_what_does_not_fit_in_64_bits(seconds: int) -> None:
    with pytest.raises(ValueError, match="dtv-boot-utc"):
        build_adt(PI5, utc_time=seconds)


def test_boot_utc_time_comes_after_what_chosen_always_carries() -> None:
    """In /chosen: right after random-seed, the last property the node always carries,
    and before the optional reserved-ranges, unique-chip-id and chip-id."""
    tree = build_adt(PI5, utc_time=1765600000, reserved_ranges=True, machine_identifier=True)

    _props, children = parse_tree(tree)
    names = list(children["chosen"][0])
    seed = names.index("random-seed")
    assert names[seed + 1 : seed + 5] == [
        "dtv-boot-utc",
        "reserved-ranges",
        "unique-chip-id",
        "chip-id",
    ]
    # The other properties of /chosen are those of the tree without the option.
    plain = build_adt(PI5, reserved_ranges=True, machine_identifier=True)
    plain_names = list(parse_tree(plain)[1]["chosen"][0])
    assert [name for name in names if name != "dtv-boot-utc"] == plain_names


def test_boot_utc_reads_none_from_a_property_of_another_size() -> None:
    """The kernel takes the property only when it is 8 bytes; boot_utc does the same."""
    root = Node("device-tree")
    root.child("chosen").prop("dtv-boot-utc", u32(1765600000))

    assert boot_utc(root.build()) is None


BOOT_UUID = "9F1C2B7A-3D4E-4F50-8A6B-1C2D3E4F5A6B"


@pytest.mark.parametrize(
    ("build", "board"), [(pi5_adt, PI5), (virt_adt, QEMU_VIRT)], ids=["pi5", "virt"]
)
def test_tree_carries_the_boot_uuid_only_when_asked(
    build: Callable[[], bytes], board: Board
) -> None:
    """/chosen/boot-uuid: only when a boot asks for it.

    The boot loader of a Mac writes one at each boot; XNU's IOGetBootUUID() takes it as
    OSData of at most 37 bytes, NUL included, uuid_parse() must read it, and sysctl
    kern.bootuuid serves it.  Without the property the sysctl answers ENOENT, and
    AppSSODaemon of macOS 27 aborts there (m27-b70).
    """
    assert read_prop(build(), "/chosen", "boot-uuid") is None
    assert boot_uuid(build()) is None

    tree = build_adt(board, boot_uuid=BOOT_UUID)

    assert read_prop(tree, "/chosen", "boot-uuid") == BOOT_UUID.encode() + b"\0"
    assert len(read_prop(tree, "/chosen", BOOT_UUID_PROP) or b"") == 37
    assert boot_uuid(tree) == BOOT_UUID


@pytest.mark.parametrize(
    "value",
    [
        BOOT_UUID,
        BOOT_UUID.lower(),
        "00000000-0000-0000-0000-000000000000",
        "FFFFFFFF-FFFF-FFFF-FFFF-FFFFFFFFFFFF",
    ],
)
def test_boot_uuid_round_trips_what_uuid_parse_reads(value: str) -> None:
    """What build_adt writes, boot_uuid reads back, in either case of hexadecimal."""
    assert boot_uuid_bytes(value) == value.encode() + b"\0"
    assert boot_uuid(build_adt(QEMU_VIRT, boot_uuid=value)) == value


@pytest.mark.parametrize(
    "value",
    [
        "",
        "9f1c2b7a3d4e4f508a6b1c2d3e4f5a6b",  # no dashes
        "9f1c2b7a-3d4e-4f50-8a6b-1c2d3e4f5a6",  # 35 characters
        "9f1c2b7a-3d4e-4f50-8a6b-1c2d3e4f5a6bb",  # 37
        "9f1c2b7z-3d4e-4f50-8a6b-1c2d3e4f5a6b",  # not hexadecimal
        "9f1c2b7a_3d4e_4f50_8a6b_1c2d3e4f5a6b",
        "{9f1c2b7a-3d4e-4f50-8a6b-1c2d3e4f5a6b}",
        "9f1c2b7a-3d4e-4f50-8a6b-1c2d3e4f5a6b\n",
    ],
)
def test_boot_uuid_refuses_what_uuid_parse_does_not_read(value: str) -> None:
    with pytest.raises(ValueError, match="boot-uuid"):
        build_adt(PI5, boot_uuid=value)


@pytest.mark.parametrize("board", [PI5, QEMU_VIRT], ids=["pi5", "virt"])
def test_boot_uuid_off_leaves_the_tree_as_before(board: Board) -> None:
    """Without the option the tree is byte for byte as before, with the boot time or
    without."""
    assert build_adt(board, boot_uuid=None) == build_adt(board)
    assert build_adt(board, boot_uuid=None, utc_time=1765600000) == build_adt(
        board, utc_time=1765600000
    )


def test_boot_uuid_comes_after_the_boot_utc_time() -> None:
    """In /chosen: after dtv-boot-utc when there is one, right after random-seed without
    it, and before the optional reserved-ranges, unique-chip-id and chip-id."""
    tree = build_adt(
        PI5, utc_time=1765600000, boot_uuid=BOOT_UUID, reserved_ranges=True, machine_identifier=True
    )

    names = list(parse_tree(tree)[1]["chosen"][0])
    seed = names.index("random-seed")
    assert names[seed + 1 : seed + 6] == [
        "dtv-boot-utc",
        "boot-uuid",
        "reserved-ranges",
        "unique-chip-id",
        "chip-id",
    ]
    plain = build_adt(PI5, reserved_ranges=True, machine_identifier=True)
    assert [name for name in names if name not in ("dtv-boot-utc", "boot-uuid")] == list(
        parse_tree(plain)[1]["chosen"][0]
    )
    bare = list(parse_tree(build_adt(PI5, boot_uuid=BOOT_UUID))[1]["chosen"][0])
    assert bare[bare.index("random-seed") + 1] == "boot-uuid"


def test_boot_uuid_reads_none_from_a_property_that_is_not_a_terminated_uuid() -> None:
    """IOGetBootUUID() takes 37 bytes at most, and uuid_parse() stops at the NUL: boot_uuid
    answers None for a property without its NUL and for one longer than a UUID."""
    root = Node("device-tree")
    root.child("chosen").prop("boot-uuid", BOOT_UUID.encode())
    assert boot_uuid(root.build()) is None

    root = Node("device-tree")
    root.child("chosen").prop("boot-uuid", BOOT_UUID.encode() + b"\0\0")
    assert boot_uuid(root.build()) is None


def count_named_nodes(blob: bytes, name: str) -> int:
    """How many nodes of the tree are named ``name``, at any depth."""

    def walk(offset: int) -> tuple[int, int]:
        nprops, nchildren = struct.unpack_from("<II", blob, offset)
        pos = offset + 8
        node_name = None
        for _ in range(nprops):
            prop_name = blob[pos : pos + 32].rstrip(b"\0").decode()
            (length,) = struct.unpack_from("<I", blob, pos + 32)
            if prop_name == "name":
                node_name = blob[pos + 36 : pos + 36 + length].rstrip(b"\0").decode()
            pos += 36 + length + (-length & 3)
        total = 1 if node_name == name else 0
        for _ in range(nchildren):
            child_total, pos = walk(pos)
            total += child_total
        return total, pos

    total, end = walk(0)
    assert end == len(blob)
    return total


def test_defaults_is_one_node_with_all_its_properties_when_asked() -> None:
    """/defaults: one node only, holding the asked properties and serial-device.

    Two nodes named ``defaults`` would leave a lookup by path on the first one only;
    the node carries, in order, ``no-effaceable-storage`` (when asked),
    ``sleep-disabled`` (when asked), ``kern.maxvnodes`` (when asked) and
    ``serial-device`` (always), and all of them are readable by path.
    """
    tree = build_adt(PI5, no_effaceable_storage=True, sleep_disabled=True, max_vnodes=132096)

    assert count_named_nodes(tree, "defaults") == 1
    _props, children = parse_tree(tree)
    defaults_props, defaults_children = children["defaults"]
    assert list(defaults_props) == [
        "name",
        "no-effaceable-storage",
        "sleep-disabled",
        "kern.maxvnodes",
        "serial-device",
    ]
    assert defaults_children == {}
    assert read_prop(tree, "/defaults", "no-effaceable-storage") == u32(1)
    assert read_prop(tree, "/defaults", "sleep-disabled") == u32(1)
    assert read_prop(tree, "/defaults", "kern.maxvnodes") == u32(132096)
    assert read_prop(tree, "/defaults", "serial-device") == u32(1)
    assert has_no_effaceable_storage(tree)
    assert has_sleep_disabled(tree)
    assert max_vnodes(tree) == 132096

    # With no option asked, the node carries serial-device only, as it always has.
    plain = build_adt(PI5)
    assert count_named_nodes(plain, "defaults") == 1
    _props, children = parse_tree(plain)
    assert list(children["defaults"][0]) == ["name", "serial-device"]


# The cores of each machine as the machine's tree gives them (docs/facts.md, "Cores in the
# firmware's tree", for the Pi 5; QEMU's tree with -smp 4 for virt), and the conduit of PSCI.
CPUS = [
    (pi5_adt, PI5, [0x000, 0x100, 0x200, 0x300], b"smc\0"),
    (virt_adt, QEMU_VIRT, [0, 1, 2, 3], b"hvc\0"),
]


@pytest.mark.parametrize(("build", "board", "mpidrs", "method"), CPUS, ids=["pi5", "virt"])
def test_cpus_name_every_core_as_xnu_parses_it(
    build: Callable[[], bytes], board: Board, mpidrs: list[int], method: bytes
) -> None:
    """/cpus/cpu0 to cpu3: what ml_parse_cpu_topology() and the IOCPU of the board read.

    ``reg`` is the core's MPIDR (Aff1:Aff0), the boot CPU at 0 and "running", the others
    "stopped"; ``device_type`` "cpu" so that the platform expert gives each nub its
    logical-cpu-id; the compatible string DtvCPU matches; one cluster, the core numbered
    in it, so that XNU does not take Affinity1 (the core number on the Pi 5) as a cluster.
    """
    assert list(board.cpu_mpidrs) == mpidrs
    _, children = parse_tree(build())
    cpus_props, cpus = children["cpus"]
    assert cpus_props["#address-cells"] == u32(1)
    assert cpus_props["#size-cells"] == u32(0)
    assert list(cpus) == [f"cpu{index}" for index in range(len(mpidrs))]
    for index, mpidr in enumerate(mpidrs):
        props, cpu_children = cpus[f"cpu{index}"]
        assert cpu_children == {}
        assert props["device_type"] == b"cpu\0"
        assert props["compatible"] == CPU_COMPATIBLE.encode() + b"\0"
        assert props["compatible"] == b"arm,cortex-a76\0"
        assert props["reg"] == u32(mpidr)
        assert props["cpu-id"] == u32(index)
        assert props["state"] == (b"running\0" if index == 0 else b"stopped\0")
        assert props["enable-method"] == b"psci\0"
        assert props["die-cluster-id"] == u32(0)
        assert props["cluster-core-id"] == u32(index)
        # The loader rewrites only cpu0's; every node carries one, as cpu0 does.
        assert props["timebase-frequency"] == u32(board.timebase_hz)
    # The MPIDRs differ: the reset vector finds the data of a core by them.
    assert len(set(mpidrs)) == len(mpidrs)


@pytest.mark.parametrize(("build", "board", "mpidrs", "method"), CPUS, ids=["pi5", "virt"])
def test_psci_names_the_conduit_of_the_machine(
    build: Callable[[], bytes], board: Board, mpidrs: list[int], method: bytes
) -> None:
    """/psci: the compatible strings of the firmware's node and its method, smc or hvc."""
    blob = build()
    assert read_prop(blob, "/psci", "method") == method
    assert read_prop(blob, "/psci", "method") == board.psci_method.encode() + b"\0"
    assert read_prop(blob, "/psci", "compatible") == PSCI_COMPATIBLE
    assert read_prop(blob, "/psci", "compatible") == b"arm,psci-1.0\0arm,psci-0.2\0"
    _, children = parse_tree(blob)
    assert children["psci"][1] == {}


def test_the_boot_cpu_is_the_one_the_loader_keeps() -> None:
    """The loader parks every core whose Aff0 and Aff1 are not both 0
    (bootloader/src/start.S): the boot CPU of the tree is at MPIDR 0 on both machines."""
    for board in (PI5, QEMU_VIRT):
        assert board.cpu_mpidrs[0] == 0
        assert len(board.cpu_mpidrs) == 4


def test_apfs_chosen_properties_and_defaults_unchanged() -> None:
    root_uuid = "84581e99-85be-4957-ac53-2947e887b3e4"
    vg_uuid = "8748FE31-7E7F-4BFA-A7E2-7A4F5E14D0F6"
    preboot_uuid = "0BAB6062-B9B4-4F63-BA6D-B774C1509568"

    plain = build_adt(QEMU_VIRT)
    assert read_prop(plain, "/chosen", "crypto-hash-method") == b"sha1\0"
    assert read_prop(plain, "/chosen", ROOT_MATCHING_PROP) is None
    assert read_prop(plain, "/chosen", OWNER_PREBOOT_UUID_PROP) is None
    assert read_prop(plain, "/chosen", BOOT_MANIFEST_HASH_PROP) is None
    assert asmb_sip(plain) is None
    assert trust_cache_range(plain) is None
    assert not has_boot_manifest_hash(plain)
    assert not has_virtio_mmio(plain)
    assert not has_pcie_ecam(plain)

    # Explicit default arguments yield byte-for-byte identical output.
    same = build_adt(
        QEMU_VIRT,
        trust_cache=None,
        root_volume_uuid=None,
        owner_preboot_uuid=None,
        apfs_route=False,
        lp_sip0=None,
        lp_sip1=None,
        virtio_mmio=False,
        pcie_ecam=False,
    )
    assert same == plain

    tree = build_adt(
        QEMU_VIRT,
        boot_uuid=vg_uuid,
        root_volume_uuid=root_uuid,
        owner_preboot_uuid=preboot_uuid,
        apfs_route=True,
        lp_sip0=2,
        lp_sip1=1,
        trust_cache=(0x40F94000, 0x6D220),
    )
    assert read_prop(tree, "/chosen", "crypto-hash-method") == (
        APFS_CRYPTO_HASH_METHOD.encode() + b"\0"
    )
    assert read_prop(tree, "/chosen", BOOT_MANIFEST_HASH_PROP) == bytes(BOOT_MANIFEST_HASH_LEN)
    assert has_boot_manifest_hash(tree)
    assert boot_uuid(tree) == vg_uuid
    assert owner_preboot_uuid(tree) == preboot_uuid
    assert read_prop(tree, "/chosen", OWNER_PREBOOT_UUID_PROP) == owner_preboot_uuid_bytes(
        preboot_uuid
    )
    expected_xml = (
        "<dict><key>IOProviderClass</key><string>IOMedia</string>"
        "<key>IOPropertyMatch</key><dict><key>UUID</key><string>"
        + root_uuid.upper()
        + "</string></dict></dict>"
    )
    assert root_matching(tree) == expected_xml
    assert read_prop(tree, "/chosen", ROOT_MATCHING_PROP) == root_matching_bytes(root_uuid)
    assert read_prop(tree, f"/chosen/{ASMB_NODE}", LP_SIP0_PROP) == u64(2)
    assert read_prop(tree, f"/chosen/{ASMB_NODE}", LP_SIP1_PROP) == u32(1)
    assert asmb_sip(tree) == (2, 1)
    assert trust_cache_range(tree) == (0x40F94000, 0x6D220)
    assert read_prop(tree, "/chosen/memory-map", "TrustCache") == u64(0x40F94000) + u64(0x6D220)


def test_apfs_chosen_validation() -> None:
    with pytest.raises(ValueError, match="root-matching"):
        build_adt(QEMU_VIRT, root_volume_uuid="not-a-uuid")
    with pytest.raises(ValueError, match="owner-preboot-uuid"):
        build_adt(QEMU_VIRT, owner_preboot_uuid="not-a-uuid")
    with pytest.raises(ValueError, match="lp-sip0"):
        build_adt(QEMU_VIRT, lp_sip0=-1)
    with pytest.raises(ValueError, match="lp-sip1"):
        build_adt(QEMU_VIRT, lp_sip1=1 << 32)


def test_virtio_mmio_bank_on_qemu_only() -> None:
    plain = build_adt(QEMU_VIRT)
    with_virtio = build_adt(QEMU_VIRT, virtio_mmio=True)

    # Without virtio_mmio, /arm-io window stays 0x08000000..0x0A000000 and no virtio-mmio node.
    assert read_prop(plain, "/arm-io", "ranges") == u64(0) + u64(0x08000000) + u64(0x02000000)
    assert read_prop(plain, f"/arm-io/{VIRTIO_MMIO_NODE}", "compatible") is None
    assert not has_virtio_mmio(plain)

    # With virtio_mmio, /arm-io window widens to cover 0x0a000000..0x0a004000.
    assert read_prop(with_virtio, "/arm-io", "ranges") == (
        u64(0) + u64(0x08000000) + u64(0x02004000)
    )
    assert has_virtio_mmio(with_virtio)
    _, children = parse_tree(with_virtio)
    arm_io_children = children["arm-io"][1]
    assert VIRTIO_MMIO_NODE in arm_io_children
    vprops, vchildren = arm_io_children[VIRTIO_MMIO_NODE]
    assert vchildren == {}
    assert vprops["compatible"] == VIRTIO_MMIO_COMPATIBLE.encode() + b"\0"
    assert pairs(vprops["reg"]) == [(0x02000000, 0x4000)]
    assert vprops["dtv-phys-base"] == u64(0x0A000000)
    assert vprops["dtv-phys-size"] == u64(0x4000)
    assert vprops["slot-count"] == u32(32)
    assert vprops["slot-stride"] == u32(0x200)
    assert vprops["interrupt-base"] == u32(16)

    # Pi 5 refuses virtio_mmio.
    with pytest.raises(ValueError, match="virtio-mmio"):
        build_adt(PI5, virtio_mmio=True)


def test_pcie_ecam_host_on_qemu_only() -> None:
    plain = build_adt(QEMU_VIRT)
    with_pcie = build_adt(QEMU_VIRT, pcie_ecam=True)

    # Without pcie_ecam there is no pcie node, and /arm-io's window is unchanged.
    assert read_prop(plain, f"/arm-io/{PCIE_ECAM_NODE}", "compatible") is None
    assert not has_pcie_ecam(plain)
    assert read_prop(with_pcie, "/arm-io", "ranges") == read_prop(plain, "/arm-io", "ranges")

    # With it, the node the driver finds by its compatible string carries the four windows.
    assert has_pcie_ecam(with_pcie)
    _, children = parse_tree(with_pcie)
    arm_io_children = children["arm-io"][1]
    assert PCIE_ECAM_NODE in arm_io_children
    pprops, pchildren = arm_io_children[PCIE_ECAM_NODE]
    assert pchildren == {}
    assert pprops["compatible"] == PCIE_ECAM_COMPATIBLE.encode() + b"\0"
    assert pprops["ecam-base"] == u64(0x4010000000)
    assert pprops["ecam-size"] == u64(0x10000000)
    assert pprops["mem32-base"] == u64(0x10000000)
    assert pprops["mem32-size"] == u64(0x2EFF0000)

    # Those are QEMU virt's own windows, and only the board with a PCIe host has them.
    assert QEMU_PCIE_ECAM.ecam_base == 0x40_1000_0000
    assert QEMU_PCIE_ECAM.mem32_size == 0x2EFF_0000
    with pytest.raises(ValueError, match="pcie-ecam"):
        build_adt(PI5, pcie_ecam=True)


def test_bcm2712_pcie_host_on_the_pi5_only() -> None:
    """--pcie-brcm: the root complex DtvPCIe and DtvXHCI find by their compatible string.

    The node is DarwinTV's (~/dev/darwinTV tools/adt/adt.py:675-693) and its values are the
    firmware's tree of the Pi 5 (docs/facts.md, "PCIe 2 root complex"; the DTS
    bcm2712.dtsi, pcie@1000120000 and msi-controller@1000130000).
    """
    plain = build_adt(PI5)
    with_pcie = build_adt(PI5, brcm_pcie=True)

    # Without the flag there is no node, and /arm-io's window is unchanged.
    assert read_prop(plain, f"/arm-io/{BCM_PCIE_NODE}", "compatible") is None
    assert not has_brcm_pcie(plain)
    assert read_prop(with_pcie, "/arm-io", "ranges") == read_prop(plain, "/arm-io", "ranges")

    # With it: the five properties DtvPCIe reads by name, as the board's addresses.
    assert has_brcm_pcie(with_pcie)
    _, children = parse_tree(with_pcie)
    arm_io_children = children["arm-io"][1]
    assert BCM_PCIE_NODE in arm_io_children
    pprops, pchildren = arm_io_children[BCM_PCIE_NODE]
    assert pchildren == {}
    assert pprops["compatible"] == BCM_PCIE_COMPATIBLE.encode() + b"\0"
    assert pprops["reg-base"] == u64(0x10_0012_0000)
    assert pprops["reg-size"] == u64(0x9310)
    assert pprops["mip-base"] == u64(0x10_0013_0000)
    assert pprops["mip-size"] == u64(0xC0)
    assert pprops["mip-msi-addr"] == u64(0xFF_FFFF_F000)
    assert pprops["mip-spi-base"] == u32(128)
    assert pprops["mip-spi-count"] == u32(64)

    # The register block the kernel refuses under 0x9310 (DtvPCIe::start), and the board's
    # own coordinates as the DTS gives them.
    assert BCM2712_PCIE.reg == (0x10_0012_0000, 0x9310)
    assert BCM2712_PCIE.mip == (0x10_0013_0000, 0xC0)

    # QEMU virt has no BCM2712 root complex: the flag is refused there.
    with pytest.raises(ValueError, match="pcie-brcm"):
        build_adt(QEMU_VIRT, brcm_pcie=True)


def test_the_apfs_route_says_that_this_board_has_no_system_configuration() -> None:
    """/chosen/syscfg-v2-data: what libMobileGestalt's parser accepts, with no entry in it."""
    plain = build_adt(QEMU_VIRT)
    assert read_prop(plain, "/chosen", "syscfg-v2-data") is None
    data = read_prop(build_adt(QEMU_VIRT, apfs_route=True), "/chosen", "syscfg-v2-data")
    assert data is not None and len(data) >= 0x18, "shorter than the header is refused"
    assert data[:4] == b"gfCS", "the magic 'SCfg', read as a little-endian word"
    entries = int.from_bytes(data[0x14:0x18], "little")
    assert entries == 0 and len(data) >= 0x18 + 20 * entries


@pytest.mark.parametrize(
    ("build", "board"), [(pi5_adt, PI5), (virt_adt, QEMU_VIRT)], ids=["pi5", "virt"]
)
def test_the_tree_carries_the_panic_log_the_loader_enables(
    build: Callable[[], bytes], board: Board
) -> None:
    """Where XNU will write its panic log, and where the driver will find the copy.

    XNU reads the "reg" of the node "pram" and /chosen/embedded-panic-log-size
    (check_for_panic_log, pexpert/arm/pe_init.c), and tests nothing of them: with a "reg"
    of zero it would map page 0 and clear a MiB there.  So the tree gives the node the
    name PRAM, which XNU never looks up, and a "reg" of zero: the bootloader names it
    pram and fills the "reg" once it has kept the RAM (bootloader/src/paniclog.c).  The
    record of the copy, /chosen/dtv-panic-log, stays zero until the bootloader makes one.
    """
    tree = build()
    assert read_prop(tree, "/pram", "reg") is None
    assert read_prop(tree, "/PRAM", "name") == b"PRAM\0"
    assert read_prop(tree, "/PRAM", "reg") == bytes(16)
    # The node holds its name and its reg, and nothing else.
    assert list(parse_tree(tree)[1][PANIC_LOG_NODE][0]) == ["name", "reg"]
    assert parse_tree(tree)[1][PANIC_LOG_NODE][1] == {}
    assert read_prop(tree, "/chosen", "embedded-panic-log-size") == u32(PANIC_LOG_SIZE)
    assert PANIC_LOG_SIZE == 0x100000
    assert read_prop(tree, "/chosen", PANIC_LOG_PROP) == bytes(16)


def test_the_panic_log_s_node_comes_after_options() -> None:
    """/options is the first child of the root after /chosen (AppleImage4 looks it up by
    path); the node of the panic log follows it, before /cpus."""
    _props, children = parse_tree(pi5_adt())
    assert list(children)[:4] == ["product", "chosen", "options", PANIC_LOG_NODE]


def test_the_panic_log_s_properties_are_the_last_of_chosen() -> None:
    """Nothing that is written in place in /chosen lies behind them, and every optional
    property that a boot asks for is still where its own test says."""
    tree = build_adt(
        PI5,
        reserved_ranges=True,
        utc_time=1765600000,
        boot_uuid="9F1C2B7A-3D4E-4F50-8A6B-1C2D3E4F5A6B",
    )
    names = list(parse_tree(tree)[1]["chosen"][0])
    assert names[-2:] == ["embedded-panic-log-size", PANIC_LOG_PROP]
    assert names[names.index("random-seed") + 1 : names.index("random-seed") + 5] == [
        "dtv-boot-utc",
        "boot-uuid",
        "reserved-ranges",
        "embedded-panic-log-size",
    ]


def test_the_kernel_has_a_second_line_of_arguments_only_when_given_one() -> None:
    assert read_prop(build_adt(QEMU_VIRT), "/chosen", "dtv-kernel-args") is None
    adt = build_adt(QEMU_VIRT, kernel_args="dtvisa=3 dtvrtc=1")
    assert read_prop(adt, "/chosen", "dtv-kernel-args") == b"dtvisa=3 dtvrtc=1\0"
