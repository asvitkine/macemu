/*
 *  scsi_sim.cpp - Emulated SCSI bus for the Mac OS SCSI Manager 4.3 (SIM)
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
 *  SheepShaver's usual disks are volumes behind its own .Disk driver, which
 *  Mac OS sees as no drive at all (Drive Setup lists nothing). This module
 *  instead lets the ROM's SCSI Manager 4.3 run and registers a SIM (SCSI
 *  Interface Module) for one emulated bus, with a SCSI disk per "scsidisk"
 *  image and a SCSI CD-ROM drive per "scsicdrom" image (IDs 0..6, disks
 *  first). The disk images are whole disks with an Apple partition map and
 *  driver partition: the SCSI Manager loads the driver from the disk, which
 *  mounts its partitions, and Drive Setup can work with it. CD images get
 *  their own CD driver (Apple_Driver43_CD) the same way.
 *
 *  SEE ALSO
 *    Inside Macintosh: Devices, chapter 4 "SCSI Manager 4.3"
 *    The SCSI Manager 4.3 sources (XPT.c, ACAM.h) for SIMinitInfo/XPT details
 *
 *  Requests are completed synchronously inside SIMaction: the result is set,
 *  then the XPT's MakeCallback is called (the XPT polls scsiResult for
 *  synchronous calls and calls the client's completion for asynchronous ones).
 */

#include <string.h>
#include <vector>

#include "sysdeps.h"
#include "cpu_emulation.h"
#include "main.h"
#include "prefs.h"
#include "sys.h"
#include "emul_op.h"
#include "thunks.h"
#include "rom_patches.h"
#include "scsi_sim.h"
#include "scsi_target.h"
#include "scsi.h"
#include "macos_util.h"
#include "xpram.h"
#include "disk.h"
#include "cdrom.h"
#include "sony.h"

#define DEBUG 0
#include "debug.h"

SS_NS_USING


// SCSI Manager 4.3 definitions (SCSI.h, ACAM.h)
enum {
	SCSINop = 0x00, SCSIExecIO = 0x01, SCSIBusInquiry = 0x03, SCSIReleaseQ = 0x04,
	SCSIAbortCommand = 0x10, SCSIResetBus = 0x11, SCSIResetDevice = 0x12, SCSITerminateIO = 0x13
};

enum {
	scsiSelectTimeout = -7926,
	scsiNonZeroStatus = -7932,
	scsiFunctionNotAvailable = -7871,
	scsiDataTypeInvalid = -7865,
	scsiCDBLengthInvalid = -7863
};

enum {	// scsiFlags
	scsiDirectionMask = 0xc0000000,
	scsiDirectionNone = 0xc0000000,
	scsiDirectionOut = 0x80000000,
	scsiDirectionIn = 0x40000000,
	scsiDisableAutosense = 0x20000000,
	scsiCDBIsPointer = 0x01000000
};

enum {	// scsiDataType
	scsiDataBuffer = 0,
	scsiDataSG = 2
};

enum {	// scsiResultFlags
	scsiAutosenseValid = 0x0002
};

// SCSI_PB header and SCSI_IO offsets
enum {
	pbLength = 6, pbFunctionCode = 8, pbResult = 10, pbDevice = 12,
	pbFlags = 20,
	ioResultFlags = 36, ioDataPtr = 40, ioDataLength = 44, ioSensePtr = 48,
	ioSenseLength = 52, ioCDBLength = 53, ioSGListCount = 54, ioSCSIstatus = 60,
	ioSenseResidual = 61, ioDataResidual = 64, ioCDB = 68, ioDataType = 102,
	SIZEOF_SCSI_IO = 0xb0
};

// SCSIBusInquiryPB offsets
enum {
	biEngineCount = 36, biMaxTransferType = 38, biDataTypes = 40, biIOpbSize = 44,
	biMaxIOpbSize = 46, biFeatureFlags = 48, biVersionNumber = 52, biHBAInquiry = 53,
	biHiBusID = 68, biInitiatorID = 69, biFlagsSupported = 76, biMaxTarget = 84,
	biMaxLUN = 86, biSIMVendor = 88, biHBAVendor = 104, biControllerFamily = 120,
	biControllerType = 136, biXPTversion = 152, biSIMversion = 156, biHBAversion = 160,
	SIZEOF_SCSIBusInquiryPB = 172
};

// SIMinitInfo offsets
enum {
	siStaticSize = 4, siSIMinit = 8, siSIMaction = 12, siSIM_ISR = 16,
	siSIMInterruptPoll = 20, siNewOldCall = 24, siIOPBSize = 28,
	siOldCallCapable = 30, siMakeCallback = 48, siBusID = 52,
	SIZEOF_SIMinitInfo = 60
};

