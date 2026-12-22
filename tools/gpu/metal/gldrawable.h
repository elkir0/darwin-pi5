/*
 * gldrawable.h — what an OpenGL context draws into when it is attached to a window.
 *
 * macOS's OpenGL over Metal (AppleMetalOpenGLRenderer, used when dtvgl=1 names this
 * accelerator) asks the Metal device for an object that stands for the window server's
 * surface: -[MTLDevice newGLDrawable]. Apple's is IOGPUMetalGLDrawable, a thin cover over a
 * kernel user client (IOServiceOpen type 7) that keeps the surface's buffers. Here there is
 * no such client: DtvMetalGLDrawable keeps the state and owns the buffers, as IOSurfaces.
 *
 * The renderer also binds the surface to the accelerator (SLSBindSurface), and that opens a
 * second user client (type 0x20, scalar selector 7, structure selector 9). When the
 * accelerator has it, nothing here gets in the way. When it does not, the bind fails and the
 * context would refuse the window: dtv_gl_install_hooks puts two functions in front of
 * libGFXShared's bind and flush callbacks, in this process alone, that take the surfaces of
 * layer-backed NSOpenGLViews over and show their frames without the kernel, through the image
 * queue of AppKit's off-screen surface. A surface that a program puts in a window itself
 * (CGLSetSurface) needs the kernel's client: without it the attach fails, as before.
 *
 * The study: docs/research/2026-12-21-gl-drawable.md.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_GLDRAWABLE_H
#define DTV_GLDRAWABLE_H

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

/* The surface mode's colour nibble for 32-bit BGRA, the only one served. */
#define DTV_GL_COLOR_BGRA8 4u
/* The mode's buffer bits: 0x400 is the back buffer (index 0), 0x800 the front one (index 1). */
#define DTV_GL_MODE_BACK 0x400u
#define DTV_GL_MODE_FRONT 0x800u
/* what every refused call answers: kIOReturnBadArgument, as IOGPUDeviceGetSurfaceInfo does */
#define DTV_GL_REFUSED ((int)0xe00002c2)

/* -[MTLDevice newGLDrawable]: a DtvMetalGLDrawable (+1). Its methods are named and typed as
 * IOGPUMetalGLDrawable's, for AppleMetalOpenGLRenderer calls them by name; they are declared in
 * gldrawable.m, because -width and -height return 32 bits there and 64 in every Metal header. */
id dtv_gl_new_drawable(id<MTLDevice> device);

/* Where the lines about a surface go (the plug-in's rw_print); none by default. */
void dtv_gl_set_log(void (*log)(const char *line));

/*
 * Puts the two functions in front of libGFXShared's bind and flush callbacks. Returns YES when
 * they are there (also when they already were); NO, with the reason in `why`, when the table
 * is not found where the exported gfxInitializeLibrary writes it -- nothing is changed then.
 */
BOOL dtv_gl_install_hooks(char *why, size_t why_size);

/* -[MTLDevice getSurfaceMode:width:height:forId:]: 0, or DTV_GL_REFUSED for an unknown surface. */
int dtv_gl_surface_mode(uint32_t surface, uint64_t *mode, uint32_t *width, uint32_t *height);

/* -[MTLDevice newTextureWithSurface:buffer:]: a texture over the surface's buffer, or nil. */
id<MTLTexture> dtv_gl_new_texture(id<MTLDevice> device, uint32_t surface, uint64_t buffer);

#endif /* DTV_GLDRAWABLE_H */
