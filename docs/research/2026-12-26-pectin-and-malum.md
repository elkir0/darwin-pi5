# Pectin and Project Malum on 25 December, and what an everyday machine still lacked
<!-- SPDX-License-Identifier: MIT -->

Read in the night of 2026-12-25: [Pectin](https://github.com/Cosmo/pectin) from `26e63d7` to `3fdec4b4` (60 commits) and [Project Malum](https://github.com/Cam396/ProjectMalum) from `8bb9bed` to `9e7ee669` (152 commits), with their open pull requests and issues.
Each finding was first tried on our board or in our tests: several of their faults are not ours, and one of ours was not in their lists.

## Taken

| What | From | Here |
| --- | --- | --- |
| A page that may be read behind each buffer of the GPU: the unit that reads uniforms and vertices fetches a little past the end | Malum `1af16b46`, Pectin `bd2f237` | kernel patch 0243 |
| Command buffers run in the order of `-enqueue`, not of `-commit` | Pectin `3ff0969` | `DtvMetalDevice.m`; `tests/guest/order_guest.m`: 5,120 words of 5,120 wrong before (`m27-hw-258`), none after (`m27-hw-267`) |
| Swift's `await commandBuffer.completed()` and `scheduled()` | Malum `9b71ed39`, Pectin `5584d00` | the same file |
| `MTLPipelineOptionFailOnBinaryArchiveMiss` | Pectin `9750be57` | the same file |
| A clamp of a value that is never a number keeps its bound | Malum `a0f0b1cd` | `tools/gpu/mesa-patches/0031` |
| Programs that count what is visible (`setVisibilityResultMode`): WebGL 2's occlusion queries, some games | Malum `1e73950d` | `DtvMetalDevice.m`, `rwa_query_begin()`; Mesa counts, so the counter left on that Malum's status page describes cannot happen here. `tests/guest/visible_guest.m`: 11 cases, as on an M4 |
| The disk says that it is solid state, so macOS does not treat it as a turning one | Malum `b8369f92` | `kexts/DtvGraphics/DtvDiskIdentity.h`; `Solid State: Yes` since `m27-hw-263` |
| Their shader tests, run through our translator | both | `tests/test_air_neighbours.py`: 135 pass, 30 are marked as not done yet, each with its reason |

## Theirs, not ours

Checked on the board and right as they were: Malum's wrong compare-and-exchange and the last value of a loop, boolean varyings and their alignment, vertex attributes that nobody reads, the limit on vertex buffers, the seed of a surface.
The icons that Malum composes anew take 0.1 to 0.9 s each here, 2.7 s for the first.

## What was missing for a machine of every day

These came from using the board as a Mac: filling its memory, and opening programs that are not Apple's.

**The memory.** Nothing was ever swapped. A program that touched 2 GiB on our 4 GiB board stopped the whole machine for ever.
The kernel now swaps as a Mac does (patch 0242), to encrypted files (0245).
Two more causes made it slow: a variable of `compressor_needs_to_swap()` that two jumps leave without a value, and a USB queue in which the reads of the programs waited behind the writes of the swap (`kexts/DtvGraphics/dtv_ioturn.h`).

| | Before | After (`m27-hw-271`) |
| --- | --- | --- |
| Filling 3 GiB | the machine stops at about 2 | 10.5 s |
| 2,304 MiB read back | — | no wrong word |
| Calculator opened while another program holds 3 GiB | never | 10.2 s |
| Calculator, TextEdit with nothing else in memory | — | 4.8 and 1.9 s |

**Programs that are not Apple's.** In the everyday profile, dyld asked our stand-in for AMFI what a program may load, got no answer, and took the strictest rule: VLC and NotepadNext died at their start.
It now answers as a Mac does (patch 0244).
NotepadNext then died of `semget`: System V's semaphores were not in our kernel's configuration (0245).

| Program | Everyday profile | Strict profile (`m27-hw-272`) |
| --- | --- | --- |
| VLC | opens | opens |
| NotepadNext | opens | opens |
| LibreOffice | opens; quits once at its very first start | opens |
| Visual Studio Code | its window comes, then it quits: its helpers trap | **opens and stays**, extensions included |
| Google Chrome | not tried | opens (`m27-hw-278`); with the GPU and WebGL since `m27-hw-280` |

**The clock.** The board has no battery for its clock, and Apple's time server is refused with the rest of Apple's network, so macOS kept the date of the lot.
`tools/guest-update/network-time.sh` names another server; macOS then mends an error of three days in 3 s (`m27-hw-265`, against a server of the bench).

**The GPU, found on the way.** The counter of visible samples, tried on the board, gave four times the pixels.
Every pass of ours ran in the V3D's four-sample mode since the first day: our library said « 1 sample » to Mesa, where one is written 0.
Told so, the GPU fills a full screen in 28 % less time, and the desktop under a film is composed 39 to 46 times a second and not 31 to 38 (`m27-hw-277`).

## To take next

| What | From | Why |
| --- | --- | --- |
| Raw pointers in argument buffers | Pectin `3a504ca`, Malum `566fe58b` | Weather's particles |
| Compressed textures (BC, ETC2, ASTC), `read()` of a cube texture | our own reading | refused today; the second stops Mesa |
| Several NVMe commands at once, and the cache cleaned for each | Malum `2f70a82d`, `783248d9`, `5e0acfd2` | ours does one at a time; no NVMe disk on our bench |
| macOS's own Wi-Fi menu: signal of the networks, link quality, widths of channels, country | Pectin `3c1f566`, `ad853f4`, `a536429`, `bef523e`, `3fdec4b4`; Malum `689f0eb6` | before our first real access point |
| Ethernet of a Compute Module 5, whose PHY is at address 0 | both | not our board |

## Not for us

Their hooks into Apple's kernel image, their installers, and the desktop on an added graphics card.
