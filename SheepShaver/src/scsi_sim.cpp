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

// SCSI status and sense keys
enum {
	STATUS_GOOD = 0x00,
	STATUS_CHECK_CONDITION = 0x02
};

enum {
	SENSE_NO_SENSE = 0x00,
	SENSE_NOT_READY = 0x02,
	SENSE_ILLEGAL_REQUEST = 0x05,
	SENSE_DATA_PROTECT = 0x07
};

const int MAX_TARGETS = 7;			// IDs 0..6, the initiator is 7

struct scsi_disk {
	void *fh;
	bool cdrom;						// SCSI CD-ROM drive (read-only, removable, READ TOC)
	loff_t size;					// image size in bytes
	uint32 block_size;				// disks: 512, or what the image's driver descriptor map says;
									// CD-ROMs: 2048, or 512 when selected by MODE SELECT
	uint32 blocks;					// size / block_size
	bool read_only;
	uint8 sense_key, asc, ascq;		// pending sense data
};

static scsi_disk targets[MAX_TARGETS];
static int num_targets = 0;
static uint32 make_callback = 0;	// XPT's MakeCallback (68k-callable)
static int bus_id = -1;
static uint32 old_dispatch = 0;		// SCSI Manager 4.3's _SCSIDispatch


/*
 *  Initialization: open the images given by "scsidisk" prefs
 */

static void set_block_size(scsi_disk &d, uint32 block_size)
{
	d.block_size = block_size;
	d.blocks = uint32(d.size / block_size);
}

// Optional "<id>:" in front of the path selects the SCSI ID (0..6)
static int parse_scsi_id(const char *&str)
{
	if (str[0] >= '0' && str[0] < '0' + MAX_TARGETS && str[1] == ':') {
		int id = str[0] - '0';
		str += 2;
		return id;
	}
	return -1;
}

// Without an explicit ID, the first disk goes to ID 0 and the first CD-ROM
// to ID 3 (as on real Macs); the others to the next free ID from there
static int free_scsi_id(bool cdrom, const bool *used)
{
	int start = cdrom ? 3 : 0;
	for (int i = 0; i < MAX_TARGETS; i++) {
		int id = (start + i) % MAX_TARGETS;
		if (!used[id])
			return id;
	}
	return -1;
}

void ScsiSimInit(void)
{
	num_targets = 0;
	for (int i = 0; i < MAX_TARGETS; i++)
		targets[i].fh = NULL;

	// IDs given in the prefs first, so the automatic ones go around them
	bool used[MAX_TARGETS] = {false};
	for (int cdrom = 0; cdrom < 2; cdrom++) {
		const char *str;
		for (int index = 0; (str = PrefsFindString(cdrom ? "scsicdrom" : "scsidisk", index)) != NULL; index++) {
			int id = parse_scsi_id(str);
			if (id >= 0)
				used[id] = true;
		}
	}
	bool claimed[MAX_TARGETS] = {false};

	for (int cdrom = 0; cdrom < 2; cdrom++) {
		const char *pref = cdrom ? "scsicdrom" : "scsidisk";
		const char *str;
		for (int index = 0; (str = PrefsFindString(pref, index)) != NULL; index++) {
			int id = parse_scsi_id(str);
			if (id < 0) {
				id = free_scsi_id(cdrom, used);
				if (id >= 0)
					used[id] = true;
			}
			if (id < 0 || claimed[id]) {
				printf("WARNING: No free SCSI ID for %s, ignored\n", str);
				continue;
			}
			claimed[id] = true;
			bool read_only = cdrom;
			if (str[0] == '*') {
				read_only = true;
				str++;
			}
			void *fh = Sys_open(str, read_only);
			if (fh == NULL) {
				printf("WARNING: Cannot open SCSI %s image %s\n", cdrom ? "CD-ROM" : "disk", str);
				continue;
			}
			scsi_disk &d = targets[id];
			num_targets++;
			d.fh = fh;
			d.cdrom = cdrom;
			d.size = SysGetFileSize(fh);
			uint32 bs = cdrom ? 2048 : 512;
			uint8 ddm[4];
			if (!cdrom && Sys_read(fh, ddm, 0, 4) == 4 && ddm[0] == 'E' && ddm[1] == 'R') {
				uint32 ddm_bs = (ddm[2] << 8) | ddm[3];
				if (ddm_bs == 1024 || ddm_bs == 2048 || ddm_bs == 4096)
					bs = ddm_bs;
			}
			set_block_size(d, bs);
			d.read_only = read_only || SysIsReadOnly(fh);
			d.sense_key = SENSE_NO_SENSE;
			d.asc = d.ascq = 0;
			D(bug("SCSI %s ID %d: %s, %u blocks of %u bytes%s\n", cdrom ? "CD-ROM" : "disk", id, str, d.blocks, d.block_size, d.read_only ? ", read-only" : ""));
		}
	}
}

