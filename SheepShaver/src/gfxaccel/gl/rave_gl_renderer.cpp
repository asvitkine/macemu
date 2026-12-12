/*
 *  rave_gl_renderer.cpp - RAVE 3D via OpenGL FBO overlay
 *
 *  Implements rave_renderer.h using desktop OpenGL.
 *  Draws into a double-buffered overlay texture and presents it at RenderEnd.
 *
 *	(C) 2026 RandoOnSteam (battlemageloveryt@gmail.com)
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#include "sysdeps.h"
#ifdef ENABLE_GFXACCEL
#include "cpu_emulation.h"
#include "video.h"
#include "rave_engine.h"
#include "rave_renderer.h"
#include "gfx_compositor.h"
#include "vbl_source.h"
#include "display_mode_controller.h"
#include "gl_ext.h"
#include "macos_util.h"
#include "gfx_log.h"

#include <cassert>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include <SDL_opengl.h>

#define RAVE_GL_ZERO             0x0000u
#define RAVE_GL_ONE              0x0001u
#define RAVE_CONTEXT_NO_Z_BUFFER (1u << 0)

static inline int RaveContextUsesDepthAttachment(uint32_t context_flags)
{
	return (context_flags & RAVE_CONTEXT_NO_Z_BUFFER) == 0;
}
static inline int RaveDrawDepthWriteEnabledForBlendFactors(
	uint32_t std_zmask, uint32_t ati_zwrite, int blend_mode, uint32_t gl_src, uint32_t gl_dst)
{
	if (std_zmask == 0 || ati_zwrite == 0) {
		return 0;
	}
	if (blend_mode == 2 && !(gl_src == RAVE_GL_ONE && gl_dst == RAVE_GL_ZERO)) {
		return 0;
	}
	return 1;
}
static inline float RaveSamplerMipBias(float rave_bias)
{
	return rave_bias - 0.5f;
}
struct RaveCompositorRect { int32_t left, top, width, height; };
static inline RaveCompositorRect RaveCompositorRectFromDrawRect(
	int32_t left, int32_t top, int32_t width, int32_t height, uint32_t mode_w, uint32_t mode_h)
{
	RaveCompositorRect out = { left, top, width, height };
	if (width > 0 && height > 0 && (uint32_t)width == mode_w && (uint32_t)height == mode_h) {
		out.left = 0;
		out.top = 0;
	}
	return out;
}

static inline float ReadMacFloat(uint32 addr)
{
	uint32 bits = ReadMacInt32(addr);
	float f;
	std::memcpy(&f, &bits, sizeof(float));
	return f;
}

struct HostV {
	float x, y, z, r, g, b, a, invW;
	// Perspective-correct texture: s = u_ow / invW after GL divide (TexCoord4).
	// v_ow is already V-flipped (invW - vOverW) matching multitex staging.
	float u_ow, v_ow;
	float kd_r, kd_g, kd_b;
	float ks_r, ks_g, ks_b;
	// Multi-texture unit 1: same overW layout + separate invW2
	float u2_ow, v2_ow, invW2;
};

struct MultiTexUV {
	float u2_ow, v2_ow, invW2;
};

struct ZSortTriangle {
	HostV    verts[3];
	float    sortKey;
	bool     textured;
	uint32_t textureMacAddr;
	int32_t  textureOp;
	int32_t  blendMode;
	uint32_t glBlendSrc;
	uint32_t glBlendDst;
	int32_t  filterMode;
};

#define RAVE_ZSORT_MAX_TRIANGLES 16384

struct RaveRendererState {
	GLuint fbo;
	GLuint color_tex;
	GLuint depth_rb;
	uint32_t w, h;
	bool pass_active;
	// AccessDrawBuffer / AccessZBuffer CPU maps (guest-visible)
	uint32_t draw_cpu_mac;
	uint32_t draw_cpu_size;
	uint32_t draw_cpu_cap;       // allocated capacity in guest bytes
	uint32_t draw_cpu_row_bytes;
	uint32_t draw_cpu_pixel_type; // kQAPixel_RGB32
	bool draw_accessed;
	uint32_t notice_device_mac;
	uint32_t notice_dirty_rect_mac;
	uint32_t z_cpu_mac;
	uint32_t z_cpu_size;
	bool z_accessed;
	// ATI GetDrawBuffer CPU-composite mode (Myth II). The guest reads the 3D
	// frame out of a vended back buffer, CPU-draws its 2D interface into it,
	// and expects that buffer to become the display. While cpu_composite_frames
	// is armed, NativeRenderEnd suppresses the GPU overlay submit so the
	// compositor presents only the framebuffer.
	uint32_t frame_generation;          // ++ at each RenderEnd
	uint32_t cpu_composite_copied_gen; // frame_generation at last overlay->back-buffer copy
	uint32_t cpu_composite_frames;      // RenderEnds left to suppress overlay submits for
	uint32_t ati_back_buffer_mac;       // guest 16bpp back buffer vended to the title
	uint8_t *ati_back_buffer_host;      // host view of ati_back_buffer_mac
	uint32_t ati_back_buffer_size;      // allocation size (screen rowBytes * height)
	bool ati_back_buffer_dirty;     // guest content awaiting present to framebuffer
	// Reused full-frame transfer storage. The notice callback runs every
	// frame, so allocating and freeing two ~1.2 MB vectors here was visible
	// in both Debug and Release profiles.
	std::vector<uint8_t> readback_bgra;
	std::vector<uint8_t> upload_bgra;
	bool draw_state_valid;
	bool draw_state_textured;
	bool draw_state_multitexture;
	uint32_t draw_state_multitexture_handle;
	uint32_t draw_state_multitexture_op;
	float draw_state_multitexture_factor;
	uint32_t draw_state_texture;
	int fog_mode;
	float fog_max_depth;
	std::vector<HostV> vertex_staging;
	std::vector<MultiTexUV> multitex_staging;
	std::vector<ZSortTriangle> zsort_buffer;

	RaveRendererState()
		: fbo(0), color_tex(0), depth_rb(0), w(0), h(0),
		  pass_active(false),
		  draw_cpu_mac(0), draw_cpu_size(0), draw_cpu_cap(0),
		  draw_cpu_row_bytes(0), draw_cpu_pixel_type(kQAPixel_RGB32),
		  draw_accessed(false),
		  notice_device_mac(0), notice_dirty_rect_mac(0),
		  z_cpu_mac(0), z_cpu_size(0), z_accessed(false),
		  frame_generation(0), cpu_composite_copied_gen(UINT32_MAX),
		  cpu_composite_frames(0),
		  ati_back_buffer_mac(0), ati_back_buffer_host(NULL),
		  ati_back_buffer_size(0), ati_back_buffer_dirty(false),
		  draw_state_valid(false), draw_state_textured(false),
		  draw_state_multitexture(false),
		  draw_state_multitexture_handle(0), draw_state_multitexture_op(0),
		  draw_state_multitexture_factor(0.f),
		  draw_state_texture(0),
		  fog_mode(0), fog_max_depth(1.f)
	{
	}
};

// Compatibility OpenGL state is context-global, not RaveDrawPrivate-local.
// A per-draw-context cache is valid only while that context remains the last
// owner to install fixed-function state.
static RaveRendererState *s_draw_state_owner = NULL;

// VideoVBL may re-enter the compositor from a guest notice callback.  The
// compositor and RAVE use the same compatibility OpenGL context, so presenting
// while a RAVE frame is open would replace its FBO and fixed-function state.
// Keep this guard set across the notice callbacks as well as the GL draws.
static RaveRendererState *s_active_render_pass = NULL;

extern "C" int RaveGLRenderPassActive(void)
{
	return s_active_render_pass != NULL ? 1 : 0;
}

static void invalidate_draw_state(RaveRendererState *ms)
{
	assert(ms != NULL);
	ms->draw_state_valid = false;
	s_draw_state_owner = NULL;
}

static void load_rave_screen_projection(uint32_t w, uint32_t h)
{
	// Preserve RAVE's ordinary window-coordinate scale. Inclusive far-edge
	// vertices are expanded individually in emit_v(); scaling every primitive
	// by w/(w-1) shifts interior geometry and exposes filtered sprite borders.
	glOrtho(0.0, (GLdouble)w, (GLdouble)h, 0.0, 0.0, -1.0);
}

static void flush_draw_batch(void);
static void discard_draw_batch(void);

// Resource uploads bind texture objects outside the draw-state path. Mark that
// disturbance here so an otherwise valid cache hit can perform no GL calls.
static void invalidate_external_gl_state(void)
{
	flush_draw_batch();
	if (s_draw_state_owner) {
		s_draw_state_owner->draw_state_valid = false;
	}
	s_draw_state_owner = NULL;
}

// Overlay fleet
static GLuint s_overlay_pair[2] = {0, 0};
static GLuint s_overlay_tex = 0;
static uint32_t s_ow = 0, s_oh = 0, s_write = 0;
static int32_t s_dst_l = 0, s_dst_t = 0, s_dst_w = 0, s_dst_h = 0;
static GLuint s_last_submitted_tex = 0;

static void set_compositor_destination_rect(int32_t left, int32_t top,
											 int32_t width, int32_t height)
{
	const DMCModeSnapshot *snap = dmc_current_snapshot();
	const RaveCompositorRect dst = RaveCompositorRectFromDrawRect(
		left, top, width, height,
		snap ? snap->width : 0, snap ? snap->height : 0);
	s_dst_l = dst.left;
	s_dst_t = dst.top;
	s_dst_w = dst.width;
	s_dst_h = dst.height;
}

static GLuint create_bgra_texture_2d(uint32_t w, uint32_t h, GLenum wrap,
									 const void *pixels)
{
	if (w == 0 || h == 0 || !GfxSharedDevice()) {
		return 0;
	}
	invalidate_external_gl_state();
	GLuint tex = 0;
	glGenTextures(1, &tex);
	if (!tex) {
		return 0;
	}
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)w, (GLsizei)h, 0,
				 GL_BGRA, GL_UNSIGNED_BYTE, pixels);
	return tex;
}

static void release_overlay(void)
{
	if (GfxSharedDevice()) {
		for (int i = 0; i < 2; i++) {
			if (s_overlay_pair[i]) {
				glDeleteTextures(1, &s_overlay_pair[i]);
				s_overlay_pair[i] = 0;
			}
		}
	} else {
		s_overlay_pair[0] = s_overlay_pair[1] = 0;
	}
	for (uint32_t h = 1; h <= RAVE_MAX_CONTEXTS; h++) {
		RaveDrawPrivate *ctx = RaveGetContext(h);
		if (ctx && ctx->renderer) {
			ctx->renderer->color_tex = 0;
		}
	}
	s_overlay_tex = 0;
	s_last_submitted_tex = 0;
	s_ow = s_oh = 0;
}

static GLuint acquire_overlay(uint32_t w, uint32_t h)
{
	if ((s_overlay_pair[0] || s_overlay_pair[1]) && (s_ow != w || s_oh != h)) {
		release_overlay();
	}
	if (!s_overlay_pair[0] || !s_overlay_pair[1]) {
		GLuint a = create_bgra_texture_2d(w, h, GL_CLAMP_TO_EDGE, NULL);
		GLuint b = create_bgra_texture_2d(w, h, GL_CLAMP_TO_EDGE, NULL);
		if (!a || !b) {
			if (a) {
				glDeleteTextures(1, &a);
			}
			if (b) {
				glDeleteTextures(1, &b);
			}
			return 0;
		}
		s_overlay_pair[0] = a;
		s_overlay_pair[1] = b;
		s_ow = w; s_oh = h;
	}
	s_overlay_tex = s_overlay_pair[s_write];
	return s_overlay_tex;
}

void RaveCreateOverlay(int32_t left, int32_t top, int32_t width, int32_t height)
{
	set_compositor_destination_rect(left, top, width, height);
	if (width > 0 && height > 0) {
		acquire_overlay((uint32_t)width, (uint32_t)height);
	}
	if (s_overlay_tex) {
		(void)dmc_set_active_owner(kDMCOwnerRAVE);
	}
}

extern "C" void rave_release_overlay_for_detach(void)
{
	flush_draw_batch();
	release_overlay();
}

void RaveInitRendererResources(RaveDrawPrivate *priv)
{
	if (!priv) {
		return;
	}
	if (priv->renderer) {
		RaveReleaseRendererResources(priv);
	}
	RaveRendererState *ms = new RaveRendererState();
	priv->renderer = ms;
	if (priv->width > 0 && priv->height > 0) {
		RaveCreateOverlay(priv->left, priv->top, priv->width, priv->height);
	}
	RAVE_LOG("RaveInitRendererResources ok %dx%d", priv->width, priv->height);
}

void RaveReleaseRendererResources(RaveDrawPrivate *priv, bool for_reboot)
{
	if (!priv || !priv->renderer) {
		return;
	}
	if (for_reboot) {
		discard_draw_batch();
	} else {
		flush_draw_batch();
	}
	RaveRendererState *ms = priv->renderer;
	if (s_active_render_pass == ms) {
		s_active_render_pass = NULL;
	}
	if (s_draw_state_owner == ms) {
		s_draw_state_owner = NULL;
	}
	if (GfxSharedDevice()) {
		GfxGLExt &ext = gfx_gl_ext();
		if (ext.fbo) {
			if (ms->fbo) {
				ext.DeleteFramebuffers(1, &ms->fbo);
			}
			if (ms->depth_rb) {
				ext.DeleteRenderbuffers(1, &ms->depth_rb);
			}
		}
	}
	if (!for_reboot && RAMBaseHost) {
		if (ms->draw_cpu_mac) {
			Mac_sysfree(ms->draw_cpu_mac);
		}
		if (ms->z_cpu_mac) {
			Mac_sysfree(ms->z_cpu_mac);
		}
		if (ms->ati_back_buffer_mac) {
			Mac_sysfree(ms->ati_back_buffer_mac);
		}
		if (ms->notice_device_mac) {
			Mac_sysfree(ms->notice_device_mac);
		}
		if (ms->notice_dirty_rect_mac) {
			Mac_sysfree(ms->notice_dirty_rect_mac);
		}
	}
	delete ms;
	priv->renderer = NULL;
}

void RaveResetRendererForReboot(void)
{
	discard_draw_batch();
	s_active_render_pass = NULL;
	s_draw_state_owner = NULL;
	rave_release_overlay_for_detach();
	s_write = 0;
	s_dst_l = s_dst_t = s_dst_w = s_dst_h = 0;
}

static void setup_rave_fbo_state(RaveRendererState *ms, uint32_t w, uint32_t h)
{
	glViewport(0, 0, (GLsizei)w, (GLsizei)h);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	// RAVE screen space: origin top-left, Y down.
	// RAVE submits window-space depth in [0,1]. OpenGL clips against [-1,1],
	// so near=0/far=-1 produces clipZ=2*z-1 and preserves RAVE depth.
	load_rave_screen_projection(w, h);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	invalidate_draw_state(ms);
}

static bool bind_overlay_fbo(RaveRendererState *ms, uint32_t w, uint32_t h)
{
	assert(ms != NULL);
	if (!GfxSharedDevice()) {
		return false;
	}
	GfxGLExt &ext = gfx_gl_ext();
	if (!ext.fbo) {
		RAVE_LOG("No FBO support on this GL context");
		return false;
	}
	GLuint tex = acquire_overlay(w, h);
	if (!tex) {
		return false;
	}
	const bool depth_storage_changed = ms->depth_rb == 0 ||
									   ms->w != w || ms->h != h;
	ms->color_tex = tex;
	ms->w = w; ms->h = h;

	if (!ms->fbo) {
		ext.GenFramebuffers(1, &ms->fbo);
		ext.GenRenderbuffers(1, &ms->depth_rb);
	}
	ext.BindFramebuffer(GL_FRAMEBUFFER, ms->fbo);
	ext.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	if (depth_storage_changed) {
		ext.BindRenderbuffer(GL_RENDERBUFFER, ms->depth_rb);
		ext.RenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24,
								(GLsizei)w, (GLsizei)h);
		ext.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
									GL_RENDERBUFFER, ms->depth_rb);
		GLenum st = ext.CheckFramebufferStatus(GL_FRAMEBUFFER);
		if (st != GL_FRAMEBUFFER_COMPLETE) {
			RAVE_LOG("FBO incomplete 0x%x", (unsigned)st);
			ext.BindFramebuffer(GL_FRAMEBUFFER, 0);
			if (ms->fbo) { ext.DeleteFramebuffers(1, &ms->fbo); ms->fbo = 0; }
			if (ms->depth_rb) { ext.DeleteRenderbuffers(1, &ms->depth_rb); ms->depth_rb = 0; }
			return false;
		}
	}
	setup_rave_fbo_state(ms, w, h);
	return true;
}

static void unbind_fbo(void)
{
	if (!GfxSharedDevice()) {
		return;
	}
	GfxGLExt &ext = gfx_gl_ext();
	if (ext.fbo) {
		ext.BindFramebuffer(GL_FRAMEBUFFER, 0);
	}
}

static bool restore_overlay_fbo(RaveRendererState *ms)
{
	assert(ms != NULL);
	if (!ms->fbo || !ms->color_tex || !GfxSharedDevice()) {
		return false;
	}
	GfxGLExt &ext = gfx_gl_ext();
	if (!ext.fbo) {
		return false;
	}
	ext.BindFramebuffer(GL_FRAMEBUFFER, ms->fbo);
	ext.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
							 GL_TEXTURE_2D, ms->color_tex, 0);
	if (ext.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		return false;
	}
	setup_rave_fbo_state(ms, ms->w, ms->h);
	return true;
}

static uint32_t notice_pixel_type(const RaveDrawPrivate *priv)
{
	// The image-buffer format was resolved when the context was created.
	// It must NOT be re-derived from priv->deviceAddr here: clients may pass
	// a stack-allocated TQADevice to QADrawContextNew (MechWarrior 2 does),
	// so by notice time that memory holds garbage - re-walking it produced
	// an RGB32 answer for a game that software-renders 555 into the buffer.
	if (priv &&
		(priv->noticePixelType == kQAPixel_RGB16 ||
		 priv->noticePixelType == kQAPixel_RGB32)) {
		return priv->noticePixelType;
	}
	const DMCModeSnapshot *snap = dmc_current_snapshot();
	return snap && snap->depth == 16 ? kQAPixel_RGB16
									 : kQAPixel_RGB32;
}

static uint32_t notice_bytes_per_pixel(uint32_t pixel_type)
{
	assert(pixel_type == kQAPixel_RGB16 ||
		   pixel_type == kQAPixel_RGB32);
	return pixel_type == kQAPixel_RGB16 ? 2u : 4u;
}

static bool ensure_draw_buffer_cpu(RaveRendererState *ms, uint32_t pixel_type)
{
	if (!ms || !ms->w || !ms->h) {
		return false;
	}
	const uint32_t bytes_per_pixel = notice_bytes_per_pixel(pixel_type);
	const uint64_t row_bytes64 = (uint64_t)ms->w * bytes_per_pixel;
	const uint64_t size64 = row_bytes64 * ms->h;
	if (size64 > UINT32_MAX) {
		return false;
	}
	const uint32_t size = (uint32_t)size64;
	if (!ms->draw_cpu_mac || size > ms->draw_cpu_cap) {
		// Reallocate when demand outgrows capacity (resolution switch / resize).
		const uint64_t capacity64 = (uint64_t)ms->w * ms->h * 4u;
		uint8_t *draw_host = ms->draw_cpu_mac ? Mac2HostAddr(ms->draw_cpu_mac) : NULL;
		if (capacity64 > UINT32_MAX ||
			!RaveReallocGuestBuffer(&ms->draw_cpu_mac, &draw_host,
									&ms->draw_cpu_cap, (uint32_t)capacity64)) {
			return false;
		}
	}
	ms->draw_cpu_size = size;
	ms->draw_cpu_row_bytes = (uint32_t)row_bytes64;
	ms->draw_cpu_pixel_type = pixel_type;
	return true;
}

static inline uint16_t rgb_to_rgb555(uint8_t r, uint8_t g, uint8_t b)
{
	return (uint16_t)(((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
}

static void convert_bgra_row_to_be_rgb555(const uint8_t *src, uint8_t *dst, uint32_t count)
{
	for (uint32_t x = 0; x < count; x++) {
		const uint16_t v = rgb_to_rgb555(src[2], src[1], src[0]);
		dst[0] = (uint8_t)(v >> 8);
		dst[1] = (uint8_t)v;
		src += 4;
		dst += 2;
	}
}

static bool read_clamped_mac_rect(uint32_t rect_addr, uint32_t max_w, uint32_t max_h,
								  int32_t &left, int32_t &right, int32_t &top, int32_t &bottom)
{
	left = 0;
	right = (int32_t)max_w;
	top = 0;
	bottom = (int32_t)max_h;
	if (rect_addr) {
		left = (int32_t)ReadMacInt32(rect_addr + 0u);
		right = (int32_t)ReadMacInt32(rect_addr + 4u);
		top = (int32_t)ReadMacInt32(rect_addr + 8u);
		bottom = (int32_t)ReadMacInt32(rect_addr + 12u);
	}
	left = std::max<int32_t>(0, std::min<int32_t>(left, (int32_t)max_w));
	right = std::max<int32_t>(0, std::min<int32_t>(right, (int32_t)max_w));
	top = std::max<int32_t>(0, std::min<int32_t>(top, (int32_t)max_h));
	bottom = std::max<int32_t>(0, std::min<int32_t>(bottom, (int32_t)max_h));
	return right > left && bottom > top;
}

static void write_memory_device_struct(uint32_t addr, uint32_t row_bytes,
									   uint32_t pixel_type, uint32_t w,
									   uint32_t h, uint32_t base_mac)
{
	WriteMacInt32(addr + kRaveDeviceOff_Type,            kRaveDeviceTypeMemory);
	WriteMacInt32(addr + kRaveDeviceOff_MemoryRowBytes,  row_bytes);
	WriteMacInt32(addr + kRaveDeviceOff_MemoryPixelType, pixel_type);
	WriteMacInt32(addr + kRaveDeviceOff_MemoryWidth,     w);
	WriteMacInt32(addr + kRaveDeviceOff_MemoryHeight,    h);
	WriteMacInt32(addr + kRaveDeviceOff_MemoryBaseAddr,  base_mac);
}

static bool readback_fbo_bgra(RaveRendererState *ms)
{
	GfxGLExt &ext = gfx_gl_ext();
	if (!ext.fbo || !ms->fbo || !GfxSharedDevice()) {
		return false;
	}
	const uint32_t w = ms->w, h = ms->h;
	ms->readback_bgra.resize((size_t)w * h * 4u);
	ext.BindFramebuffer(GL_FRAMEBUFFER, ms->fbo);
	GLint old_pack = 4;
	glGetIntegerv(GL_PACK_ALIGNMENT, &old_pack);
	gfx_gl_drain_errors();
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, (GLsizei)w, (GLsizei)h,
				 GL_BGRA, GL_UNSIGNED_BYTE, ms->readback_bgra.data());
	glPixelStorei(GL_PACK_ALIGNMENT, old_pack);
	return glGetError() == GL_NO_ERROR;
}

struct NoticeRGB555Tables {
	enum { kBGRAEntries = 32768 };
	uint32_t bgra[kBGRAEntries];

	NoticeRGB555Tables()
	{
		for (uint32_t value = 0; value < (uint32_t)kBGRAEntries; value++) {
			const uint8_t r5 = (uint8_t)((value >> 10) & 0x1fu);
			const uint8_t g5 = (uint8_t)((value >> 5) & 0x1fu);
			const uint8_t b5 = (uint8_t)(value & 0x1fu);
			const uint8_t r = (uint8_t)((r5 << 3) | (r5 >> 2));
			const uint8_t g = (uint8_t)((g5 << 3) | (g5 >> 2));
			const uint8_t b = (uint8_t)((b5 << 3) | (b5 >> 2));
			// GL_BGRA/GL_UNSIGNED_BYTE consumes bytes in memory order B, G, R, A.
#ifdef WORDS_BIGENDIAN
			bgra[value] = ((uint32_t)b << 24) | ((uint32_t)g << 16) |
						  ((uint32_t)r << 8) | 0xffu;
#else
			bgra[value] = (uint32_t)b | ((uint32_t)g << 8) |
						  ((uint32_t)r << 16) | 0xff000000u;
#endif
		}
	}
};

static const NoticeRGB555Tables &notice_rgb555_tables()
{
	static const NoticeRGB555Tables tables;
	return tables;
}

// GL render targets are bottom-up. RAVE's CPU image-buffer contract is a
// top-down big-endian RGB16 or RGB32 byte stream matching the display.
static bool copy_overlay_to_guest(const RaveDrawPrivate *priv,
								  RaveRendererState *ms)
{
	const uint32_t pixel_type = notice_pixel_type(priv);
	if (!ensure_draw_buffer_cpu(ms, pixel_type) || !readback_fbo_bgra(ms)) {
		return false;
	}
	const uint32_t w = ms->w, h = ms->h;
	uint8_t *guest = Mac2HostAddr(ms->draw_cpu_mac);
	if (!guest) {
		return false;
	}
	for (uint32_t guest_y = 0; guest_y < h; guest_y++) {
		const uint8_t *src = ms->readback_bgra.data() +
							 (size_t)(h - 1u - guest_y) * w * 4u;
		uint8_t *dst = guest + (size_t)guest_y * ms->draw_cpu_row_bytes;
		if (pixel_type == kQAPixel_RGB16) {
			convert_bgra_row_to_be_rgb555(src, dst, w);
		} else {
			for (uint32_t x = 0; x < w; x++) {
				const uint8_t b = src[x * 4u + 0u];
				const uint8_t g = src[x * 4u + 1u];
				const uint8_t r = src[x * 4u + 2u];
				const uint8_t a = src[x * 4u + 3u];
				dst[x * 4u + 0u] = a;
				dst[x * 4u + 1u] = r;
				dst[x * 4u + 2u] = g;
				dst[x * 4u + 3u] = b;
			}
		}
	}
	return true;
}

static bool upload_guest_to_overlay(RaveRendererState *ms, uint32_t rect_addr)
{
	if (!ms || !ms->color_tex || !ms->draw_cpu_mac || !GfxSharedDevice()) {
		return false;
	}
	int32_t left = 0, right = 0, top = 0, bottom = 0;
	if (!read_clamped_mac_rect(rect_addr, ms->w, ms->h, left, right, top, bottom)) {
		return restore_overlay_fbo(ms);
	}

	const uint32_t upload_w = (uint32_t)(right - left);
	const uint32_t upload_h = (uint32_t)(bottom - top);
	const uint32_t pixel_type = ms->draw_cpu_pixel_type;
	const uint32_t bytes_per_pixel = notice_bytes_per_pixel(pixel_type);
	if ((uint64_t)right * bytes_per_pixel > ms->draw_cpu_row_bytes ||
		(uint64_t)bottom * ms->draw_cpu_row_bytes > ms->draw_cpu_size) {
		return false;
	}
	ms->upload_bgra.resize((size_t)upload_w * upload_h * 4u);
	const uint8_t *guest = Mac2HostAddr(ms->draw_cpu_mac);
	if (!guest) {
		return false;
	}
	const NoticeRGB555Tables &tables = notice_rgb555_tables();
	for (uint32_t gl_row = 0; gl_row < upload_h; gl_row++) {
		const uint32_t guest_y = (uint32_t)bottom - 1u - gl_row;
		const uint8_t *src = guest + (size_t)guest_y * ms->draw_cpu_row_bytes +
							 (size_t)(uint32_t)left * bytes_per_pixel;
		uint8_t *dst = ms->upload_bgra.data() +
					   (size_t)gl_row * upload_w * 4u;
		if (pixel_type == kQAPixel_RGB16) {
			uint32_t *dst32 = reinterpret_cast<uint32_t *>(dst);
			for (uint32_t x = 0; x < upload_w; x++) {
				const uint16_t rgb555 = (uint16_t)(((uint16_t)src[x * 2u] << 8) |
												   src[x * 2u + 1u]);
				dst32[x] = tables.bgra[rgb555 & 0x7fffu];
			}
		} else {
			for (uint32_t x = 0; x < upload_w; x++) {
				dst[x * 4u + 0u] = src[x * 4u + 3u];
				dst[x * 4u + 1u] = src[x * 4u + 2u];
				dst[x * 4u + 2u] = src[x * 4u + 1u];
				dst[x * 4u + 3u] = src[x * 4u + 0u];
			}
		}
	}

	unbind_fbo();
	glBindTexture(GL_TEXTURE_2D, ms->color_tex);
	GLint old_unpack = 4;
	glGetIntegerv(GL_UNPACK_ALIGNMENT, &old_unpack);
	gfx_gl_drain_errors();
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexSubImage2D(GL_TEXTURE_2D, 0, left, (GLint)ms->h - bottom,
					(GLsizei)upload_w, (GLsizei)upload_h,
					GL_BGRA, GL_UNSIGNED_BYTE, ms->upload_bgra.data());
	glPixelStorei(GL_UNPACK_ALIGNMENT, old_unpack);
	const bool uploaded = glGetError() == GL_NO_ERROR;
	return restore_overlay_fbo(ms) && uploaded;
}

static void fire_notice_method(RaveDrawPrivate *priv, uint32_t selector)
{
	if (!priv || !priv->renderer || selector >= RAVE_NUM_NOTICE_METHODS) {
		return;
	}
	const uint32_t callback = priv->noticeMethods[selector].callback;
	if (!callback) {
		return;
	}
	RaveRendererState *ms = priv->renderer;
	const uint32_t refcon = priv->noticeMethods[selector].refCon;
	if (selector == 3u || selector == 4u) {
		if (!copy_overlay_to_guest(priv, ms)) {
			return;
		}
		if (!ms->notice_device_mac) {
			ms->notice_device_mac = Mac_sysalloc(24);
		}
		if (!ms->notice_dirty_rect_mac) {
			ms->notice_dirty_rect_mac = Mac_sysalloc(16);
		}
		// The guest notice callback writes directly into draw_cpu_mac (handed
		// to it via the device block). A null/invalid pointer is what produces
		// the vm_write_memory_4 access violation, so refuse to deliver rather
		// than hand the guest a bad address.
		if (!ms->notice_device_mac || !ms->notice_dirty_rect_mac ||
			!ms->draw_cpu_mac || !Mac2HostAddr(ms->draw_cpu_mac)) {
			return;
		}
		write_memory_device_struct(ms->notice_device_mac, ms->draw_cpu_row_bytes,
								   ms->draw_cpu_pixel_type, ms->w, ms->h,
								   ms->draw_cpu_mac);
		WriteMacInt32(ms->notice_dirty_rect_mac + 0u, 0);
		WriteMacInt32(ms->notice_dirty_rect_mac + 4u, ms->w);
		WriteMacInt32(ms->notice_dirty_rect_mac + 8u, 0);
		WriteMacInt32(ms->notice_dirty_rect_mac + 12u, ms->h);

		const uint32_t draw_ctx_addr = priv->drawContextAddr;
		ms->pass_active = false;
		unbind_fbo();
		call_macos4(callback, draw_ctx_addr, ms->notice_device_mac,
					ms->notice_dirty_rect_mac, refcon);
		RaveDrawPrivate *live = RaveGetContextFromDrawAddr(draw_ctx_addr);
		if (!live || live->renderer != ms) {
			return;
		}
		const bool uploaded = upload_guest_to_overlay(
			ms, ms->notice_dirty_rect_mac);
		const bool restored = uploaded || restore_overlay_fbo(ms);
		ms->pass_active = restored;
		if (!restored) {
			if (s_active_render_pass == ms) {
				s_active_render_pass = NULL;
			}
			GfxCompositorFlushDeferredPresent();
		}
	} else {
		call_macos2(callback, priv->drawContextAddr, refcon);
	}
}

// ---- GL state from RAVE tags ----

// RAVE carries the GL blend-factor enums verbatim; unknown values fall back
// to the straight-alpha factor the fixed-function path assumes.
static GLenum rave_gl_blend_factor(uint32_t f)
{
	switch (f) {
	case 0: return GL_ZERO;
	case 1: return GL_ONE;
	case 0x0300: return GL_SRC_COLOR;
	case 0x0301: return GL_ONE_MINUS_SRC_COLOR;
	case 0x0302: return GL_SRC_ALPHA;
	case 0x0303: return GL_ONE_MINUS_SRC_ALPHA;
	case 0x0304: return GL_DST_ALPHA;
	case 0x0305: return GL_ONE_MINUS_DST_ALPHA;
	case 0x0306: return GL_DST_COLOR;
	case 0x0307: return GL_ONE_MINUS_DST_COLOR;
	default: return GL_SRC_ALPHA;
	}
}

static void apply_blend(RaveDrawPrivate *priv)
{
	assert(priv != NULL);
	int blend = (int)priv->state[kQATag_Blend].i; // kQATag_Blend
	GfxGLExt &ext = gfx_gl_ext();
	if (blend == 2) {
		// OpenGL blend factors - map common GL enums if present
		uint32_t src = priv->state[kQATagGL_BlendSrc].i;
		uint32_t dst = priv->state[kQATagGL_BlendDst].i;
		glEnable(GL_BLEND);
		if (ext.BlendFuncSeparate) {
			ext.BlendFuncSeparate(rave_gl_blend_factor(src),
								  rave_gl_blend_factor(dst),
								  GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		} else {
			glBlendFunc(rave_gl_blend_factor(src),
						rave_gl_blend_factor(dst));
		}
	} else {
		// Mode 0 uses premultiplied alpha blending (src=ONE, dst=1-SRC_ALPHA).
		// ONE. Fixed-function GL emits straight color, so SRC_ALPHA produces
		// the same RGB. Separate alpha factors preserve the overlay's alpha for
		// the compositor instead of accidentally squaring it.
		glEnable(GL_BLEND);
		if (ext.BlendFuncSeparate) {
			ext.BlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
								  GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		} else {
			glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		}
	}
}

static void apply_depth(RaveDrawPrivate *priv)
{
	assert(priv != NULL);
	if (!RaveContextUsesDepthAttachment(priv->flags)) {
		glDisable(GL_DEPTH_TEST);
		glDepthMask(GL_FALSE);
		return;
	}
	int zfunc = (int)priv->state[kQATag_ZFunction].i; // kQATag_ZFunction
	bool zwrite = zfunc != 0 && RaveDrawDepthWriteEnabledForBlendFactors(
		priv->state[kQATag_ZBufferMask].i,
		priv->ati_state[kRaveATIDepthWriteEnableIndex].i,
		(int)priv->state[kQATag_Blend].i, priv->state[kQATagGL_BlendSrc].i, priv->state[kQATagGL_BlendDst].i);
	glEnable(GL_DEPTH_TEST);
	static const GLenum zmap[] = {
		GL_ALWAYS, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER,
		GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS, GL_NEVER
	};
	if (zfunc >= 0 && zfunc < 9) {
		glDepthFunc(zmap[zfunc]);
	} else {
		glDepthFunc(GL_LEQUAL);
	}
	glDepthMask(zwrite ? GL_TRUE : GL_FALSE);
}

static void apply_alpha_test(RaveDrawPrivate *priv)
{
	assert(priv != NULL);
	int func = (int)priv->state[kQATag_AlphaTestFunc].i;
	float ref = priv->state[kQATag_AlphaTestRef].f;
	if (func == 0 || func == 7) {
		glDisable(GL_ALPHA_TEST);
		return;
	}
	glEnable(GL_ALPHA_TEST);
	static const GLenum amap[] = {
		GL_ALWAYS, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER,
		GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS
	};
	if (func >= 0 && func < 8) {
		glAlphaFunc(amap[func], ref);
	}
}

static void configure_bound_texture(RaveDrawPrivate *priv,
									const RaveResourceEntry *entry)
{
	assert(priv != NULL);
	assert(entry != NULL);
	const int standardFilter = (int)priv->state[kQATag_TextureFilter].i;
	const bool glSamplerOverride = priv->state[kQATagGL_TextureWrapU].i != 0 ||
								   priv->state[kQATagGL_TextureWrapV].i != 0 ||
								   priv->state[kQATagGL_TextureMagFilter].i != 0 ||
								   priv->state[kQATagGL_TextureMinFilter].i != 0;
	GLenum mag = glSamplerOverride
		? (priv->state[kQATagGL_TextureMagFilter].i == 1 ? GL_LINEAR : GL_NEAREST)
		: (standardFilter >= 1 ? GL_LINEAR : GL_NEAREST);
	GLenum minf;
	if (glSamplerOverride) {
		minf = priv->state[kQATagGL_TextureMinFilter].i == 1 ? GL_LINEAR : GL_NEAREST;
	} else if (standardFilter >= 2) {
		// A mip minification mode on a one-level texture makes the texture
		// incomplete. Desktop OpenGL then returns (0,0,0,1), which presents
		// exactly like the all-black world reported by Descent II.
		minf = entry->mip_levels > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR;
	} else if (standardFilter == 1) {
		// kQATextureFilter_Mid is bilinear within the nearest mip level.
		// Omitting mip
		// selection here made MechWarrior 2 minify its 128x128 terrain from
		// level zero in every frame, producing pronounced shimmer.
		minf = entry->mip_levels > 1 ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR;
	} else {
		minf = GL_NEAREST;
	}
	const bool shrink = (priv->state[kQATag_TextureOp].i & 8) != 0;
	const uint32_t wrapU = priv->state[kQATagGL_TextureWrapU].i;
	const uint32_t wrapV = priv->state[kQATagGL_TextureWrapV].i;
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minf);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
		(shrink || wrapU == 1) ? GL_CLAMP_TO_EDGE : GL_REPEAT);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,
		(shrink || wrapV == 1) ? GL_CLAMP_TO_EDGE : GL_REPEAT);

	// Mipmap LOD bias (kQATag_MipmapBias=41). RAVE centers the bias at 0.5;
	// uses RaveSamplerMipBias(state[kQATag_MipmapBias]) so
	// non-default bias selects the same mip levels as real hardware. LOD bias
	// is per-texture-object state, so it is a TexParameter, not a TexEnv.
	glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS,
					RaveSamplerMipBias(priv->state[kQATag_MipmapBias].f));
}

static GLuint bind_texture_unit(RaveDrawPrivate *priv, uint32_t tex_mac, int unit)
{
	assert(priv != NULL);
	assert(priv->renderer != NULL);
	GfxGLExt &ext = gfx_gl_ext();
	if (ext.multitex && ext.ActiveTexture) {
		ext.ActiveTexture(GL_TEXTURE0 + unit);
	}
	if (!tex_mac) {
		glDisable(GL_TEXTURE_2D);
		return 0;
	}
	RaveResourceEntry *entry = RaveResourceGet(RaveResourceFindByAddr(tex_mac));
	if (!entry) {
		glDisable(GL_TEXTURE_2D);
		return 0;
	}
	if (!entry->gpu_texture && entry->pixmap_mac_addr != 0) {
		RaveRealizeDeferredTexture(entry);
	}
	if (!entry->gpu_texture) {
		glDisable(GL_TEXTURE_2D);
		return 0;
	}
	GLuint tex = (GLuint)(uintptr_t)entry->gpu_texture;
	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, tex);
	configure_bound_texture(priv, entry);
	if (unit != 0) {
		glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS,
						RaveSamplerMipBias(priv->state[kQATag_MultiTextureMipmapBias].f));
	}
	return tex;
}

static GLuint bind_current_texture(RaveDrawPrivate *priv)
{
	GLuint tex = bind_texture_unit(priv, priv->state[kQATag_Texture].i, 0);
	if (!tex) {
		return 0;
	}
	int top = (int)priv->state[kQATag_TextureOp].i;
	if (top & 16) {
		GLfloat env[4] = { priv->state[kQATagGL_TextureBlendRed].f, priv->state[kQATagGL_TextureBlendGreen].f,
			priv->state[kQATagGL_TextureBlendBlue].f, priv->state[kQATagGL_TextureBlendAlpha].f };
		glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, env);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_BLEND);
	} else if (top & 4) {
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_DECAL);
	} else {
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	}
	return tex;
}

// ---- Vertices (defined before z-sort / emit helpers) ----

static bool accept_draw(RaveDrawPrivate *priv)
{
	return priv && priv->renderer && priv->renderer->pass_active &&
		   s_active_render_pass == priv->renderer;
}


static HostV read_gouraud_v(uint32 addr)
{
	HostV v = {};
	v.x = ReadMacFloat(addr + 0);
	v.y = ReadMacFloat(addr + 4);
	v.z = ReadMacFloat(addr + 8);
	v.invW = ReadMacFloat(addr + 12);
	v.r = ReadMacFloat(addr + 16);
	v.g = ReadMacFloat(addr + 20);
	v.b = ReadMacFloat(addr + 24);
	v.a = ReadMacFloat(addr + 28);
	v.u_ow = v.v_ow = 0.f;
	v.kd_r = v.kd_g = v.kd_b = 1.f;
	v.ks_r = v.ks_g = v.ks_b = 0.f;
	v.invW2 = v.invW;
	return v;
}

static HostV read_texture_v(uint32 addr)
{
	HostV v = read_gouraud_v(addr);
	float uOverW = ReadMacFloat(addr + 32);
	float vOverW = ReadMacFloat(addr + 36);
	// Keep overW form for GL TexCoord4 perspective divide.
	// Flip V: uploaded textures have row 0 at top.
	v.u_ow = uOverW;
	v.v_ow = (v.invW > 1e-8f) ? (v.invW - vOverW) : (1.0f - vOverW);
	v.kd_r = ReadMacFloat(addr + 40);
	v.kd_g = ReadMacFloat(addr + 44);
	v.kd_b = ReadMacFloat(addr + 48);
	v.ks_r = ReadMacFloat(addr + 52);
	v.ks_g = ReadMacFloat(addr + 56);
	v.ks_b = ReadMacFloat(addr + 60);
	return v;
}

static void apply_color_mask(const RaveDrawPrivate *priv)
{
	// RAVE channel bits are R,G,B,A in bits 0..3.
	uint32_t channelMask = priv->state[kQATag_ChannelMask].i & 0xfu;
	if (channelMask == 0) {
		channelMask = 0xfu;
	}
	glColorMask((channelMask & 1u) ? GL_TRUE : GL_FALSE,
				(channelMask & 2u) ? GL_TRUE : GL_FALSE,
				(channelMask & 4u) ? GL_TRUE : GL_FALSE,
				(channelMask & 8u) ? GL_TRUE : GL_FALSE);
}

static void apply_fog(RaveDrawPrivate *priv)
{
	assert(priv != NULL);
	RaveRendererState *ms = priv->renderer;
	assert(ms != NULL);
	// Standard RAVE fog tags (mode=0 means off; 1=Alpha, 2=Linear, 3=Exp, 4=Exp2).
	// Remaps QD3D's Exp2-with-plane-params to Linear (Bugdom etc.).
	//
	// The ATI RAVE fog extension (Myth II) sets priv->ati_fog_active and its
	// own fog tag block instead of the standard RAVE fog tags.
	int fogMode = 0;
	float fstart = 0.f;
	float fend = 0.f;
	float fdens = 0.f;
	GLfloat col[4] = {0.f, 0.f, 0.f, 0.f};
	if (priv->ati_fog_active) {
		switch ((int)priv->ati_state[kRaveATIFogModeIndex].i) {
			case 0: fogMode = 0; break; // kQATIFogDisable -> None
			case 1: fogMode = 3; break; // kQATIFogExp
			case 2: fogMode = 4; break; // kQATIFogExp2
			case 3: fogMode = 1; break; // kQATIFogAlpha
			case 4: fogMode = 2; break; // kQATIFogLinear
			default: fogMode = 0; break;
		}
		col[0] = priv->ati_state[kRaveATIFogColorRIndex].f;
		col[1] = priv->ati_state[kRaveATIFogColorGIndex].f;
		col[2] = priv->ati_state[kRaveATIFogColorBIndex].f;
		col[3] = priv->ati_state[kRaveATIFogColorAIndex].f;
		fdens  = priv->ati_state[kRaveATIFogDensityIndex].f;
		fstart = priv->ati_state[kRaveATIFogStartIndex].f;
		fend   = priv->ati_state[kRaveATIFogEndIndex].f;
	} else {
		fogMode = (int)priv->state[kQATag_FogMode].i;
		col[0] = priv->state[kQATag_FogColor_r].f;
		col[1] = priv->state[kQATag_FogColor_g].f;
		col[2] = priv->state[kQATag_FogColor_b].f;
		col[3] = priv->state[kQATag_FogColor_a].f;
		fstart = priv->state[kQATag_FogStart].f;
		fend   = priv->state[kQATag_FogEnd].f;
		fdens  = priv->state[kQATag_FogDensity].f;
		if (fogMode == 4 && fstart >= 0.f && fstart < fend && fdens > fend) {
			// QD3D linear fog mislabeled as Exp2 - treat as linear
			fogMode = 2;
		}
	}
	if (fogMode <= 0 || fogMode > 4) {
		ms->fog_mode = 0;
		glDisable(GL_FOG);
		return;
	}
	ms->fog_mode = fogMode;
	ms->fog_max_depth = priv->state[kQATag_FogMaxDepth].f != 0.f ? priv->state[kQATag_FogMaxDepth].f : 1.f;
	glEnable(GL_FOG);
	GLenum glMode = (fogMode == 3) ? GL_EXP
	              : (fogMode == 4) ? GL_EXP2
	              : GL_LINEAR;
	glFogi(GL_FOG_MODE, (GLint)glMode);
	glFogfv(GL_FOG_COLOR, col);
	glFogf(GL_FOG_START, fogMode == 1 ? 0.f : fstart);
	glFogf(GL_FOG_END, fogMode == 1 ? 1.f : (fend > 0.f ? fend : 1.f));
	if (glMode == GL_EXP || glMode == GL_EXP2) {
		glFogf(GL_FOG_DENSITY, fdens > 0.f ? fdens : 0.1f);
	}
	if (gfx_gl_ext().FogCoordf) {
		glFogi(GL_FOG_COORDINATE_SOURCE, GL_FOG_COORDINATE);
	}
}

static void apply_draw_state(RaveDrawPrivate *priv, bool textured)
{
	assert(priv != NULL);
	assert(priv->renderer != NULL);
	RaveRendererState *ms = priv->renderer;
	const uint32_t enabledLayers = priv->state[kQATag_MultiTextureEnable].i;
	const uint32_t currentLayer = priv->state[kQATag_MultiTextureCurrent].i;
	const bool multiLayerEnabled =
		(enabledLayers == 0) || (currentLayer < 32 && (enabledLayers & (1u << currentLayer)) != 0);
	const bool multi = textured && priv->multiTextureActive &&
					   priv->multiTextureHandle != 0 &&
					   priv->state[kQATag_MultiTexture].i != 0 &&
					   multiLayerEnabled &&
					   gfx_gl_ext().multitex;
	const bool residentState = s_draw_state_owner == ms &&
							   ms->draw_state_valid &&
							   ms->draw_state_textured == textured &&
							   ms->draw_state_multitexture == multi &&
							   ms->draw_state_multitexture_handle == priv->multiTextureHandle &&
							   ms->draw_state_multitexture_op == priv->multiTextureOp &&
							   ms->draw_state_multitexture_factor == priv->multiTextureFactor &&
							   (!textured || ms->draw_state_texture == priv->state[kQATag_Texture].i);
	if (residentState && priv->dirty_flags == 0) {
		return;
	}
	apply_blend(priv);
	apply_depth(priv);
	apply_alpha_test(priv);
	apply_fog(priv);
	apply_color_mask(priv);

	// GL scissor tags use top-left RAVE coordinates.
	int32_t sx0 = (int32_t)priv->state[kQATagGL_ScissorXMin].i;
	int32_t sy0 = (int32_t)priv->state[kQATagGL_ScissorYMin].i;
	int32_t sx1 = (int32_t)priv->state[kQATagGL_ScissorXMax].i;
	int32_t sy1 = (int32_t)priv->state[kQATagGL_ScissorYMax].i;
	sx0 = std::max<int32_t>(0, std::min<int32_t>(sx0, priv->width));
	sx1 = std::max<int32_t>(0, std::min<int32_t>(sx1, priv->width));
	sy0 = std::max<int32_t>(0, std::min<int32_t>(sy0, priv->height));
	sy1 = std::max<int32_t>(0, std::min<int32_t>(sy1, priv->height));
	if (sx1 > sx0 && sy1 > sy0) {
		glEnable(GL_SCISSOR_TEST);
		glScissor(sx0, priv->height - sy1, sx1 - sx0, sy1 - sy0);
	} else {
		glDisable(GL_SCISSOR_TEST);
	}
	GfxGLExt &ext = gfx_gl_ext();
	if (textured && (priv->state[kQATag_TextureOp].i & 2) && ext.SecondaryColor3f) {
		glEnable(GL_COLOR_SUM);
	} else {
		glDisable(GL_COLOR_SUM);
	}
	if (textured) {
		bind_current_texture(priv);
		if (multi) {
			bind_texture_unit(priv, priv->multiTextureHandle, 1);
			// multiTextureOp: 0=Add, 1=Modulate, 2=BlendAlpha, 3=Fixed
			int mop = (int)priv->multiTextureOp;
			if (mop == 0) {
				glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_ADD);
			} else if (mop == 2 || mop == 3) {
				if (mop == 3) {
					float f = priv->multiTextureFactor;
					if (f < 0.f) {
						f = 0.f;
					}
					if (f > 1.f) {
						f = 1.f;
					}
					GLfloat c[4] = { f, f, f, f };
					glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c);
				}
				glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
				glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_INTERPOLATE);
				glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_TEXTURE);
				glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_PREVIOUS);
				glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, GL_SRC_COLOR);
				glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, GL_SRC_COLOR);
				glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE2_RGB, mop == 3 ? GL_CONSTANT : GL_TEXTURE);
				glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND2_RGB, GL_SRC_ALPHA);
				glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
				glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, GL_PREVIOUS);
				glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_ALPHA, GL_SRC_ALPHA);
			} else {
				glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
			}
			if (ext.ActiveTexture) {
				ext.ActiveTexture(GL_TEXTURE0);
			}
		}
	} else {
		glDisable(GL_TEXTURE_2D);
	}
	if (!multi && ext.multitex && ext.ActiveTexture) {
		ext.ActiveTexture(GL_TEXTURE1);
		glDisable(GL_TEXTURE_2D);
		ext.ActiveTexture(GL_TEXTURE0);
	}
	priv->dirty_flags = 0;
	ms->draw_state_valid = true;
	ms->draw_state_textured = textured;
	ms->draw_state_multitexture = multi;
	ms->draw_state_multitexture_handle = priv->multiTextureHandle;
	ms->draw_state_multitexture_op = priv->multiTextureOp;
	ms->draw_state_multitexture_factor = priv->multiTextureFactor;
	ms->draw_state_texture = textured ? priv->state[kQATag_Texture].i : 0;
	s_draw_state_owner = ms;
}

static void emit_texcoords(const HostV &v)
{
	// glTexCoord4f(s,t,r,q): after perspective divide s' = s/q.
	// Pass (u_ow, v_ow, 0, invW) so s' = u, t' = v.
	float q = (v.invW > 1e-8f) ? v.invW : 1.f;
	float q2 = (v.invW2 > 1e-8f) ? v.invW2 : q;
	GfxGLExt &ext = gfx_gl_ext();
	if (ext.multitex && ext.MultiTexCoord4f) {
		ext.MultiTexCoord4f(GL_TEXTURE0, v.u_ow, v.v_ow, 0.f, q);
		ext.MultiTexCoord4f(GL_TEXTURE1, v.u2_ow, v.v2_ow, 0.f, q2);
	} else if (ext.multitex && ext.MultiTexCoord2f) {
		ext.MultiTexCoord2f(GL_TEXTURE0, v.u_ow / q, v.v_ow / q);
		ext.MultiTexCoord2f(GL_TEXTURE1, v.u2_ow / q2, v.v2_ow / q2);
	} else {
		glTexCoord4f(v.u_ow, v.v_ow, 0.f, q);
	}
}

static void emit_v(const RaveRendererState *ms, const HostV &v, bool textured, int texture_op)
{
	float r = v.r, g = v.g, b = v.b, a = v.a;
	float x = v.x, y = v.y;
	const float vertexAlpha = a;
	if (textured && (texture_op & 16)) {
		// GL_BLEND uses the primary color as its incoming object color.
		r = v.r; g = v.g; b = v.b;
	} else if (textured && !(texture_op & 4)) {
		// GL_MODULATE emulates the RAVE texture operation. TextureOp_None
		// replaces the complete object color, including alpha, so the primary
		// color must be opaque white. Descent II submits its explosion/death
		// sprites with vertex alpha zero and expects their ARGB16 texture alpha
		// to remain authoritative. Modulate instead multiplies texture alpha by
		// vertex alpha.
		if (texture_op & 1) {
			r = v.kd_r; g = v.kd_g; b = v.kd_b;
		} else {
			r = g = b = 1.f;
			if ((texture_op & (2 | 16)) == 0) {
				a = 1.f;
			}
		}
		// Highlight's +ks term is supplied as the post-texture secondary color
		// below when the compatibility context exposes that entry point.
	}
	GfxGLExt &ext = gfx_gl_ext();
	if (ext.FogCoordf && ms->fog_mode == 1) {
		a = 1.f;
	}
	glColor4f(r, g, b, a);
	if (ext.FogCoordf && ms->fog_mode != 0) {
		float fogCoord;
		if (ms->fog_mode == 1) {
			// GL linear fog uses (end-c)/(end-start), so c=1-alpha
			// reproduces RAVE FogMode_Alpha's interpolation factor.
			fogCoord = 1.f - vertexAlpha;
		} else {
			fogCoord = v.invW > 1e-8f ? (1.f / v.invW)
										  : (v.z * ms->fog_max_depth);
		}
		ext.FogCoordf(fogCoord);
	}
	if (ext.SecondaryColor3f) {
		if (textured && (texture_op & 2)) {
			ext.SecondaryColor3f(v.ks_r, v.ks_g, v.ks_b);
		} else {
			ext.SecondaryColor3f(0.f, 0.f, 0.f);
		}
	}
	if (textured) {
		emit_texcoords(v);
	}
	// Some RAVE clients describe the complete drawable with inclusive pixel
	// maxima (511,383 for a 512x384 context). The submitted value can arrive a
	// small fixed-point fraction below that integer, so an exact-float test
	// still leaves the terminal row/column clear. Use one legacy rasterizer
	// subpixel (1/16 pixel) as the boundary tolerance. Interior geometry is not
	// rescaled, avoiding the filtered-sprite shift caused by global expansion.
	const float edge_tolerance = 1.f / 16.f;
	if (ms->w > 1 && std::fabs(x - (float)(ms->w - 1)) <= edge_tolerance) {
		x = (float)ms->w;
	}
	if (ms->h > 1 && std::fabs(y - (float)(ms->h - 1)) <= edge_tolerance) {
		y = (float)ms->h;
	}
	// Clamp submitted RAVE depth into [0,1] so compatibility GL does not
	// otherwise clip legacy negative/oversized values before depth testing.
	glVertex3f(x, y, RaveClampDepth(v.z));
}

// Diablo submits most of a frame as hundreds of tiny fans and strips. The
// compatibility driver is far slower when each becomes its own glBegin/glEnd
// pair, so convert consecutive calls with unchanged RAVE state to one triangle
// batch. State setters only touch priv->state/dirty_flags; any operation that
// changes live GL state flushes this batch first.
static std::vector<HostV> s_draw_batch;
static RaveDrawPrivate *s_draw_batch_owner = NULL;
static bool s_draw_batch_textured = false;
static int s_draw_batch_texture_op = 0;
static uint32_t s_draw_batch_texture = 0;

static void discard_draw_batch(void)
{
	std::vector<HostV>().swap(s_draw_batch);
	s_draw_batch_owner = NULL;
}

static void flush_draw_batch(void)
{
	if (s_draw_batch.empty()) {
		return;
	}
	if (!GfxSharedDevice() || !s_draw_batch_owner || !s_draw_batch_owner->renderer) {
		s_draw_batch.clear();
		s_draw_batch_owner = NULL;
		return;
	}
	const RaveRendererState *ms = s_draw_batch_owner->renderer;
	glBegin(GL_TRIANGLES);
	for (size_t bi = 0; bi < s_draw_batch.size(); bi++) {
		emit_v(ms, s_draw_batch[bi], s_draw_batch_textured,
		       s_draw_batch_texture_op);
	}
	glEnd();
	s_draw_batch.clear();
	s_draw_batch_owner = NULL;
}

static void queue_draw_triangle(RaveDrawPrivate *priv, bool textured,
								int texture_op, const HostV &a,
								const HostV &b, const HostV &c)
{
	const bool compatible = s_draw_batch_owner == priv &&
		priv->dirty_flags == 0 && s_draw_state_owner == priv->renderer &&
		priv->renderer->draw_state_valid &&
		s_draw_batch_textured == textured &&
		s_draw_batch_texture_op == texture_op &&
		(!textured || s_draw_batch_texture == priv->state[kQATag_Texture].i);
	if (!compatible) {
		flush_draw_batch();
		apply_draw_state(priv, textured);
		if (s_draw_batch.capacity() == 0) {
			s_draw_batch.reserve(8192);
		}
		s_draw_batch_owner = priv;
		s_draw_batch_textured = textured;
		s_draw_batch_texture_op = texture_op;
		s_draw_batch_texture = textured ? priv->state[kQATag_Texture].i : 0;
	}
	s_draw_batch.push_back(a);
	s_draw_batch.push_back(b);
	s_draw_batch.push_back(c);
}

// ---- Z-sorted transparency (kQATag_ZSortedHint = state[kQATag_ZSortedHint]) ----

static inline bool zsort_enabled(const RaveDrawPrivate *priv)
{
	// RAVE kQATag_ZSortedHint enables software Z-sorting when == 1.
	assert(priv != NULL);
	return priv->state[kQATag_ZSortedHint].i == 1;
}

static void buffer_zsort_tri(RaveDrawPrivate *priv, const HostV &a, const HostV &b, const HostV &c, bool textured)
{
	RaveRendererState *ms = priv->renderer;
	if (!ms || ms->zsort_buffer.size() >= RAVE_ZSORT_MAX_TRIANGLES) {
		return;
	}
	ZSortTriangle tri;
	tri.verts[0] = a;
	tri.verts[1] = b;
	tri.verts[2] = c;
	tri.sortKey = (RaveClampDepth(a.z) + RaveClampDepth(b.z) + RaveClampDepth(c.z)) / 3.0f;
	tri.textured = textured;
	tri.textureMacAddr = priv->state[kQATag_Texture].i;
	tri.textureOp = (int32_t)priv->state[kQATag_TextureOp].i;
	tri.blendMode = (int32_t)priv->state[kQATag_Blend].i;
	tri.glBlendSrc = priv->state[kQATagGL_BlendSrc].i;
	tri.glBlendDst = priv->state[kQATagGL_BlendDst].i;
	tri.filterMode = (int32_t)priv->state[kQATag_TextureFilter].i;
	ms->zsort_buffer.push_back(tri);
}

// Back-to-front ordering for the software Z-sort buffer.
static bool ZSortTriangleFartherFirst(const ZSortTriangle &x,
									  const ZSortTriangle &y)
{
	return x.sortKey > y.sortKey;
}

static bool zsort_same_state(const ZSortTriangle &a, const ZSortTriangle &b)
{
	return a.textured == b.textured &&
		   a.textureMacAddr == b.textureMacAddr &&
		   a.textureOp == b.textureOp &&
		   a.blendMode == b.blendMode &&
		   a.glBlendSrc == b.glBlendSrc &&
		   a.glBlendDst == b.glBlendDst &&
		   a.filterMode == b.filterMode;
}

static void flush_zsort_buffer(RaveDrawPrivate *priv)
{
	flush_draw_batch();
	if (!priv || !priv->renderer || priv->renderer->zsort_buffer.empty()) {
		return;
	}
	if (!GfxSharedDevice()) {
		return;
	}

	auto &buf = priv->renderer->zsort_buffer;
	std::sort(buf.begin(), buf.end(), ZSortTriangleFartherFirst);

	uint32_t saved_tex = priv->state[kQATag_Texture].i;
	int32_t saved_top = (int32_t)priv->state[kQATag_TextureOp].i;
	int32_t saved_blend = (int32_t)priv->state[kQATag_Blend].i;
	uint32_t saved_gs = priv->state[kQATagGL_BlendSrc].i, saved_gd = priv->state[kQATagGL_BlendDst].i;
	int32_t saved_filt = (int32_t)priv->state[kQATag_TextureFilter].i;
	bool saved_multi = priv->multiTextureActive;
	priv->multiTextureActive = false;

	// Disable depth write for transparent sorted pass (typical RAVE behavior).
	glDepthMask(GL_FALSE);

	size_t i = 0;
	while (i < buf.size()) {
		const ZSortTriangle &head = buf[i];
		priv->state[kQATag_Texture].i = head.textureMacAddr;
		priv->state[kQATag_TextureOp].i = (uint32_t)head.textureOp;
		priv->state[kQATag_Blend].i = (uint32_t)head.blendMode;
		priv->state[kQATagGL_BlendSrc].i = head.glBlendSrc;
		priv->state[kQATagGL_BlendDst].i = head.glBlendDst;
		priv->state[kQATag_TextureFilter].i = (uint32_t)head.filterMode;
		invalidate_draw_state(priv->renderer);
		apply_draw_state(priv, head.textured);
		glDepthMask(GL_FALSE);
		glBegin(GL_TRIANGLES);
		do {
			const ZSortTriangle &tri = buf[i];
			emit_v(priv->renderer, tri.verts[0], head.textured, head.textureOp);
			emit_v(priv->renderer, tri.verts[1], head.textured, head.textureOp);
			emit_v(priv->renderer, tri.verts[2], head.textured, head.textureOp);
			i++;
		} while (i < buf.size() && zsort_same_state(head, buf[i]));
		glEnd();
	}

	priv->state[kQATag_Texture].i = saved_tex;
	priv->state[kQATag_TextureOp].i = (uint32_t)saved_top;
	priv->state[kQATag_Blend].i = (uint32_t)saved_blend;
	priv->state[kQATagGL_BlendSrc].i = saved_gs;
	priv->state[kQATagGL_BlendDst].i = saved_gd;
	priv->state[kQATag_TextureFilter].i = (uint32_t)saved_filt;
	priv->multiTextureActive = saved_multi;
	buf.clear();
	apply_depth(priv); // restore depth write
	invalidate_draw_state(priv->renderer);
}

static bool copy_initial_texture(GLuint source, uint32_t w, uint32_t h)
{
	if (!source || source == s_overlay_tex) {
		return source == s_overlay_tex;
	}
	GfxGLExt &ext = gfx_gl_ext();
	glPushAttrib(GL_ENABLE_BIT | GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
				 GL_TEXTURE_BIT | GL_VIEWPORT_BIT | GL_SCISSOR_BIT);
	if (ext.multitex && ext.ActiveTexture) {
		ext.ActiveTexture(GL_TEXTURE1);
		glDisable(GL_TEXTURE_2D);
		ext.ActiveTexture(GL_TEXTURE0);
	}
	gfx_gl_reset_2d_blit_state();
	glDisable(GL_COLOR_SUM);
	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, source);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glColor4f(1.f, 1.f, 1.f, 1.f);
	gfx_gl_drain_errors();
	glBegin(GL_QUADS);
	// Render-target textures use bottom-left texture coordinates while RAVE's
	// projection uses top-left screen coordinates.
	glTexCoord2f(0.f, 1.f); glVertex3f(0.f, 0.f, 0.f);
	glTexCoord2f(1.f, 1.f); glVertex3f((float)w, 0.f, 0.f);
	glTexCoord2f(1.f, 0.f); glVertex3f((float)w, (float)h, 0.f);
	glTexCoord2f(0.f, 0.f); glVertex3f(0.f, (float)h, 0.f);
	glEnd();
	const GLenum err = glGetError();
	glPopAttrib();
	return err == GL_NO_ERROR;
}

// ---- Render lifecycle ----

int32_t NativeRenderStart(uint32_t drawContextAddr, uint32_t dirtyRectAddr, uint32_t initialContextAddr)
{
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!priv || !priv->renderer) {
		return kQAError;
	}
	RaveRendererState *ms = priv->renderer;
	uint32_t w = priv->width > 0 ? (uint32_t)priv->width : s_ow;
	uint32_t h = priv->height > 0 ? (uint32_t)priv->height : s_oh;
	if (!w || !h) {
		return kQAError;
	}
	// Re-evaluate after a DrawSprocket mode transition; context creation can
	// precede the logical display snapshot becoming current.
	set_compositor_destination_rect(priv->left, priv->top,
									priv->width, priv->height);

	// Flush and close any prior active render pass cleanly on nested RenderStart.
	const bool closed_prior_pass = (s_active_render_pass != NULL);
	if (closed_prior_pass) {
		flush_draw_batch();
		s_active_render_pass->pass_active = false;
		s_active_render_pass = NULL;
	}

	// Capture the source before bind_overlay_fbo advances this context to the
	// current write texture. This implements kQAOptional_BufferComposite for
	// initialContext, including the common self-context/double-buffer case.
	GLuint initialTex = 0;
	uint32_t initialHandle = 0;
	if (initialContextAddr) {
		initialHandle = ReadMacInt32(initialContextAddr + 0);
		RaveDrawPrivate *initial = RaveGetContext(initialHandle);
		if (initial && initial->renderer) {
			initialTex = initial->renderer->color_tex;
		}
		if (!initialTex) {
			initialTex = s_last_submitted_tex;
		}
	}
	if (!bind_overlay_fbo(ms, w, h)) {
		if (closed_prior_pass) {
			unbind_fbo();
			GfxCompositorFlushDeferredPresent();
		}
		return kQAError;
	}
	// If bind_overlay_fbo reallocated the overlay pair due to a resize,
	// initialTex was deleted and must not be sampled.
	if (initialTex && initialTex != s_overlay_pair[0] && initialTex != s_overlay_pair[1]) {
		initialTex = 0;
	}
	s_active_render_pass = ms;
	// Clear/load actions must not inherit the previous draw's write mask or
	// scissor rectangle. Draw state is re-applied before every draw call.
	glDisable(GL_SCISSOR_TEST);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glDepthMask(GL_TRUE);
	ms->pass_active = true;
	ms->draw_accessed = false;
	ms->z_accessed = false;
	ms->zsort_buffer.clear();

	// RAVE clear state is alpha at tag 1 and RGB at tags 2/3/4. The overlay
	// overlay is premultiplied.
	float ca = priv->state[kQATag_ColorBG_a].f < 0.0f ? 0.0f : (priv->state[kQATag_ColorBG_a].f > 1.0f ? 1.0f : priv->state[kQATag_ColorBG_a].f);
	if (ca == 0.0f) {
		ca = 1.0f;
	}
	const float cr = priv->state[kQATag_ColorBG_r].f * ca;
	const float cg = priv->state[kQATag_ColorBG_g].f * ca;
	const float cb = priv->state[kQATag_ColorBG_b].f * ca;
	glClearDepth(1.0);
	bool initialCopied = false;
	if (initialContextAddr && initialTex) {
		initialCopied = copy_initial_texture(initialTex, w, h);
		if (initialCopied) {
			glClear(GL_DEPTH_BUFFER_BIT);
		}
	}
	if (!initialCopied) {
		glClearColor(cr, cg, cb, ca);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	}
	// Fire the image-buffer initializer after the render target has
	// been cleared/loaded and before the first 3D draw.
	fire_notice_method(priv, 3);
	return kQANoErr;
}

int32_t NativeRenderEnd(uint32_t drawContextAddr, uint32_t modifiedRectAddr)
{
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!priv || !priv->renderer) {
		return kQAError;
	}
	RaveRendererState *ms = priv->renderer;
	if (!ms->pass_active) {
		if (s_active_render_pass == ms) {
			s_active_render_pass = NULL;
		}
		return kQANoErr;
	}
	flush_zsort_buffer(priv);
	// Descent II registers selector 4. It receives the rendered image in the
	// active display format, composites its CPU-side 2D content, and returns a
	// dirty rectangle. Keep both trace stages so callback vs 3D failures are
	// distinguishable in one log.
	fire_notice_method(priv, 4);
	// Re-fetch after guest callback in case the callback deleted the context.
	priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!priv || !priv->renderer) {
		if (s_active_render_pass == ms) {
			s_active_render_pass = NULL;
		}
		GfxCompositorFlushDeferredPresent();
		return kQANoErr;
	}
	ms = priv->renderer;
	if (ms->pass_active) {
		glFlush();
		unbind_fbo();
		ms->pass_active = false;
	}
	ms->draw_accessed = false;
	ms->z_accessed = false;
	priv->multiTextureActive = false;
	ms->multitex_staging.clear();

	ms->frame_generation++;

	// CPU-composite mode (ATI GetDrawBuffer): suppress overlay submit while armed
	// so the compositor shows the guest framebuffer (with its 2D UI) without flicker.
	if (ms->cpu_composite_frames > 0) {
		ms->cpu_composite_frames--;
	} else {
		ms->ati_back_buffer_dirty = false;
		(void)dmc_set_active_owner(kDMCOwnerRAVE);
		const DMCModeSnapshot *snap = dmc_current_snapshot();
		const int32_t submitResult = GfxCompositorSubmitOverlay(
			(void *)(uintptr_t)s_overlay_tex, s_ow, s_oh,
			(float)s_dst_l, (float)s_dst_t,
			(float)(s_dst_w > 0 ? s_dst_w : (int32_t)s_ow),
			(float)(s_dst_h > 0 ? s_dst_h : (int32_t)s_oh),
			snap ? snap->generation : 0);
		if (submitResult == kGfxAccelNoErr) {
			s_last_submitted_tex = s_overlay_tex;
			s_write ^= 1;
			s_overlay_tex = s_overlay_pair[s_write];
		}
	}
	if (s_active_render_pass == ms) {
		s_active_render_pass = NULL;
	}
	vbl_source_sync_3d_pacing_for_engine(kGfxFramePacingEngineRAVE);
	GfxCompositorFlushDeferredPresent();
	// Fire render-completion notice last (guest code may delete or reuse ctx).
	fire_notice_method(priv, 0);
	return kQANoErr;
}

int32_t NativeRenderAbort(uint32_t drawContextAddr)
{
	flush_draw_batch();
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!priv || !priv->renderer) {
		return kQAError;
	}
	RaveRendererState *ms = priv->renderer;
	if (ms->pass_active) {
		unbind_fbo();
		ms->pass_active = false;
	}
	ms->draw_accessed = false;
	ms->z_accessed = false;
	if (s_active_render_pass == ms) {
		s_active_render_pass = NULL;
	}
	invalidate_draw_state(ms);
	ms->zsort_buffer.clear();
	priv->multiTextureActive = false;
	ms->multitex_staging.clear();
	GfxCompositorFlushDeferredPresent();
	return kQANoErr;
}
int32_t NativeFlush(uint32_t)
{
	flush_draw_batch();
	if (GfxSharedDevice()) {
		glFlush();
	}
	return kQANoErr;
}

int32_t NativeSync(uint32_t)
{
	flush_draw_batch();
	if (GfxSharedDevice()) {
		glFinish();
	}
	return kQANoErr;
}

// ATI RaveExtFuncs slot 4 (Myth II): returns a 16bpp xRGB1555 guest back buffer
// containing the rendered 3D frame so the title can CPU-draw its 2D UI without
// an unlock call; arms cpu_composite_frames to suppress conflicting overlay submits.
int32_t NativeATIGetDrawBuffer(uint32_t drawContextAddr, uint32_t deviceStructAddr)
{
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!priv || !priv->renderer || deviceStructAddr == 0) {
		return kQAError;
	}
	flush_draw_batch();
	if (!priv->renderer->zsort_buffer.empty()) {
		flush_zsort_buffer(priv);
	}
	RaveRendererState *ms = priv->renderer;

	GfxAccelScreenSurface screen = {};
	if (!GfxCompositorGetScreenSurface(&screen) ||
		screen.mac_base == 0 || screen.host_base == NULL ||
		screen.row_bytes <= 0 || screen.width <= 0 || screen.height <= 0) {
		return kQAError;
	}
	const bool screen16 =
		screen.depth == APPLE_16_BIT && screen.mac_base == screen_base;

	if (!screen16) {
		// Screen is not in a 16bpp mode (callers of this ATI extension do
		// 16-bit pixel math on the buffer). Return the RGB32 CPU draw buffer so
		// the pointer is at least valid guest memory.
		if (!ms->color_tex || !ensure_draw_buffer_cpu(ms, kQAPixel_RGB32)) {
			return kQAError;
		}
		uint32_t cpuMac = ms->draw_cpu_mac;
		if (cpuMac == 0 || Mac2HostAddr(cpuMac) == NULL) {
			return kQAError;
		}
		write_memory_device_struct(deviceStructAddr, ms->w * 4u,
								   kQAPixel_RGB32, ms->w, ms->h, cpuMac);
		RAVE_LOG("ATIGetDrawBuffer: ctx=0x%08x non-16bpp screen, returned RGB32 CPU buffer",
				 drawContextAddr);
		return kQANoErr;
	}

	// Re-arm CPU-composite mode: RenderEnd suppresses overlay submits while
	// this is nonzero so the compositor presents only the framebuffer. 2 covers
	// the RenderEnd that follows before the next GetDrawBuffer re-arms.
	ms->cpu_composite_frames = 2;

	// Vend a private guest back buffer, laid out identically to the screen
	// framebuffer. The guest composes scene + interface here; the visible
	// framebuffer only ever receives completed frames (the present below), so
	// no intermediate erase/redraw state can reach the display.
	const uint64_t backSize64 =
		(uint64_t)(uint32_t)screen.row_bytes * (uint32_t)screen.height;
	if (backSize64 == 0 || backSize64 > (uint64_t)RAMSize) {
		return kQAError;
	}
	const uint32_t backSize = (uint32_t)backSize64;
	const uint32_t prevBackMac = ms->ati_back_buffer_mac;
	if (!RaveReallocGuestBuffer(&ms->ati_back_buffer_mac, &ms->ati_back_buffer_host,
								&ms->ati_back_buffer_size, backSize)) {
		return kQAError;
	}
	if (ms->ati_back_buffer_mac != prevBackMac) {
		ms->ati_back_buffer_dirty = false;
	}

	// Present: everything the guest drew since the previous lock is now a
	// completed frame - copy it to the visible framebuffer in one pass.
	if (ms->ati_back_buffer_dirty && ms->ati_back_buffer_host != NULL) {
		GfxCompositorScreenPublishBegin();
		memcpy(screen.host_base, ms->ati_back_buffer_host, backSize);
		GfxCompositorScreenPublishEnd();
	}

	// Transfer a newly rendered 3D frame into the back buffer, converting
	// BGRA8 -> xRGB1555 big-endian. Skipped when no frame has been rendered
	// since the last copy (e.g. the paused in-game menu relocking every tick)
	// so guest-drawn interface pixels persist in the back buffer.
	const bool newContent = (ms->frame_generation != ms->cpu_composite_copied_gen) ||
							ms->pass_active;
	if (newContent && ms->color_tex && ms->ati_back_buffer_host && GfxSharedDevice()) {
		GfxGLExt &ext = gfx_gl_ext();
		if (ext.fbo && ms->fbo) {
			const uint32_t w = ms->w, h = ms->h;
			// The guest may call GetDrawBuffer with a render pass still open
			// (RenderStart but no RenderEnd yet). Drain pending GL work before
			// reading back, while keeping pass_active / s_active_render_pass
			// intact so the matching NativeRenderEnd still runs normally.
			if (ms->pass_active) {
				glFlush();
			}
			glFinish();
			if (readback_fbo_bgra(ms)) {
				const RaveCompositorRect dstRect = RaveCompositorRectFromDrawRect(
					priv->left, priv->top, (int32_t)w, (int32_t)h,
					screen.width, screen.height);
				const int32_t dstX = dstRect.left > 0 ? dstRect.left : 0;
				const int32_t dstY = dstRect.top  > 0 ? dstRect.top  : 0;
				int64_t copyW = (int64_t)w;
				int64_t copyH = (int64_t)h;
				if (dstX + copyW > screen.width) {
					copyW = (int64_t)screen.width - dstX;
				}
				if (dstY + copyH > screen.height) {
					copyH = (int64_t)screen.height - dstY;
				}
				// GL render targets are bottom-up; the framebuffer contract is
				// top-down, so flip rows during the copy.
				for (int64_t y = 0; y < copyH; y++) {
					const uint8_t *s = ms->readback_bgra.data() +
									   (size_t)((uint32_t)(h - 1u - (uint32_t)y) * w) * 4u;
					uint8_t *d = ms->ati_back_buffer_host +
								 (size_t)(dstY + y) * screen.row_bytes +
								 (size_t)dstX * 2;
					convert_bgra_row_to_be_rgb555(s, d, (uint32_t)copyW);
				}
				ms->cpu_composite_copied_gen = ms->frame_generation;
			}
			if (ms->pass_active) {
				invalidate_draw_state(ms);
			} else {
				ext.BindFramebuffer(GL_FRAMEBUFFER, 0);
			}
		}
	}

	// The vendored back buffer MUST be a valid guest pointer. If the
	// (re)allocation above failed or the host mapping is gone, handing the
	// guest a zero/garbage baseAddr would make its subsequent stw through the
	// TQADevice->baseAddr fault in vm_write_memory_4. Bail cleanly instead.
	if (ms->ati_back_buffer_mac == 0 ||
		Mac2HostAddr(ms->ati_back_buffer_mac) != ms->ati_back_buffer_host ||
		ms->ati_back_buffer_host == NULL) {
		RAVE_LOG("ATIGetDrawBuffer: ctx=0x%08x back buffer unavailable (mac=0x%08x host=%p) - aborting",
				 drawContextAddr, ms->ati_back_buffer_mac,
				 (void *)ms->ati_back_buffer_host);
		return kQAError;
	}

	// Subsequent RenderEnd submits stay suppressed while cpu_composite_frames
	// is armed. The completed CPU frame above joins the same screen through
	// the normal guest-dirty upload path.
	ms->ati_back_buffer_dirty = true;

	write_memory_device_struct(deviceStructAddr, (uint32_t)screen.row_bytes,
							   kQAPixel_RGB16, (uint32_t)screen.width,
							   (uint32_t)screen.height, ms->ati_back_buffer_mac);
	RAVE_LOG("ATIGetDrawBuffer: ctx=0x%08x -> back buffer 0x%08x %ux%u rowBytes=%u",
				 drawContextAddr, ms->ati_back_buffer_mac,
				 (uint32_t)screen.width, (uint32_t)screen.height,
				 (uint32_t)screen.row_bytes);
	return kQANoErr;
}

// ---- Draws ----

static inline void apply_multitex_uv(const RaveRendererState *ms, uint32_t idx, HostV &v)
{
	if (idx < ms->multitex_staging.size()) {
		const MultiTexUV &uv2 = ms->multitex_staging[idx];
		v.u2_ow = uv2.u2_ow;
		v.v2_ow = uv2.v2_ow;
		v.invW2 = uv2.invW2 > 0.f ? uv2.invW2 : v.invW;
	}
}

int32_t NativeDrawTri(uint32_t drawContextAddr, uint32_t v0, uint32_t v1,
					  uint32_t v2, uint32_t /*flags*/, bool textured)
{
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!accept_draw(priv)) {
		return kQANoErr;
	}
	const int top = textured ? (int)priv->state[kQATag_TextureOp].i : 0;
	HostV a = textured ? read_texture_v(v0) : read_gouraud_v(v0);
	HostV b = textured ? read_texture_v(v1) : read_gouraud_v(v1);
	HostV c = textured ? read_texture_v(v2) : read_gouraud_v(v2);
	if (textured && priv->multiTextureActive && priv->renderer->multitex_staging.size() >= 3) {
		apply_multitex_uv(priv->renderer, 0, a);
		apply_multitex_uv(priv->renderer, 1, b);
		apply_multitex_uv(priv->renderer, 2, c);
	}
	if (zsort_enabled(priv)) {
		buffer_zsort_tri(priv, a, b, c, textured);
		return kQANoErr;
	}
	queue_draw_triangle(priv, textured, top, a, b, c);
	return kQANoErr;
}

