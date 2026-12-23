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
 *  This file provides those services on the host, including a single-host-thread,
 *  preemptively time-sliced MP task scheduler for tasks created via MPCreateTask:
 *  - There is one virtual processor; MP tasks run on the same emulator thread
 *    as the Mac OS ("blue") task, avoiding host-thread races against kpx_cpu
 *    and Mac memory.
 *  - Waits from the blue task return immediately (as on a real kernel), so the
 *    blue task is always runnable and never deadlocks.
 *  - Non-blue MP tasks can block on queues, semaphores, critical regions,
 *    events, and delays, and are time-sliced via SPCFLAG_NK2_PREEMPT.
 *
 *  Register conventions follow the reverse-engineered NanoKernel sources
 *  (Elliot Nunn, powermac-rom/NanoKernel): call number in r0, status in r3,
 *  results in r4.. (per call).
 *
 *  Only active when the booting System needs it (see NK2Activate), so
 *  Mac OS 8.6 to 9.0.4 run exactly as before.
 */

#include "sysdeps.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <string.h>

#include "cpu_emulation.h"
#include "macos_util.h"
#include "main.h"
#include "thunks.h"
#include "timer.h"
#include "xlowmem.h"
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

// NanoKernel / Multiprocessing Services status codes
const int32 kMPCallBad = -4;
const int32 kMPInvalidIDErr = -29299;
const int32 kMPInsufficientResourcesErr = -29298;
const int32 kMPTimeoutErr = -29296;
const int32 kMPDeletedErr = -29295;
const int32 kMPBlueBlockingErr = -29293;

// Scheduler timeslice parameters (microseconds)
const uint64 BASE_QUANTUM_USEC = 4000;
const uint64 MIN_QUANTUM_USEC = 2000;
const uint64 MAX_QUANTUM_USEC = 16000;

enum ObjClass {
	OBJ_PROCESS,
	OBJ_TASK,
	OBJ_QUEUE,
	OBJ_SEMAPHORE,
	OBJ_CRITREGION,
	OBJ_EVENT,
	OBJ_NOTIFICATION,
	OBJ_TIMER,
	OBJ_OTHER
};

enum TaskState {
	TASK_SUSPENDED,
	TASK_READY,
	TASK_RUNNING,
	TASK_BLOCKED_QUEUE,
	TASK_BLOCKED_SEMAPHORE,
	TASK_BLOCKED_EVENT,
	TASK_BLOCKED_CRITREGION,
	TASK_BLOCKED_DELAY,
	TASK_TERMINATED
};

struct Message {
	uint32 w1, w2, w3;
};

struct Object {
	ObjClass cls;

	// Tasks (OBJ_TASK)
	uint32 process_id;
	TaskState state;
	bool aborted;
	uint32 label;					// SomeLabelField (MPCall 63 / sc -2)
	uint32 weight;					// 1..10000, default 100 (MPCall 14)
	uint32 run_mode;				// saved XLM_RUN_MODE
	uint32 wait_obj_id;				// object ID currently blocked on
	bool has_deadline;
	uint64 deadline_usec;
	uint64 slice_start_usec;
	uint32 term_queue;				// termination QueueID (MPCall 7 r4)
	uint32 term_param1;				// termination param 1 (MPCall 8 r6)
	uint32 term_param2;				// termination param 2 (MPCall 8 r7)
	NK2CpuState ctx;

	// Semaphores (OBJ_SEMAPHORE)
	uint32 value, max;				// MPSemaphoreCount is UInt32

	// Events (OBJ_EVENT)
	uint32 flags;

	// Critical regions (OBJ_CRITREGION)
	uint32 owner_task;
	uint32 nest_count;

	// Queues (OBJ_QUEUE)
	std::deque<Message> messages;

	// Waiter FIFO (OBJ_QUEUE, OBJ_SEMAPHORE, OBJ_EVENT, OBJ_CRITREGION)
	std::deque<uint32> waiters;

	// Notifications (OBJ_NOTIFICATION)
	uint32 notify_queue_id;
	uint32 notify_w1, notify_w2, notify_w3;
	uint32 notify_sem_id;
	uint32 notify_event_id;
	uint32 notify_event_flags;

	Object(ObjClass c = OBJ_OTHER)
		: cls(c),
		  process_id(0),
		  state(TASK_SUSPENDED),
		  aborted(false),
		  label(0),
		  weight(100),
		  run_mode(MODE_NATIVE),
		  wait_obj_id(0),
		  has_deadline(false),
		  deadline_usec(0),
		  slice_start_usec(0),
		  term_queue(0),
		  term_param1(0),
		  term_param2(0),
		  value(0),
		  max(0),
		  flags(0),
		  owner_task(0),
		  nest_count(0),
		  notify_queue_id(0),
		  notify_w1(0),
		  notify_w2(0),
		  notify_w3(0),
		  notify_sem_id(0),
		  notify_event_id(0),
		  notify_event_flags(0)
	{
		memset(&ctx, 0, sizeof(ctx));
	}
};

static bool active = false;
static uint32 info_v2 = 0;			// v2 NanoKernelInfo record (SheepMem)
static uint32 fe13_thunk = 0;		// PowerPC code for the FE13 slot (SheepMem), 0 if unusable
static uint32 next_id = FIRST_ID;
static std::map<uint32, Object> objects;
static bool warned[256];
static uint32 saved_info[2];		// v1 NanoKernelInfo pointer, version and length
static uint32 saved_fe13;			// and the FE13 slot, put back by NK2Reset

