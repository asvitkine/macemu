/*
 *  nanokernel2.cpp - Host-side NanoKernel 2 services for Mac OS 9.1 and later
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

/*
 *  SheepShaver runs the ROM's own (old style) nanokernel, patched, and stops
 *  the System file from replacing it. Up to Mac OS 9.0.4 that is enough. From
 *  9.1 on, the System loads MPLibrary during boot and requires it to start,
 *  and MPLibrary needs a version 2 kernel: version 2 info records in Kernel
 *  Data and kernel calls made with the PowerPC `sc` instruction.
 *
 *  This file provides those services on the host, enough for the Mac OS
 *  ("blue") task: there is one processor and one task. Multiprocessing tasks
 *  can be created but are never run, and waits from the blue task return at
 *  once (blue may not block on a real kernel either).
 *
 *  Register conventions follow the reverse-engineered NanoKernel sources
 *  (Elliot Nunn, powermac-rom/NanoKernel): call number in r0, status in r3,
 *  results in r4.. (per call).
 *
 *  Only active when the booting System needs it (see NK2Activate), so
 *  Mac OS 8.6 to 9.0.4 run exactly as before.
 */

#include "sysdeps.h"

#include <deque>
#include <map>

#include "cpu_emulation.h"
#include "main.h"
#include "thunks.h"
#include "nanokernel2.h"

#define DEBUG 0
#include "debug.h"

SS_NS_BEGIN


// Kernel Data locations
const uint32 NK_INFO_NANOKERNEL = KERNEL_DATA_BASE + 0xfe0;	// ptr, version.w, length.w
const uint32 NK_INFO_TABLE = KERNEL_DATA_BASE + 0xfc8;		// ProcessorState .. SystemInfo, 8 bytes each
const uint32 EDP_BASE = KERNEL_DATA_BASE + 0x1000;			// 68k emulator data page
const uint32 EDP_FE13_SLOT = EDP_BASE + 0x9ac;				// vector of the FE13 emulator opcode

// NanoKernelInfo v2 layout
const uint32 NKI_V1_SIZE = 0x100;
const uint32 NKI_V2_SIZE = 0x160;
const uint32 NKI_BLUE_PROCESS = 0x100;
const uint32 NKI_BLUE_TASK = 0x104;
const uint32 NKI_PAGE_QUEUE = 0x108;
const uint32 NKI_TASK_COUNT = 0x10c;

// Fixed IDs
const uint32 BLUE_PROCESS_ID = 1;	// MPLibrary checks this
const uint32 BLUE_TASK_ID = 2;
const uint32 PAGE_QUEUE_ID = 3;
const uint32 RAM_AREA_ID = 4;		// the one area: all of Mac RAM
const uint32 FIRST_ID = 0x100;

// Status codes
const int32 noErr = 0;
const int32 paramErr = -50;
const int32 kMPCallBad = -4;
const int32 kMPInsufficientResourcesErr = -29298;
const int32 kMPInvalidIDErr = -29299;
const int32 kMPTimeoutErr = -29296;
const int32 kMPBlueBlockingErr = -29293;

enum ObjClass { OBJ_PROCESS, OBJ_TASK, OBJ_QUEUE, OBJ_SEMAPHORE, OBJ_CRITREGION, OBJ_EVENT, OBJ_NOTIFICATION, OBJ_TIMER, OBJ_OTHER };

struct Message {
	uint32 w1, w2, w3;
};

struct Object {
	ObjClass cls;
	uint32 label;					// tasks: SomeLabelField (MPCall 63)
	uint32 value, max;				// semaphores (MPSemaphoreCount is UInt32)
	uint32 flags;					// events
	uint32 owner;					// critical regions: entry count
	std::deque<Message> messages;	// queues
	Object(ObjClass c = OBJ_OTHER) : cls(c), label(0), value(0), max(0), flags(0), owner(0) {}
};

