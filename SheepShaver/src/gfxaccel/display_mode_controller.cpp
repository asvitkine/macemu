/*
 *  display_mode_controller.cpp - Display-mode state & subscriber broadcast.
 *
 *  (C) 2026 Sierra Burkhart (sierra760)
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 */

#include "sysdeps.h"
#ifdef ENABLE_GFXACCEL
#include "display_mode_controller.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

static std::mutex s_write_mutex;
static std::atomic<const DMCModeSnapshot *> s_current(NULL);
static const DMCModeSnapshot *s_retired[2] = { NULL, NULL };

static bool s_initialized = false;
static DMCState s_state = kDMCStateQuiescent;
static uint32_t s_next_generation = 1;
static std::vector<DMCSubscriber> s_subscribers;

static bool s_mode_switch_prepared = false;
static DMCState s_mode_switch_source_state = kDMCStateQuiescent;
static DMCModeDesc s_mode_switch_requested = {};

static thread_local bool s_in_dmc_call = false;

struct DMCReentryScope {
	bool installed;
	DMCReentryScope() : installed(!s_in_dmc_call)
	{
		if (installed) {
			s_in_dmc_call = true;
		}
	}
	~DMCReentryScope()
	{
		if (installed) {
			s_in_dmc_call = false;
		}
	}
};

static int32_t dmc_validate_mode_desc(const DMCModeDesc *m)
{
	if (!m || m->width == 0 || m->width > 4096 || m->height == 0 || m->height > 4096) {
		return kDMCErrInvalidModeDesc;
	}
	switch (m->depth) {
		case 1: case 2: case 4: case 8: case 16: case 32: break;
		default: return kDMCErrInvalidModeDesc;
	}
	if (m->row_bytes == 0 || m->pitch < m->row_bytes) {
		return kDMCErrInvalidModeDesc;
	}
	return kDMCNoErr;
}

static bool dmc_same_geometry(const DMCModeDesc *a, const DMCModeDesc *b)
{
	return a && b && a->width == b->width && a->height == b->height &&
		   a->depth == b->depth && a->row_bytes == b->row_bytes && a->pitch == b->pitch;
}

static DMCModeSnapshot *dmc_alloc_snapshot(const DMCModeDesc *m, uint32_t gen, uint32_t owner)
{
	DMCModeSnapshot *s = (DMCModeSnapshot *)calloc(1, sizeof(DMCModeSnapshot));
	if (!s) {
		return NULL;
	}
	s->generation       = gen;
	s->width            = m->width;
	s->height           = m->height;
	s->depth            = m->depth;
	s->row_bytes        = m->row_bytes;
	s->pitch            = m->pitch;
	s->vbl_usec         = m->vbl_usec;
	s->active_owner     = owner;
	s->screen_base_mac  = m->screen_base_mac;
	s->screen_base_host = m->screen_base_host;
	return s;
}

static DMCState dmc_state_for_owner(uint32_t owner)
{
	return (owner == kDMCOwnerRAVE) ? kDMCStateThreeDOwner : kDMCStateQuickDrawOwner;
}

static void dmc_retire_snapshot(const DMCModeSnapshot *old_snap, uint32_t this_gen)
{
	if (!old_snap) {
		return;
	}
	size_t slot = (size_t)((this_gen - 1) & 1u);
	if (s_retired[slot]) {
		free((void *)s_retired[slot]);
	}
	s_retired[slot] = old_snap;
}

static void dmc_fire_exit(const DMCModeSnapshot *outgoing)
{
	for (size_t i = 0; i < s_subscribers.size(); ++i) {
		if (s_subscribers[i].on_mode_exit) {
			(void)s_subscribers[i].on_mode_exit(outgoing, s_subscribers[i].ctx);
		}
	}
}

static int32_t dmc_fire_enter(const DMCModeSnapshot *incoming, bool advisory)
{
	for (size_t idx = s_subscribers.size(); idx > 0; --idx) {
		const DMCSubscriber &sub = s_subscribers[idx - 1];
		if (!sub.on_mode_enter) {
			continue;
		}
		int32_t err = sub.on_mode_enter(incoming, sub.ctx);
		if (!advisory && err != kDMCNoErr) {
			return kDMCErrSubscriberRejected;
		}
	}
	return kDMCNoErr;
}