// Scheduler state (emulator thread, except active_mp_task_count which tick_func reads)
static uint32 current_task_id = BLUE_TASK_ID;
static std::deque<uint32> ready_queue;
static std::atomic<uint32> active_mp_task_count(0);
static bool blue_idle_yield = false;
static uint32 live_task_count = 1;


#if !EMULATED_PPC
void NK2TriggerPreempt(void)
{
}
#endif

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
	if (disp & 0x02000000) {
		disp -= 0x04000000;
	}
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

static uint32 new_id(ObjClass cls)
{
	uint32 id = next_id++;
	if (next_id < FIRST_ID) {
		next_id = FIRST_ID;
	}
	objects[id] = Object(cls);
	return id;
}

static Object *lookup(uint32 id, ObjClass cls)
{
	std::map<uint32, Object>::iterator it = objects.find(id);
	if (it == objects.end() || it->second.cls != cls) {
		return NULL;
	}
	return &it->second;
}

static void remove_from_deque(std::deque<uint32> &dq, uint32 id)
{
	dq.erase(std::remove(dq.begin(), dq.end(), id), dq.end());
}

static void update_task_count_info(void)
{
	if (active && info_v2 != 0) {
		WriteMacInt32(info_v2 + NKI_TASK_COUNT, live_task_count);
	}
}

static void recompute_active_mp_count(void)
{
	uint32 count = 0;
	for (std::map<uint32, Object>::const_iterator it = objects.begin(); it != objects.end(); ++it) {
		if (it->second.cls == OBJ_TASK && it->first != BLUE_TASK_ID &&
			it->second.state != TASK_SUSPENDED && it->second.state != TASK_TERMINATED) {
			count++;
		}
	}
	active_mp_task_count.store(count, std::memory_order_relaxed);
}

static void enqueue_ready(uint32 id, Object *t)
{
	t->state = TASK_READY;
	t->wait_obj_id = 0;
	t->has_deadline = false;
	remove_from_deque(ready_queue, id);
	ready_queue.push_back(id);
}

// Compute duration deadline from Mac OS Duration encoding (NKTimers.s:886-910)
static void set_duration_deadline(Object *t, uint32 timeout)
{
	if (timeout == 0x7fffffff) {
		t->has_deadline = false;
		t->deadline_usec = 0;
		return;
	}
	uint64 now = GetTicks_usec();
	int32 dur = (int32)timeout;
	uint64 delta = (dur > 0) ? ((uint64)dur * 1000ULL) : (uint64)(-(int64)dur);
	t->has_deadline = true;
	t->deadline_usec = now + delta;
}

// Compute (a * b) / c without overflowing 64-bit intermediate
static uint64 nk2_muldiv64(uint64 a, uint32 b, uint32 c)
{
	if (c == 0) {
		return 0;
	}
	uint64 hi = (a >> 32) * (uint64)b;
	uint64 lo = (a & 0xffffffffULL) * (uint64)b;
	hi += (lo >> 32);
	uint64 q_hi = hi / c;
	uint64 rem = hi % c;
	uint64 q_lo = ((rem << 32) + (lo & 0xffffffffULL)) / c;
	return (q_hi << 32) | q_lo;
}

static uint64 task_quantum_usec(const Object *t)
{
	uint64 q = (BASE_QUANTUM_USEC * (uint64)t->weight) / 100ULL;
	if (q < MIN_QUANTUM_USEC) {
		return MIN_QUANTUM_USEC;
	}
	if (q > MAX_QUANTUM_USEC) {
		return MAX_QUANTUM_USEC;
	}
	return q;
}

static bool can_preempt_blue(const NK2CpuBridge *bridge)
{
	uint32 run_mode = ReadMacInt32(XLM_RUN_MODE);
	if (run_mode == MODE_EMUL_OP) {
		return false;
	}
	if ((int32)ReadMacInt32(XLM_IRQ_NEST) > 0) {
		return false;
	}
	if (bridge->gpr[1] == KernelDataAddr) {
		return false;
	}
	if (run_mode == MODE_68K && (bridge->gpr[25] & 7) != 0) {
		return false;
	}
	return true;
}

// Switch CPU context from current_task_id to next_id.
// Caller must already have updated outgoing task's state (e.g. READY, BLOCKED_*, TERMINATED)
// and removed next_id from ready_queue.
static void switch_to_task(const NK2CpuBridge *bridge, uint32 next_id)
{
	if (next_id == current_task_id) {
		Object *cur = lookup(current_task_id, OBJ_TASK);
		if (cur) {
			cur->state = TASK_RUNNING;
			cur->slice_start_usec = GetTicks_usec();
		}
		return;
	}

	Object *out_task = lookup(current_task_id, OBJ_TASK);
	Object *in_task = lookup(next_id, OBJ_TASK);
	if (!in_task) {
		in_task = lookup(BLUE_TASK_ID, OBJ_TASK);
		next_id = BLUE_TASK_ID;
		if (!in_task) {
			return;
		}
	}

	if (out_task && out_task->state != TASK_TERMINATED) {
		bridge->save_state(bridge->cpu, &out_task->ctx);
		if (current_task_id == BLUE_TASK_ID) {
			out_task->run_mode = ReadMacInt32(XLM_RUN_MODE);
		}
	}

	current_task_id = next_id;
	in_task->state = TASK_RUNNING;
	in_task->slice_start_usec = GetTicks_usec();

	if (next_id == BLUE_TASK_ID) {
		WriteMacInt32(XLM_RUN_MODE, in_task->run_mode);
	} else {
		WriteMacInt32(XLM_RUN_MODE, MODE_NATIVE);
	}

	bridge->restore_state(bridge->cpu, &in_task->ctx);
}