static bool active = false;
static uint32 info_v2 = 0;			// v2 NanoKernelInfo record (SheepMem)
static uint32 fe13_thunk = 0;		// PowerPC code for the FE13 slot (SheepMem), 0 if unusable
static uint32 next_id = FIRST_ID;
static std::map<uint32, Object> objects;
static bool warned[256];
static uint32 saved_info[2];		// v1 NanoKernelInfo pointer, version and length
static uint32 saved_fe13;			// and the FE13 slot, put back by NK2Reset


// FE13 is the 68k "return to PowerPC" opcode of the 9.1+ MixedMode. Its switch
// frames are the same as the older FE02 ones, so the FE13 slot gets a thunk
// that does what the emulator's FE02 opcode entry does.
static uint32 make_fe13_thunk(void)
{
	const uint32 tbl = 0x380000 + 0xfe02 * 8;		// emulator opcode table entry for FE02
	uint32 w0 = ntohl(*(uint32 *)(ROMBaseHost + tbl));
	uint32 w1 = ntohl(*(uint32 *)(ROMBaseHost + tbl + 4));
	if ((w0 & 0xffff0000) != 0x809f0000 || (w1 & 0xfc000003) != 0x48000000) {
		D(bug("NK2: unexpected FE02 entry %08x %08x\n", w0, w1));
		return 0;
	}
	int32 disp = w1 & 0x03fffffc;
	if (disp & 0x02000000)
		disp -= 0x04000000;
	uint32 target = tbl + 4 + disp;				// ROM offset of the FE02 handler
	if (target < ROM_SIZE - 0x100000 || target >= ROM_SIZE) {
		return 0;
	}
	// The emulator runs from the copy of the ROM's last MB placed after the ROM
	uint32 run = ROMBase + ROM_SIZE + (target - (ROM_SIZE - 0x100000));

	uint32 th = SheepMem::ReserveProc(5 * 4);
	WriteMacInt32(th + 0, w0);						// lwz r4,disp(r31)
	WriteMacInt32(th + 4, 0x3ca00000 | (run >> 16));		// lis r5,hi
	WriteMacInt32(th + 8, 0x60a50000 | (run & 0xffff));	// ori r5,r5,lo
	WriteMacInt32(th + 12, 0x7ca903a6);				// mtctr r5
	WriteMacInt32(th + 16, 0x4e800420);				// bctr
	return th;
}

void NK2Init(void)
{
	info_v2 = SheepMem::Reserve(NKI_V2_SIZE);
	fe13_thunk = make_fe13_thunk();
	NK2Reset();
}

void NK2Reset(void)
{
	// A restart may boot a System older than 9.1: give it back the v1 kernel
	// it saw at cold boot, or its libraries take the v2 paths and make kernel
	// calls that are no longer answered
	if (active) {
		WriteMacInt32(NK_INFO_NANOKERNEL, saved_info[0]);
		WriteMacInt32(NK_INFO_NANOKERNEL + 4, saved_info[1]);
		if (fe13_thunk)
			WriteMacInt32(EDP_FE13_SLOT, saved_fe13);
	}
	active = false;
	objects.clear();
	next_id = FIRST_ID;
	memset(warned, 0, sizeof(warned));
}

bool NK2Active(void)
{
	return active;
}