// Keep the Mac's startup disk choice: main.cpp writes "bootscsi" into PRAM at
// every start, so a SCSI device picked in the Startup Disk control panel
// would only last until SheepShaver quits. Put that choice into "bootscsi".
static void save_boot_choice(void)
{
	if (num_targets == 0 || !ScsiSimActive())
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
		if (id < MAX_TARGETS && targets[id].fh != NULL && !(zero && old_id < 0))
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
	for (int i = 0; i < MAX_TARGETS; i++) {
		if (targets[i].fh)
			Sys_close(targets[i].fh);
		targets[i].fh = NULL;
	}
	num_targets = 0;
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
	if (num_targets == 0)
		return;

	// Default startup record: sdExtDevID, sdPartition, sdSlotNum, sdSRsrcID.
	// All zeros (ID 0) is also what "no default" looks like, so that only
	// counts when asked for with "bootscsi"
	uint8 ext_dev = XPRAM[0x1378];
	if (XPRAM[0x137a] != 0 || XPRAM[0x137b] != 0 || (ext_dev == 0 && ScsiSimBootID() < 0))
		return;
	int id = ext_dev >> 3;
	if (id >= MAX_TARGETS || targets[id].fh == NULL)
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
	if (num_targets == 0)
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
 *  Data transfer between the image and the request's buffer or S/G list
 */

struct segment {
	uint32 addr, len;
};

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

static uint32 segments_size(const std::vector<segment> &segs)
{
	uint32 n = 0;
	for (size_t i = 0; i < segs.size(); i++)
		n += segs[i].len;
	return n;
}

// Copy host data to the request (data in); returns bytes copied
static uint32 copy_to_mac(const std::vector<segment> &segs, const uint8 *src, uint32 len)
{
	uint32 done = 0;
	for (size_t i = 0; i < segs.size() && done < len; i++) {
		uint32 n = segs[i].len < len - done ? segs[i].len : len - done;
		Host2Mac_memcpy(segs[i].addr, src + done, n);
		done += n;
	}
	return done;
}

// Copy the request's data (data out) to a host buffer; returns bytes copied
static uint32 copy_from_mac(const std::vector<segment> &segs, uint8 *dst, uint32 len)
{
	uint32 done = 0;
	for (size_t i = 0; i < segs.size() && done < len; i++) {
		uint32 n = segs[i].len < len - done ? segs[i].len : len - done;
		Mac2Host_memcpy(dst + done, segs[i].addr, n);
		done += n;
	}
	return done;
}

// Read or write image blocks directly from/to the request's memory
static uint32 transfer_blocks(const std::vector<segment> &segs, void *fh, loff_t offset, uint32 len, bool write)
{
	uint32 done = 0;
	for (size_t i = 0; i < segs.size() && done < len; i++) {
		uint32 n = segs[i].len < len - done ? segs[i].len : len - done;
		uint8 *host = Mac2HostAddr(segs[i].addr);
		size_t actual = write ? Sys_write(fh, host, offset + done, n) : Sys_read(fh, host, offset + done, n);
		done += actual;
		if (actual != n)
			break;
	}
	return done;
}


/*
 *  SCSI disk target
 */

static void set_sense(scsi_disk &d, uint8 key, uint8 asc, uint8 ascq = 0)
{
	d.sense_key = key;
	d.asc = asc;
	d.ascq = ascq;
}

static void make_sense_data(const scsi_disk &d, uint8 *sense)
{
	memset(sense, 0, 18);
	sense[0] = 0x70;				// current error, fixed format
	sense[2] = d.sense_key;
	sense[7] = 10;					// additional sense length
	sense[12] = d.asc;
	sense[13] = d.ascq;
}

static void put_be32(uint8 *p, uint32 v)
{
	p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

static void put_be16(uint8 *p, uint16 v)
{
	p[0] = v >> 8; p[1] = v;
}

static void copy_padded(uint8 *dst, const char *src, size_t len)
{
	memset(dst, ' ', len);
	memcpy(dst, src, strlen(src) < len ? strlen(src) : len);
}

// Simple geometry for the mode pages
static void geometry(uint32 blocks, uint32 &cyls, uint8 &heads, uint16 &sectors)
{
	heads = 16;
	sectors = 63;
	cyls = blocks / (heads * sectors);
	if (cyls == 0)
		cyls = 1;
}

// Append mode page `page` to buf, returns its length (0 = unknown page)
static int mode_page(const scsi_disk &d, uint8 page, int page_control, uint8 *buf)
{
	uint32 cyls; uint8 heads; uint16 sectors;
	geometry(d.blocks, cyls, heads, sectors);
	switch (page) {
		case 0x00:	// vendor specific (Apple drives have it; Drive Setup asks)
			buf[0] = 0x00; buf[1] = 0;
			return 2;
		case 0x01:	// read-write error recovery
			memset(buf, 0, 12);
			buf[0] = 0x01; buf[1] = 10;
			return 12;
		case 0x03:	// format device
			memset(buf, 0, 24);
			buf[0] = 0x03; buf[1] = 22;
			put_be16(buf + 10, sectors);
			put_be16(buf + 12, d.block_size);
			return 24;
		case 0x04:	// rigid disk geometry
			memset(buf, 0, 24);
			buf[0] = 0x04; buf[1] = 22;
			buf[2] = cyls >> 16; buf[3] = cyls >> 8; buf[4] = cyls;
			buf[5] = heads;
			put_be16(buf + 20, 5400);	// rotation rate
			return 24;
		case 0x08:	// caching
			memset(buf, 0, 12);
			buf[0] = 0x08; buf[1] = 10;
			return 12;
		case 0x30:	// Apple vendor page of Apple's drive firmware: Drive Setup only
					// initializes drives with it (unlike the CD-ROM page, the
					// string follows the page header directly)
			memset(buf, 0, 24);
			buf[0] = 0x30; buf[1] = 22;
			if (page_control != 1)
				memcpy(buf + 2, "APPLE COMPUTER, INC   ", 22);
			return 24;
		default:
			return 0;
	}
}

// CD-ROM mode pages (as QEMU's scsi-cd with the q800 quirks)
static int mode_page_cdrom(const scsi_disk &d, uint8 page, int page_control, uint8 *buf)
{
	switch (page) {
		case 0x01:	// read error recovery
			memset(buf, 0, 8);
			buf[0] = 0x01; buf[1] = 6;
			return 8;
		case 0x0d:	// CD device parameters
			memset(buf, 0, 8);
			buf[0] = 0x0d; buf[1] = 6;
			buf[3] = 0x01;				// inactivity timer
			buf[5] = 60; buf[7] = 75;	// S units per M unit, F units per S unit
			return 8;
		case 0x0e:	// CD audio control
			memset(buf, 0, 16);
			buf[0] = 0x0e; buf[1] = 14;
			buf[2] = 0x04;				// immediate
			buf[8] = 0x01; buf[9] = 0xff;	// port 0: channel 0, full volume
			buf[10] = 0x02; buf[11] = 0xff;	// port 1: channel 1
			return 16;
		case 0x2a:	// capabilities and mechanical status
			memset(buf, 0, 22);
			buf[0] = 0x2a; buf[1] = 20;
			buf[2] = 0x3b;				// reads CD-R, CD-RW, method 2, DVD-ROM...
			buf[4] = 0x7f;				// audio play, ...
			buf[5] = 0xff;
			buf[6] = 0x2d;				// eject, lock, tray loader
			buf[7] = 0x03;
			put_be16(buf + 8, 16 * 176);
			put_be16(buf + 10, 255);	// volume levels
			put_be16(buf + 12, 2048);	// buffer
			put_be16(buf + 14, 16 * 176);
			return 22;
		case 0x30:	// Apple vendor page: Mac OS checks it to recognize an Apple CD drive
			memset(buf, 0, 32);
			buf[0] = 0x30; buf[1] = 0x1e;
			if (page_control != 1)
				memcpy(buf + 2 + 8, "APPLE COMPUTER, INC   ", 22);
			return 32;
		default:
			return 0;
	}
}

static void lba_to_msf(uint8 *buf, uint32 lba)
{
	lba += 150;
	buf[0] = (lba / 75) / 60;
	buf[1] = (lba / 75) % 60;
	buf[2] = lba % 75;
}

// READ TOC: one data track, then the lead-out (sizes in 2048-byte frames)
static bool read_toc(const scsi_disk &d, const uint8 *cdb, std::vector<uint8> &out)
{
	bool msf = cdb[1] & 2;
	int format = cdb[2] & 0x0f;
	if (format == 0)
		format = cdb[9] >> 6;			// SCSI-2 drives (and Apple's drivers) put it here
	int start_track = cdb[6];
	uint32 frames = uint32(d.size / 2048);
	out.clear();
	out.push_back(0); out.push_back(0);
	out.push_back(1); out.push_back(1);	// first, last track (or session)
	if (format == 0) {
		if (start_track > 1 && start_track != 0xaa)
			return false;
		if (start_track <= 1) {
			uint8 t[8] = {0, 0x14, 1, 0, 0, 0, 0, 0};	// data track 1 at 0
			if (msf)
				lba_to_msf(t + 5, 0);
			out.insert(out.end(), t, t + 8);
		}
		uint8 lo[8] = {0, 0x16, 0xaa, 0, 0, 0, 0, 0};	// lead-out
		if (msf)
			lba_to_msf(lo + 5, frames);
		else
			put_be32(lo + 4, frames);
		out.insert(out.end(), lo, lo + 8);
	} else if (format == 1) {	// session info: one session, track 1 at 0
		uint8 t[8] = {0, 0x14, 1, 0, 0, 0, 0, 0};
		if (msf)
			lba_to_msf(t + 5, 0);
		out.insert(out.end(), t, t + 8);
	} else if (format == 2) {	// raw TOC: points A0 (first track), A1 (last), A2 (lead-out), track 1
		static const uint8 points[4] = {0xa0, 0xa1, 0xa2, 0x01};
		for (int i = 0; i < 4; i++) {
			uint8 t[11] = {1, 0x14, 0, points[i], 0, 0, 0, 0, 0, 0, 0};
			if (points[i] == 0xa0 || points[i] == 0xa1)
				t[8] = 1;				// track number in PMIN
			else if (points[i] == 0xa2) {
				if (msf)
					lba_to_msf(t + 8, frames);
				else
					put_be32(t + 7, frames);
			} else if (msf)
				lba_to_msf(t + 8, 0);
			out.insert(out.end(), t, t + 11);
		}
	} else
		return false;
	put_be16(&out[0], out.size() - 2);
	return true;
}

// Execute a CDB; data in is returned in `in`, data out is passed in the segments.
// Returns the SCSI status.
static uint8 execute_cdb(scsi_disk &d, const uint8 *cdb, int cdb_len,
                         const std::vector<segment> &segs, std::vector<uint8> &in, uint32 &transferred)
{
	transferred = 0;
	in.clear();
	uint8 op = cdb[0];

	// Command group length check
	int need = op < 0x20 ? 6 : op < 0x60 ? 10 : op < 0xa0 ? 16 : 12;
	if (cdb_len < need) {
		set_sense(d, SENSE_ILLEGAL_REQUEST, 0x24);	// invalid field in CDB
		return STATUS_CHECK_CONDITION;
	}

	// REQUEST SENSE reports and clears the pending sense; everything else clears it first
	if (op == 0x03) {
		uint8 sense[18];
		make_sense_data(d, sense);
		uint32 alloc = cdb[4];
		in.assign(sense, sense + (alloc < 18 ? alloc : 18));
		set_sense(d, SENSE_NO_SENSE, 0);
		return STATUS_GOOD;
	}
	set_sense(d, SENSE_NO_SENSE, 0);

	switch (op) {
		case 0x00:	// TEST UNIT READY
		case 0x04:	// FORMAT UNIT
		case 0x0b:	// SEEK(6)
		case 0x16:	// RESERVE
		case 0x17:	// RELEASE
		case 0x1b:	// START STOP UNIT
		case 0x1d:	// SEND DIAGNOSTIC
		case 0x1e:	// PREVENT ALLOW MEDIUM REMOVAL
		case 0x2b:	// SEEK(10)
		case 0x2f:	// VERIFY(10)
		case 0x35:	// SYNCHRONIZE CACHE(10)
			return STATUS_GOOD;

		case 0x15:		// MODE SELECT(6)
		case 0x55: {	// MODE SELECT(10): pages accepted and ignored, but a CD-ROM
						// takes the block size from the block descriptor (512 or 2048)
			bool ten = op == 0x55;
			uint32 len = ten ? (cdb[7] << 8) | cdb[8] : cdb[4];
			uint8 p[256];
			if (len > sizeof(p))
				len = sizeof(p);
			len = copy_from_mac(segs, p, len);
			transferred = len;
			uint32 hdr = ten ? 8 : 4;
			uint32 bd_len = ten ? (p[6] << 8) | p[7] : p[3];
			if (d.cdrom && len >= hdr + 8 && bd_len >= 8) {
				uint32 bs = (p[hdr + 5] << 16) | (p[hdr + 6] << 8) | p[hdr + 7];
				if (bs == 512 || bs == 2048) {
					set_block_size(d, bs);
					D(bug(" CD-ROM block size %u\n", bs));
				}
			}
			return STATUS_GOOD;
		}

		case 0x43: {	// READ TOC
			if (!d.cdrom) {
				set_sense(d, SENSE_ILLEGAL_REQUEST, 0x20);
				return STATUS_CHECK_CONDITION;
			}
			if (!read_toc(d, cdb, in)) {
				set_sense(d, SENSE_ILLEGAL_REQUEST, 0x24);
				return STATUS_CHECK_CONDITION;
			}
			uint32 alloc = (cdb[7] << 8) | cdb[8];
			if (in.size() > alloc)
				in.resize(alloc);
			return STATUS_GOOD;
		}

		case 0x12: {	// INQUIRY
			if (cdb[1] & 1) {	// vital product data pages: not supported
				set_sense(d, SENSE_ILLEGAL_REQUEST, 0x24);
				return STATUS_CHECK_CONDITION;
			}
			uint8 inq[36];
			memset(inq, 0, sizeof(inq));
			inq[0] = d.cdrom ? 0x05 : 0x00;	// CD-ROM / direct-access device
			inq[1] = d.cdrom ? 0x80 : 0x00;	// removable
			inq[2] = 0x02;			// SCSI-2
			inq[3] = 0x02;			// response data format
			inq[4] = sizeof(inq) - 5;
			// An Apple-shipped drive (as QEMU's q800 machine does): Drive
			// Setup only initializes drives it knows
			if (d.cdrom) {				// the drive of Apple's CD 300
				memcpy(inq + 8, "SONY    ", 8);
				memcpy(inq + 16, "CD-ROM CDU-8003A", 16);
				memcpy(inq + 32, "1.9a", 4);
			} else {
				// A Quantum Fireball TM 2.1 GB with Apple firmware: the
				// disk utilities of the time only initialize drives they
				// know (Drive Setup 1.0: "QUANTUM,FIREBALL*" plus the
				// Apple mode page 0x30), and take the size from READ CAPACITY
				memcpy(inq + 8, "QUANTUM ", 8);
				memcpy(inq + 16, "FIREBALL_TM2110S", 16);
				memcpy(inq + 32, "300X", 4);
			}
			uint32 alloc = cdb[4];
			in.assign(inq, inq + (alloc < sizeof(inq) ? alloc : sizeof(inq)));
			return STATUS_GOOD;
		}

		case 0x25: {	// READ CAPACITY(10)
			uint8 cap[8];
			put_be32(cap, d.blocks ? d.blocks - 1 : 0);
			put_be32(cap + 4, d.block_size);
			in.assign(cap, cap + 8);
			return STATUS_GOOD;
		}

		case 0x1a:		// MODE SENSE(6)
		case 0x5a: {	// MODE SENSE(10)
			bool ten = op == 0x5a;
			bool dbd = cdb[1] & 0x08;
			uint8 page = cdb[2] & 0x3f;
			int page_control = cdb[2] >> 6;
			if (d.cdrom && page == 0x30)
				dbd = true;			// else Mac OS doesn't recognize the drive (QEMU)
			uint32 alloc = ten ? (cdb[7] << 8) | cdb[8] : cdb[4];
			std::vector<uint8> r(ten ? 8 : 4, 0);
			if (!dbd) {		// block descriptor
				uint8 bd[8] = {0};
				uint32 b = d.blocks > 0xffffff ? 0xffffff : d.blocks;
				bd[1] = b >> 16; bd[2] = b >> 8; bd[3] = b;
				put_be32(bd + 4, d.block_size);
				bd[4] = 0;
				r.insert(r.end(), bd, bd + 8);
			}
			uint8 buf[32];
			D(bug(" MODE SENSE page %02x pc %d\n", page, page_control));
			if (page == 0x3f) {
				static const uint8 disk_pages[] = {0x01, 0x03, 0x04, 0x08, 0x30, 0x00};
				static const uint8 cd_pages[] = {0x01, 0x0d, 0x0e, 0x2a, 0x30};
				const uint8 *pages = d.cdrom ? cd_pages : disk_pages;
				size_t num_pages = d.cdrom ? sizeof(cd_pages) : sizeof(disk_pages);
				for (size_t i = 0; i < num_pages; i++) {
					int n = d.cdrom ? mode_page_cdrom(d, pages[i], page_control, buf) : mode_page(d, pages[i], page_control, buf);
					r.insert(r.end(), buf, buf + n);
				}
			} else {
				int n = d.cdrom ? mode_page_cdrom(d, page, page_control, buf) : mode_page(d, page, page_control, buf);
				if (n == 0) {
					set_sense(d, SENSE_ILLEGAL_REQUEST, 0x24);
					return STATUS_CHECK_CONDITION;
				}
				r.insert(r.end(), buf, buf + n);
			}
			if (ten) {
				put_be16(&r[0], r.size() - 2);
				r[3] = (d.read_only && !d.cdrom) ? 0x80 : 0;
				put_be16(&r[6], dbd ? 0 : 8);
			} else {
				r[0] = r.size() - 1;
				r[2] = (d.read_only && !d.cdrom) ? 0x80 : 0;
				r[3] = dbd ? 0 : 8;
			}
			if (r.size() > alloc)
				r.resize(alloc);
			in = r;
			return STATUS_GOOD;
		}

		case 0x08:		// READ(6)
		case 0x28:		// READ(10)
		case 0xa8:		// READ(12)
		case 0x0a:		// WRITE(6)
		case 0x2a: {	// WRITE(10)
			uint32 lba, count;
			if (op == 0x08 || op == 0x0a) {
				lba = ((cdb[1] & 0x1f) << 16) | (cdb[2] << 8) | cdb[3];
				count = cdb[4] ? cdb[4] : 256;
			} else if (op == 0xa8) {
				lba = (cdb[2] << 24) | (cdb[3] << 16) | (cdb[4] << 8) | cdb[5];
				count = (cdb[6] << 24) | (cdb[7] << 16) | (cdb[8] << 8) | cdb[9];
			} else {
				lba = (cdb[2] << 24) | (cdb[3] << 16) | (cdb[4] << 8) | cdb[5];
				count = (cdb[7] << 8) | cdb[8];
			}
			if (lba > d.blocks || count > d.blocks - lba) {
				set_sense(d, SENSE_ILLEGAL_REQUEST, 0x21);	// LBA out of range
				return STATUS_CHECK_CONDITION;
			}
			bool write = op == 0x0a || op == 0x2a;
			D(bug(" %s LBA %u count %u (block size %u)\n", write ? "write" : "read", lba, count, d.block_size));
			if (write && d.read_only) {
				set_sense(d, SENSE_DATA_PROTECT, 0x27);		// write protected
				return STATUS_CHECK_CONDITION;
			}
			uint32 len = count * d.block_size;
			uint32 avail = segments_size(segs);
			if (len > avail)
				len = avail;
			transferred = transfer_blocks(segs, d.fh, (loff_t)lba * d.block_size, len, write);
			if (transferred != len) {
				set_sense(d, write ? 0x03 : 0x03, write ? 0x0c : 0x11);	// medium error
				return STATUS_CHECK_CONDITION;
			}
			return STATUS_GOOD;
		}

		default:
			D(bug(" unsupported SCSI command %02x\n", op));
			set_sense(d, SENSE_ILLEGAL_REQUEST, 0x20);	// invalid command operation code
			return STATUS_CHECK_CONDITION;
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

	if (target >= MAX_TARGETS || targets[target].fh == NULL || lun != 0) {
		D(bug(" ExecIO ID %d LUN %d cmd %02x: no device\n", target, lun, ReadMacInt8(pb + ioCDB)));
		WriteMacInt16(pb + pbResult, (uint16)scsiSelectTimeout);
		return;
	}
	scsi_disk &d = targets[target];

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
	std::vector<uint8> in;
	uint32 transferred = 0;
	uint8 status = execute_cdb(d, cdb, cdb_len, segs, in, transferred);
	if (!in.empty() && (flags & scsiDirectionMask) == scsiDirectionIn)
		transferred = copy_to_mac(segs, &in[0], in.size());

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
		make_sense_data(d, sense);
		uint8 n = sense_len < 18 ? sense_len : 18;
		Host2Mac_memcpy(sense_ptr, sense, n);
		WriteMacInt8(pb + ioSenseResidual, sense_len - n);
		WriteMacInt16(pb + ioResultFlags, scsiAutosenseValid);
		set_sense(d, SENSE_NO_SENSE, 0);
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

bool ScsiSimTargetPresent(int id)
{
	return id >= 0 && id < MAX_TARGETS && targets[id].fh != NULL;
}

bool ScsiSimOldCommand(int id, int lun, const uint8 *cdb, int cdb_len, bool reading,
                       int sg_size, uint8 **sg_ptr, uint32 *sg_len, uint16 *stat)
{
	*stat = 0;
	if (!ScsiSimTargetPresent(id) || lun != 0)
		return false;
	scsi_disk &d = targets[id];

	std::vector<segment> segs;
	for (int i = 0; i < sg_size; i++) {
		segment s = {Host2MacAddr(sg_ptr[i]), sg_len[i]};
		segs.push_back(s);
	}
	std::vector<uint8> in;
	uint32 transferred = 0;
	uint8 status = execute_cdb(d, cdb, cdb_len, segs, in, transferred);
	if (!in.empty() && reading)
		transferred = copy_to_mac(segs, &in[0], in.size());
	D(bug(" old call ID %d cmd %02x -> status %d, %u bytes\n", id, cdb[0], status, transferred));
	*stat = status;
	return true;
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