// vertexMode: 0=points 1=lines 2=polyline 3=triangles 4=strip 5=fan (typical RAVE)
static GLenum map_vertex_mode(uint32_t mode, bool &need_convert_fan)
{
	need_convert_fan = false;
	switch (mode) {
	case 0: return GL_POINTS;
	case 1: return GL_LINES;
	case 2: return GL_LINE_STRIP;
	case 3: return GL_TRIANGLES;
	case 4: return GL_TRIANGLE_STRIP;
	case 5: need_convert_fan = true; return GL_TRIANGLES;
	default: return GL_TRIANGLE_STRIP;
	}
}

static HostV read_tex_mt(RaveDrawPrivate *priv, uint32 verticesAddr,
						 uint32 stride, uint32 idx)
{
	HostV v = read_texture_v(verticesAddr + idx * stride);
	if (priv->multiTextureActive && priv->renderer) {
		apply_multitex_uv(priv->renderer, idx, v);
	}
	return v;
}

static inline HostV read_vertex_at(RaveDrawPrivate *priv, uint32 verticesAddr,
								   uint32 idx, bool textured)
{
	return textured ? read_tex_mt(priv, verticesAddr, 64, idx)
					: read_gouraud_v(verticesAddr + idx * 32);
}

static inline void emit_tri_or_zsort(RaveDrawPrivate *priv, bool textured, bool zsort,
									 int top, const HostV &a, const HostV &b, const HostV &c)
{
	if (zsort) {
		buffer_zsort_tri(priv, a, b, c, textured);
	} else {
		queue_draw_triangle(priv, textured, top, a, b, c);
	}
}

