# Pectin and Project Malum: what changed, what we take, what we offer
<!-- SPDX-License-Identifier: MIT -->

Read on 2026-12-22: [Pectin](https://github.com/Cosmo/pectin) from `3c57ff2` to `309dbc9` (139 commits) and [Project Malum](https://github.com/Cam396/ProjectMalum) from `b576465` to `dc29000` (318 commits).
Both run Apple's own kernel behind a small hypervisor or a shim; we build XNU. So a driver, a fact or a translator rule can pass from one to the other; a patch of the kernel's image cannot.

## Taken

| What | From | Here |
| --- | --- | --- |
| The seed of the kernel from the Pi 5's hardware generator | Pectin `40b6d4f` | `bootloader/src/entropy.c`; `m27-hw-134` |
| An unknown SMC key answers `0x84` | Malum, `smc_keys.hpp`; we said `0x80` | `dtv_smc.c`. Read on a Mac, which also gave `0xb8` for an index past the end |
| The four SHA-512 instructions for a program that does not ask for them | Pectin `6bd6df2`, Malum `8503cb5` | patch 0224; `m27-hw-140` |
| A transfer that sleeps until its interrupt, and why interrupts went missing | the question came from Malum `ed838e2` and Pectin `4133f41` | patch 0223; our cause was another one, see below |
| The memory the GPU may use, a pipeline without a fragment function, surfaces held while a recorded job reads them, function tables of more than 64 entries, `frexp` | Malum `470a70e`, `102d621`; Pectin `1ee101f`, `49177bd`, `1825bc3` | `tools/gpu/metal`, `tools/gpu/air`; `m27-hw-141` |

**The missing USB interrupts.** Both projects found that a message of the RP1 is lost when an event comes while the handler works, and passed to level-triggered lines with an acknowledge.
Ours were lost for another reason, on the same symptom: an event is on the ring a moment before its interrupt.
A poll that takes the event in that moment clears *Event Handler Busy* too early; the controller then raises it, and holds the next interrupts back.
Clearing it again just before the sleep, and looking at the ring once more, was enough: one interrupt missing in nearly three minutes of reads, where there were 64 in eight seconds.

## To take next

| What | From | Why |
| --- | --- | --- |
| The end of a frame by interrupt, a flip seen in its own frame, real times for WindowServer | Pectin `f790b69`, `41f0383`, `34827ad`, `77c2c44` | our wait looks every millisecond, and a flip takes two frames |
| A ring of two to four screen buffers | Malum `32704b3` | ends one copy of the screen a frame |
| Several NVMe commands at once, the buffer mapped once | Malum `648eb02`, `9fc0ee8` | ours does one at a time, through a copy |
| Complex arithmetic (`fcmla`, `fcadd`, `fmlal`), atomics that are not aligned but stay inside 16 bytes | Malum `a278061`, `e6cd5db` | a native program dies of them |
| Wi-Fi: message 4 before its keys, 15 tries a frame, a failed join sent again | Malum `0f63300`, `c565e2c`, `85ae010` | before our first real access point |
| Ethernet: a transmit doorbell rung while the transmitter stops | Pectin `032a981` | ours has no such check |
| The fan: temperature smoothed, speed by steps; the hardware watchdog | Pectin `6b0047b`, `b831063` | noise, and a board that comes back alone |
| Setup Assistant's panes marked as seen; the services launchd refuses to disable | Malum `5133413`, `9f19148` | nothing to click away at the login |

## Not for us

Their work on the kernel's image (relocated hooks, the shim's page tables), their compositors, Rosetta, Bluetooth, and their installers.

## What we offer

Each is small, has its test where a test can run, and says what was not run on their system.

| To | What |
| --- | --- |
| Malum | the seed from the hardware generator (an image has one seed for all its boots), [47](https://github.com/Cam396/ProjectMalum/pull/47); `0xb8` for an SMC index past the end, [48](https://github.com/Cam396/ProjectMalum/pull/48) |
| Pectin | `ctz`, `clz`, `popcount` in the argument's own type, [36](https://github.com/Cosmo/pectin/pull/36); `0xb8` for an SMC index past the end, [35](https://github.com/Cosmo/pectin/pull/35) |

Later: the grid's real size in Pectin's compute path (`threads_per_grid` is the group count times the group size; Malum repaired the same in `d683b77`), and `tools/bench/secparity`.

## Read again in the night of 23 December

Pectin from `309dbc9` to `0bbd493`, Project Malum from `dc29000` to `eecdf84`.

| What | From | Here |
| --- | --- | --- |
| Films decoded by the chip | Pectin `83945a2` | ported and on by default: `m27-hw-181` to `-203` |
| `fairplayd` turned off, so that Music opens | Pectin `0bbd493`, Malum `e007969` | `tools/guest-update/quiet-services.sh`; `m27-hw-202` |
| Two textures over one surface written back in between; the parents of a view | Malum `07dc61b`, `a3da585` | the idea, in `DtvMetalDevice.m` |
| SceneKit and SpriteKit draw | Malum `4edcee1`, `29d352e`, Pectin `83945a2`, `6553f84` | they do, for reasons of our own: a pipeline's reflection, partial views; `m27-hw-188`, `-202` |
| Only the changed part of a frame copied; caches cleaned where needed | Malum `32704b3`, `a216b21` | being written (`dtvfbdamage`) |
| Every job starts with the blend colour 0 | Malum `f684c5d` | not needed: each draw of ours sets it (`air_metal.c`, `set_blend_color`) |
| A texture taken out of a slot again; the job of a pass that goes on | Malum `ba4d84b`, `de7a94e` | faults of their encoder, not in ours |
| Pictures in any byte order | Malum `c7a7e76`, Pectin `e8f0954` | not needed: ours runs WindowServer's own shaders and has no table of them |
| Vertical sync sent to clients | Pectin `34827ad` | not needed: WindowServer registers for types 1 and 9, never for 5, which is the framework's number for vertical sync. Pectin sends it on type 1, the framework's number for power: to be checked with them |
| The Underscan slider and where macOS keeps it | Malum `eecdf84`, `aba5af3` | for later: a picture that a television cuts |
| `audiomxd` and `configd` loop at the login window | Pectin issue 21, Malum `a3af475` | not seen: our guest signs in by itself. To look at when it does not |
| Rosetta 2 and Metal for Intel programs | both | not for us yet: Apple's package has to be downloaded from Apple |
