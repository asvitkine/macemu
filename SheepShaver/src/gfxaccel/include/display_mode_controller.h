/*
 *  display_mode_controller.h - Authoritative owner of display-mode state.
 *
 *  (C) 2026 Sierra Burkhart (sierra760)
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 */

#ifndef DISPLAY_MODE_CONTROLLER_H
#define DISPLAY_MODE_CONTROLLER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum DMCError {
	kDMCNoErr                          = 0,
	kDMCErrNotInitialized              = -3001,
	kDMCErrAlreadyInitialized          = -3002,
	kDMCErrTransitionInProgress        = -3003,
	kDMCErrInvalidModeDesc             = -3004,
	kDMCErrInvalidOwner                = -3005,
	kDMCErrSubscriberRejected          = -3007,
	kDMCErrIllegalTransition           = -3009,
	kDMCErrReentrantRequest            = -3013,
	kDMCErrSubscriberNotFound          = -3014,
	kDMCErrSubscriberAlreadyRegistered = -3015,
	kDMCErrOutOfMemory                 = -3016
};

enum DMCOwner {
	kDMCOwnerQuickDraw = 0,
	kDMCOwnerRAVE      = 1
};

enum DMCState {
	kDMCStateQuiescent      = 0,
	kDMCStateQuickDrawOwner = 1,
	kDMCStateThreeDOwner    = 2,
	kDMCStateTransitioning  = 3
};

struct DMCModeDesc {
	uint32_t  width;
	uint32_t  height;
	uint32_t  depth;
	uint32_t  row_bytes;
	uint32_t  pitch;
	uint32_t  vbl_usec;
	uint32_t  screen_base_mac;
	void     *screen_base_host;
};

struct DMCModeSnapshot {
	uint32_t  generation;
	uint32_t  width;
	uint32_t  height;
	uint32_t  depth;
	uint32_t  row_bytes;
	uint32_t  pitch;
	uint32_t  vbl_usec;
	uint32_t  active_owner;
	uint32_t  screen_base_mac;
	void     *screen_base_host;
};

typedef int32_t (*DMCExitFn)(const struct DMCModeSnapshot *outgoing, void *ctx);
typedef int32_t (*DMCEnterFn)(const struct DMCModeSnapshot *incoming, void *ctx);

struct DMCSubscriber {
	const char *name;
	DMCExitFn   on_mode_exit;
	DMCEnterFn  on_mode_enter;
	void       *ctx;
};

int32_t dmc_create(const struct DMCModeDesc *initial_mode);
int32_t dmc_subscribe(const struct DMCSubscriber *sub);
int32_t dmc_unsubscribe(const char *name);
const struct DMCModeSnapshot *dmc_current_snapshot(void);
int32_t dmc_prepare_mode_switch(const struct DMCModeDesc *new_mode);
int32_t dmc_cancel_prepared_mode_switch(void);
int32_t dmc_request_mode_switch(const struct DMCModeDesc *new_mode);
int32_t dmc_set_active_owner(uint32_t owner);

#ifdef __cplusplus
}
#endif

#endif /* DISPLAY_MODE_CONTROLLER_H */