const int MAX_TARGETS = SCSI_MAX_TARGETS;
typedef ScsiSegment segment;

enum {	// SCSI status
	STATUS_GOOD = 0x00
};

static uint32 make_callback = 0;	// XPT's MakeCallback (68k-callable)
static int bus_id = -1;
static uint32 old_dispatch = 0;		// SCSI Manager 4.3's _SCSIDispatch


/*
 *  Initialization: open the images given by the "scsidisk" and "scsicdrom" prefs
 */

void ScsiSimInit(void)
{
	ScsiTargetInit();
}

// Keep the Mac's startup disk choice: main.cpp writes "bootscsi" into PRAM at
// every start, so a SCSI device picked in the Startup Disk control panel
// would only last until SheepShaver quits. Put that choice into "bootscsi".
static void save_boot_choice(void)
{
	if (ScsiTargetCount() == 0 || !ScsiSimActive())
		return;
	int old_id = ScsiSimBootID();
	int new_id = old_id;
	if (XPRAM[0x137a] != 0 || XPRAM[0x137b] != 0) {
		// Not a SCSI device (a driver reference number, like bootdriver
		// writes): the Mac starts up from a plain disk or CD-ROM drive
		new_id = -1;
	} else {
		int id = XPRAM[0x1378] >> 3;
		// All zero is ID 0, or what main.cpp wrote without "bootscsi"
		bool zero = XPRAM[0x1378] == 0 && XPRAM[0x1379] == 0;
		if (ScsiTargetPresent(id) && !(zero && old_id < 0))
			new_id = id;
	}
	if (new_id == old_id)
		return;
	printf("Startup disk changed in Mac OS: \"bootscsi %d\" saved\n", new_id);
	PrefsReplaceInt32("bootscsi", new_id);
	SavePrefsItem("bootscsi");
}

void ScsiSimExit(void)
{
	save_boot_choice();
	ScsiTargetExit();
}

bool ScsiSimActive(void)
{
	return (ROMType == ROMTYPE_NEWWORLD || ROMType == ROMTYPE_TNT) && (PrefsFindString("scsidisk", 0) != NULL || PrefsFindString("scsicdrom", 0) != NULL);
}


int ScsiSimBootID(void)
{
	int id = PrefsFindInt32("bootscsi");
	if (id < 0 || id >= MAX_TARGETS)
		return -1;
	if (PrefsFindString("scsidisk", 0) == NULL && PrefsFindString("scsicdrom", 0) == NULL)
		return -1;
	return id;
}


/*
 *  Startup search (called after it loaded the drivers of the SCSI devices)
 *
 *  The New World ROM's startup search takes the first bootable drive in the
 *  drive queue (none of our drives match the Open Firmware boot path it looks
 *  for first). The SCSI drives come after the "disk" and "cdrom" drives, which
 *  are added earlier, so the drives of the default startup device in PRAM are
 *  moved to the front: the "bootscsi" device, or one chosen in Startup Disk.
 */

// Driver loaded by the SCSI Manager for the device with this sdExtDevID on our bus?
static bool is_scsi_boot_driver(uint32 refnum, void *arg)
{
	int16 ref = (int16)refnum;
	if (ref == DiskRefNum || ref == CDROMRefNum || ref == SonyRefNum || ref >= 0)
		return false;
	uint32 unit = ~ref & 0xffff;
	if (unit < 48 || unit >= ReadMacInt16(0x1d2))	// SCSI drivers go to unit 48 and up (UnitNtryCnt)
		return false;
	uint32 handle = ReadMacInt32(ReadMacInt32(0x11c) + unit * 4);	// UTableBase
	if (handle == 0 || ReadMacInt32(handle) == 0)
		return false;
	uint32 dce = ReadMacInt32(handle);
	return ReadMacInt8(dce + 40) == 0							// dCtlSlot
		&& ReadMacInt8(dce + 41) == 0							// dCtlSlotId (sRsrc ID of the bus)
		&& ReadMacInt8(dce + 50) == *(uint8 *)arg;				// dCtlExtDev
}

