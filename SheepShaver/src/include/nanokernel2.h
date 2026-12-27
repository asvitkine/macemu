// nanokernel2.h - Host-side NanoKernel 2 services for Mac OS 9.1 and later
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef NANOKERNEL2_H
#define NANOKERNEL2_H

#include "emu_mode.h"

SS_NS_BEGIN

// Reserve memory; call once after PatchROM()
extern void NK2Init(void);

// Mac OS reset: forget all state, back to the plain ROM kernel behaviour
extern void NK2Reset(void);

// The System being booted needs NanoKernel 2 services (Mac OS 9.1 and later);
// called when its 'boot' 3 resource is loaded
extern void NK2Activate(void);
extern bool NK2Active(void);

// PowerPC `sc` instruction. Returns -1 if not handled (illegal instruction),
// a cr0 value (0..15) to set, or 16 to leave the CR alone.
extern int NK2Syscall(uint32 *gpr);

SS_NS_END

#endif
