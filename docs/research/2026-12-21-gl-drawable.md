# OpenGL in a window: the drawable, the bind and the flush
<!-- SPDX-License-Identifier: MIT -->

Evidence below comes from a Mac M4 running macOS 27.0.1 (26A434), its own device `AGXG16GDevice`: disassembly in `lldb` from the host's shared cache, and Objective-C method tracing in small test programs with a window of their own.
Nothing here was observed on the board (macOS 27.2.1) yet, unless a sentence says so.
Offsets are of 27.0.1.

## The problem

With `dtvgl=1`, Apple's OpenGL draws off screen on the board ([the note on GLCoreIR](2026-12-21-glcoreir.md)), but Grapher's 3D area stays white, and the plug-in logs one gap: `-[DtvMetalDevice newGLDrawable]`, answered with 0.
On the Mac that method is `IOGPUMetalDevice`'s and returns an `IOGPUMetalGLDrawable`, a cover over a kernel user client.
A nil there makes `gldAttachDrawable` return `0x271e`, so the context has no window to draw into.

## Attaching a context to a surface

`CGLSetSurface(context, connection, window, surface)` reaches `gldAttachDrawable` in `AppleMetalOpenGLRenderer`, then `GLRDrawable::attachDrawable` (disassembly, and the order traced):

| Step | Call | A failure gives |
| --- | --- | --- |
| 1 | `-[device newGLDrawable]`, once per surface number and process; the renderer keeps it | `0x271e` |
| 2 | `setSwapRectX:y:w:h:` (zeros seen), `setSwapInterval:1 limit:0` | |
| 3 | the bind callback of libGFXShared's table: `bind(connection, window, &surface, 0x4c24, display)` | `0x2715` (10005) |
| 4 | `setDrawableSurface:mode:colorDepthMode:face:level:volatile:fixedSource:scaleOptions:scaledWidth:scaledHeight:` | `getSurfaceMode:width:height:forId:` on the device, one more try, then `0x2715` |
| 5 | `width`, `height`, `surfaceWidth`, `surfaceHeight` | |
| 6 | `lookupIOSurfaceAtIndex:` for each buffer, wrapped with `newTextureWithDescriptor:iosurface:plane:` | |

What the calls carry (traced):

- The mode is `0xc00` with a back buffer and `0x800` without; bit `0x400` is index 0, the back buffer, and bit `0x800` is index 1, the front one.
- The colour depth mode is 4, for which the surfaces are `BGRA`.
- With `kCGLCPSurfaceBackingSize` set to 100x75, `fixedSource` is 1, `scaleOptions` 3 and the scaled size 100x75; the drawable then answers 100x75 for both of its sizes.
- `windowMode` answers `0x24`.
- `lookupIOSurfaceAtIndex:` returns a reference that the renderer releases with `CFRelease`.
- The surfaces have the size of the window server's surface in pixels, and their first row is the top of the picture.
- After a resize the same steps come again, with the same surface number and new surfaces.
- `signalSharedEvent:value:operation:` and `clearDrawable` were never called.

## A flush

`CGLFlushDrawable` runs `gldPresentFramebufferData`, which swaps the renderer's front and back, flushes the context's command buffer and calls the flush callback: `flush(connection, window, surface, 0, 0, 1, index)`.
The index is the one `lookupIOSurfaceAtIndex:` was asked: 0 and 1 in turn with two buffers, always 1 with one (traced, with the pixels of both surfaces read at each flush).
Then, still inside the flush, OpenGL calls AppKit's `NSCGLSurfaceFlush`.

How the frame reaches the window server depends on who carries the surface:

- **A layer-backed `NSOpenGLView`**, the default: its layer is an `_NSOpenGLViewBackingLayer` whose contents are an `NSCGLSurface`.
  That object owns an off-screen window with one surface, and a `CAImageQueue`.
  `-[NSCGLSurface flushRect:]` asks `SLSGetSurfaceBinding`, makes an `NSIOAccelSurface` when the surface is an accelerated one, gets an ordinary IOSurface from its `frontBuffer` (a copy drawn by a private OpenGL context of the same process) and puts it in the queue with `CAImageQueueInsertImage`.
  WindowServer needs no GPU driver of the kernel for this: it gets an IOSurface.