void ScsiSimBootOrder(void)
{
	if (ScsiTargetCount() == 0)
		return;

	// Default startup record: sdExtDevID, sdPartition, sdSlotNum, sdSRsrcID.
	// All zeros (ID 0) is also what "no default" looks like, so that only
	// counts when asked for with "bootscsi"
	uint8 ext_dev = XPRAM[0x1378];
	if (XPRAM[0x137a] != 0 || XPRAM[0x137b] != 0 || (ext_dev == 0 && ScsiSimBootID() < 0))
		return;
	int id = ext_dev >> 3;
	if (!ScsiTargetPresent(id))
		return;
	D(bug("Startup search: drives of SCSI ID %d to the front\n", id));
	MoveDrivesToFront(is_scsi_boot_driver, &ext_dev);
#if DEBUG
	for (uint32 e = ReadMacInt32(0x308 + 2); e; e = ReadMacInt32(e)) {
		int16 ref = ReadMacInt16(e + 8);
		uint32 unit = ~ref & 0xffff, dce = 0;
		if (ref < 0 && unit < ReadMacInt16(0x1d2)) {
			uint32 h = ReadMacInt32(ReadMacInt32(0x11c) + unit * 4);
			dce = h ? ReadMacInt32(h) : 0;
		}
		D(bug(" drive %d refnum %d slot %d id %d extdev %02x\n", ReadMacInt16(e + 6), ref,
			dce ? ReadMacInt8(dce + 40) : -1, dce ? ReadMacInt8(dce + 41) : -1, dce ? ReadMacInt8(dce + 50) : -1));
	}
#endif
}


/*
 *  Register the SIM with the SCSI Manager (called at the end of InitSCSIMgr)
 */

void ScsiSimRegister(void)
{
	if (ScsiTargetCount() == 0)
		return;

	// SIMinit(SIMinitInfo *): C calling convention, OSErr in D0
	static const uint8 sim_init_template[] = {
		M68K_EMUL_OP_SCSI_SIM_INIT >> 8, M68K_EMUL_OP_SCSI_SIM_INIT & 0xff,
		0x4e, 0x75						// rts
	};
	BUILD_SHEEPSHAVER_PROCEDURE(sim_init);

	// SIMaction(pb, statics): the EMUL_OP returns the pb in D0 and the
	// XPT's MakeCallback in A0 (0 = no callback)
	static const uint8 sim_action_template[] = {
		M68K_EMUL_OP_SCSI_SIM_ACTION >> 8, M68K_EMUL_OP_SCSI_SIM_ACTION & 0xff,
		0x22, 0x08,						// move.l	a0,d1
		0x67, 0x06,						// beq.s	1
		0x2f, 0x00,						// move.l	d0,-(sp)
		0x4e, 0x90,						// jsr		(a0)		MakeCallback(pb)
		0x58, 0x8f,						// addq.l	#4,sp
		0x4e, 0x75						// 1 rts
	};
	BUILD_SHEEPSHAVER_PROCEDURE(sim_action);

	// SIM_ISR and SIMInterruptPoll: nothing pending
	static const uint8 sim_poll_template[] = {
		0x70, 0x00,						// moveq	#0,d0
		0x4e, 0x75						// rts
	};
	BUILD_SHEEPSHAVER_PROCEDURE(sim_poll);

	static const uint8 sim_rts_template[] = {
		0x4e, 0x75						// rts
	};
	BUILD_SHEEPSHAVER_PROCEDURE(sim_rts);

	M68kRegisters r;
	r.d[0] = SIZEOF_SIMinitInfo;
	Execute68kTrap(0xa71e, &r);			// NewPtrSysClear()
	uint32 info = r.a[0];
	if (info == 0)
		return;
	WriteMacInt32(info + siStaticSize, 4);
	WriteMacInt32(info + siSIMinit, sim_init);
	WriteMacInt32(info + siSIMaction, sim_action);
	WriteMacInt32(info + siSIM_ISR, sim_poll);
	WriteMacInt32(info + siSIMInterruptPoll, sim_poll);
	WriteMacInt32(info + siNewOldCall, sim_rts);
	WriteMacInt16(info + siIOPBSize, SIZEOF_SCSI_IO);
	// Old SCSI Manager calls reach our devices (_SCSIDispatch is emulated,
	// see below): this also makes the XPT map the old SCSI IDs 0-6 to our
	// bus (SCSIGetVirtualIDInfo), which Drive Setup 1.0 relies on
	WriteMacInt8(info + siOldCallCapable, 1);

	r.d[0] = 2;							// xptSCSIRegisterBus
	r.a[0] = info;
	Execute68kTrap(0xa089, &r);			// _SCSIAtomic
	int16 err = (int16)r.d[0];
	make_callback = ReadMacInt32(info + siMakeCallback);
	bus_id = err == 0 ? ReadMacInt16(info + siBusID) : -1;
	D(bug("SCSIRegisterBus returned %d, bus %d, MakeCallback %08x\n", err, bus_id, make_callback));

	// Old SCSI Manager calls (_SCSIDispatch) to our devices: what the
	// emulation in emul_op.cpp doesn't handle goes on to the SCSI Manager 4.3
	if (bus_id == 0) {
		static const uint8 scsi_dispatch_template[] = {
			M68K_EMUL_OP_SCSI_DISPATCH >> 8, M68K_EMUL_OP_SCSI_DISPATCH & 0xff,
			0x4e, 0xd0						// jmp		(a0)
		};
		BUILD_SHEEPSHAVER_PROCEDURE(scsi_dispatch);
		old_dispatch = ReadMacInt32(0xe54);
		WriteMacInt32(0xe54, scsi_dispatch);
		SCSIReset();
		D(bug("_SCSIDispatch %08x -> %08x\n", old_dispatch, scsi_dispatch));
	}
}

