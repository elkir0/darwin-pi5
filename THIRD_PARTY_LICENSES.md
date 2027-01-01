# Third-party licenses

darwin-pi5 does not vendor third-party source trees. The table records the upstreams it
fetches, patches, references, copies files from, or ports code from; the licence of a ported
patch or of copied files is reproduced below the table.

| Upstream | License | How it is used |
|---|---|---|
| [apple-oss-distributions/xnu](https://github.com/apple-oss-distributions/xnu) | APSL-2.0 | Fetched at a pinned tag; `patches/` are applied to it |
| [tansanrao/xnu](https://github.com/tansanrao/xnu) | XNU is APSL-2.0; the port commits of the `xnu-on-pi` branch state no licence | Research reference for non-Apple arm64, GICv2 and timer work; no code is copied |
| [tansanrao/xnu-on-pi](https://github.com/tansanrao/xnu-on-pi) | No explicit license | Design reference only; no code is copied |
| [dipa-studio/ios-sweet](https://github.com/dipa-studio/ios-sweet) | MIT (`LICENSE`, Copyright (c) 2026 dipa-studio; corrected 2026-12-06, this table said none) | Same XNU tag as here. Its kernel patches are ported into `patches/` from `0035`, each with its upstream number and notice (ADR 0010), and each has a row in the provenance table of `patches/README.md`; the first is `0036`, from its `0014-sweet-kernel-hmac-prng.patch` (text below) |
| [oosexgang/hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel) | MIT for its own work, APSL-2.0 for what extends XNU and for HakiOS's user space (`NOTICE.md`); each imported file names its licence in its header | Files imported from `e72c3ed`, with HakiOS's notices kept (the list, the exceptions and the licence texts below): `tools/gpu/air/`, the AIR-to-NIR frontend and `libdtv-air` (MIT, `Copyright © 2026 HakiOS contributors`); `tools/gpu/metal/`, the Metal device bundle (APSL-2.0, `Copyright (c) 2026 HakiOS contributors; modifications (c) 2026 DarwinTV contributors`; its `air_metal.h` is MIT); patch `0071`, the class `IOAcceleratorES` (APSL-2.0, as its header says). Also a research reference for the loader, drivers, bench tooling and userland bring-up |
| [Mesa](https://gitlab.freedesktop.org/mesa/mesa) | MIT (its core and every file changed here; `docs/license.rst`) | Fetched at a pinned commit (`bad94c3`, `scripts/fetch-mesa.sh`) into `third_party/mesa/`, which is not committed. `tools/gpu/mesa-patches/` are patches of ours to it: they state no licence of their own, change MIT files of Mesa (its `meson.build` files, the Gallium `v3d` and `softpipe` drivers) and add one file of ours, `src/broadcom/clif/dtv_clif_replay.c` (MIT, `Copyright © 2026 DarwinTV contributors`); `tools/gpu/air/` is copied into its tree at build time. Patch `0069` adds `iokit/Kernel/arm/dtv_v3d_drm.h`, a subset of Mesa's `include/drm-uapi/v3d_drm.h`, which is the Linux kernel's DRM uapi header: MIT, `Copyright © 2014-2018 Broadcom`, its notice kept whole |
| [apple-oss-distributions/msdosfs](https://github.com/apple-oss-distributions/msdosfs) | APSL-2.0. Ten of the thirteen files imported also carry the 4-clause BSD notice of Wolfgang Solfrank and TooLs GmbH (with its advertising clause), and twelve the notice of Paul Popelka | Patch `0034` adds the kernel sources of `msdosfs.kext` at `msdosfs-529.80.4` under `bsd/msdosfs/`: 13 files as Apple published them but for one include, with Apple's notices and the older ones kept. The wrappers under `bsd/miscfs/msdosfs/` and `msdosfs_mountroot.c` are ours |
| [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | BSD-2-Clause-Patent (`LICENSE`) | Research reference for the UEFI road and for the prelinking of Apple's kexts. Patch `0250` takes its system calls from its `darwin26-syscalls.patch`. Two kernel patches of its kit `kits/XnuPrelink` are ported into `patches/` as `0037` and `0038` (ADR 0011, gate B0) |
| [UniXNU/XnuPrelink](https://github.com/UniXNU/XnuPrelink) | BSD-2-Clause-Patent (`LICENSE`) | The kit of UniXNU, its submodule `kits/XnuPrelink`: it prelinks the kexts of a kernelcache into a kernel built from source. Its two kernel patches are ported into `patches/` as `0037` and `0038`, each with its upstream name and notice (ADR 0010, point 4), and each has a row in the provenance table of `patches/README.md` (text below) |
| [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) | BSD-2-Clause-Patent (`LICENSE`, Copyright (c) 2026 yzddMr6 and contributors) for its own work; APSL-2.0 for its kernel patches, derived from XNU (`NOTICE`) | Same XNU tag as the macOS 27 route (`xnu-12377.121.6`), read at `5c7882b` in the clone `third_party/refs/yzddmr6_onepluspad-2pro-macos-5c7882b` (ADR 0023, point 5). Four of its kernel patches are ported as `0137` to `0140` (APSL-2.0), each with its upstream number and a row in the provenance table of `patches/README.md`; `tools/prelink` adapts three mechanisms of its builder (the FIPS re-seal, the pointer rebinds, interior pointers), and `kexts/DtvGraphics/DtvVirtioBlock.cpp` follows its `IOBlockStorageDevice` subclass pattern; each place carries an `Upstream:` line (text below) |
| [Cam396/ProjectMalum](https://github.com/Cam396/ProjectMalum) | MIT (`LICENSE`, Copyright (c) 2026 cam396) for its own tooling and documentation; its patches of third-party projects keep their upstream licences (`THIRD_PARTY_NOTICES.md`) | Read at `fbeba67` in the clone `third_party/refs/cam396_projectmalum-fbeba67` (ADR 0023, point 5; the author agreed with cam396 that its work is reused with credit). `tools/trustcache` clears the constraint category as its packer `pr13_malum_pack.py` does; `scripts/mkapfs-macos.sh` prints the volume-group bind after its `malum-xlate/apfs_grow.c`; `DtvVirtioBlock.cpp` takes the `IOStorageCompletion` layout its `malum-kext/vma2_kpi.hpp` checked on macOS 27; `tools/adt/nvram.py` carries its `malum-xlate/nvram.py`, the empty CHRP bank of `/chosen/nvram-proxy-data`; patch `0143` takes the placement of its Big Sur PAC design (after validation), not its code; `tools/audio/null/` ports its CoreAudio null output plug-in `malum-audio/null/` from `b576465` (MIT, Copyright (c) 2026 Project Malum contributors, with `CLEANROOM.md` kept); `kexts/DtvGraphics/dtv_edid.c` ports the EDID parsing of its `malum-kext/display_edid.cpp` and the EDID and display property calls of its `malum-kext/vc_mailbox.cpp` (MIT, commit `287c30b`); `tools/gpu/air/tests/odd_vectors.ll` and `buffer_alignment.ll` start from its AIR unit cases of the same names (MIT, commits `4c33a2c` and `78ab025`); `tools/gpu/metal/DtvMetalDevice.m`: two textures over one surface written back in between, and the parents of a view, after its commits `07dc61b` and `a3da585` (the idea, not the code); `tools/gpu/metal/ycbcr_target.m`, `ycbcr_target.h` and the `rw_ycbcr_*.metal` beside them: the formats, matrices and ranges of a recording's render targets, and the picture that stands for one, after its `ycbcr_target.h`, `ycbcr_target.inc` and `mfcs_ycbcr.metal` (MIT, commit `0928d99`); `tools/guest-update/quiet-services.sh`: the two services to turn off, after its `e007969` and Pectin's `0bbd493` (the finding, not the code). `kexts/DtvGraphics/DtvMobileFramebuffer.cpp` and `dtv_modes.c`: field 76 (`0x4c`) of `IOAVVideoTimingData` (`IsOverscanned`) and the 75 % Underscan slider bound, after its `docs/OVERSCAN.md` (MIT, the finding, not the code). `tools/guest-update/display-keep/`: a launchd job that gives the Underscan slider's value back, and the two calls of SkyLight, after its `malum-display-keep.c` (MIT, commit `b572b29`).  `kexts/DtvGraphics/dtv_bt.c`, `DtvBluetooth.cpp`, `DtvSerialOps.h` and `DtvRadioPins.cpp` port its `malum-kext/bluetooth_cyw43455.cpp`, `bt_uart.hpp`, `bt_h4.hpp`, `bt_hci.hpp`, `bt_address.hpp`, `serial_stream.hpp` and `radio_pins.cpp` (MIT, read at `8bb9bed`), as plain C over a struct of ops: the device logic, the bring-up and the port, with their fixes through commits `f32c378`, `24dd0f7`, `8525462`, `92cb449` and `5fd2dc0`; none of its hooks into Apple's binary. Each place names it (text below) The installer (`tools/installer/`, 2026-12-24, read at `8bb9bed`) takes from it `fat32.py` (its `malum-xlate/fat32.py`, changed), the resumed download, the unwrapping of an image's key and its decryption of `media.py` (its `install_media.py` and `fetch_macos27_rootfs.py`), the way to a live volume superblock of `apfs.py` (its `apfs_isc.py`), and the idea of `configs/installer/firstboot.sh` (its `build_nvme_image.py`). On 2026-12-30 (read at `8bb9bed`): `tools/installer/crypto.py` takes the EVP calls of AES-CTR of its `aea.py`; `tools/installer/aea.py` the chain of clusters, the cursor that resumes, the keys and the MACs of its `aea.py` and `ipsw_stream.py` (the stream reader, the pool of threads, the padding and the errors are ours); `tools/installer/lzfse.py` the call to `lzfse_decode_buffer` and the spare byte that tells "exactly full" from "too long" of its `lzfse_decoder The installer of 2026-12-30 takes its APFS reader and writer, read at `add7cab`: `tools/installer/apfswrite/read.py` ports `apfs_read.py` and `apfs_space.py`, `files.py` `apfs_files.py`, `tree.py` `apfs_tree.py`, `write.py` `apfs_write.py`, and `isc.py` follows `apfs_isc.py` (with Pectin's `apfs_xart.py`, `093ac1c`); changed as each header says (over a file object, with the checksum of `apfs.py`, the date and the UUIDs given), and `recount` in `tests/test_installer_apfswrite.py` is after its `test_apfs_write.py` `tools/gpu/mesa-patches/0031`: a clamp of what is never a number keeps its bound (MIT, commit `a0f0b1cd`); the shaders `nb_malum_targets.ll` and others named `nb_` in `tools/gpu/air/tests/`, each with its origin in the directory's README (MIT); `tools/gpu/metal/DtvMetalDevice.m`: Swift's wait for a command buffer, after its `9b71ed39`; kernel patch 0243, a page that may be read behind each buffer, after its `1af16b46`; `kexts/DtvGraphics/DtvDiskIdentity.h`, a disk that says it is solid state, after its `b8369f92` (the idea, not the code). |
| [Cosmo/pectin](https://github.com/Cosmo/pectin) and [Arm Trusted Firmware-A](https://github.com/ARM-software/arm-trusted-firmware) | MIT (Copyright (c) 2026 pectin contributors) and BSD-3-Clause (Copyright (c) 2024, Mario Bălănică) | `bootloader/src/counter.c`: the value of the divider for 24 MHz and the check against the system timer come from Pectin `0e524ef` (`third_party/tf-a`, `rpi5_setup.c`), and the SMC's protocol and number formats of `kexts/DtvGraphics/dtv_smc.c` from Pectin `60541f9`, both read in Project Malum at `95b707d` (`malum-xlate/rpi5/rpi5_setup.c`, `malum-kext/smc_pi5.cpp`); `kexts/DtvGraphics/dtv_hdmiaudio.c`: the HDMI audio register map, the start/stop sequence, the TMDS/N/CTS derivations, the IEC 60958 subframe, the audio InfoFrame and the DMA40 control block after Pectin `3c57ff2` (`drivers/audio/hdmi_audio_bcm2712.cpp`, `drivers/audio/hdmi_audio_format.hpp`), rewritten as plain C, none of its kernel hooks ported; `kexts/DtvGraphics/dtv_hvs.c`: the display lists and, for `dtvfbmodes=1`, the scaled plane, its filter and its placement after Pectin `3c57ff2` (`drivers/display/hvs_plane.hpp`, `hdmi_kms_bcm2712.cpp`, `display_bcm2712.cpp`), rewritten as plain C; the address of the divider from TF-A (`plat/rpi/rpi5/include/rpi_hw.h`); `kexts/DtvGraphics/dtv_hevcfe.h`, `dtv_hevc_check.h`, `dtv_hevc_check.c`, `dtv_hevc_layout.c` and `dtv_hevc_regs.c` are taken from Pectin `83945a2` (`drivers/video/hevcfe.h`, `check.h`, `hevc_check.c`, `hevc_layout.c`, `hevc_regs.c`), only their include names changed; `dtv_hevc.c` ports its `drivers/video/hevc_engine.cpp`, `hevc_bus.cpp` and `hevc_irq_bus.cpp`, `dtv_hevc_session.c` the pure half of its `hevc_service.cpp` and `DtvHevc.cpp` the rest of that file, as plain C over an operations table with no hypervisor relay and no PiSP clock; `DtvMetalAccelerator.cpp` makes the client for the HEVC selectors of its `drivers/gpu/v3d_service.cpp`; `kexts/DtvGraphics/dtv_hevc_uapi.h` keeps the structures of its `drivers/video/hevc_uapi.h`; `tools/video/hevc/`: the user side of the HEVC decoder of BCM2712, taken at `83945a2` and changed as each file's header says: `lib/cabac.h`, `lib/hevcfe.h`, `lib/internal.h`, `lib/decoder.c`, `lib/emit.c`, `lib/params.c`, `lib/slice.c` from `media/hevc/lib/`, `lib/hevc_layout.c` from `drivers/video/hevc_layout.c`, `src/engine.{c,h}`, `src/kept.{c,h}`, `src/provider.{c,h}`, `src/sand.{c,h}`, `src/software.{c,h}`, `src/kern.h` and `src/hevc_uapi.h` from `media/hevc/src/`, `src/kern_dtv.c` from `media/hevc/src/kern_v3d.c`, `plugin/hook.c`, and `tests/video/layout.c`, `contexts.c`, `sand.m` from `tests/hevc/`; `lib/cabac.h` is the table of CABAC initializers Pectin generated from HM 16.22's `ContextTables.h`, copyright ITU/ISO/IEC, under the BSD text below (texts below); `kexts/DtvGraphics/dtv_bt.c` and `DtvBluetooth.cpp` follow, through Project Malum's port, its `drivers/bluetooth/bluetooth_cyw43455.cpp`, `h4.hpp` and `kernel/pack.py`'s node `/arm-io/uarta` (MIT, read at `26e63d7`), whose interrupt-driven driver is commit `d5fc79d`; `kexts/DtvGraphics/DtvAir.cpp`, `DtvAirWork.cpp`, `DtvAirPackets.cpp` and `DtvAirKit.h` follow its `drivers/wifi/wifi_native_registry.cpp`, `wifi_native_boot.cpp`, `wifi_native_wcl_kernel.cpp`, `wifi_native_skywalk.cpp` and `kernel/interfaces/gen_wifi_native_boot.py` (MIT, read at `8faf196`), as C++ subclasses over our own core; `kexts/DtvGraphics/DtvScreen.cpp`, `DtvScreenFramebuffer.cpp`, `DtvScreen.h`, `dtv_screen.c` and `dtv_screen.h` follow its `drivers/display/display_bcm2712.cpp` (the framebuffer registered before any monitor, the node `/arm-io/disp-hdmi-secondary`, the properties of the service and of its timing elements, the order at a hot plug) and `display_hotplug.hpp` (MIT, read at `8faf196`, and in Project Malum's port at `9e7ee66`), rewritten over Apple's own class. The digests of the restore image of 27.2.1 in `tools/installer/media.py` were first pinned by Pectin `093ac1c`; they were measured again on our copy `tools/gpu/metal/DtvMetalDevice.m`: command buffers in the order of `-enqueue` and pipelines from their archives alone, after its `3ff0969` and `9750be57` (the idea, not the code); the shader `nb_pectin_targets.ll` and others named `nb_` in `tools/gpu/air/tests/` (MIT). |
| [Cosmo/pectin](https://github.com/Cosmo/pectin), through Project Malum | MIT | Mesa patches `0013` and `0014` (register allocation, copy propagation) are from Malum's commit `52e93a5`, by Devran Cosmo Uenal. The vertex fixes in `tools/gpu/air/air_metal.c` are after Malum's `f2e64b4` and `ffacb84`, by cam396. The Wi-Fi driver (`kexts/DtvGraphics/dtv_cyw43455.c`, `dtv_wpa2.c`) follows Pectin's port (`60541f9`) as Malum carries it at `95b707d` |
| [lzfse/lzfse](https://github.com/lzfse/lzfse) | BSD-3-Clause (Copyright (c) 2015-2016, Apple Inc.) | The kit carries `lib/<platform>/liblzfse.{so,dll}`, built from it (`tools/installer/kitlist.py`, input `lzfse-lib`, `licences/LZFSE.txt`), and `tools/installer/lzfse.py` loads it for the kernel collection and the encrypted images. `tools/installer/lzfse_py.py` is written from the format as that project publishes it (the stream framing; its compressed blocks are refused by name, not decoded), and measured against Apple's `libcompression` (text below) |
| [Python](https://www.python.org), as built by [python-build-standalone](https://github.com/astral-sh/python-build-standalone) | PSF-2.0 for Python; the licences of what it is built with are in `tools/window/licences/` | The applications for the Mac and for Windows carry it, with those licences beside it; none of it is in the repository |
| [Microsoft.Web.WebView2](https://www.nuget.org/packages/Microsoft.Web.WebView2) 1.0.4443.33 | BSD-3-Clause (Copyright (C) Microsoft Corporation) | The application for Windows carries its three libraries, with the licence beside them (`app/licences/WEBVIEW2.txt`); none of it is in the repository |
| [Inokinoki/xnu-bcm2711-hackintosh](https://github.com/Inokinoki/xnu-bcm2711-hackintosh) | Apache-2.0 | Research reference on the same XNU tag; no code is copied |
| [Raspberry Pi Linux](https://github.com/raspberrypi/linux) | GPL-2.0 | Device-tree facts and hardware addresses; no code is copied |
| [Raspberry Pi documentation](https://www.raspberrypi.com/documentation/) | CC BY-SA 4.0 / custom | Hardware and boot-flow reference |

## dipa-studio/ios-sweet

The `LICENSE` of the repository at `45263be`, as it is:

```text
MIT License

Copyright (c) 2026 dipa-studio

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## oosexgang/hakios-xnu-kernel

What is imported, read at `e72c3ed` in the clone `third_party/refs/oosexgang__hakios-xnu-kernel`
(`make refs`). Each file keeps the notice it was given; the READMEs of the two directories say what
changed.

- `tools/gpu/air/`, from `components/metal/tools/mesa/air/`: `air_bitcode.c`, `air_bitcode.h`,
  `air_module.c`, `air_module.h`, `air_private.h`, `air_to_nir.c`, `air_print.c`,
  `air_metallib.c`, `nir_air.h`, `air_run.c`, `air_metal_test.c`, `air_metal.c`, `air_metal.h`,
  `air2nir.c`, `air_layout.c`, `air_intrinsics.c` and `meson.build`. Sixteen of them say, upstream
  and here, `Copyright © 2026 HakiOS contributors` and `SPDX-License-Identifier: MIT`.
  `air_metal.h` has no header upstream; here it carries the header of its copy in
  `tools/gpu/metal/` (MIT, Copyright (c) 2026 HakiOS contributors). `air_metal.c`, `air_to_nir.c`
  and `air_metal.h` are changed here, the others are as they are upstream. Seven test shaders of
  `tools/gpu/air/tests/` (`argbuf_set.ll`, `argbuf_direct.ll`, `fragpos.ll`, `rast_frag.ll`,
  `rgb9e5.ll`, `buffer_compare.ll`, `irem.ll`) come unchanged from `components/metal/tools/air/`;
  they carry no header, upstream or here, and `tools/gpu/air/tests/README.md` records them as MIT,
  Copyright (c) 2026 HakiOS contributors.
- `tools/gpu/metal/`: `DtvMetalDevice.m` (from `components/metal/src/metal_driver.m`), `drawable.h`
  (from `userland/userland/src/board/drawable.h`), `drawable.m` (from
  `userland/userland/src/drawable.m`), `rw_null.metal` (from `components/metal/src/rw_null.metal`)
  and `dtv_metal_probe.m` (adapted from `components/metal/src/metal_props.c`), each under
  `SPDX-License-Identifier: APSL-2.0` and `Copyright (c) 2026 HakiOS contributors; modifications
  (c) 2026 DarwinTV contributors` (`©` in `dtv_metal_probe.m`); `air_metal.h`, copied from
  `components/metal/tools/mesa/air/air_metal.h`, under MIT, Copyright (c) 2026 HakiOS contributors.
  `tools/gpu/metal/README.md` gives each file's origin and licence.
- Patch `0071`: `iokit/Kernel/arm/DtvAccelerator.cpp`, the class `IOAcceleratorES`, ported from
  `drivers/iokit/MiniIOMobileFramebuffer.cpp` under APSL-2.0. Its header says so; it carries no
  copyright line.

Upstream, the files these come from under `components/metal/src/`, `userland/` and `drivers/iokit/`
carry no notice of their own: HakiOS's `NOTICE.md` puts what extends XNU, and what came from its
`userland/` and `darwin/` (the Metal device among them), under APSL-2.0, and lets the files with an
`SPDX-License-Identifier` say their own.

The MIT licence, the `License-Text` of `LICENSES/preferred/MIT` at `e72c3ed`, as it is (the file
headers name the holders `HakiOS contributors`):

```text
MIT License

Copyright (c) 2026 the hakios-arm64e-renoir contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

The APSL-2.0: HakiOS's copy is `LICENSES/other/APSL-2.0`. Its text, as Apple ships it with XNU, is in
`LICENSE.APSL`; Apple's copy is at
<https://opensource.apple.com/license/apsl/> (SPDX: <https://spdx.org/licenses/APSL-2.0.html>).

## UniXNU/XnuPrelink

The `LICENSE` of the kit at `34c8064`, the submodule `kits/XnuPrelink` of
`UniXNU/UniXNU` at `f383c9f`, as it is. The system calls of patch `0250` come from the same authors, under the same licence:

```text
Copyright (c) 2026, UniXNU contributors. All rights reserved.

SPDX-License-Identifier: BSD-2-Clause-Patent

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

Subject to the terms and conditions of this license, each copyright holder
and contributor hereby grants to those receiving rights under this license
a perpetual, worldwide, non-exclusive, no-charge, royalty-free, irrevocable
(except for failure to satisfy the conditions of this license) patent
license to make, have made, use, offer to sell, sell, import, and otherwise
transfer this software, where such license applies only to those patent
claims, already acquired or hereafter acquired, licensable by such copyright
holder or contributor that are necessarily infringed by:

(a) their Contribution(s) (the licensed copyrights of copyright holders and
    non-copyrightable additions of contributors, in source or binary form)
    alone; or

(b) combination of their Contribution(s) with the work of authorship to
    which such Contribution(s) was added by such copyright holder or
    contributor, if, at the time the Contribution is added, such addition
    causes such combination to be necessarily infringed. The patent license
    shall not apply to any other combinations which include the
    Contribution.

Except as expressly stated above, no rights or licenses from any copyright
holder or contributor is granted under this license, whether expressly, by
implication, estoppel or otherwise.

DISCLAIMER

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
```

If you believe a file is missing an attribution, open an issue and it will be
fixed.

## yzddmr6/onepluspad-2pro-macos

The `LICENSE` of the repository at `5c7882b`, as it is. Its kernel patches, ported as `0137` to `0140`,
are under APSL-2.0, the licence of XNU they derive from (its `NOTICE`, "kernel/patches (XNU-derived)
APSL-2.0").

```text
Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.

SPDX-License-Identifier: BSD-2-Clause-Patent

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

Subject to the terms and conditions of this license, each copyright holder
and contributor hereby grants to those receiving rights under this license
a perpetual, worldwide, non-exclusive, no-charge, royalty-free, irrevocable
(except for failure to satisfy the conditions of this license) patent
license to make, have made, use, offer to sell, sell, import, and otherwise
transfer this software, where such license applies only to those patent
claims, already acquired or hereafter acquired, licensable by such copyright
holder or contributor that are necessarily infringed by:

(a) their Contribution(s) (the licensed copyrights of copyright holders and
    non-copyrightable additions of contributors, in source or binary form)
    alone; or

(b) combination of their Contribution(s) with the work of authorship to
    which such Contribution(s) was added by such copyright holder or
    contributor, if, at the time the Contribution is added, such addition
    causes such combination to be necessarily infringed. The patent license
    shall not apply to any other combinations which include the
    Contribution.

Except as expressly stated above, no rights or licenses from any copyright
holder or contributor is granted under this license, whether expressly, by
implication, estoppel or otherwise.

DISCLAIMER

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
```

## Cam396/ProjectMalum

The `LICENSE` of the repository at `fbeba67`, as it is:

```text
MIT License

Copyright (c) 2026 cam396

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

---

Note: The MIT License above applies to original tooling, build/test harnesses,
and documentation authored in this lab repository. Patches and separate source
forks derived from upstream third-party projects remain under their respective
upstream licenses as documented in THIRD_PARTY_NOTICES.md.
```

## Cosmo/pectin and Arm Trusted Firmware-A

For `bootloader/src/counter.c`, `kexts/DtvGraphics/dtv_smc.c`, `kexts/DtvGraphics/dtv_hdmiaudio.c`, `kexts/DtvGraphics/dtv_hvs.c`, the HEVC files of `kexts/DtvGraphics/`, its `DtvAir*`, `DtvScreen*` and `dtv_screen.*` files, its `dtv_bt.*` and `DtvBluetooth.cpp`, and `tools/video/hevc/`. Pectin's licence, as Project Malum carries it (`licenses/pectin.txt`, `95b707d`) for the first four, and as Pectin carries it (`LICENSE`, `83945a2`) for the HEVC decoder, the Wi-Fi, the second screen and the Bluetooth port (`122fbc9`, `9339450`):

```text
MIT License

Copyright (c) 2026 pectin contributors

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Software, and to permit persons to whom the
Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
DEALINGS IN THE SOFTWARE.
```

The BSD-3-Clause of the file it comes from:

```text
Copyright (c) 2024, Mario Bălănică <mariobalanica02@gmail.com>

Redistribution and use in source and binary forms, with or without modification,
are permitted provided that the following conditions are met:

* Redistributions of source code must retain the above copyright notice, this
  list of conditions and the following disclaimer.

* Redistributions in binary form must reproduce the above copyright notice, this
  list of conditions and the following disclaimer in the documentation and/or
  other materials provided with the distribution.

* Neither the name of the copyright holder nor the names of its contributors
  may be used to endorse or promote products derived from this software without
  specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

The BSD license of HM 16.22, ITU/ISO/IEC's reference software of H.265, for the CABAC
initialization values of `tools/video/hevc/lib/cabac.h`, which Pectin generated from its
`source/Lib/TLibCommon/ContextTables.h`. The text is Pectin's `third_party/licenses/hm.txt`
(`83945a2`), as it is:

```text
/* The copyright in this software is being made available under the BSD
 * License, included below. This software may be subject to other third party
 * and contributor rights, including patent rights, and no such rights are
 * granted under this license.
 *
 * Copyright (c) 2010-2020, ITU/ISO/IEC
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *  * Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *  * Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *  * Neither the name of the ITU/ISO/IEC nor the names of its contributors may
 *    be used to endorse or promote products derived from this software without
 *    specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */
```

## lzfse/lzfse

The licence of the project, as its `LICENSE` carries it. The kit's `lib/<platform>/liblzfse.*`
are built from it; `tools/installer/lzfse_py.py` is written from the format it publishes.

```text
Copyright (c) 2015-2016, Apple Inc. All rights reserved.

Redistribution and use in source and binary forms, with or without modification, are permitted
provided that the following conditions are met:

1.  Redistributions of source code must retain the above copyright notice, this list of
    conditions and the following disclaimer.

2.  Redistributions in binary form must reproduce the above copyright notice, this list of
    conditions and the following disclaimer in the documentation and/or other materials
    provided with the distribution.

3.  Neither the name of the copyright holder nor the names of its contributors may be used to
    endorse or promote products derived from this software without specific prior written
    permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR
IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND
FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY
WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```
