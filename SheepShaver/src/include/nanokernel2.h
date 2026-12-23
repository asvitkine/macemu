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

// Saved architectural PPC state for NanoKernel 2 MP task context switches.
// Kept self-contained (POD) so nanokernel2.{h,cpp} has no kpx_cpu header deps.
struct alignas(16) NK2CpuState {
	uint32 gpr[32];
	uint64 fpr[32];
	uint32 vr[32][4];
	uint32 cr;
	uint32 xer;
	uint32 vscr;
	uint32 vrsave;
	uint32 fpscr;
	uint32 lr;
	uint32 ctr;
	uint32 pc;
};

// Bridge passed from kpx_cpu into NK2 calls so non-switching syscalls avoid
// copying full FP/AltiVec state, while context switches save/restore all regs.
struct NK2CpuBridge {
	void *cpu;
	uint32 *gpr;
	uint32 (*get_cr)(void *cpu);
	void (*set_cr0)(void *cpu, uint32 cr0);
	uint32 (*get_pc)(void *cpu);
	void (*set_pc)(void *cpu, uint32 pc);
	void (*save_state)(void *cpu, NK2CpuState *dst);
	void (*restore_state)(void *cpu, const NK2CpuState *src);
};

// Reserve memory; call once after PatchROM()
extern void NK2Init(void);

// Mac OS reset: forget all state, back to the plain ROM kernel behaviour
extern void NK2Reset(void);

// The System being booted needs NanoKernel 2 services (Mac OS 9.1 and later);
// called when its 'boot' 3 resource is loaded
extern void NK2Activate(void);
extern bool NK2Active(void);

// PowerPC `sc` instruction. Returns false if NK2 is inactive (illegal insn).
// When returning true, NK2Syscall has already advanced/switched PC and CR0.
extern bool NK2Syscall(const NK2CpuBridge *bridge, uint64 now_tb, bool can_switch);

// Scheduler hooks called from kpx_cpu::check_spcflags() (at execute_depth == 1)
extern bool NK2IsBlueCurrent(void);
extern void NK2SwitchToBlue(const NK2CpuBridge *bridge);
extern void NK2PreemptTick(const NK2CpuBridge *bridge, bool allow_rotate_blue);

// Thread-safe (atomic) query for tick_func: true when >= 1 MP task is active
extern bool NK2HasActiveMPTasks(void);

// Emulator-thread queries/hooks for OP_IDLE_TIME and tick_func
extern bool NK2HasRunnableMPTask(void);
extern void NK2YieldFromIdle(void);
extern void NK2TriggerPreempt(void);

SS_NS_END

#endif