int16 ScsiSimInitProc(uint32 info)
{
	D(bug("SIMinit(%08x)\n", info));
	return 0;
}


/*
 *  SCSI Manager 4.3 requests
 */

static void get_segments(uint32 pb, std::vector<segment> &segs)
{
	segs.clear();
	uint32 data = ReadMacInt32(pb + ioDataPtr);
	uint32 length = ReadMacInt32(pb + ioDataLength);
	if (length == 0 || data == 0)
		return;
	if (ReadMacInt8(pb + ioDataType) == scsiDataSG) {
		uint16 count = ReadMacInt16(pb + ioSGListCount);
		uint32 total = 0;
		for (uint16 i = 0; i < count && total < length; i++) {
			segment s = {ReadMacInt32(data + i * 8), ReadMacInt32(data + i * 8 + 4)};
			if (s.len > length - total)
				s.len = length - total;
			segs.push_back(s);
			total += s.len;
		}
	} else {
		segment s = {data, length};
		segs.push_back(s);
	}
}

static void exec_io(uint32 pb)
{
	uint8 target = ReadMacInt8(pb + pbDevice + 2);
	uint8 lun = ReadMacInt8(pb + pbDevice + 3);
	uint32 flags = ReadMacInt32(pb + pbFlags);
	uint32 data_length = ReadMacInt32(pb + ioDataLength);

	WriteMacInt16(pb + ioResultFlags, 0);
	WriteMacInt8(pb + ioSCSIstatus, 0);
	WriteMacInt32(pb + ioDataResidual, data_length);

	if (!ScsiTargetPresent(target) || lun != 0) {
		D(bug(" ExecIO ID %d LUN %d cmd %02x: no device\n", target, lun, ReadMacInt8(pb + ioCDB)));
		WriteMacInt16(pb + pbResult, (uint16)scsiSelectTimeout);
		return;
	}
	uint8 data_type = ReadMacInt8(pb + ioDataType);
	if (data_length && data_type != scsiDataBuffer && data_type != scsiDataSG) {
		WriteMacInt16(pb + pbResult, (uint16)scsiDataTypeInvalid);
		return;
	}

	int cdb_len = ReadMacInt8(pb + ioCDBLength);
	if (cdb_len < 6 || cdb_len > 16) {
		WriteMacInt16(pb + pbResult, (uint16)scsiCDBLengthInvalid);
		return;
	}
	uint8 cdb[16];
	uint32 cdb_addr = (flags & scsiCDBIsPointer) ? ReadMacInt32(pb + ioCDB) : pb + ioCDB;
	Mac2Host_memcpy(cdb, cdb_addr, cdb_len);

	std::vector<segment> segs;
	get_segments(pb, segs);
	uint32 transferred = 0;
	uint8 status = ScsiTargetCommand(target, cdb, cdb_len, segs, (flags & scsiDirectionMask) == scsiDirectionIn, transferred);

	D(bug(" ExecIO ID %d cmd %02x len %u -> status %d, %u bytes\n", target, cdb[0], data_length, status, transferred));
	WriteMacInt8(pb + ioSCSIstatus, status);
	WriteMacInt32(pb + ioDataResidual, data_length > transferred ? data_length - transferred : 0);

	if (status == STATUS_GOOD) {
		WriteMacInt16(pb + pbResult, 0);
		return;
	}

	// CHECK CONDITION: autosense
	uint32 sense_ptr = ReadMacInt32(pb + ioSensePtr);
	uint8 sense_len = ReadMacInt8(pb + ioSenseLength);
	if (!(flags & scsiDisableAutosense) && sense_ptr && sense_len) {
		uint8 sense[18];
		ScsiTargetSense(target, sense);
		uint8 n = sense_len < 18 ? sense_len : 18;
		Host2Mac_memcpy(sense_ptr, sense, n);
		WriteMacInt8(pb + ioSenseResidual, sense_len - n);
		WriteMacInt16(pb + ioResultFlags, scsiAutosenseValid);
	}
	WriteMacInt16(pb + pbResult, (uint16)scsiNonZeroStatus);
}
/*
 *  Old SCSI Manager calls (SCSIGet/SCSISelect/SCSICmd/SCSIRead/SCSIComplete,
 *  emulated in scsi.cpp, which collects the TIB's transfers into an S/G list)
 */