// Pick the next runnable task from ready_queue (falling back to Blue).
static uint32 pop_next_runnable_task(void)
{
	while (!ready_queue.empty()) {
		uint32 id = ready_queue.front();
		ready_queue.pop_front();
		Object *t = lookup(id, OBJ_TASK);
		if (t && t->state == TASK_READY && !t->aborted) {
			return id;
		}
	}
	return BLUE_TASK_ID;
}

// Wake all tasks whose timeout or MPDelayUntil deadline has expired.
static void wake_expired_tasks(uint64 now_usec)
{
	for (std::map<uint32, Object>::iterator it = objects.begin(); it != objects.end(); ++it) {
		Object &t = it->second;
		if (t.cls != OBJ_TASK || !t.has_deadline || now_usec < t.deadline_usec) {
			continue;
		}
		if (t.state == TASK_BLOCKED_DELAY) {
			t.ctx.gpr[3] = noErr;
			enqueue_ready(it->first, &t);
		} else if (t.state == TASK_BLOCKED_QUEUE ||
				   t.state == TASK_BLOCKED_SEMAPHORE ||
				   t.state == TASK_BLOCKED_EVENT ||
				   t.state == TASK_BLOCKED_CRITREGION) {
			std::map<uint32, Object>::iterator oit = objects.find(t.wait_obj_id);
			if (oit != objects.end()) {
				remove_from_deque(oit->second.waiters, it->first);
			}
			t.ctx.gpr[3] = kMPTimeoutErr;
			enqueue_ready(it->first, &t);
		}
	}
}

// Wake all waiters on a deleted synchronization object with kMPDeletedErr.
static void wake_waiters_deleted(uint32 id, Object *o)
{
	while (!o->waiters.empty()) {
		uint32 tid = o->waiters.front();
		o->waiters.pop_front();
		Object *t = lookup(tid, OBJ_TASK);
		if (t && !t->aborted && t->wait_obj_id == id) {
			t->ctx.gpr[3] = kMPDeletedErr;
			enqueue_ready(tid, t);
		}
	}
}

// Pop the first live blocked waiter from an object's waiter FIFO.
static Object *pop_live_waiter(Object *o, TaskState expected_state, uint32 *out_tid)
{
	while (!o->waiters.empty()) {
		uint32 tid = o->waiters.front();
		o->waiters.pop_front();
		Object *t = lookup(tid, OBJ_TASK);
		if (t && t->state == expected_state && !t->aborted) {
			*out_tid = tid;
			return t;
		}
	}
	return NULL;
}

static int32 notify_queue_internal(uint32 qid, uint32 w1, uint32 w2, uint32 w3)
{
	Object *o = lookup(qid, OBJ_QUEUE);
	if (!o) {
		return kMPInvalidIDErr;
	}
	uint32 tid = 0;
	Object *waiter = pop_live_waiter(o, TASK_BLOCKED_QUEUE, &tid);
	if (waiter) {
		// Direct hand-off: write message words into waiter's saved regs
		waiter->ctx.gpr[3] = noErr;
		waiter->ctx.gpr[4] = w1;
		waiter->ctx.gpr[5] = w2;
		waiter->ctx.gpr[6] = w3;
		enqueue_ready(tid, waiter);
	} else {
		Message m = { w1, w2, w3 };
		o->messages.push_back(m);
	}
	return noErr;
}

static int32 signal_semaphore_internal(uint32 sid)
{
	Object *o = lookup(sid, OBJ_SEMAPHORE);
	if (!o) {
		return kMPInvalidIDErr;
	}
	uint32 tid = 0;
	Object *waiter = pop_live_waiter(o, TASK_BLOCKED_SEMAPHORE, &tid);
	if (waiter) {
		waiter->ctx.gpr[3] = noErr;
		enqueue_ready(tid, waiter);
		return noErr;
	}
	if (o->value >= o->max) {
		return kMPInsufficientResourcesErr;
	}
	o->value++;
	return noErr;
}

static int32 set_event_internal(uint32 eid, uint32 flags)
{
	Object *o = lookup(eid, OBJ_EVENT);
	if (!o) {
		return kMPInvalidIDErr;
	}
	o->flags |= flags;
	if (o->flags != 0) {
		uint32 tid = 0;
		Object *waiter = pop_live_waiter(o, TASK_BLOCKED_EVENT, &tid);
		if (waiter) {
			waiter->ctx.gpr[3] = noErr;
			waiter->ctx.gpr[4] = o->flags;
			o->flags = 0;
			enqueue_ready(tid, waiter);
		}
	}
	return noErr;
}