- **A surface that a program puts in a window itself** (`CGLSetSurface`): `SLSFlushSurfaceWithOptionsAndIndex` takes the IOSurface from the kernel with `IOAccelSurfaceControl(connection, 0x14, index)`, or, when that fails, sends the device `newTextureWithSurface:buffer:`, and presents it in a `CAMetalLayer` of SkyLight's own (disassembly).

## What the kernel must have

Two user clients of the accelerator are in this path.

The first is the drawable's own: `IOGPUGLDrawableCreate` opens type 7.
Its selectors are 0 `clearDrawable`, 1 `setDrawableSurface` (structure in of `0x30` bytes, out of `0x28`), 2 the swap rectangle (4 scalars), 3 the swap interval (2), 4 the shared event (3), 5 the lookup (index in, mach port of the IOSurface out).
An object in user space replaces all of it.

The second is the bind's, and no object of the plug-in replaces it.
`SLSBindSurface(connection, window, surface, 2, 0x4c24, 0)` calls, in the client:

| Call | In the kernel | Input |
| --- | --- | --- |
| `IOAccelCreateSurface(service, surface, 0x4024, &connection)` | `IOServiceOpen` type `0x20`, then selector 7 | 2 scalars: surface number, mode `0x4024` |
| `IOAccelSetSurfaceFramebufferShape(connection, region, 2, 0)` | selector 9 | 2 scalars: options 2, framebuffer 0; structure of `0xc` bytes and 8 more per rectangle: a 32-bit count, then bounds of 8 bytes |

Neither returns data.
Selector 9 comes again when the surface changes its size.
`IOAccelSurfaceControl` may fail, because `newTextureWithSurface:buffer:` is the second way.
`DtvMetalAccelerator` names no user client class, so `IOServiceOpen` should be refused on the board (inferred from its source), the bind fails, and the attach with it.

## What the plug-in does

`tools/gpu/metal/gldrawable.m`, behind `dtvgl=1`:

- `DtvMetalGLDrawable` keeps the state and owns one IOSurface for each buffer.
  Its size comes from `SLSGetSurfaceBounds` and `SLSGetSurfaceResolution`.
  It serves BGRA8 only: another depth is refused, and the renderer's question that follows is answered with BGRA8.
- The device answers `newGLDrawable`, `getSurfaceMode:width:height:forId:` and `newTextureWithSurface:buffer:`.
- The first drawable puts two functions of the plug-in in front of libGFXShared's bind and flush callbacks, in that process alone.
  Their place is read from the exported `gfxInitializeLibrary`, which stores its fourth and fifth arguments (`str x3`, `str x4`); nothing is changed unless both hold functions of `OpenGL.framework`.
- When Apple's bind succeeds, everything goes on as Apple wrote it.
- When it fails and the surface is AppKit's, the bind is answered with success.
  A flush then copies the buffer into one of four IOSurfaces and puts it in the `NSCGLSurface`'s image queue, as `flushRect:` does.
  AppKit's own `flushRect:` follows and adds nothing, because its binding type stayed 0.
- When it fails and a program put the surface in a window itself, the attach is refused, as before.
  That case needs the kernel's client.
- A flush waits for the next sixtieth of a second when the swap interval is 1 (60 Hz is assumed).

## What was seen working on the Mac

One program was run once with the Mac's device made to answer `newGLDrawable` with `DtvMetalGLDrawable`, and with `IOAccelCreateSurface` made to fail in that process, as it should on the board.
Apple's renderer attached the context, two frames and a third after a resize were right in our IOSurfaces, and the same colours were read back from the program's own window.
Thirty flushes in a loop took 0.485 s, and the drawable was freed at the end.
That was with the Mac's GPU, not with the V3D, and before the last changes to the file (the case below was removed, the CPU copy waits for the GPU, and a flush has its own autorelease pool).

## The WindowServer crash, and the rule it left

The same program had a second mode, for a surface in a window itself.
When the accelerated bind failed, it bound the surface to a CoreAnimation context instead: `SLSBindSurface(connection, window, surface, 4, 0, contextId)`, with a `CAMetalLayer` as the context's layer.
The meaning of type 4 was inferred from the disassembly of the client side; no caller of Apple's was read.
At 20:59:32 WindowServer died, the login session ended with it, and every open application was closed.