template <typename Fn>
static int32_t dmc_locked(bool require_init, Fn &&fn)
{
	DMCReentryScope reentry;
	if (!reentry.installed) {
		return kDMCErrReentrantRequest;
	}
	std::lock_guard<std::mutex> guard(s_write_mutex);
	if (require_init && !s_initialized) {
		return kDMCErrNotInitialized;
	}
	return fn();
}

int32_t dmc_create(const struct DMCModeDesc *initial_mode)
{
	return dmc_locked(false, [&]() -> int32_t {
		if (s_initialized) {
			return kDMCErrAlreadyInitialized;
		}
		int32_t verr = dmc_validate_mode_desc(initial_mode);
		if (verr != kDMCNoErr) {
			return verr;
		}

		DMCModeSnapshot *snap = dmc_alloc_snapshot(initial_mode, s_next_generation, kDMCOwnerQuickDraw);
		if (!snap) {
			return kDMCErrOutOfMemory;
		}
		s_next_generation++;

		s_current.store(snap, std::memory_order_release);
		s_state = kDMCStateQuickDrawOwner;
		s_initialized = true;

		if (dmc_fire_enter(snap, false) != kDMCNoErr) {
			dmc_fire_exit(snap);
			s_current.store(NULL, std::memory_order_release);
			s_state = kDMCStateQuiescent;
			free(snap);
			s_initialized = false;
			s_next_generation--;
			return kDMCErrSubscriberRejected;
		}
		return kDMCNoErr;
	});
}

int32_t dmc_subscribe(const struct DMCSubscriber *sub)
{
	return dmc_locked(true, [&]() -> int32_t {
		if (!sub || !sub->name) {
			return kDMCErrSubscriberRejected;
		}
		for (size_t i = 0; i < s_subscribers.size(); ++i) {
			if (strcmp(s_subscribers[i].name, sub->name) == 0) {
				return kDMCErrSubscriberAlreadyRegistered;
			}
		}
		s_subscribers.push_back(*sub);

		const DMCModeSnapshot *cur = s_current.load(std::memory_order_relaxed);
		if (cur && sub->on_mode_enter) {
			(void)sub->on_mode_enter(cur, sub->ctx);
		}
		return kDMCNoErr;
	});
}

int32_t dmc_unsubscribe(const char *name)
{
	return dmc_locked(true, [&]() -> int32_t {
		if (!name) {
			return kDMCErrSubscriberNotFound;
		}
		for (size_t i = 0; i < s_subscribers.size(); ++i) {
			if (strcmp(s_subscribers[i].name, name) == 0) {
				s_subscribers.erase(s_subscribers.begin() + (std::ptrdiff_t)i);
				return kDMCNoErr;
			}
		}
		return kDMCErrSubscriberNotFound;
	});
}

const struct DMCModeSnapshot *dmc_current_snapshot(void)
{
	return s_current.load(std::memory_order_acquire);
}

int32_t dmc_prepare_mode_switch(const struct DMCModeDesc *new_mode)
{
	return dmc_locked(true, [&]() -> int32_t {
		if (s_state == kDMCStateTransitioning || s_mode_switch_prepared) {
			return kDMCErrTransitionInProgress;
		}
		int32_t verr = dmc_validate_mode_desc(new_mode);
		if (verr != kDMCNoErr) {
			return verr;
		}

		const DMCModeSnapshot *outgoing = s_current.load(std::memory_order_relaxed);
		s_mode_switch_source_state = s_state;
		s_mode_switch_requested = *new_mode;
		s_mode_switch_prepared = true;
		s_state = kDMCStateTransitioning;

		if (outgoing) {
			dmc_fire_exit(outgoing);
		}
		return kDMCNoErr;
	});
}

static void dmc_rollback_prepared_locked(DMCState restore_state)
{
	const DMCModeSnapshot *outgoing = s_current.load(std::memory_order_relaxed);
	s_state = restore_state;
	s_mode_switch_prepared = false;
	memset(&s_mode_switch_requested, 0, sizeof(s_mode_switch_requested));
	if (outgoing) {
		(void)dmc_fire_enter(outgoing, true);
	}
}