static void release_critregion_ownership(Object *cr)
{
	uint32 tid = 0;
	Object *waiter = pop_live_waiter(cr, TASK_BLOCKED_CRITREGION, &tid);
	if (waiter) {
		cr->owner_task = tid;
		cr->nest_count = 1;
		waiter->ctx.gpr[3] = noErr;
		enqueue_ready(tid, waiter);
	} else {
		cr->owner_task = 0;
		cr->nest_count = 0;
	}
}

static int32 terminate_task_internal(uint32 tid, uint32 term_status, const NK2CpuBridge *bridge, bool can_switch)
{
	if (tid == BLUE_TASK_ID) {
		return kMPInvalidIDErr;
	}
	Object *t = lookup(tid, OBJ_TASK);
	if (!t) {
		return kMPInvalidIDErr;
	}
	if (t->aborted) {
		return kMPInsufficientResourcesErr;
	}

	// Unlink from ready queue or wait queue
	remove_from_deque(ready_queue, tid);
	if (t->wait_obj_id != 0) {
		std::map<uint32, Object>::iterator oit = objects.find(t->wait_obj_id);
		if (oit != objects.end()) {
			remove_from_deque(oit->second.waiters, tid);
		}
		t->wait_obj_id = 0;
	}

	// Release any critical regions owned by this task
	for (std::map<uint32, Object>::iterator it = objects.begin(); it != objects.end(); ++it) {
		if (it->second.cls == OBJ_CRITREGION && it->second.owner_task == tid) {
			release_critregion_ownership(&it->second);
		}
	}

	t->aborted = true;
	t->state = TASK_TERMINATED;
	t->has_deadline = false;
	recompute_active_mp_count();

	// Post termination notification if configured (NKTasks.s:455-480)
	if (t->term_queue != 0) {
		notify_queue_internal(t->term_queue, t->term_param1, t->term_param2, term_status);
		t->term_queue = 0;
	}

	// Self-termination: switch immediately to next runnable task
	if (tid == current_task_id) {
		if (bridge && can_switch) {
			uint32 next = pop_next_runnable_task();
			switch_to_task(bridge, next);
		} else {
			NK2TriggerPreempt();
		}
	}
	return noErr;
}

static int32 delete_obj(uint32 id, ObjClass cls)
{
	Object *o = lookup(id, cls);
	if (!o || id < FIRST_ID) {
		return kMPInvalidIDErr;
	}
	if (cls == OBJ_QUEUE || cls == OBJ_SEMAPHORE || cls == OBJ_EVENT || cls == OBJ_CRITREGION) {
		wake_waiters_deleted(id, o);
	}
	objects.erase(id);
	return noErr;
}

// What a wait from the blue task returns when it can't be satisfied
static int32 no_wait(uint32 timeout)
{
	return timeout == 0 ? kMPTimeoutErr : kMPBlueBlockingErr;
}

void NK2Init(void)
{
	info_v2 = SheepMem::Reserve(NKI_V2_SIZE);
	fe13_thunk = make_fe13_thunk();
	NK2Reset();
}

void NK2Reset(void)
{
	if (active) {
		WriteMacInt32(NK_INFO_NANOKERNEL, saved_info[0]);
		WriteMacInt32(NK_INFO_NANOKERNEL + 4, saved_info[1]);
		if (fe13_thunk) {
			WriteMacInt32(EDP_FE13_SLOT, saved_fe13);
		}
	}
	active = false;
	objects.clear();
	ready_queue.clear();
	current_task_id = BLUE_TASK_ID;
	active_mp_task_count.store(0, std::memory_order_relaxed);
	blue_idle_yield = false;
	live_task_count = 1;
	next_id = FIRST_ID;
	memset(warned, 0, sizeof(warned));
}

bool NK2Active(void)
{
	return active;
}

bool NK2IsBlueCurrent(void)
{
	return current_task_id == BLUE_TASK_ID;
}

bool NK2HasActiveMPTasks(void)
{
	return active_mp_task_count.load(std::memory_order_relaxed) != 0;
}

bool NK2HasRunnableMPTask(void)
{
	if (!active || ready_queue.empty()) {
		return false;
	}
	for (std::deque<uint32>::const_iterator it = ready_queue.begin(); it != ready_queue.end(); ++it) {
		if (*it != BLUE_TASK_ID) {
			Object *t = lookup(*it, OBJ_TASK);
			if (t && t->state == TASK_READY && !t->aborted) {
				return true;
			}
		}
	}
	return false;
}

void NK2YieldFromIdle(void)
{
	blue_idle_yield = true;
	NK2TriggerPreempt();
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
	if (old) {
		for (uint32 i = 0; i < NKI_V1_SIZE; i += 4) {
			WriteMacInt32(info_v2 + i, ReadMacInt32(old + i));
		}
	}
	WriteMacInt32(info_v2 + NKI_BLUE_PROCESS, BLUE_PROCESS_ID);
	WriteMacInt32(info_v2 + NKI_BLUE_TASK, BLUE_TASK_ID);
	WriteMacInt32(info_v2 + NKI_PAGE_QUEUE, PAGE_QUEUE_ID);
	WriteMacInt32(info_v2 + NKI_TASK_COUNT, 1);
	WriteMacInt32(NK_INFO_NANOKERNEL, info_v2);
	WriteMacInt16(NK_INFO_NANOKERNEL + 4, 0x0200);
	WriteMacInt16(NK_INFO_NANOKERNEL + 6, NKI_V2_SIZE);

	objects[BLUE_PROCESS_ID] = Object(OBJ_PROCESS);
	Object blue(OBJ_TASK);
	blue.process_id = BLUE_PROCESS_ID;
	blue.state = TASK_RUNNING;
	blue.run_mode = ReadMacInt32(XLM_RUN_MODE);
	blue.slice_start_usec = GetTicks_usec();
	objects[BLUE_TASK_ID] = blue;
	objects[PAGE_QUEUE_ID] = Object(OBJ_QUEUE);
	current_task_id = BLUE_TASK_ID;
	live_task_count = 1;

	if (fe13_thunk) {
		WriteMacInt32(EDP_FE13_SLOT, fe13_thunk);
	}

	active = true;
	D(bug("NK2: active, NanoKernelInfo v2 at %08x, FE13 thunk %08x\n", info_v2, fe13_thunk));
}

