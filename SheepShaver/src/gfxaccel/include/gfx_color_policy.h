/*
 *  gfx_color_policy.h - shared display gamma policy for accelerated paths.
 *
 *  (C) 2026 Sierra Burkhart (sierra760)
 */

#ifndef GFX_COLOR_POLICY_H
#define GFX_COLOR_POLICY_H

#include <stddef.h>
#include <stdint.h>

static inline void GfxColorFillIdentityGammaLUT(uint8_t *lut)
{
	if (lut == NULL) return;
	for (int i = 0; i < 256; i++) {
		lut[i]       = (uint8_t)i;
		lut[256 + i] = (uint8_t)i;
		lut[512 + i] = (uint8_t)i;
	}
}

#endif /* GFX_COLOR_POLICY_H */
