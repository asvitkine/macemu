/*
 *  gl_offscreen_policy.h - OpenGL offscreen drawable analysis helpers.
 *
 *  (C) 2026 Sierra Burkhart (sierra760)
 */

#ifndef GL_OFFSCREEN_POLICY_H
#define GL_OFFSCREEN_POLICY_H

#include <stdint.h>

static inline uint32_t GLOffscreenDrawableBytesPerPixel(uint32_t width,
                                                        uint32_t rowbytes)
{
	if (width == 0) return 0;

	const uint64_t min_32bpp_rowbytes = (uint64_t)width * 4u;
	const uint64_t min_16bpp_rowbytes = (uint64_t)width * 2u;
	if ((uint64_t)rowbytes >= min_32bpp_rowbytes) return 4;
	if ((uint64_t)rowbytes >= min_16bpp_rowbytes) return 2;
	return 0;
}

static inline bool GLShouldAcceptOffscreenDrawable(uint32_t width,
                                                   uint32_t height,
                                                   uint32_t rowbytes,
                                                   uint32_t baseaddr)
{
	return width != 0 &&
	       height != 0 &&
	       GLOffscreenDrawableBytesPerPixel(width, rowbytes) != 0 &&
	       baseaddr != 0;
}

static inline bool GLShouldReadbackOffscreenDrawable(bool is_offscreen,
                                                     uint32_t width,
                                                     uint32_t height,
                                                     uint32_t rowbytes,
                                                     uint32_t baseaddr)
{
	return is_offscreen &&
	       GLShouldAcceptOffscreenDrawable(width, height, rowbytes, baseaddr);
}

static inline bool GLShouldClearColorAttachment(uint32_t clear_mask)
{
	return (clear_mask & 0x00004000u) != 0;
}

static inline bool GLShouldClearDepthAttachment(uint32_t clear_mask)
{
	return (clear_mask & 0x00000100u) != 0;
}

static inline bool GLShouldClearStencilAttachment(uint32_t clear_mask)
{
	return (clear_mask & 0x00000400u) != 0;
}

static inline bool GLShouldApplyAttachmentClear(uint32_t clear_mask)
{
	return GLShouldClearColorAttachment(clear_mask) ||
	       GLShouldClearDepthAttachment(clear_mask) ||
	       GLShouldClearStencilAttachment(clear_mask);
}

#endif /* GL_OFFSCREEN_POLICY_H */
