# Metal's answers follow the code that asks
<!-- SPDX-License-Identifier: MIT -->

Static study of macOS 27.0.1 (26A434) on a Mac: disassembly of the files and of the shared cache, arm64e, nothing run with a window.
Offsets are of 27.0.1; the board runs 27.2.1, whose copy of the OpenGL renderer was not at hand.
**Nothing here has run on the board.** Board facts are cited with their boot.

## The rule

`dtvmetal_auto=N` (off by default) is a sum of bits; a list that is on the boot line wins over its bit.
The plug-in takes the return address of `-supportsFamily:`, finds its image with `dladdr` once per call site, and asks `tools/gpu/metal/answers.h`.
An image that is not in the table gets today's answer.

| Bit | Who asks | Yes to | Replaces |
| --- | --- | --- | --- |
| 1 | `AppleMetalOpenGLRenderer` | Apple1 to Apple5 | `dtvmetal_apple5=` |
| 2 | `libANGLE-shared.dylib`, `WebCore`, `libGLESv2.dylib`, `<product> Framework` | Mac2 | `dtvmetal_mac2=` |
| 4 | any program (not a family question) | Core Image's stitchable reflection | `dtvmetal_ci=` |
| 8 | code under `/System/Applications/`, then `Metal` in the same process | Apple1, Apple2 | `dtvmetal_apple2=` |
| 16 | nobody: see part 5 | | `dtvmetal_procs=` |

The return address is the caller's: a call through a selector stub ends in a jump, so the stub leaves no frame.
A caller that itself ends in a jump is seen as its own caller; the two calls of the renderer and those of Chess and WebCore are plain calls.

## 1. OpenGL

- The renderer asks twice, in `GLDDeviceRec::initWithDisplayMask`: Apple7 (+0x6a94), then Apple5 (+0x6ac0). A yes to Apple5 loads its table of capabilities; two noes log "Unknown GPU!!" and abort. It asks no other family itself.
- Chess aborted before it asked anything: `-[MBCBoardView initWithFrame:]` calls `-maxAntiAliasing`, which calls `CGLQueryRendererInfo` (Chess +0x16b44), and that loads the renderer whatever Chess draws with. The return addresses of the crash of `m27-hw-94` are those two calls (+0x16b48, +0x22e4). Apple2 by name does not help: the renderer wants Apple5.
- The yes is safe for the choice of Chess: it draws with Metal if *its own* question, Apple2 (+0x33fac), is yes, and never looks at OpenGL's answer. With bit 1 and no Apple2 it draws with OpenGL.
- One difference from the list: Metal's table of formats (`MTLPixelFormatGetInfoForDevice`) asks from Metal's image and stays truthful. Called with a stand-in device, the table differs for 81 formats between the two answers. The depth, stencil and integer bits the renderer reads are the same and BC1 to BC7 stay known; the alignment of linear textures differs (R8: 1 against 4).

## 2. Mac2

- The list is right for WebKit: its GPU process is one executable, `com.apple.WebKit.GPU`, in `WebKit.framework/XPCServices`, for every program that embeds WebKit.
- WebCore asks first (`GraphicsContextGLCocoa::platformInitializeContext` +0x54, a no ends the context), then ANGLE: both need the yes.
- Electron and CEF ship ANGLE as `libGLESv2.dylib`; Chrome links it into `Google Chrome Framework`, hence the suffix. These are the names found in the applications of a Mac; none was run on the board.
- A yes to everybody is not truthful and reaches others. These ask for Mac2 in 27.0.1: VFX, CoreRE, MPSRayIntersector, Espresso, WebGPU, PencilKit, ImageIO, VideoProcessing, GESS, CoreMaterial3D, NeutrinoCore, RealityKit's USD, Freeform, Music. Espresso, for one, turns MPSGraph on with it. QuartzCore, Core Image and MPSCore never ask, and SceneKit asks no family at all.
- Unlike the list, the rule leaves WebGPU (same process) with the truthful no.

## 3. Core Image

