/*
 *  rave_renderer.h - GPU rendering interface for RAVE
 *
 *  (C) 2026 Sierra Burkhart (sierra760)
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  C++ callable interface for the RAVE GPU renderer. All backend objects
 *  live inside the opaque RaveRendererState struct.
 */

#ifndef RAVE_RENDERER_H
#define RAVE_RENDERER_H

#include <stdint.h>

struct RaveDrawPrivate;

extern void RaveCreateOverlay(int32_t left, int32_t top, int32_t width, int32_t height);

#ifdef __cplusplus
extern "C" {
#endif
void rave_release_overlay_for_detach(void);
#ifdef __cplusplus
}
#endif

// Per-context renderer resource management
extern void RaveInitRendererResources(struct RaveDrawPrivate *priv);
extern void RaveReleaseRendererResources(struct RaveDrawPrivate *priv, bool for_reboot = false);
extern void RaveResetRendererForReboot(void);

// Render method implementations (called from rave_dispatch.cpp)
extern int32_t NativeRenderStart(uint32_t drawContextAddr, uint32_t dirtyRectAddr, uint32_t initialContextAddr);
extern int32_t NativeRenderEnd(uint32_t drawContextAddr, uint32_t modifiedRectAddr);
extern int32_t NativeRenderAbort(uint32_t drawContextAddr);
extern int32_t NativeFlush(uint32_t drawContextAddr);
extern int32_t NativeSync(uint32_t drawContextAddr);

// Draw method implementations (called from rave_dispatch.cpp)
extern int32_t NativeDrawTri(uint32_t drawContextAddr, uint32_t v0, uint32_t v1,
							 uint32_t v2, uint32_t flags, bool textured);
extern int32_t NativeDrawVertexArray(uint32_t drawContextAddr, uint32_t nVertices,
									 uint32_t vertexMode, uint32_t verticesAddr,
									 uint32_t flagsAddr, bool textured);
extern int32_t NativeSubmitVertices(uint32_t drawContextAddr, uint32_t nVertices,
									uint32_t verticesAddr, bool textured);
extern int32_t NativeDrawPoint(uint32_t drawContextAddr, uint32_t v0Addr);
extern int32_t NativeDrawLine(uint32_t drawContextAddr, uint32_t v0Addr, uint32_t v1Addr);

// Multi-texture vertex submission (RAVE 1.6 extension)
extern int32_t NativeSubmitMultiTextureParams(uint32_t drawContextAddr,
	uint32_t nVertices, uint32_t multiTexParamsAddr);

// Bitmap draw method (2D sprite/HUD rendering)
extern int32_t NativeDrawBitmap(uint32_t drawContextAddr, uint32_t vertexAddr, uint32_t bitmapMacAddr);

// Indexed triangle mesh drawing (uses previously submitted vertices from staging buffer)
extern int32_t NativeDrawTriMesh(uint32_t drawContextAddr, uint32_t numTriangles,
								 uint32_t trianglesAddr, bool textured);

// Notice method implementations (called from rave_dispatch.cpp)
extern int32_t NativeSetNoticeMethod(uint32_t drawContextAddr, uint32_t method,
                                      uint32_t callback, uint32_t refCon);
extern int32_t NativeGetNoticeMethod(uint32_t drawContextAddr, uint32_t method,
                                      uint32_t callbackOutPtr, uint32_t refConOutPtr);

// RAVE 1.6 buffer access (draw/Z buffer readback + writeback)
// SDK: AccessDrawBuffer(ctx, TQAPixelBuffer*)   -- TQAPixelBuffer = {rowBytes, pixelType, width, height, baseAddr}
// SDK: AccessZBuffer(ctx, TQAZBuffer*)           -- TQAZBuffer = {width, height, rowBytes, zbuffer, zDepth, isBigEndian}
extern int32_t NativeAccessDrawBuffer(uint32_t drawContextAddr, uint32_t bufferStructAddr);
extern int32_t NativeAccessDrawBufferEnd(uint32_t drawContextAddr, uint32_t dirtyRectAddr);
extern int32_t NativeAccessZBuffer(uint32_t drawContextAddr, uint32_t bufferStructAddr);
extern int32_t NativeAccessZBufferEnd(uint32_t drawContextAddr, uint32_t dirtyRectAddr);

// RAVE 1.6 mid-frame buffer clear (sub-rect clear)
extern int32_t NativeClearDrawBuffer(uint32_t drawContextAddr, uint32_t rectAddr,
                                      uint32_t initialContextAddr);
extern int32_t NativeClearZBuffer(uint32_t drawContextAddr, uint32_t rectAddr, uint32_t initialContextAddr);

// RAVE 1.6 render-to-texture/bitmap (called from rave_dispatch.cpp)
extern int32_t NativeResourceNewFromDrawContext(uint32_t drawContextAddr, uint32_t flags,
												uint32_t outPtr, bool isTexture);

// GPU texture creation/upload functions (called from rave_engine.cpp via void* handle)
extern void *RaveCreateTexture(uint32_t width, uint32_t height, uint32_t mipLevels,
                               const uint8_t *pixelData, uint32_t bytesPerRow);
extern void RaveUploadMipLevel(void *gpuTexture, uint32_t level, uint32_t width, uint32_t height,
                               const uint8_t *pixelData, uint32_t bytesPerRow);
extern void RaveReleaseTexture(void *gpuTexture);

#endif /* RAVE_RENDERER_H */
