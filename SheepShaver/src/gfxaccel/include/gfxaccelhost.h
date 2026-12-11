#ifndef GFXACCELHOST_H
#define GFXACCELHOST_H

#include <stdint.h>

struct GLContext;
struct GLTextureObject;

uint32_t GuestTickCount(void);

void GfxAccelHostBeginFrame(GLContext *ctx);
void GfxAccelHostBitmap(GLContext *ctx, int width, int height, const uint8_t *bgra_data, int data_len);
void GfxAccelHostClear(GLContext *ctx, uint32_t mask);
void GfxAccelHostDestroyTexture(GLTextureObject *texObj);
void GfxAccelHostDrawPixels(GLContext *ctx, int width, int height, const uint8_t *bgra_data, int data_len);
void GfxAccelHostEndFrame(GLContext *ctx);
void GfxAccelHostFlushImmediateMode(GLContext *ctx);
void GfxAccelHostInit(GLContext *ctx);
uint8_t * GfxAccelHostReadFramebufferRect(GLContext *ctx, int x, int y, int width, int height, int *out_len);
void GfxAccelHostRelease(GLContext *ctx);
void GfxAccelHostUploadSubTexture(GLContext *ctx, GLTextureObject *texObj, int level, int xoff, int yoff, int w, int h, const uint8_t *data, int bytesPerRow);
void GfxAccelHostUploadTexture(GLContext *ctx, GLTextureObject *texObj, int level, int width, int height, const uint8_t *data, int dataLen);

#endif