- The fix answers `-arguments` and `-returnType` of a function of our device, of type 5, from its AIR, where Metal answers nil and Core Image then writes through a null pointer. A function without that metadata gets Metal's own answer.
- No reason was found for "Preview only" but caution: it was switched on for `mtlsrc`, Preview and WebKit's GPU process only (`m27-hw-94`).
- Cost: `libLLVM.dylib` of `GPUCompiler` is loaded at the first such question of a process. Its size in memory on the board is not measured.

## 4. Apple2

- Of all the executables of `/System/Applications`, only Chess asks for Apple1 or Apple2 (Freeform and Music ask for Mac2). Wallpaper extensions ask too, but live in `/System/Library/ExtensionKit`: they keep the truthful no.
- The second need of Chess is indirect: MetalPerformanceShaders asks Metal's table whether BGRA8Unorm_sRGB can be written, and *Metal* asks Apple1. So Metal hears yes too, but only after the application's own code was told yes for Apple2.
- MPS alone cannot be the rule: the Apple1 table takes writing away from A8Unorm, which would harm others.
- QuartzCore inside Chess now hears the truthful no; with the list it heard yes.

## 5. Every process

- Without `dtvmetal_procs=`, every process already gets a device. As the list wins when present, bit 16 has nothing to do; the trial is to **take the list off the line**.
- `m27-mu-35`: `loginwindow` crashed twice that way (VFX, AvatarKit, LoginUIKit, after a command queue); `m27-mu-36`, with the list, not once. Nothing here fixes that.
- Refused a device in the board's logs of 2026-12-20 and 21, so they would make one. At login: `loginwindow`, Finder, ControlCenter, NotificationCenter, MenuBarAgent, TextInputMenuAgent, TextInputSwitcher, CursorUIViewService, WallpaperAerialsExtension, Siri AI, replayd, avconferenced, mediaanalysisd, VTDecoderXPCService, talagentd, GamePolicyAgent, Installer Progress. When used: Safari, the open and save panel service, System Settings, Photos, TextEdit, Calculator, Activity Monitor.
- Cost of each: not measured. What is known: 8,190 GPU handles for all, 615 in use by the desktop with the list, and 6,656 at most for one program. Two greedy programs can therefore empty the pool, which is what `dtvgpu_reserve` is for.
- A program outside the list has no device, so bits 1, 2, 4 and 8 do nothing for it: "OpenGL for every program" needs part 5 too.

## Uncertain

- 27.2.1 may ask from other offsets (harmless) or other images (truthful no: OpenGL would abort as without the rule).
- Linear textures in OpenGL, under the truthful table of formats.
- Whether ANGLE in a Chromium program needs more than Mac2.

## To look at on the board

Keep `dtvgl=1` and the usual line; take off the list each bit replaces; the program must be in `dtvmetal_procs=`.
The log says `dtvmetal_auto=: family N, yes to ...` once per process.

| Trial | Argument | Off the line | Look at |
| --- | --- | --- | --- |
| Grapher, `glwin` | `dtvmetal_auto=1` | `dtvmetal_apple5=` | 3D area drawn, no "Unknown GPU!!", textures not sheared |
| Chess, by Metal | `dtvmetal_auto=1` | `dtvmetal_apple5=` (keep `dtvmetal_apple2=Chess`) | opens, no abort, still draws with Metal; also reopened at login |
| Chess, by OpenGL | `dtvmetal_auto=1` | both lists | opens; slower is expected |
| Chess, all by rule | `dtvmetal_auto=9` | both lists | Metal, reflection of the pieces blurred, no MPS abort |
| Safari, WebGL page | `dtvmetal_auto=2` | `dtvmetal_mac2=` | context made, same rate as with the list |
| Preview, an image and its adjustments | `dtvmetal_auto=4` | `dtvmetal_ci=` | as with the list; then Photos and the window server unharmed |
| All of the above | `dtvmetal_auto=15` | the four lists | the reference desktop, no new crash |
| Every process, last, after `dtvgpu_reserve` | `dtvmetal_auto=31` | also `dtvmetal_procs=` | `loginwindow` does not crash; GPU handles in use; free memory |