int32_t NativeDrawVertexArray(uint32_t drawContextAddr, uint32_t nVertices,
							  uint32_t vertexMode, uint32_t verticesAddr,
							  uint32_t /*flagsAddr*/, bool textured)
{
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!nVertices || !verticesAddr) {
		return kQANoErr;
	}
	if (!accept_draw(priv)) {
		return kQANoErr;
	}
	const int top = textured ? (int)priv->state[kQATag_TextureOp].i : 0;
	bool fan = false;
	GLenum mode = map_vertex_mode(vertexMode, fan);
	const bool zsort = zsort_enabled(priv) && (fan || vertexMode == 3 || vertexMode == 4 || vertexMode == 5);

	if (fan && nVertices >= 3) {
		HostV v0 = read_vertex_at(priv, verticesAddr, 0, textured);
		for (uint32 i = 1; i + 1 < nVertices; i++) {
			emit_tri_or_zsort(priv, textured, zsort, top, v0,
				read_vertex_at(priv, verticesAddr, i, textured),
				read_vertex_at(priv, verticesAddr, i + 1, textured));
		}
		return kQANoErr;
	}
	if (vertexMode == 3) {
		for (uint32 i = 0; i + 2 < nVertices; i += 3) {
			emit_tri_or_zsort(priv, textured, zsort, top,
				read_vertex_at(priv, verticesAddr, i, textured),
				read_vertex_at(priv, verticesAddr, i + 1, textured),
				read_vertex_at(priv, verticesAddr, i + 2, textured));
		}
		return kQANoErr;
	}
	if (vertexMode == 4 && nVertices >= 3) {
		HostV a = read_vertex_at(priv, verticesAddr, 0, textured);
		HostV b = read_vertex_at(priv, verticesAddr, 1, textured);
		for (uint32 i = 2; i < nVertices; i++) {
			HostV c = read_vertex_at(priv, verticesAddr, i, textured);
			if ((i & 1) == 0) {
				emit_tri_or_zsort(priv, textured, zsort, top, a, b, c);
			} else {
				emit_tri_or_zsort(priv, textured, zsort, top, b, a, c);
			}
			a = b; b = c;
		}
		return kQANoErr;
	}
	flush_draw_batch();
	apply_draw_state(priv, textured);
	float w = priv->state[kQATag_Width].f;
	if (w < 1.f) {
		w = 1.f;
	}
	if (mode == GL_POINTS) {
		glPointSize(w);
	} else if (mode == GL_LINES || mode == GL_LINE_STRIP) {
		glLineWidth(w);
	}
	glBegin(mode);
	for (uint32 i = 0; i < nVertices; i++) {
		emit_v(priv->renderer, read_vertex_at(priv, verticesAddr, i, textured), textured, top);
	}
	glEnd();
	return kQANoErr;
}

