/*
 *  gl_metal_draw_state.h - OpenGL fixed-function draw state helpers.
 *
 *  (C) 2026 Sierra Burkhart (sierra760)
 */

#ifndef GL_METAL_DRAW_STATE_H
#define GL_METAL_DRAW_STATE_H

#include <cstdint>

static inline bool GLMetalPreparedDrawStateSurvivesDisable(
	uint32_t last_enable_draw_serial, uint32_t completed_draw_serial,
	bool had_resource)
{
	return had_resource && last_enable_draw_serial == completed_draw_serial;
}

static inline bool GLMetalLatchedTexture2DSurvivesDisable(
	uint32_t last_enable_draw_serial, uint32_t completed_draw_serial,
	bool had_resource)
{
	if (!had_resource)
		return false;
	/* Latch ONLY the trailing-draw pattern: enable -> specify -> disable with
	 * NO draw in between (the pending draw arrives after the teardown). If a
	 * draw already consumed the enable (serial advanced), the bracket was
	 * well-formed and the disable is authoritative - latching past it leaks
	 * the unit onto every later draw (Quake 3: world lightmap unit 1 glued
	 * onto weapon/HUD/menu with a stale texcoord pointer, per-frame flicker). */
	return completed_draw_serial == last_enable_draw_serial;
}

static inline bool GLMetalLatchedTexture2DSurvivesTextureRebind(
	bool latched_for_array_draw, bool binding_nonzero_texture)
{
	return latched_for_array_draw && binding_nonzero_texture;
}

#endif /* GL_METAL_DRAW_STATE_H */
