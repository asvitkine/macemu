/*
 *  gfxaccel_backend.h - Graphics acceleration GPU backend selection
 *
 *  (C) 2026 Sierra Burkhart (sierra760) / OpenGL+SDL port
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  Selects Metal (Apple) vs OpenGL+SDL (desktop / non-Apple).
 *
 *  CMake defines exactly one of:
 *    GFXACCEL_USE_METAL
 *    GFXACCEL_USE_OPENGL
 *
 *  If neither is defined, defaults are:
 *    Apple platforms -> Metal
 *    everything else -> OpenGL
 */

#ifndef GFXACCEL_BACKEND_H
#define GFXACCEL_BACKEND_H

#ifndef GFXACCEL_USE_OPENGL
#  define GFXACCEL_USE_OPENGL 1
#endif

/* Historical Metal format values used at some call sites (BGRA8Unorm = 80). */
#ifndef MTLPixelFormatBGRA8Unorm
#define MTLPixelFormatBGRA8Unorm 80u
#endif

#endif /* GFXACCEL_BACKEND_H */