int32_t NativeSubmitVertices(uint32_t drawContextAddr, uint32_t nVertices,
							 uint32_t verticesAddr, bool textured)
{
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!priv || !priv->renderer || !nVertices || !verticesAddr) {
		return kQANoErr;
	}
	if (nVertices > 65536) {
		nVertices = 65536;
	}
	if (!Mac2HostAddr(verticesAddr)) {
		return kQAError;
	}
	auto &staging = priv->renderer->vertex_staging;
	staging.resize(nVertices);
	const uint32 stride = textured ? 64 : 32;
	for (uint32 i = 0; i < nVertices; i++) {
		staging[i] = textured ? read_texture_v(verticesAddr + i * stride)
							  : read_gouraud_v(verticesAddr + i * stride);
	}
	return kQANoErr;
}

int32_t NativeSubmitMultiTextureParams(uint32_t drawContextAddr, uint32_t nVertices, uint32_t multiTexParamsAddr)
{
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!priv || !priv->renderer) {
		return kQANoErr;
	}
	flush_draw_batch();
	if (!nVertices || !multiTexParamsAddr) {
		priv->multiTextureActive = false;
		priv->renderer->multitex_staging.clear();
		return kQANoErr;
	}
	// MultiTextureEnable / Current layer gates
	uint32_t currentLayer = priv->state[kQATag_MultiTextureCurrent].i;  // kQATag_MultiTextureCurrent
	uint32_t enabledLayers = priv->state[kQATag_MultiTextureEnable].i; // kQATag_MultiTextureEnable
	if (enabledLayers != 0 && (currentLayer >= 32 || (enabledLayers & (1u << currentLayer)) == 0)) {
		priv->multiTextureActive = false;
		priv->renderer->multitex_staging.clear();
		return kQANoErr;
	}
	// TQAVMultiTexture: 12 bytes/vertex (invW, uOverW, vOverW) per RAVE 1.6
	static const uint32 kMultiTexStride = 12;
	if (nVertices > 65536) {
		nVertices = 65536;
	}
	auto &mt = priv->renderer->multitex_staging;
	mt.resize(nVertices);
	for (uint32 i = 0; i < nVertices; i++) {
		uint32 srcAddr = multiTexParamsAddr + i * kMultiTexStride;
		float invW = ReadMacFloat(srcAddr + 0);
		float uOverW = ReadMacFloat(srcAddr + 4);
		float vOverW = ReadMacFloat(srcAddr + 8);
		float v2_ow = (invW > 1e-8f) ? (invW - vOverW) : (1.0f - vOverW);
		mt[i] = { uOverW, v2_ow, invW };
	}
	priv->multiTextureHandle = priv->state[kQATag_MultiTexture].i;  // kQATag_MultiTexture
	priv->multiTextureOp = priv->state[kQATag_MultiTextureOp].i;      // kQATag_MultiTextureOp
	priv->multiTextureFactor = priv->state[kQATag_MultiTextureFactor].f;  // kQATag_MultiTextureFactor
	priv->multiTextureActive = (priv->multiTextureHandle != 0);
	return kQANoErr;
}