int32_t dmc_cancel_prepared_mode_switch(void)
{
	return dmc_locked(true, [&]() -> int32_t {
		if (!s_mode_switch_prepared || s_state != kDMCStateTransitioning) {
			return kDMCErrIllegalTransition;
		}
		dmc_rollback_prepared_locked(s_mode_switch_source_state);
		return kDMCNoErr;
	});
}

int32_t dmc_request_mode_switch(const struct DMCModeDesc *new_mode)
{
	return dmc_locked(true, [&]() -> int32_t {
		const bool prepared = s_mode_switch_prepared && s_state == kDMCStateTransitioning;
		if (s_state == kDMCStateTransitioning && !prepared) {
			return kDMCErrTransitionInProgress;
		}

		int32_t verr = dmc_validate_mode_desc(new_mode);
		if (verr == kDMCNoErr && prepared && !dmc_same_geometry(&s_mode_switch_requested, new_mode)) {
			verr = kDMCErrInvalidModeDesc;
		}
		if (verr != kDMCNoErr) {
			if (prepared) {
				dmc_rollback_prepared_locked(s_mode_switch_source_state);
			}
			return verr;
		}

		const DMCModeSnapshot *outgoing = s_current.load(std::memory_order_relaxed);
		DMCState src_state = prepared ? s_mode_switch_source_state : s_state;
		uint32_t new_owner = (outgoing && outgoing->active_owner == kDMCOwnerRAVE)
			? (uint32_t)kDMCOwnerRAVE : (uint32_t)kDMCOwnerQuickDraw;

		if (!prepared) {
			s_state = kDMCStateTransitioning;
			if (outgoing) {
				dmc_fire_exit(outgoing);
			}
		}

		DMCModeSnapshot *incoming = dmc_alloc_snapshot(new_mode, s_next_generation, new_owner);
		if (!incoming) {
			dmc_rollback_prepared_locked(src_state);
			return kDMCErrOutOfMemory;
		}
		s_next_generation++;

		s_current.store(incoming, std::memory_order_release);
		s_state = dmc_state_for_owner(new_owner);
		s_mode_switch_prepared = false;
		memset(&s_mode_switch_requested, 0, sizeof(s_mode_switch_requested));

		if (dmc_fire_enter(incoming, false) != kDMCNoErr) {
			dmc_fire_exit(incoming);
			s_current.store(outgoing, std::memory_order_release);
			s_state = src_state;
			if (outgoing) {
				(void)dmc_fire_enter(outgoing, true);
			}
			dmc_retire_snapshot(incoming, incoming->generation + 1);
			return kDMCErrSubscriberRejected;
		}

		dmc_retire_snapshot(outgoing, incoming->generation);
		return kDMCNoErr;
	});
}

int32_t dmc_set_active_owner(uint32_t owner)
{
	return dmc_locked(true, [&]() -> int32_t {
		if (owner != (uint32_t)kDMCOwnerQuickDraw && owner != (uint32_t)kDMCOwnerRAVE) {
			return kDMCErrInvalidOwner;
		}
		if (s_state == kDMCStateTransitioning) {
			return kDMCErrTransitionInProgress;
		}

		const DMCModeSnapshot *outgoing = s_current.load(std::memory_order_relaxed);
		if (!outgoing) {
			return kDMCErrNotInitialized;
		}
		if (outgoing->active_owner == owner && s_state == dmc_state_for_owner(owner)) {
			return kDMCNoErr;
		}

		DMCModeSnapshot *incoming = (DMCModeSnapshot *)calloc(1, sizeof(DMCModeSnapshot));
		if (!incoming) {
			return kDMCErrOutOfMemory;
		}
		*incoming = *outgoing;
		incoming->generation = s_next_generation++;
		incoming->active_owner = owner;

		s_current.store(incoming, std::memory_order_release);
		s_state = dmc_state_for_owner(owner);
		dmc_retire_snapshot(outgoing, incoming->generation);
		return kDMCNoErr;
	});
}
#endif // ENABLE_GFXACCEL