void NK2Activate(void)
{
	// CheckLoad remains hooked for the whole session; ignore later 'boot' 3
	// loads (e.g. installers or ResEdit) so we don't wipe live MP objects.
	if (active) {
		return;
	}
	NK2Reset();

	saved_info[0] = ReadMacInt32(NK_INFO_NANOKERNEL);
	saved_info[1] = ReadMacInt32(NK_INFO_NANOKERNEL + 4);
	saved_fe13 = ReadMacInt32(EDP_FE13_SLOT);

	// v2 NanoKernelInfo: the v1 counters plus the new fields
	uint32 old = ReadMacInt32(NK_INFO_NANOKERNEL);
	Mac_memset(info_v2, 0, NKI_V2_SIZE);
	if (old)
		for (uint32 i = 0; i < NKI_V1_SIZE; i += 4)
			WriteMacInt32(info_v2 + i, ReadMacInt32(old + i));
	WriteMacInt32(info_v2 + NKI_BLUE_PROCESS, BLUE_PROCESS_ID);
	WriteMacInt32(info_v2 + NKI_BLUE_TASK, BLUE_TASK_ID);
	WriteMacInt32(info_v2 + NKI_PAGE_QUEUE, PAGE_QUEUE_ID);
	WriteMacInt32(info_v2 + NKI_TASK_COUNT, 1);
	WriteMacInt32(NK_INFO_NANOKERNEL, info_v2);
	WriteMacInt16(NK_INFO_NANOKERNEL + 4, 0x0200);
	WriteMacInt16(NK_INFO_NANOKERNEL + 6, NKI_V2_SIZE);

	objects[BLUE_PROCESS_ID] = Object(OBJ_PROCESS);
	objects[BLUE_TASK_ID] = Object(OBJ_TASK);
	objects[PAGE_QUEUE_ID] = Object(OBJ_QUEUE);

	if (fe13_thunk)
		WriteMacInt32(EDP_FE13_SLOT, fe13_thunk);

	active = true;
	D(bug("NK2: active, NanoKernelInfo v2 at %08x, FE13 thunk %08x\n", info_v2, fe13_thunk));
}


static uint32 new_id(ObjClass cls)
{
	uint32 id = next_id++;
	objects[id] = Object(cls);
	return id;
}

static Object *lookup(uint32 id, ObjClass cls)
{
	std::map<uint32, Object>::iterator it = objects.find(id);
	if (it == objects.end() || it->second.cls != cls)
		return NULL;
	return &it->second;
}

static int32 delete_obj(uint32 id, ObjClass cls)
{
	if (!lookup(id, cls) || id < FIRST_ID)
		return kMPInvalidIDErr;
	objects.erase(id);
	return noErr;
}

// What a wait from the blue task returns when it can't be satisfied
static int32 no_wait(uint32 timeout)
{
	return timeout == 0 ? kMPTimeoutErr : kMPBlueBlockingErr;
}