The crash report says: `EXC_BAD_ACCESS`, `KERN_INVALID_ADDRESS at 0x230`, on WindowServer's main thread, in `WSCALayerBacking::UpdateBoundsExceedIOSurfaceLimits()+0`, called by `WSWindowOrSurfaceMustFlatten+152`, `generate_layers_for_window_surfaces`, `generate_layers_for_window` and `WS::Updater::UpdateDisplays`.
It is a null dereference: the compositor used the layer backing of a window's surface that had none (inferred from the address and the function's first instruction being the one that faulted).
What had just been done is known; which part of it is enough to trigger the crash (the type, a context without a committed layer, the earlier failed bind) was not looked for.

So:

- the plug-in never binds a surface itself, and `tests/test_gldrawable.py` checks that the call stays out;
- the tests of this code open no window and run in a sandbox that refuses WindowServer's services;
- what only a screen can show is tried on the board.

## What the board said (2026-12-21, `m27-hw-109` to `m27-hw-112`)

- The kernel has no surface client, the bind fails, and the frames go through AppKit's image queue, as planned: `glwin` shows its triangle, 424 frames in 20 s, no OpenGL error (`m27-hw-109`).
- Grapher draws. `Toroid.gcx` turns, `Primitives.gcx`, `Torus-Knot.gcx` and `Contours.gcx` are lit, coloured and cut by the depth buffer, and the 2D curves of `Bessel Functions.gcx` are right (`m27-hw-112`). It took four corrections, none of them in the drawable:
  - **The uniforms.** The renderer's `processReflection` looks among the pipeline's arguments for an active buffer named "vs_uniform_buffer" and binds the matrices at its index; with no arguments listed it binds none, and every draw lacked buffer 0. The library now lists them (`rwa_render_argument`) and the reflection object answers (`DtvGLArgument`). An argument is also asked questions nobody had written down (`-bufferDataType`), so it answers zero to those it does not know: raising ended Grapher.
  - **The storage mode.** The renderer keeps two pools of buffers, private and shared, and puts a buffer back in the one its `-storageMode` names. This driver's one kind of memory answered "shared" always, so the 4 KB index buffer of each `glBegin`/`glEnd` of quads went to the pool it is never taken from: 4,096 new buffers a frame, the kernel's 8,190 GPU handles gone within a second, and the window server dead at its next allocation. Told what it asked for, the renderer stays at about 2,100.
  - **The inline bytes.** `-setBytes:` made a buffer for four bytes; they now share blocks of 64 KB in a program that draws with OpenGL.
  - **A share.** A program is refused a buffer past 6,656, and one that draws with OpenGL waits for the GPU before a new buffer past 1,536, so that one program cannot take the window server's handles.
- The plug-in must be built for arm64e (`scripts/build-metal-macos.sh --arch arm64e`): macOS ignored the arm64 one without a word and Grapher drew in software.

## Not proved

- That the lattice of `Toroid.gcx` is what Apple's own driver shows: it was not opened on a Mac, as this code's tests open no window there. The same for the white of the cone in `Primitives.gcx`.
- A program with thousands of draws that is not OpenGL's: the kernel itself keeps no handle back for the window server.
- The case in which the kernel has the client: `NSIOAccelSurface`'s copy and SkyLight's `newTextureWithSurface:buffer:` over our device.
- A view without a back buffer, or with a backing size of its own, shown without the kernel.
- What `signalSharedEvent:value:operation:` must wait for: it sets the value at once.

## Board experiment (steps 1 to 3 done)

1. Start with `dtvgl=1` and `dtvmetal_apple5` naming `glwin`, and run `glwin` in the login session: a gradient triangle for 20 s, its errors, and its window read back.
2. Look for the plug-in's lines: `the accelerator has no surface client`, then `shown through AppKit's image queue`.
3. The same with Grapher and `Toroid.gcx`.
4. If a program is found that uses `CGLSetSurface` on its own window, give `DtvMetalAccelerator` the user client above.
