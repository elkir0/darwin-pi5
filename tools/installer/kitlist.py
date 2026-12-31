"""What a kit holds: the closed list.

Each :class:`Item` says where a file goes in the kit, where it comes from (a file of the
repository, or an *input*, a product of one of the repository's builds), and what it must be. A
folder of an input is listed file by file too: a file that the list does not have never enters a
kit.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

from dataclasses import dataclass

from tools.installer.refuse import DATA, MACHO, TEXT

REPOSITORY = "repository"

MIT = "MIT"
APSL = "APSL-2.0"
APSL_MIT = "APSL-2.0 AND MIT"
GPL = "GPL-2.0"
LZFSE = "BSD-3-Clause"

MACOS_VERSION, MACOS_BUILD = "27.2.1", "26B131"


@dataclass(frozen=True)
class Item:
    """One file of the kit, or a whole folder when ``folder`` is true.

    ``part`` is the path inside an input that is a folder.
    """

    path: str
    source: str  # REPOSITORY, or the name of an input
    part: str
    kind: str
    licence: str
    executable: bool = False
    folder: bool = False


@dataclass(frozen=True)
class Input:
    """A product of a build: its name on the command line, its usual place, what makes it."""

    name: str
    default: str
    made_by: str
    folder: bool = False
    ignored: tuple[str, ...] = ()


INPUTS = (
    Input("kernel", "build/kernel.macos27", "scripts/build-xnu.sh"),
    Input("kernel-symbols", "build/kernel.macos27.unstripped", "scripts/build-xnu.sh"),
    Input("kext", "build/kexts/DtvGraphics", "scripts/build-kext.sh"),
    Input("kext-plist", "kexts/DtvGraphics/Info.plist", "the repository, at the kext's commit"),
    Input("prelink", "configs/installer/prelink.json", "the arguments the kext was linked with"),
    Input("loader", "bootloader/build/installer/loader8.img", "make installer-loader"),
    Input("device-tree", "build/bcm2712-rpi-5-b.dtb", "make fetch-dtb"),
    Input("metal", "build/metal-macos/DtvMetal.bundle", "scripts/build-metal-macos.sh", True),
    Input("hdmi-audio", "build/audio/DtvHdmiAudio.driver", "tools/audio/hdmi/build.sh", True),
    Input("null-audio", "build/audio/DtvNullAudio.driver", "tools/audio/null/build.sh", True),
    Input("display-keep", "build/tools/dtv-display-keep", "tools/guest-update/display-keep"),
    Input("wifi-tool", "build/tools/dtv-wifi", "scripts/build-wifi-tool.sh"),
    Input(
        "companion",
        "build/companion",
        "scripts/build-companion.sh",
        True,
        ("org.darwin-pi5.companion.plist",),
    ),
    Input("apsl", "third_party/xnu/APPLE_LICENSE", "make xnu-fetch"),
    Input(
        "board-types",
        "build/board-types/DtvTypes.bundle",
        "scripts/build-board-types.sh",
        True,
    ),
    # Apple's open-source lzfse, built once per platform the kit is made for: lib/<platform>/
    Input("lzfse-lib", "build/lzfse", "scripts/build-lzfse.sh", True),
)
INPUT_NAMES = tuple(entry.name for entry in INPUTS)

GUEST = "guest"  # its files go to the Data volume, at the same paths (tools/installer/rootfs.py)
_APPS = f"{GUEST}/Applications"
_METAL = f"{GUEST}/Library/GPUBundles/DtvMetal.bundle"
_HAL = f"{GUEST}/Library/Audio/Plug-Ins/HAL"
_TYPES = f"{GUEST}/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/DtvTypes.bundle"
_LIBEXEC = f"{GUEST}/usr/local/libexec/dtv"
_DAEMONS = f"{GUEST}/Library/LaunchDaemons"
_UPDATE = "tools/guest-update"


def _bundle(root: str, source: str, program: str, licence: str) -> tuple[Item, ...]:
    return (
        Item(f"{root}/Contents/Info.plist", source, "Contents/Info.plist", TEXT, licence),
        Item(
            f"{root}/Contents/_CodeSignature/CodeResources",
            source,
            "Contents/_CodeSignature/CodeResources",
            TEXT,
            licence,
        ),
        Item(
            f"{root}/Contents/MacOS/{program}",
            source,
            f"Contents/MacOS/{program}",
            MACHO,
            licence,
            True,
        ),
    )


BINARIES = (
    Item("kernel/kernel", "kernel", "", MACHO, APSL),
    Item("kernel/kernel.symbols", "kernel-symbols", "", MACHO, APSL),
    Item("kernel/DtvGraphics", "kext", "", MACHO, APSL_MIT),
    Item("kernel/DtvGraphics.plist", "kext-plist", "", TEXT, MIT),
    Item("kernel/prelink.json", "prelink", "", TEXT, MIT),
    Item("boot/kernel8.img", "loader", "", DATA, MIT),
    Item("boot/bcm2712-rpi-5-b.dtb", "device-tree", "", DATA, GPL),
    *_bundle(_METAL, "metal", "DtvMetal", APSL_MIT),
    Item(
        f"{_METAL}/Contents/Frameworks/libdtv-air.dylib",
        "metal",
        "Contents/Frameworks/libdtv-air.dylib",
        MACHO,
        MIT,
        True,
    ),
    Item(f"{_TYPES}/Contents/Info.plist", "board-types", "Contents/Info.plist", TEXT, MIT),
    Item(
        f"{_TYPES}/Contents/Resources/Board.icns",
        "board-types",
        "Contents/Resources/Board.icns",
        DATA,
        MIT,
    ),
    *_bundle(f"{_HAL}/DtvHdmiAudio.driver", "hdmi-audio", "DtvHdmiAudio", MIT),
    Item(
        f"{_HAL}/DtvHdmiAudio.driver/Contents/Resources/LICENSE",
        "hdmi-audio",
        "Contents/Resources/LICENSE",
        TEXT,
        MIT,
    ),
    *_bundle(f"{_HAL}/DtvNullAudio.driver", "null-audio", "DtvNullAudio", MIT),
    Item(
        f"{_HAL}/DtvNullAudio.driver/Contents/Resources/LICENSE",
        "null-audio",
        "Contents/Resources/LICENSE",
        TEXT,
        MIT,
    ),
    Item(f"{_LIBEXEC}/dtv-display-keep", "display-keep", "", MACHO, MIT, True),
    Item(f"{GUEST}/usr/local/bin/dtv-wifi", "wifi-tool", "", MACHO, MIT, True),
    Item(f"{_LIBEXEC}/dtv-companion-helper", "companion", "dtv-companion-helper", MACHO, MIT, True),
    Item(
        f"{_APPS}/Pi Companion.app/Contents/MacOS/PiCompanion",
        "companion",
        "Pi Companion.app/Contents/MacOS/PiCompanion",
        MACHO,
        MIT,
        True,
    ),
    Item(f"{_APPS}/Pi Companion.app", "companion", "Pi Companion.app", DATA, MIT, folder=True),
    Item("licences/APPLE_LICENSE", "apsl", "", TEXT, APSL),
    Item(
        "lib/linux-x86_64/liblzfse.so", "lzfse-lib", "linux-x86_64/liblzfse.so", DATA, LZFSE, True
    ),
    Item(
        "lib/linux-aarch64/liblzfse.so", "lzfse-lib", "linux-aarch64/liblzfse.so", DATA, LZFSE, True
    ),
    Item(
        "lib/windows-x86_64/liblzfse.dll",
        "lzfse-lib",
        "windows-x86_64/liblzfse.dll",
        DATA,
        LZFSE,
        True,
    ),
    Item("licences/LZFSE.txt", "lzfse-lib", "LZFSE.txt", TEXT, LZFSE),
)

FILES = (
    Item("README.txt", REPOSITORY, "configs/installer/README.txt", TEXT, MIT),
    Item("LICENSE", REPOSITORY, "LICENSE", TEXT, MIT),
    Item("LICENSE.APSL", REPOSITORY, "LICENSE.APSL", TEXT, MIT),
    Item("NOTICE", REPOSITORY, "NOTICE", TEXT, MIT),
    Item("THIRD_PARTY_LICENSES.md", REPOSITORY, "THIRD_PARTY_LICENSES.md", TEXT, MIT),
    Item("licences/MESA.txt", REPOSITORY, "configs/installer/licences/MESA.txt", TEXT, MIT),
    Item("docs/install.md", REPOSITORY, "docs/install.md", TEXT, MIT),
    Item("darwin-pi5-install", REPOSITORY, "configs/installer/darwin-pi5-install", TEXT, MIT, True),
    Item("boot/config.txt", REPOSITORY, "configs/installer/config.txt", TEXT, MIT),
    Item("boot/README.txt", REPOSITORY, "configs/installer/BOOT-README.txt", TEXT, MIT),
    Item(f"{_LIBEXEC}/dtv-update.sh", REPOSITORY, f"{_UPDATE}/dtv-update.sh", TEXT, MIT, True),
    Item(f"{_LIBEXEC}/containers.sh", REPOSITORY, f"{_UPDATE}/containers.sh", TEXT, MIT, True),
    Item(f"{_LIBEXEC}/vaults.sh", REPOSITORY, f"{_UPDATE}/vaults.sh", TEXT, MIT, True),
    Item(
        f"{_LIBEXEC}/quiet-services.sh",
        REPOSITORY,
        f"{_UPDATE}/quiet-services.sh",
        TEXT,
        MIT,
        True,
    ),
    Item(
        f"{_LIBEXEC}/rest-services.sh", REPOSITORY, f"{_UPDATE}/rest-services.sh", TEXT, MIT, True
    ),
    Item(f"{_LIBEXEC}/services.tsv", REPOSITORY, f"{_UPDATE}/services.tsv", TEXT, MIT),
    Item(f"{_LIBEXEC}/network-time.sh", REPOSITORY, f"{_UPDATE}/network-time.sh", TEXT, MIT, True),
    Item(f"{_LIBEXEC}/firstboot.sh", REPOSITORY, "configs/installer/firstboot.sh", TEXT, MIT, True),
    Item(
        f"{_DAEMONS}/org.darwin-pi5.firstboot.plist",
        REPOSITORY,
        "configs/installer/org.darwin-pi5.firstboot.plist",
        TEXT,
        MIT,
    ),
    Item(
        f"{_DAEMONS}/com.darwintv.update.plist",
        REPOSITORY,
        f"{_UPDATE}/com.darwintv.update.plist",
        TEXT,
        MIT,
    ),
    Item(
        f"{_DAEMONS}/com.darwintv.display-keep.plist",
        REPOSITORY,
        f"{_UPDATE}/display-keep/com.darwintv.display-keep.plist",
        TEXT,
        MIT,
    ),
    Item(
        f"{_DAEMONS}/org.darwin-pi5.companion.plist",
        REPOSITORY,
        "tools/companion/org.darwin-pi5.companion.plist",
        TEXT,
        MIT,
    ),
    *(
        Item(path, REPOSITORY, path, TEXT, MIT)
        for path in (
            "configs/macos-27/profiles/daily.conf",
            "configs/macos-27/profiles/minimal.conf",
            "configs/macos-27/profiles/strict.conf",
            "configs/macos-27/lab/loginwindow.plist",
            "configs/macos-27/lab/prefs/Library/Preferences/com.apple.PowerManagement.plist",
            "configs/macos-27/lab/prefs/Library/Preferences/com.apple.screensaver.plist",
        )
    ),
)

# the Python of the kit: whole packages, without what only the factory runs
PYTHON = (
    "tools/__init__.py",
    "tools/bootline.py",
    "tools/launchdlist.py",
    "tools/adt/*.py",
    "tools/pacstrip/__init__.py",
    "tools/pacstrip/rewrite.py",
    "tools/payload/*.py",
    "tools/prelink/*.py",
    "tools/trustcache/*.py",
    "tools/rootimage/__init__.py",
    "tools/rootimage/account.py",
    "tools/rootimage/gptdisk.py",
    "tools/installer/*.py",
    "tools/installer/hosts/*.py",
    "tools/installer/apfswrite/*.py",  # the APFS writer, for a disk made without a Mac
)
PYTHON_FACTORY_ONLY = (
    "tools/installer/__main__.py",
    "tools/installer/kit.py",
    "tools/installer/kitlist.py",
    "tools/installer/refuse.py",
)

# What the installer's own modules carry, for THIRD_PARTY_LICENSES.md: the module, what it
# ports or follows, the upstream and its licence. Each module's header says the same.
PORTS = (
    (
        "tools/installer/media.py",
        "the resumed download, the unwrapping of a key, the decryption",
        "Cam396/ProjectMalum (install_media.py, fetch_macos27_rootfs.py, 8bb9bed)",
        "MIT",
    ),
    (
        "tools/installer/crypto.py",
        "the EVP calls of AES-CTR",
        "Cam396/ProjectMalum (aea.py, 8bb9bed)",
        "MIT",
    ),
    (
        "tools/installer/aea.py",
        "the chain of clusters, the cursor, the keys and the MACs",
        "Cam396/ProjectMalum (aea.py, ipsw_stream.py, 8bb9bed)",
        "MIT",
    ),
    (
        "tools/installer/lzfse.py",
        "the call to lzfse_decode_buffer, the spare byte",
        "Cam396/ProjectMalum (lzfse_decoder.py, 8bb9bed)",
        "MIT",
    ),
    (
        "tools/installer/lzfse.py",
        "the library it loads, when the kit carries one",
        "lzfse/lzfse",
        "BSD-3-Clause",
    ),
    (
        "tools/installer/lzfse_py.py",
        "the stream framing, measured against libcompression",
        "lzfse/lzfse (the format as published)",
        "BSD-3-Clause",
    ),
)