int32_t NativeDrawPoint(uint32_t drawContextAddr, uint32_t v0)
{
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!accept_draw(priv)) {
		return kQANoErr;
	}
	flush_draw_batch();
	apply_draw_state(priv, false);
	HostV a = read_gouraud_v(v0);
	float w = priv->state[kQATag_Width].f;
	if (w < 1.f) {
		w = 1.f;
	}
	glPointSize(w);
	glBegin(GL_POINTS); emit_v(priv->renderer, a, false, 0); glEnd();
	return kQANoErr;
}

static void clip_terminal_guard_line(HostV &a, HostV &b,
									 int32_t width, int32_t height)
{
	if (width <= 1 || height <= 1) {
		return;
	}
	const float tolerance = 1.f / 16.f;
	const float far_x = (float)(width - 1);
	const float far_y = (float)(height - 1);

	// A few RAVE clients close their software viewport with full-span lines on
	// the inclusive maximum coordinates. Legacy line setup treats these as
	// guard edges; desktop OpenGL rasterizes half of a width-one line inward,
	// repainting the final visible row/column. Move only those full-span guard
	// lines beyond the half-open clip boundary. Short edge-aligned HUD lines
	// remain ordinary visible primitives.
	const bool right_guard =
		std::fabs(a.x - far_x) <= tolerance &&
		std::fabs(b.x - far_x) <= tolerance &&
		std::min(a.y, b.y) <= tolerance &&
		std::max(a.y, b.y) >= far_y - tolerance;
	const bool bottom_guard =
		std::fabs(a.y - far_y) <= tolerance &&
		std::fabs(b.y - far_y) <= tolerance &&
		std::min(a.x, b.x) <= tolerance &&
		std::max(a.x, b.x) >= far_x - tolerance;
	if (right_guard) {
		a.x = b.x = (float)width + 1.f;
	}
	if (bottom_guard) {
		a.y = b.y = (float)height + 1.f;
	}
}