void NK2SwitchToBlue(const NK2CpuBridge *bridge)
{
	if (!active || current_task_id == BLUE_TASK_ID) {
		return;
	}
	Object *cur = lookup(current_task_id, OBJ_TASK);
	if (cur && cur->state == TASK_RUNNING && !cur->aborted) {
		enqueue_ready(current_task_id, cur);
	}
	remove_from_deque(ready_queue, BLUE_TASK_ID);
	switch_to_task(bridge, BLUE_TASK_ID);
}

void NK2PreemptTick(const NK2CpuBridge *bridge, bool allow_rotate_blue)
{
	if (!active) {
		return;
	}
	uint64 now = GetTicks_usec();
	wake_expired_tasks(now);

	if (ready_queue.empty()) {
		blue_idle_yield = false;
		return;
	}

	Object *cur = lookup(current_task_id, OBJ_TASK);
	if (!cur) {
		return;
	}

	bool force_yield = (cur->aborted || cur->state == TASK_TERMINATED);
	if (current_task_id == BLUE_TASK_ID) {
		if (!allow_rotate_blue) {
			return;
		}
		if (!can_preempt_blue(bridge)) {
			return;
		}
		if (blue_idle_yield) {
			blue_idle_yield = false;
			force_yield = true;
		}
	}

	uint64 elapsed = (now >= cur->slice_start_usec) ? (now - cur->slice_start_usec) : 0;
	if (!force_yield && elapsed < task_quantum_usec(cur)) {
		return;
	}

	uint32 next = pop_next_runnable_task();
	if (next == current_task_id) {
		cur->slice_start_usec = now;
		return;
	}

	if (cur->state == TASK_RUNNING && !cur->aborted) {
		enqueue_ready(current_task_id, cur);
	}
	switch_to_task(bridge, next);
}

