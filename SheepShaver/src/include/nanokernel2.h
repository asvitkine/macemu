/*
 *  nanokernel2.h - Host-side NanoKernel 2 services for Mac OS 9.1 and later
 *
 *  SheepShaver (C) Christian Bauer and Marc Hellwig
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