int NK2Syscall(uint32 *gpr)
{
	if (!active)
		return -1;

	uint32 call = gpr[0];

	// Negative numbers are fast paths that only touch r0 and cr0
	switch (call) {
	case 0xffffffff:	// is the current task blue? (cr0.eq if not)
		gpr[0] = 0x00010000;
		return 4;		// gt
	case 0xfffffffe:	// current task's label in r0, cr0 as above
		gpr[0] = objects[BLUE_TASK_ID].label;
		return 4;
	case 0xfffffffd:	// back to supervisor after instruction emulation: nothing to do here
		return 16;
	}

	int32 status = noErr;
	Object *o;

	switch (call) {
	case 0:				// give a page to the kernel pool
	case 1:
	case 2:				// MPRegisterCpuPlugin
		break;
	case 3:				// MPProcessors
		status = 1;
		break;

	// Processes
	case 4:				// MPCreateProcess -> r5
		gpr[5] = new_id(OBJ_PROCESS);
		break;
	case 5:				// MPTerminateProcess
		status = lookup(gpr[3], OBJ_PROCESS) ? noErr : kMPInvalidIDErr;
		break;
	case 6:				// MPDeleteProcess
		status = delete_obj(gpr[3], OBJ_PROCESS);
		break;

	// Tasks (created but never run)
	case 7:				// create task -> r10
		if (!lookup(gpr[3], OBJ_PROCESS))
			status = kMPInvalidIDErr;
		else
			gpr[10] = new_id(OBJ_TASK);
		break;
	case 8:				// task setup
		break;
	case 9:				// task control
	case 10:
		status = lookup(gpr[3], OBJ_TASK) ? noErr : kMPInvalidIDErr;
		break;
	case 11:			// MPIsTaskBlue: 1 if the task (0 = current) is blue
		status = (gpr[3] == 0 || gpr[3] == BLUE_TASK_ID) ? 1 : 0;
		break;
	case 12:			// current task ID in r3, its label in r4
		gpr[4] = objects[BLUE_TASK_ID].label;
		gpr[3] = BLUE_TASK_ID;
		return 16;
	case 13:			// MPYieldWithHint
	case 14:			// MPSetTaskWeight
		break;
	case 63:			// set task label
		if ((o = lookup(gpr[3], OBJ_TASK)) != NULL)
			o->label = gpr[4];
		else
			status = kMPInvalidIDErr;
		break;
	case 99:			// MPSetBlueProcessID
	case 114:			// MPSetTaskCPU
	case 126:			// KCSetTaskType
		break;
	case 116:			// MPGetNextIDOwnedByProcess: nothing to iterate over
	case 37:			// MPGetNextID
		status = kMPInvalidIDErr;
		break;

	// Queues
	case 15:			// MPCreateQueue -> r4
		gpr[4] = new_id(OBJ_QUEUE);
		break;
	case 16:			// MPDeleteQueue
		status = delete_obj(gpr[3], OBJ_QUEUE);
		break;
	case 17:			// MPNotifyQueue(id, w1, w2, w3)
		if ((o = lookup(gpr[3], OBJ_QUEUE)) != NULL) {
			Message m = {gpr[4], gpr[5], gpr[6]};
			o->messages.push_back(m);
		} else
			status = kMPInvalidIDErr;
		break;
	case 18:			// MPWaitOnQueue(id, ..., timeout r7) -> r4..r6
		if ((o = lookup(gpr[3], OBJ_QUEUE)) == NULL)
			status = kMPInvalidIDErr;
		else if (o->messages.empty())
			status = no_wait(gpr[7]);
		else {
			gpr[4] = o->messages.front().w1;
			gpr[5] = o->messages.front().w2;
			gpr[6] = o->messages.front().w3;
			o->messages.pop_front();
		}
		break;
	case 19:			// MPQueryQueue -> r4 message count
		if ((o = lookup(gpr[3], OBJ_QUEUE)) != NULL)
			gpr[4] = (uint32)o->messages.size();
		else
			status = kMPInvalidIDErr;
		break;
	case 39:			// MPSetQueueReserve
		status = lookup(gpr[3], OBJ_QUEUE) ? noErr : kMPInvalidIDErr;
		break;

	// Semaphores
	case 20:			// MPCreateSemaphore(max, initial) -> r5
		if (gpr[4] > gpr[3])
			status = kMPInsufficientResourcesErr;
		else {
			gpr[5] = new_id(OBJ_SEMAPHORE);
			o = lookup(gpr[5], OBJ_SEMAPHORE);
			o->max = gpr[3];
			o->value = gpr[4];
		}
		break;
	case 21:			// MPDeleteSemaphore
		status = delete_obj(gpr[3], OBJ_SEMAPHORE);
		break;
	case 22:			// MPSignalSemaphore
		if ((o = lookup(gpr[3], OBJ_SEMAPHORE)) == NULL)
			status = kMPInvalidIDErr;
		else if (o->value >= o->max)
			status = kMPInsufficientResourcesErr;
		else
			o->value++;
		break;
	case 23:			// MPWaitOnSemaphore(id, timeout)
		if ((o = lookup(gpr[3], OBJ_SEMAPHORE)) == NULL)
			status = kMPInvalidIDErr;
		else if (o->value > 0)
			o->value--;
		else
			status = no_wait(gpr[4]);
		break;
	case 24:			// MPQuerySemaphore -> r4
		if ((o = lookup(gpr[3], OBJ_SEMAPHORE)) != NULL)
			gpr[4] = o->value;
		else
			status = kMPInvalidIDErr;
		break;

	// Critical regions: one task, so entering always succeeds
	case 25:			// MPCreateCriticalRegion -> r4
		gpr[4] = new_id(OBJ_CRITREGION);
		break;
	case 26:			// MPDeleteCriticalRegion
		status = delete_obj(gpr[3], OBJ_CRITREGION);
		break;
	case 27:			// MPEnterCriticalRegion
		if ((o = lookup(gpr[3], OBJ_CRITREGION)) != NULL)
			o->owner++;
		else
			status = kMPInvalidIDErr;
		break;
	case 28:			// MPExitCriticalRegion
		if ((o = lookup(gpr[3], OBJ_CRITREGION)) != NULL && o->owner > 0)
			o->owner--;
		else
			status = kMPInvalidIDErr;
		break;
	case 29:			// MPQueryCriticalRegion
		status = lookup(gpr[3], OBJ_CRITREGION) ? noErr : kMPInvalidIDErr;
		break;

	// Timers and delays (no time passes for the blue task here)
	case 40:			// NKCreateTimer -> r4
		gpr[4] = new_id(OBJ_TIMER);
		break;
	case 41:			// NKDeleteTimer
		status = delete_obj(gpr[3], OBJ_TIMER);
		break;
	case 30:			// NKSetTimerNotify
	case 31:			// MPArmTimer
	case 32:			// MPCancelTimer
	case 33:			// MPDelayUntil
	case 55:			// MPDelayUntilSys
		break;

	// Events
	case 49:			// MPCreateEvent -> r4
		gpr[4] = new_id(OBJ_EVENT);
		break;
	case 50:			// MPDeleteEvent
		status = delete_obj(gpr[3], OBJ_EVENT);
		break;
	case 51:			// MPSetEvent(id, flags)
		if ((o = lookup(gpr[3], OBJ_EVENT)) != NULL)
			o->flags |= gpr[4];
		else
			status = kMPInvalidIDErr;
		break;
	case 52:			// MPWaitForEvent(id, ..., timeout) -> r4 flags
		if ((o = lookup(gpr[3], OBJ_EVENT)) == NULL)
			status = kMPInvalidIDErr;
		else if (o->flags == 0)
			status = no_wait(gpr[5]);
		else {
			gpr[4] = o->flags;
			o->flags = 0;
		}
		break;
	case 53:			// MPQueryEvent
		status = lookup(gpr[3], OBJ_EVENT) ? noErr : kMPInvalidIDErr;
		break;
	case 54:			// MPSetSWIEvent
		break;

	// Notifications
	case 64:			// MPCreateNotification -> r4
		gpr[4] = new_id(OBJ_NOTIFICATION);
		break;
	case 65:			// MPDeleteNotification
		status = delete_obj(gpr[3], OBJ_NOTIFICATION);
		break;
	case 66:			// MPModifyNotification
	case 67:			// MPCauseNotification
		status = lookup(gpr[3], OBJ_NOTIFICATION) ? noErr : kMPInvalidIDErr;
		break;

	// Exceptions and debugging
	case 56:			// MPSetExceptionHandler
	case 59:
	case 132:			// NKSetClockDriftCorrection
		break;

	// Memory: no virtual memory, all of RAM is one area
	case 77:			// MPSetAreaBackingProvider
		break;
	case 80:			// MPGetAreaFromAddress(space, address) -> r5
		gpr[5] = RAM_AREA_ID;
		break;

	// Info records
	case 107: {			// NKLocateInfoRecord(selector) -> r4 ptr, r5 version, r6 length
		uint32 sel = gpr[3];
		if (sel >= 2 && sel <= 7) {
			uint32 slot = NK_INFO_TABLE + (7 - sel) * 8;
			gpr[4] = ReadMacInt32(slot);
			gpr[5] = ReadMacInt16(slot + 4);
			gpr[6] = ReadMacInt16(slot + 6);
		} else
			status = paramErr;
		break;
	}

	default:
		if (call < 256 && !warned[call]) {
			warned[call] = true;
			D(bug("NK2: unimplemented MP call %u (r3=%08x r4=%08x)\n", call, gpr[3], gpr[4]));
		}
		status = kMPCallBad;
		break;
	}

	gpr[3] = status;
	return 16;
}

SS_NS_END