bool NK2Syscall(const NK2CpuBridge *bridge, uint64 now_tb, bool can_switch)
{
	if (!active) {
		return false;
	}

	uint32 *gpr = bridge->gpr;
	uint32 call = gpr[0];

	// Advance PC past `sc` for the calling task before any possible switch
	bridge->set_pc(bridge->cpu, bridge->get_pc(bridge->cpu) + 4);

	const bool is_blue = (current_task_id == BLUE_TASK_ID);

	// Negative numbers are fast paths that only touch r0 and cr0 (NKInterrupts.s:2939-3011)
	switch (call) {
	case 0xffffffff:	// is the current task blue? (cr0.eq if not, cr0.gt if blue)
		gpr[0] = is_blue ? 0x00200000 : 0;
		bridge->set_cr0(bridge->cpu, is_blue ? 4 : 2);
		return true;
	case 0xfffffffe: {	// current task's label in r0, cr0 as above
		Object *cur = lookup(current_task_id, OBJ_TASK);
		gpr[0] = cur ? cur->label : 0;
		bridge->set_cr0(bridge->cpu, is_blue ? 4 : 2);
		return true;
	}
	case 0xfffffffd:	// back to supervisor after instruction emulation: nothing to do here
		return true;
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
	case 5: {			// MPTerminateProcess
		uint32 pid = gpr[3];
		if (!lookup(pid, OBJ_PROCESS)) {
			status = kMPInvalidIDErr;
		} else {
			std::deque<uint32> to_term;
			bool term_self = false;
			for (std::map<uint32, Object>::const_iterator it = objects.begin(); it != objects.end(); ++it) {
				if (it->second.cls == OBJ_TASK && it->first != BLUE_TASK_ID &&
					it->second.process_id == pid && !it->second.aborted) {
					if (it->first == current_task_id) {
						term_self = true;
					} else {
						to_term.push_back(it->first);
					}
				}
			}
			// Terminate all sibling tasks before self so self-termination cannot switch to a doomed sibling.
			for (std::deque<uint32>::const_iterator it = to_term.begin(); it != to_term.end(); ++it) {
				terminate_task_internal(*it, kMPDeletedErr, NULL, false);
			}
			if (term_self) {
				status = terminate_task_internal(current_task_id, kMPDeletedErr, bridge, can_switch);
				if (status == noErr && can_switch) {
					return true;
				}
			}
		}
		break;
	}
	case 6:				// MPDeleteProcess
		status = delete_obj(gpr[3], OBJ_PROCESS);
		break;

	// Tasks (NKTasks.s:57-640)
	case 7: {			// NKCreateTask(proc r3, termQ r4, opts r5, label r6, r12 r7, pc r8, r2 r9) -> r10
		if (!lookup(gpr[3], OBJ_PROCESS)) {
			status = kMPInvalidIDErr;
		} else if ((gpr[5] & ~0x06U) != 0) {
			status = kMPInsufficientResourcesErr;
		} else {
			uint32 tid = new_id(OBJ_TASK);
			Object *t = lookup(tid, OBJ_TASK);
			t->process_id = gpr[3];
			t->term_queue = gpr[4];
			t->label = gpr[6];
			t->weight = 100;
			t->state = TASK_SUSPENDED;
			t->run_mode = MODE_NATIVE;
			t->ctx.gpr[12] = gpr[7];
			t->ctx.pc = gpr[8];
			t->ctx.gpr[2] = gpr[9];
			live_task_count++;
			update_task_count_info();
			gpr[10] = tid;
			D(bug("NK2: CreateTask id=%08x proc=%08x pc=%08x r2=%08x r12=%08x label=%08x\n",
				  tid, gpr[3], gpr[8], gpr[9], gpr[7], gpr[6]));
		}
		break;
	}
	case 8: {			// NKReadyTask(tid r3, name r4, arg_r3 r5, termP1 r6, termP2 r7, sp r8, stackSize r9)
		o = lookup(gpr[3], OBJ_TASK);
		if (!o || o->state != TASK_SUSPENDED || o->aborted) {
			status = kMPInvalidIDErr;
		} else {
			o->ctx.gpr[3] = gpr[5];
			o->term_param1 = gpr[6];
			o->term_param2 = gpr[7];
			o->ctx.gpr[1] = gpr[8];
			enqueue_ready(gpr[3], o);
			recompute_active_mp_count();
			D(bug("NK2: ReadyTask id=%08x sp=%08x arg=%08x\n", gpr[3], gpr[8], gpr[5]));
		}
		break;
	}
	case 9: {			// MPTerminateTask(tid r3, status r4)
		uint32 tid = gpr[3];
		bool self_term = (tid == current_task_id);
		status = terminate_task_internal(tid, gpr[4], bridge, can_switch);
		if (self_term && status == noErr && can_switch) {
			// Already switched to next task; do not overwrite its r3
			return true;
		}
		break;
	}
	case 10: {			// MPDeleteTask(tid r3)
		o = lookup(gpr[3], OBJ_TASK);
		const bool deletable = o && gpr[3] >= FIRST_ID && gpr[3] != current_task_id &&
			(o->state == TASK_SUSPENDED || (o->aborted && o->state == TASK_TERMINATED));
		if (!deletable) {
			status = kMPInvalidIDErr;
		} else {
			objects.erase(gpr[3]);
			if (live_task_count > 1) {
				live_task_count--;
			}
			update_task_count_info();
			recompute_active_mp_count();
		}
		break;
	}
	case 11:			// MPIsTaskBlue: 1 if the task (0 = current) is blue
		status = (gpr[3] == 0) ? (is_blue ? 1 : 0) : (gpr[3] == BLUE_TASK_ID ? 1 : 0);
		break;
	case 12: {			// MPCurrentTaskID -> r3 task ID, r4 label
		Object *cur = lookup(current_task_id, OBJ_TASK);
		gpr[4] = cur ? cur->label : 0;
		gpr[3] = current_task_id;
		return true;
	}
	case 13:			// MPYieldWithHint
		if (can_switch && !ready_queue.empty()) {
			if (!is_blue || can_preempt_blue(bridge)) {
				Object *cur = lookup(current_task_id, OBJ_TASK);
				uint32 next = pop_next_runnable_task();
				if (cur && next != current_task_id) {
					gpr[3] = noErr;
					enqueue_ready(current_task_id, cur);
					switch_to_task(bridge, next);
					return true;
				}
			}
		}
		break;
	case 14:			// MPSetTaskWeight(tid r3, weight r4)
		o = lookup(gpr[3], OBJ_TASK);
		if (!o || gpr[4] < 1 || gpr[4] > 10000) {
			status = kMPInvalidIDErr;
		} else {
			o->weight = gpr[4];
		}
		break;
	case 63:			// set task label
		if ((o = lookup(gpr[3], OBJ_TASK)) != NULL) {
			o->label = gpr[4];
		} else {
			status = kMPInvalidIDErr;
		}
		break;
	case 99:			// MPSetBlueProcessID(proc r3, label r4)
		if ((o = lookup(BLUE_TASK_ID, OBJ_TASK)) != NULL) {
			o->process_id = gpr[3];
			if (gpr[4] != 0) {
				o->label = gpr[4];
			}
		}
		break;
	case 114:			// MPSetTaskCPU
	case 126:			// KCSetTaskType
		break;
	case 116:			// MPGetNextIDOwnedByProcess: nothing to iterate over
	case 37:			// MPGetNextID
		status = kMPInvalidIDErr;
		break;

	// Queues (NKSync.s:66-589)
	case 15:			// MPCreateQueue -> r4
		gpr[4] = new_id(OBJ_QUEUE);
		break;
	case 16:			// MPDeleteQueue
		status = delete_obj(gpr[3], OBJ_QUEUE);
		break;
	case 17:			// MPNotifyQueue(id r3, w1 r4, w2 r5, w3 r6)
		status = notify_queue_internal(gpr[3], gpr[4], gpr[5], gpr[6]);
		break;
	case 18:			// MPWaitOnQueue(id r3, ..., timeout r7) -> r4..r6
		if ((o = lookup(gpr[3], OBJ_QUEUE)) == NULL) {
			status = kMPInvalidIDErr;
		} else if (!o->messages.empty()) {
			gpr[4] = o->messages.front().w1;
			gpr[5] = o->messages.front().w2;
			gpr[6] = o->messages.front().w3;
			o->messages.pop_front();
		} else if (is_blue || gpr[7] == 0) {
			status = no_wait(gpr[7]);
		} else if (!can_switch) {
			status = kMPTimeoutErr;
		} else {
			Object *cur = lookup(current_task_id, OBJ_TASK);
			cur->state = TASK_BLOCKED_QUEUE;
			cur->wait_obj_id = gpr[3];
			set_duration_deadline(cur, gpr[7]);
			o->waiters.push_back(current_task_id);
			uint32 next = pop_next_runnable_task();
			switch_to_task(bridge, next);
			return true;
		}
		break;
	case 19:			// MPQueryQueue -> r4 message count
		if ((o = lookup(gpr[3], OBJ_QUEUE)) != NULL) {
			gpr[4] = (uint32)o->messages.size();
		} else {
			status = kMPInvalidIDErr;
		}
		break;
	case 39:			// MPSetQueueReserve
		status = lookup(gpr[3], OBJ_QUEUE) ? noErr : kMPInvalidIDErr;
		break;

	// Semaphores (NKSync.s:657-926)
	case 20:			// MPCreateSemaphore(max r3, initial r4) -> r5
		if (gpr[4] > gpr[3]) {
			status = kMPInsufficientResourcesErr;
		} else {
			gpr[5] = new_id(OBJ_SEMAPHORE);
			o = lookup(gpr[5], OBJ_SEMAPHORE);
			o->max = gpr[3];
			o->value = gpr[4];
		}
		break;
	case 21:			// MPDeleteSemaphore
		status = delete_obj(gpr[3], OBJ_SEMAPHORE);
		break;
	case 22:			// MPSignalSemaphore(id r3)
		status = signal_semaphore_internal(gpr[3]);
		break;
	case 23:			// MPWaitOnSemaphore(id r3, timeout r4)
		if ((o = lookup(gpr[3], OBJ_SEMAPHORE)) == NULL) {
			status = kMPInvalidIDErr;
		} else if (o->value > 0) {
			o->value--;
		} else if (is_blue || gpr[4] == 0) {
			status = no_wait(gpr[4]);
		} else if (!can_switch) {
			status = kMPTimeoutErr;
		} else {
			Object *cur = lookup(current_task_id, OBJ_TASK);
			cur->state = TASK_BLOCKED_SEMAPHORE;
			cur->wait_obj_id = gpr[3];
			set_duration_deadline(cur, gpr[4]);
			o->waiters.push_back(current_task_id);
			uint32 next = pop_next_runnable_task();
			switch_to_task(bridge, next);
			return true;
		}
		break;
	case 24:			// MPQuerySemaphore -> r4
		if ((o = lookup(gpr[3], OBJ_SEMAPHORE)) != NULL) {
			gpr[4] = o->value;
		} else {
			status = kMPInvalidIDErr;
		}
		break;

	// Critical regions (NKSync.s:1021-1289)
	case 25:			// MPCreateCriticalRegion -> r4
		gpr[4] = new_id(OBJ_CRITREGION);
		break;
	case 26:			// MPDeleteCriticalRegion
		status = delete_obj(gpr[3], OBJ_CRITREGION);
		break;
	case 27:			// MPEnterCriticalRegion(id r3, timeout r4, proc r5)
		if ((o = lookup(gpr[3], OBJ_CRITREGION)) == NULL) {
			status = kMPInvalidIDErr;
		} else if (o->owner_task == 0 || o->owner_task == current_task_id) {
			o->owner_task = current_task_id;
			o->nest_count++;
		} else if (is_blue || gpr[4] == 0) {
			status = no_wait(gpr[4]);
		} else if (!can_switch) {
			status = kMPTimeoutErr;
		} else {
			Object *cur = lookup(current_task_id, OBJ_TASK);
			cur->state = TASK_BLOCKED_CRITREGION;
			cur->wait_obj_id = gpr[3];
			set_duration_deadline(cur, gpr[4]);
			o->waiters.push_back(current_task_id);
			uint32 next = pop_next_runnable_task();
			switch_to_task(bridge, next);
			return true;
		}
		break;
	case 28:			// MPExitCriticalRegion(id r3, proc r4)
		if ((o = lookup(gpr[3], OBJ_CRITREGION)) == NULL) {
			status = kMPInvalidIDErr;
		} else if (o->owner_task != current_task_id || o->nest_count == 0) {
			status = kMPInsufficientResourcesErr;
		} else {
			o->nest_count--;
			if (o->nest_count == 0) {
				release_critregion_ownership(o);
			}
		}
		break;
	case 29:			// MPQueryCriticalRegion
		status = lookup(gpr[3], OBJ_CRITREGION) ? noErr : kMPInvalidIDErr;
		break;

	// Timers and delays (NKMPCalls.s:797-875)
	case 40:			// NKCreateTimer -> r4
		gpr[4] = new_id(OBJ_TIMER);
		break;
	case 41:			// NKDeleteTimer
		status = delete_obj(gpr[3], OBJ_TIMER);
		break;
	case 30:			// NKSetTimerNotify
	case 31:			// MPArmTimer
	case 32:			// MPCancelTimer
		break;
	case 33:			// MPDelayUntil(absTime.hi r3, absTime.lo r4)
	case 55: {			// MPDelayUntilSys(absTime.hi r3, absTime.lo r4)
		if (!is_blue && can_switch) {
			uint64 target_tb = (((uint64)(gpr[3] & 0x7fffffffU)) << 32) | (uint64)gpr[4];
			if (target_tb > now_tb && TimebaseSpeed > 0) {
				uint64 delta_usec = nk2_muldiv64(target_tb - now_tb, 1000000, (uint32)TimebaseSpeed);
				if (delta_usec > 0) {
					Object *cur = lookup(current_task_id, OBJ_TASK);
					cur->state = TASK_BLOCKED_DELAY;
					cur->wait_obj_id = 0;
					cur->has_deadline = true;
					cur->deadline_usec = GetTicks_usec() + delta_usec;
					uint32 next = pop_next_runnable_task();
					switch_to_task(bridge, next);
					return true;
				}
			}
		}
		break;
	}

	// Events (NKSync.s:1403-1921)
	case 49:			// MPCreateEvent -> r4
		gpr[4] = new_id(OBJ_EVENT);
		break;
	case 50:			// MPDeleteEvent
		status = delete_obj(gpr[3], OBJ_EVENT);
		break;
	case 51:			// MPSetEvent(id r3, flags r4)
		status = set_event_internal(gpr[3], gpr[4]);
		break;
	case 52:			// MPWaitForEvent(id r3, ..., timeout r5) -> r4 flags
		if ((o = lookup(gpr[3], OBJ_EVENT)) == NULL) {
			status = kMPInvalidIDErr;
		} else if (o->flags != 0) {
			gpr[4] = o->flags;
			o->flags = 0;
		} else if (is_blue || gpr[5] == 0) {
			status = no_wait(gpr[5]);
		} else if (!can_switch) {
			status = kMPTimeoutErr;
		} else {
			Object *cur = lookup(current_task_id, OBJ_TASK);
			cur->state = TASK_BLOCKED_EVENT;
			cur->wait_obj_id = gpr[3];
			set_duration_deadline(cur, gpr[5]);
			o->waiters.push_back(current_task_id);
			uint32 next = pop_next_runnable_task();
			switch_to_task(bridge, next);
			return true;
		}
		break;
	case 53:			// MPQueryEvent
		status = lookup(gpr[3], OBJ_EVENT) ? noErr : kMPInvalidIDErr;
		break;
	case 54:			// MPSetSWIEvent
		break;

	// Notifications (NKSync.s:2292-2556)
	case 64:			// MPCreateNotification -> r4
		gpr[4] = new_id(OBJ_NOTIFICATION);
		break;
	case 65:			// MPDeleteNotification
		status = delete_obj(gpr[3], OBJ_NOTIFICATION);
		break;
	case 66: {			// MPModifyNotification(id r3, targetID r4, r5..r7)
		o = lookup(gpr[3], OBJ_NOTIFICATION);
		if (!o) {
			status = kMPInvalidIDErr;
		} else if (gpr[4] == 0) {
			// Clear notification targets
			o->notify_queue_id = 0;
			o->notify_sem_id = 0;
			o->notify_event_id = 0;
		} else if (lookup(gpr[4], OBJ_QUEUE)) {
			o->notify_queue_id = gpr[4];
			o->notify_w1 = gpr[5];
			o->notify_w2 = gpr[6];
			o->notify_w3 = gpr[7];
		} else if (lookup(gpr[4], OBJ_SEMAPHORE)) {
			o->notify_sem_id = gpr[4];
		} else if (lookup(gpr[4], OBJ_EVENT)) {
			o->notify_event_id = gpr[4];
			o->notify_event_flags = gpr[5];
		} else {
			status = kMPInvalidIDErr;
		}
		break;
	}
	case 67: {			// MPCauseNotification(id r3)
		o = lookup(gpr[3], OBJ_NOTIFICATION);
		if (!o) {
			status = kMPInvalidIDErr;
		} else if (o->notify_queue_id == 0 && o->notify_sem_id == 0 && o->notify_event_id == 0) {
			status = kMPInsufficientResourcesErr;
		} else {
			int32 err = noErr;
			if (o->notify_queue_id != 0) {
				int32 e = notify_queue_internal(o->notify_queue_id, o->notify_w1, o->notify_w2, o->notify_w3);
				if (e != noErr && err == noErr) {
					err = e;
				}
			}
			if (o->notify_sem_id != 0) {
				int32 e = signal_semaphore_internal(o->notify_sem_id);
				if (e != noErr && err == noErr) {
					err = e;
				}
			}
			if (o->notify_event_id != 0) {
				int32 e = set_event_internal(o->notify_event_id, o->notify_event_flags);
				if (e != noErr && err == noErr) {
					err = e;
				}
			}
			status = err;
		}
		break;
	}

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
		} else {
			status = paramErr;
		}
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
	return true;
}

SS_NS_END