uint32 ScsiSimOldDispatch(uint16 selector)
{
	D(bug("_SCSIDispatch selector %d to the SCSI Manager 4.3\n", selector));
	return old_dispatch;
}

static void copy_padded(uint8 *dst, const char *src, size_t len)
{
	memset(dst, ' ', len);
	memcpy(dst, src, strlen(src) < len ? strlen(src) : len);
}

static void bus_inquiry(uint32 pb)
{
	if (ReadMacInt16(pb + pbLength) < SIZEOF_SCSIBusInquiryPB) {
		WriteMacInt16(pb + pbResult, (uint16)-7872);	// scsiPBLengthError
		return;
	}

	// Every field gets a value: callers (like Drive Setup 1.0 under Mac OS
	// 7.5.3) don't clear the parameter block, and range-check what they get.
	// Keep what the XPT may have put in already (I/O PB sizes, XPT version)
	uint16 io_pb_size = ReadMacInt16(pb + biIOpbSize), max_io_pb_size = ReadMacInt16(pb + biMaxIOpbSize);
	uint32 xpt_version = ReadMacInt32(pb + biXPTversion);
	Mac_memset(pb + biEngineCount, 0, SIZEOF_SCSIBusInquiryPB - biEngineCount);
	WriteMacInt32(pb + biXPTversion, xpt_version);
	WriteMacInt16(pb + biEngineCount, 0);
	WriteMacInt16(pb + biMaxTransferType, 1);
	WriteMacInt32(pb + biDataTypes, (1 << scsiDataBuffer) | (1 << scsiDataSG));
	WriteMacInt16(pb + biIOpbSize, io_pb_size ? io_pb_size : SIZEOF_SCSI_IO);
	WriteMacInt16(pb + biMaxIOpbSize, max_io_pb_size ? max_io_pb_size : SIZEOF_SCSI_IO);
	WriteMacInt8(pb + biHiBusID, bus_id > 0 ? bus_id : 0);
	WriteMacInt32(pb + biFeatureFlags, 0x80 | 0x10);	// scsiBusInternal, scsiBusOldCallCapable
	WriteMacInt8(pb + biVersionNumber, 1);
	WriteMacInt8(pb + biHBAInquiry, 0);
	WriteMacInt8(pb + biInitiatorID, 7);
	WriteMacInt32(pb + biFlagsSupported, scsiDirectionMask | scsiDisableAutosense | scsiCDBIsPointer);
	WriteMacInt16(pb + biMaxTarget, MAX_TARGETS);
	WriteMacInt16(pb + biMaxLUN, 0);
	uint8 s[16];
	copy_padded(s, "SheepShaver", 16); Host2Mac_memcpy(pb + biSIMVendor, s, 16);
	copy_padded(s, "SheepShaver", 16); Host2Mac_memcpy(pb + biHBAVendor, s, 16);
	copy_padded(s, "Emulated", 16); Host2Mac_memcpy(pb + biControllerFamily, s, 16);
	copy_padded(s, "Virtual SCSI", 16); Host2Mac_memcpy(pb + biControllerType, s, 16);
	Host2Mac_memcpy(pb + biSIMversion, (const uint8 *)"1.0 ", 4);
	Host2Mac_memcpy(pb + biHBAversion, (const uint8 *)"1.0 ", 4);
	WriteMacInt16(pb + pbResult, 0);
}


/*
 *  SIMaction: returns the MakeCallback routine to call with the pb, or 0
 */

uint32 ScsiSimAction(uint32 pb, uint32 statics)
{
	uint8 func = ReadMacInt8(pb + pbFunctionCode);
	D(bug("SIMaction pb %08x func %02x\n", pb, func));
	switch (func) {
		case SCSIExecIO:
			exec_io(pb);
			return make_callback;

		case SCSIBusInquiry:
			bus_inquiry(pb);
			return 0;

		case SCSINop:
		case SCSIReleaseQ:
		case SCSIAbortCommand:
		case SCSIResetBus:
		case SCSIResetDevice:
		case SCSITerminateIO:
			WriteMacInt16(pb + pbResult, 0);
			return make_callback;

		default:
			WriteMacInt16(pb + pbResult, (uint16)scsiFunctionNotAvailable);
			return 0;
	}
}
