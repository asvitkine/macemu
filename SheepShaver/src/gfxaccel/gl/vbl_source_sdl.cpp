/*
 *  vbl_source_sdl.cpp - SDL/timer-based VBL source (OpenGL backend)
 *
 *  Paced tick counter driven from GfxCompositorPresent. Timing comes from
 *  the port's own GetTicks_usec/Delay_usec (sysdeps.h), not from SDL.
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
#include "gfx_compositor.h"
#include "vbl_source.h"

#include <atomic>
#include <cstring>

static VBLSourceCallbackFn s_primary_cb = NULL;
static void *s_primary_ctx = NULL;

static const uint64_t kDefaultCadenceUsec = 16667;

static std::atomic<uint64_t> s_cadence_usec(kDefaultCadenceUsec);
static std::atomic<uint64_t> s_last_tick_usec(0);
static std::atomic<int> s_in_callback(0);
static bool s_initialized = false;

// Per-engine next deadlines on the steady-clock microsecond timeline.
static uint64_t s_engine_deadline_usec[kGfxFramePacingEngineCount] = {};

// GetTicks_usec and Delay_usec are the tree's own per-platform monotonic
// clock and sleep (declared in each port's sysdeps.h).
static uint64_t now_usec(void)
{
	return (uint64_t)GetTicks_usec();
}

// Sleep to an absolute deadline on that same timeline.
static void sleep_until_usec(uint64_t deadline)
{
	uint64_t now = now_usec();
	while (deadline > now + 1000) {
		Delay_usec(deadline - now);
		now = now_usec();
	}
}

int32_t vbl_source_init(void * /*host_layer*/,
						VBLSourceCallbackFn callback,
						void *ctx)
{
	if (s_initialized) {
		return kGfxAccelErrVBLAlreadyRunning;
	}
	s_primary_cb = callback;
	s_primary_ctx = ctx;
	s_cadence_usec.store(kDefaultCadenceUsec, std::memory_order_seq_cst);
	s_last_tick_usec.store(0, std::memory_order_seq_cst);
	std::memset(s_engine_deadline_usec, 0,
				sizeof(s_engine_deadline_usec));
	s_initialized = true;
	return kGfxAccelNoErr;
}

void vbl_source_shutdown(void)
{
	s_initialized = false;
	s_primary_cb = NULL;
	s_primary_ctx = NULL;
	s_last_tick_usec.store(0, std::memory_order_seq_cst);
	std::memset(s_engine_deadline_usec, 0,
				sizeof(s_engine_deadline_usec));
}

void vbl_source_signal_3d_pacing(void)
{
	// A VBL signal anchors the live cadence grid. It must not also advance
	// every engine's private deadline: doing both makes the next sync wait
	// for the following boundary and creates a structural half-rate cap.
	s_last_tick_usec.store(now_usec(), std::memory_order_seq_cst);
}

int32_t vbl_source_sync_3d_pacing_for_engine(int32_t engine_id)
{
	if (!s_initialized) {
		return kGfxAccelErrVBLNotInitialized;
	}
	if (engine_id < 0 || engine_id >= kGfxFramePacingEngineCount) {
		engine_id = 0;
	}

	const uint64_t now = now_usec();
	uint64_t deadline = s_engine_deadline_usec[engine_id];
	const uint64_t cad = GfxFramePacingClampCadenceUsec(
		s_cadence_usec.load(std::memory_order_seq_cst));
	const uint64_t last_tick = s_last_tick_usec.load(std::memory_order_seq_cst);
	const bool tick_is_fresh = last_tick != 0 &&
		now <= last_tick + cad * GFX_FRAME_PACING_STALE_TICKS;
	if (!tick_is_fresh) {
		const uint64_t fallback_deadline = now + cad;
		if (deadline == 0 || deadline <= now || deadline > fallback_deadline + cad) {
			deadline = fallback_deadline;
		}
	} else if (deadline == 0 || deadline > last_tick + 2u * cad) {
		// First sync, cadence change, or long idle: anchor to the first
		// boundary following the most recent live tick.
		deadline = last_tick + cad;
	}

	if (tick_is_fresh && deadline <= now) {
		// Rendering (or another co-resident engine) already crossed this
		// boundary. Consume it without sleeping, then target the next one.
		deadline += ((now - deadline) / cad + 1u) * cad;
		s_engine_deadline_usec[engine_id] = deadline;
		return kGfxAccelNoErr;
	}

	if (deadline <= now) {
		deadline += ((now - deadline) / cad + 1u) * cad;
	}
	sleep_until_usec(deadline);
	s_engine_deadline_usec[engine_id] = deadline + cad;
	return 0;
}

// Drive one VBL tick from the compositor present path.
// Emulates display-link delivery without Apple frameworks.
extern "C" void vbl_source_sdl_tick(double target_ts)
{
	if (!s_initialized) {
		return;
	}
	// Guest callbacks can pump the event loop and encounter another VBL on
	// this same thread; the nested chain must not run the primary callback twice.
	if (s_in_callback.exchange(1, std::memory_order_seq_cst) != 0) {
		return;
	}

	vbl_source_signal_3d_pacing();

	if (s_primary_cb) {
		s_primary_cb(s_primary_ctx, NULL, target_ts);
	}

	s_in_callback.store(0, std::memory_order_seq_cst);
}
#endif // ENABLE_GFXACCEL