int32_t NativeDrawLine(uint32_t drawContextAddr, uint32_t v0, uint32_t v1)
{
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!accept_draw(priv)) {
		return kQANoErr;
	}
	flush_draw_batch();
	apply_draw_state(priv, false);
	HostV a = read_gouraud_v(v0), b = read_gouraud_v(v1);
	clip_terminal_guard_line(a, b, priv->width, priv->height);
	float w = priv->state[kQATag_Width].f;
	if (w < 1.f) {
		w = 1.f;
	}
	glLineWidth(w);
	glBegin(GL_LINES); emit_v(priv->renderer, a, false, 0); emit_v(priv->renderer, b, false, 0); glEnd();
	return kQANoErr;
}

int32_t NativeDrawBitmap(uint32_t drawContextAddr, uint32_t vertexAddr, uint32_t bitmapMacAddr)
{
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!accept_draw(priv)) {
		return kQANoErr;
	}
	flush_draw_batch();

	// Bitmap: screen-aligned textured quad from TQAVBitmap + texture resource
	uint32 handle = RaveResourceFindByAddr(bitmapMacAddr);
	RaveResourceEntry *entry = RaveResourceGet(handle);
	if (!entry) {
		return kQANoErr;
	}
	if (!entry->gpu_texture && entry->pixmap_mac_addr) {
		RaveRealizeDeferredTexture(entry);
	}
	if (!entry->gpu_texture) {
		return kQANoErr;
	}

	float x = ReadMacFloat(vertexAddr + 0);
	float y = ReadMacFloat(vertexAddr + 4);
	float z = RaveClampDepth(ReadMacFloat(vertexAddr + 8));
	float alpha = ReadMacFloat(vertexAddr + 28);
	float w = entry->width > 0 ? (float)entry->width : 1.f;
	float h = entry->height > 0 ? (float)entry->height : 1.f;
	float scaleX = priv->state[kQATag_BitmapScale_x].f;
	float scaleY = priv->state[kQATag_BitmapScale_y].f;
	if (scaleX <= 0.f) {
		scaleX = 1.f;
	}
	if (scaleY <= 0.f) {
		scaleY = 1.f;
	}
	w *= scaleX;
	h *= scaleY;

	apply_draw_state(priv, false);
	glDisable(GL_DEPTH_TEST);
	glDepthMask(GL_FALSE);
	glDisable(GL_FOG);
	glDisable(GL_ALPHA_TEST);
	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, (GLuint)(uintptr_t)entry->gpu_texture);
	int bitmapFilter = (int)priv->state[kQATag_BitmapFilter].i;
	GLenum mag = bitmapFilter >= 1 ? GL_LINEAR : GL_NEAREST;
	GLenum minf = bitmapFilter >= 2 && entry->mip_levels > 1
		? GL_LINEAR_MIPMAP_LINEAR : mag;
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minf);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glColor4f(1, 1, 1, alpha);
	glBegin(GL_QUADS);
	glTexCoord2f(0, 0); glVertex3f(x, y, z);
	glTexCoord2f(1, 0); glVertex3f(x + w, y, z);
	glTexCoord2f(1, 1); glVertex3f(x + w, y + h, z);
	glTexCoord2f(0, 1); glVertex3f(x, y + h, z);
	glEnd();
	// DrawBitmap deliberately overrides fixed-function state. The next RAVE
	// draw must not treat the cached state as still resident in GL.
	invalidate_draw_state(priv->renderer);
	return kQANoErr;
}

