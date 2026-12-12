/*
 *  vbl_source.h - VBL tick source and 3D frame deadline pacing.
 *
 *  (C) 2026 Sierra Burkhart (sierra760)
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 */

#ifndef VBL_SOURCE_H
#define VBL_SOURCE_H

#include <stdint.h>
#include "gfx_frame_pacing_policy.h"

#ifdef __cplusplus
extern "C" {
#endif

enum GfxAccelVBLError {
	kGfxAccelErrVBLNotInitialized = -4009,
	kGfxAccelErrVBLAlreadyRunning = -4011
};

typedef void (*VBLSourceCallbackFn)(void *ctx,
                                    void *drawable,
                                    double target_presentation_ts);

int32_t vbl_source_init(void *host_layer,
                        VBLSourceCallbackFn callback,
                        void *ctx);
void    vbl_source_shutdown(void);
int32_t vbl_source_sync_3d_pacing_for_engine(int32_t engine_id);
void    vbl_source_signal_3d_pacing(void);

#ifdef __cplusplus
}
#endif

#endif /* VBL_SOURCE_H */