int32_t NativeDrawTriMesh(uint32_t drawContextAddr, uint32_t numTriangles,
						  uint32_t trianglesAddr, bool textured)
{
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!numTriangles || !trianglesAddr) {
		return kQANoErr;
	}
	if (!accept_draw(priv)) {
		return kQANoErr;
	}
	RaveRendererState *ms = priv->renderer;
	const auto &verts = ms->vertex_staging;
	const uint32_t vcount = (uint32_t)verts.size();
	if (vcount == 0) {
		return kQANoErr;
	}
	flush_draw_batch();
	const int top = textured ? (int)priv->state[kQATag_TextureOp].i : 0;
	const bool apply_mt = textured && priv->multiTextureActive && !ms->multitex_staging.empty();
	const bool zsort = zsort_enabled(priv);
	if (!zsort) {
		apply_draw_state(priv, textured);
		glBegin(GL_TRIANGLES);
	}
	for (uint32 t = 0; t < numTriangles; t++) {
		uint32 triAddr = trianglesAddr + t * 16;
		uint32 i0 = ReadMacInt32(triAddr + 4);
		uint32 i1 = ReadMacInt32(triAddr + 8);
		uint32 i2 = ReadMacInt32(triAddr + 12);
		if (i0 >= vcount || i1 >= vcount || i2 >= vcount) {
			continue;
		}
		HostV a = verts[i0], b = verts[i1], c = verts[i2];
		if (apply_mt) {
			apply_multitex_uv(ms, i0, a);
			apply_multitex_uv(ms, i1, b);
			apply_multitex_uv(ms, i2, c);
		}
		if (zsort) {
			buffer_zsort_tri(priv, a, b, c, textured);
		} else {
			emit_v(ms, a, textured, top);
			emit_v(ms, b, textured, top);
			emit_v(ms, c, textured, top);
		}
	}
	if (!zsort) {
		glEnd();
	}
	return kQANoErr;
}

int32_t NativeSetNoticeMethod(uint32_t drawContextAddr, uint32_t method, uint32_t callback, uint32_t refCon)
{
	RaveDrawPrivate *c = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!c || method >= RAVE_NUM_NOTICE_METHODS) {
		return kQAError;
	}
	c->noticeMethods[method].callback = callback;
	c->noticeMethods[method].refCon = refCon;
	return kQANoErr;
}
int32_t NativeGetNoticeMethod(uint32_t drawContextAddr, uint32_t method, uint32_t callbackOutPtr, uint32_t refConOutPtr)
{
	RaveDrawPrivate *c = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!c || method >= RAVE_NUM_NOTICE_METHODS) {
		return kQAError;
	}
	if (callbackOutPtr) {
		WriteMacInt32(callbackOutPtr, c->noticeMethods[method].callback);
	}
	if (refConOutPtr) {
		WriteMacInt32(refConOutPtr, c->noticeMethods[method].refCon);
	}
	return kQANoErr;
}

int32_t NativeAccessDrawBuffer(uint32_t drawContextAddr, uint32_t bufferStructAddr)
{
	flush_draw_batch();
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!priv || !priv->renderer || !bufferStructAddr) {
		return kQAError;
	}
	RaveRendererState *ms = priv->renderer;
	if (!ms->pass_active || !ms->color_tex || !GfxSharedDevice()) {
		return kQAError;
	}
	if (!copy_overlay_to_guest(priv, ms)) {
		return kQAError;
	}
	WriteMacInt32(bufferStructAddr + 0, ms->draw_cpu_row_bytes);
	WriteMacInt32(bufferStructAddr + 4, ms->draw_cpu_pixel_type);
	WriteMacInt32(bufferStructAddr + 8, ms->w);
	WriteMacInt32(bufferStructAddr + 12, ms->h);
	WriteMacInt32(bufferStructAddr + 16, ms->draw_cpu_mac);
	ms->draw_accessed = true;
	return kQANoErr;
}

int32_t NativeAccessDrawBufferEnd(uint32_t drawContextAddr, uint32_t dirtyRectAddr)
{
	flush_draw_batch();
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!priv || !priv->renderer) {
		return kQAError;
	}
	RaveRendererState *ms = priv->renderer;
	if (!ms->draw_accessed || !ms->draw_cpu_mac || !GfxSharedDevice()) {
		return kQANoErr;
	}
	if (!ms->pass_active || s_active_render_pass != ms) {
		ms->draw_accessed = false;
		return kQANoErr;
	}
	const bool uploaded = upload_guest_to_overlay(ms, dirtyRectAddr);
	ms->draw_accessed = false;
	ms->pass_active = uploaded;
	if (!uploaded) {
		unbind_fbo();
		if (s_active_render_pass == ms) {
			s_active_render_pass = NULL;
			GfxCompositorFlushDeferredPresent();
		}
	}
	return uploaded ? kQANoErr : kQAError;
}

int32_t NativeAccessZBuffer(uint32_t drawContextAddr, uint32_t bufferStructAddr)
{
	flush_draw_batch();
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!priv || !priv->renderer || !bufferStructAddr) {
		return kQAError;
	}
	RaveRendererState *ms = priv->renderer;
	if (!ms->pass_active || !ms->depth_rb || !GfxSharedDevice()) {
		return kQAError;
	}
	uint32_t w = ms->w, h = ms->h;
	const uint64_t rowBytes64 = (uint64_t)w * 4u;
	const uint64_t bufSize64 = rowBytes64 * (uint64_t)h;
	if (w == 0 || h == 0 || rowBytes64 > UINT32_MAX || bufSize64 > UINT32_MAX) {
		return kQAError;
	}
	uint32_t rowBytes = (uint32_t)rowBytes64;
	uint32_t bufSize = (uint32_t)bufSize64;
	uint8_t *z_host = ms->z_cpu_mac ? Mac2HostAddr(ms->z_cpu_mac) : NULL;
	if (!RaveReallocGuestBuffer(&ms->z_cpu_mac, &z_host, &ms->z_cpu_size, bufSize)) {
		return kQAError;
	}
	std::vector<float> depth((size_t)w * h);
	GfxGLExt &ext = gfx_gl_ext();
	if (ext.fbo) {
		ext.BindFramebuffer(GL_FRAMEBUFFER, ms->fbo);
	}
	GLint old_pack = 4;
	glGetIntegerv(GL_PACK_ALIGNMENT, &old_pack);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
	glPixelStorei(GL_PACK_ALIGNMENT, old_pack);
	// Flip rows: OpenGL FBOs are bottom-up, RAVE CPU buffers are top-down.
	for (uint32_t y = 0; y < h; y++) {
		const size_t src_row = (size_t)(h - 1 - y) * (size_t)w;
		const uint32_t dst_row = y * w;
		for (uint32_t x = 0; x < w; x++) {
			uint32 bits;
			std::memcpy(&bits, &depth[src_row + x], 4);
			WriteMacInt32(ms->z_cpu_mac + (dst_row + x) * 4, bits);
		}
	}
	WriteMacInt32(bufferStructAddr + 0, w);
	WriteMacInt32(bufferStructAddr + 4, h);
	WriteMacInt32(bufferStructAddr + 8, rowBytes);
	WriteMacInt32(bufferStructAddr + 12, ms->z_cpu_mac);
	WriteMacInt32(bufferStructAddr + 16, 32);
	WriteMacInt32(bufferStructAddr + 20, 1); // big-endian PPC
	ms->z_accessed = true;
	return kQANoErr;
}

int32_t NativeAccessZBufferEnd(uint32_t drawContextAddr, uint32_t /*dirtyRectAddr*/)
{
	flush_draw_batch();
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!priv || !priv->renderer) {
		return kQAError;
	}
	RaveRendererState *ms = priv->renderer;
	if (!ms->z_accessed || !ms->z_cpu_mac || !GfxSharedDevice()) {
		return kQANoErr;
	}
	if (!ms->pass_active || s_active_render_pass != ms) {
		ms->z_accessed = false;
		return kQANoErr;
	}
	uint32_t w = ms->w, h = ms->h;
	if (w == 0 || h == 0 || (uint64_t)w * (uint64_t)h * 4u > ms->z_cpu_size) {
		ms->z_accessed = false;
		return kQAError;
	}
	std::vector<float> depth((size_t)w * h);
	// Flip rows: RAVE CPU buffers are top-down, OpenGL DrawPixels is bottom-up.
	for (uint32_t y = 0; y < h; y++) {
		const uint32_t src_row = y * w;
		const size_t dst_row = (size_t)(h - 1 - y) * (size_t)w;
		for (uint32_t x = 0; x < w; x++) {
			uint32 bits = ReadMacInt32(ms->z_cpu_mac + (src_row + x) * 4);
			std::memcpy(&depth[dst_row + x], &bits, 4);
		}
	}
	GfxGLExt &ext = gfx_gl_ext();
	if (ext.fbo) {
		ext.BindFramebuffer(GL_FRAMEBUFFER, ms->fbo);
	}
	// Write guest depth into the FBO depth attachment via DrawPixels
	glPushAttrib(GL_CURRENT_BIT | GL_ENABLE_BIT | GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_PIXEL_MODE_BIT | GL_VIEWPORT_BIT | GL_TRANSFORM_BIT);
	glPushClientAttrib(GL_CLIENT_PIXEL_STORE_BIT);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_ALPHA_TEST);
	glDisable(GL_TEXTURE_2D);
	glDisable(GL_FOG);
	glDisable(GL_STENCIL_TEST);
	glColor4f(1.f, 1.f, 1.f, 1.f);
	glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
	glDepthMask(GL_TRUE);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_ALWAYS);
	glViewport(0, 0, (GLsizei)w, (GLsizei)h);
	glMatrixMode(GL_PROJECTION);
	glPushMatrix();
	glLoadIdentity();
	glOrtho(0, (GLdouble)w, 0, (GLdouble)h, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glPushMatrix();
	glLoadIdentity();
	// glWindowPos2i if available; else RasterPos with modelview identity
	if (ext.WindowPos2i) {
		ext.WindowPos2i(0, 0);
	} else {
		glRasterPos2i(0, 0);
	}
	glDrawPixels((GLsizei)w, (GLsizei)h, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
	glMatrixMode(GL_MODELVIEW);
	glPopMatrix();
	glMatrixMode(GL_PROJECTION);
	glPopMatrix();
	glMatrixMode(GL_MODELVIEW);
	glPopClientAttrib();
	glPopAttrib();
	ms->z_accessed = false;
	if (s_active_render_pass == ms) {
		ms->pass_active = true;
	}
	invalidate_draw_state(ms);
	return kQANoErr;
}

static void clear_buffer_with_rect(const RaveRendererState *ms, uint32_t rectAddr, GLbitfield mask)
{
	glDisable(GL_SCISSOR_TEST);
	if (rectAddr) {
		int32_t left = 0, right = 0, top = 0, bottom = 0;
		if (!read_clamped_mac_rect(rectAddr, ms->w, ms->h, left, right, top, bottom)) {
			return;
		}
		glEnable(GL_SCISSOR_TEST);
		glScissor(left, (int32_t)ms->h - bottom, right - left, bottom - top);
		glClear(mask);
		glDisable(GL_SCISSOR_TEST);
		return;
	}
	glClear(mask);
}

int32_t NativeClearDrawBuffer(uint32_t drawContextAddr, uint32_t rectAddr, uint32_t initialContextAddr)
{
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!priv || !priv->renderer || !priv->renderer->pass_active) {
		return kQANoErr;
	}
	if (!GfxSharedDevice()) {
		return kQAError;
	}
	flush_draw_batch();
	invalidate_draw_state(priv->renderer);
	float cr = priv->state[kQATag_ColorBG_r].f, cg = priv->state[kQATag_ColorBG_g].f,
		  cb = priv->state[kQATag_ColorBG_b].f, ca = 1.f;
	if (initialContextAddr) {
		uint32_t initHandle = ReadMacInt32(initialContextAddr);
		RaveDrawPrivate *initCtx = RaveGetContext(initHandle);
		if (initCtx) {
			// ColorBG r/g/b at state 2/3/4, force opaque alpha
			cr = initCtx->state[kQATag_ColorBG_r].f;
			cg = initCtx->state[kQATag_ColorBG_g].f;
			cb = initCtx->state[kQATag_ColorBG_b].f;
			ca = 1.f;
		}
	}
	apply_color_mask(priv);
	glClearColor(cr, cg, cb, ca);
	clear_buffer_with_rect(priv->renderer, rectAddr, GL_COLOR_BUFFER_BIT);
	return kQANoErr;
}
int32_t NativeClearZBuffer(uint32_t drawContextAddr, uint32_t rectAddr,
						   uint32_t initialContextAddr)
{
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!priv || !priv->renderer || !priv->renderer->pass_active) {
		return kQANoErr;
	}
	if (!GfxSharedDevice()) {
		return kQAError;
	}
	flush_draw_batch();
	invalidate_draw_state(priv->renderer);
	if (!RaveContextUsesDepthAttachment(priv->flags) ||
		!RaveEffectiveDepthWriteEnabled(
			priv->state[kQATag_ZBufferMask].i,
			priv->ati_state[kRaveATIDepthWriteEnableIndex].i)) {
		return kQANoErr;
	}
	float clearDepth = 1.f;
	if (initialContextAddr) {
		const uint32_t initHandle = ReadMacInt32(initialContextAddr);
		RaveDrawPrivate *initCtx = RaveGetContext(initHandle);
		if (initCtx && initCtx->state[kQATagGL_DepthBG].f != 0.f) {
			clearDepth = initCtx->state[kQATagGL_DepthBG].f;
		}
	}
	glClearDepth(RaveClampDepth(clearDepth));
	glDepthMask(GL_TRUE);
	clear_buffer_with_rect(priv->renderer, rectAddr, GL_DEPTH_BUFFER_BIT);
	apply_depth(priv);
	return kQANoErr;
}
int32_t NativeResourceNewFromDrawContext(uint32_t drawContextAddr, uint32_t /*flags*/,
										 uint32_t newResourcePtr, bool isTexture)
{
	if (newResourcePtr) {
		WriteMacInt32(newResourcePtr, 0);
	}
	RaveDrawPrivate *priv = RaveGetContextFromDrawAddr(drawContextAddr);
	if (!priv || !newResourcePtr) {
		return kQAError;
	}
	uint32_t w = (uint32_t)(priv->width > 0 ? priv->width : 640);
	uint32_t h = (uint32_t)(priv->height > 0 ? priv->height : 480);
	uint32_t handle = RaveResourceAlloc(isTexture ? kRaveResourceTexture : kRaveResourceBitmap);
	if (!handle) {
		return kQAError;
	}
	RaveResourceEntry *entry = RaveResourceGet(handle);
	if (!entry) {
		return kQAError;
	}
	GLuint tex = create_bgra_texture_2d(w, h, GL_CLAMP_TO_EDGE, NULL);
	if (!tex) {
		RaveResourceFree(handle);
		return kQAError;
	}
	entry->gpu_texture = (void *)(uintptr_t)tex;
	entry->pixel_type = kQAPixel_ARGB32;
	entry->width = w;
	entry->height = h;
	entry->mip_levels = 1;
	entry->row_bytes = w * 4;
	uint32_t cpuMac = Mac_sysalloc(w * h * 4);
	if (cpuMac) {
		entry->cpu_pixel_mac_addr = cpuMac;
		entry->cpu_pixel_data = Mac2HostAddr(cpuMac);
		entry->cpu_pixel_data_size = w * h * 4;
	}
	WriteMacInt32(newResourcePtr, entry->mac_addr);
	return kQANoErr;
}

void *RaveCreateTexture(uint32_t width, uint32_t height, uint32_t /*mipLevels*/,
							 const uint8_t *pixels, uint32_t /*rowBytes*/)
{
	// Engine expands to BGRA8 before calling us
	return (void *)(uintptr_t)create_bgra_texture_2d(width, height, GL_REPEAT, pixels);
}

void RaveUploadMipLevel(void *gpuTexture, uint32_t level, uint32_t width, uint32_t height,
						const uint8_t *data, uint32_t /*rowBytes*/)
{
	if (!gpuTexture || !data || !GfxSharedDevice()) {
		return;
	}
	invalidate_external_gl_state();
	GLuint tex = (GLuint)(uintptr_t)gpuTexture;
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, (GLint)level, GL_RGBA8, (GLsizei)width, (GLsizei)height, 0,
				 GL_BGRA, GL_UNSIGNED_BYTE, data);
}

void RaveReleaseTexture(void *gpuTexture)
{
	if (!gpuTexture || !GfxSharedDevice()) {
		return;
	}
	invalidate_external_gl_state();
	GLuint tex = (GLuint)(uintptr_t)gpuTexture;
	glDeleteTextures(1, &tex);
}

void RaveTextureUploadBatchEnd(void)
{
	if (GfxSharedDevice()) {
		glFlush();
	}
}
#endif // ENABLE_GFXACCEL
