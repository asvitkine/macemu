/*
 *  sony.cpp - Replacement .Sony driver (floppy drives)
 *
 *  Basilisk II (C) 1997-2008 Christian Bauer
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
 *  SEE ALSO
 *    Inside Macintosh: Devices, chapter 1 "Device Manager"
 *    Technote DV 05: "Drive Queue Elements"
 *    Technote DV 07: "Forcing Floppy Disk Size to be Either 400K or 800K"
 *    Technote DV 17: "Sony Driver: What Your Sony Drives For You"
 *    Technote DV 23: "Driver Education"
 *    Technote FL 24: "Don't Look at ioPosOffset for Devices"
 */

#include "sysdeps.h"

#include <string.h>
#include <atomic>
#include <vector>

#ifndef NO_STD_NAMESPACE
using std::vector;
#endif

#include "cpu_emulation.h"
#include "main.h"
#include "macos_util.h"
#include "rom_patches.h"
#include "sys.h"
#include "prefs.h"
#include "sony.h"

#define DEBUG 0
#include "debug.h"


// Floppy disk icon
const uint8 SonyDiskIcon[258] = {
	0x7f, 0xff, 0xff, 0xf8, 0x81, 0x00, 0x01, 0x04, 0x81, 0x00, 0x71, 0x02, 0x81, 0x00, 0x89, 0x01,
	0x81, 0x00, 0x89, 0x01, 0x81, 0x00, 0x89, 0x01, 0x81, 0x00, 0x89, 0x01, 0x81, 0x00, 0x89, 0x01,
	0x81, 0x00, 0x71, 0x01, 0x81, 0x00, 0x01, 0x01, 0x80, 0xff, 0xfe, 0x01, 0x80, 0x00, 0x00, 0x01,
	0x80, 0x00, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01,
	0x80, 0x00, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01, 0x87, 0xff, 0xff, 0xe1, 0x88, 0x00, 0x00, 0x11,
	0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11,
	0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11,
	0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11, 0x7f, 0xff, 0xff, 0xfe,

	0x7f, 0xff, 0xff, 0xf8, 0xff, 0xff, 0xff, 0xfc, 0xff, 0xff, 0xff, 0xfe, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f, 0xff, 0xff, 0xfe,

	0, 0
};

// Floppy drive icon
const uint8 SonyDriveIcon[258] = {
	0x7f, 0xff, 0xff, 0xf8, 0x81, 0x00, 0x01, 0x04, 0x81, 0x00, 0x71, 0x02, 0x81, 0x00, 0x89, 0x01,
	0x81, 0x00, 0x89, 0x01, 0x81, 0x00, 0x89, 0x01, 0x81, 0x00, 0x89, 0x01, 0x81, 0x00, 0x89, 0x01,
	0x81, 0x00, 0x71, 0x01, 0x81, 0x00, 0x01, 0x01, 0x80, 0xff, 0xfe, 0x01, 0x80, 0x00, 0x00, 0x01,
	0x80, 0x00, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01,
	0x80, 0x00, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01, 0x87, 0xff, 0xff, 0xe1, 0x88, 0x00, 0x00, 0x11,
	0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11,
	0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11,
	0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11, 0x88, 0x00, 0x00, 0x11, 0x7f, 0xff, 0xff, 0xfe,

	0x7f, 0xff, 0xff, 0xf8, 0xff, 0xff, 0xff, 0xfc, 0xff, 0xff, 0xff, 0xfe, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f, 0xff, 0xff, 0xfe,

	0, 0
};


// Disk format of a floppy image: 400K and 800K are GCR disks (400K
// single-sided), 720K and 1440K MFM ones.
enum FloppyFormat { FMT_UNKNOWN = -1, FMT_400K = 0, FMT_800K, FMT_720K, FMT_1440K };

// Struct for each drive
struct sony_drive_info {
	sony_drive_info() = default;
	sony_drive_info(void *fh_, bool ro) : fh(fh_), read_only(ro) {}

	void close_fh(void)
	{
		Sys_close(fh);
		Sys_close(saved_fh);
		fh = saved_fh = NULL;
	}

	int num = 0;				// Drive number
	void *fh = NULL;			// Floppy driver file handle
	void *saved_fh = NULL;		// Disk from the prefs while an inserted image is in the drive
	bool to_be_mounted = false;	// Flag: drive must be mounted in accRun
	bool read_only = false;		// Flag: force write protection
	bool inserted = false;		// Flag: image inserted while running (closed on eject)
	FloppyFormat formatted = FMT_UNKNOWN;	// Format the Mac gave the disk (Control 6), FMT_UNKNOWN = from image size
	uint32 status = 0;			// Mac address of drive status record
};

// List of drives handled by this driver
typedef vector<sony_drive_info> drive_vec;
static drive_vec drives;

// Icon addresses (Mac address space, set by PatchROM())
uint32 SonyDiskIconAddr;
uint32 SonyDriveIconAddr;

// Flag: Control(accRun) has been called, interrupt routine is now active
static bool acc_run_called = false;

// Image inserted while running (SonyInsertHandle()), waiting for interrupt time
static std::atomic<void *> pending_insert(nullptr);


/*
 *  Get reference to drive info or drives.end() if not found
 */

static drive_vec::iterator get_drive_info(int num)
{
	drive_vec::iterator info, end = drives.end();
	for (info = drives.begin(); info != end; ++info) {
		if (info->num == num)
			return info;
	}
	return info;
}


static constexpr loff_t kFloppySize400K = 400 * 1024;
static constexpr loff_t kFloppySize720K = 720 * 1024;
static constexpr loff_t kFloppySize800K = 800 * 1024;
static constexpr loff_t kFloppySize1440K = 1440 * 1024;
// Tagged 400K/800K DiskCopy 4.2 images (12-byte tags per 512-byte sector)
// after FileDiskLayout() strips the 84-byte header and aligns to 512 bytes.
static constexpr loff_t kDiskCopyHeaderSize = 84;
static constexpr loff_t kSectorMask = ~static_cast<loff_t>(0x1ff);
static constexpr loff_t kDiskCopyTagged400KSize = (419284 - kDiskCopyHeaderSize) & kSectorMask;
static constexpr loff_t kDiskCopyTagged800KSize = (838484 - kDiskCopyHeaderSize) & kSectorMask;

static FloppyFormat get_format_for_size(loff_t size)
{
	switch (size) {
		case kFloppySize400K:
		case kDiskCopyTagged400KSize:
			return FMT_400K;
		case kFloppySize800K:
		case kDiskCopyTagged800KSize:
			return FMT_800K;
		case kFloppySize720K:
			return FMT_720K;
		case kFloppySize1440K:
			return FMT_1440K;
		default:
			return FMT_UNKNOWN;
	}
}

static FloppyFormat get_disk_format(const sony_drive_info &info)
{
	if (info.fh == NULL) {
		return FMT_1440K;
	}
	if (info.formatted != FMT_UNKNOWN) {
		return info.formatted;
	}
	FloppyFormat fmt = get_format_for_size(SysGetFileSize(info.fh));
	return (fmt != FMT_UNKNOWN) ? fmt : FMT_1440K;
}

// The Sony driver's format list (as in the Quadra ROM): blocks, then flags,
// sectors per track and tracks (GCR disks have 8 to 12 sectors per track).
struct FloppyFormatInfo {
	FloppyFormat format;
	uint32 blocks;
	uint32 flags;
};

static const FloppyFormatInfo format_list[] = {
	{ FMT_400K,   800, 0x810a0050 },	// 400K: 1 side
	{ FMT_800K,  1600, 0x820a0050 },	// 800K: 2 sides
	{ FMT_720K,  1440, 0x82090050 },	// 720K: 2 sides, 9 sectors per track
	{ FMT_1440K, 2880, 0x92120050 },	// 1440K: 2 sides, high density, 18 sectors per track
};

// The formats the disk in the drive takes, as a slice of format_list.
static const FloppyFormatInfo *get_format_range(FloppyFormat cur_fmt, int *count)
{
	if (cur_fmt == FMT_1440K) {
		*count = 1;
		return &format_list[FMT_1440K];
	} else {
		*count = 3;
		return &format_list[FMT_400K];
	}
}

// Resolve Control(6)'s csParam (1-based index into the format list, 0 = current)
// to a FloppyFormat, or FMT_UNKNOWN if out of range.
static FloppyFormat resolve_requested_format(FloppyFormat cur_fmt, uint16 format_num)
{
	if (format_num == 0) {
		return cur_fmt;
	}
	int count;
	const FloppyFormatInfo *formats = get_format_range(cur_fmt, &count);
	if (format_num > count) {
		return FMT_UNKNOWN;
	}
	return formats[format_num - 1].format;
}

// Set the disk fields of the drive status for the disk in the drive.
static void set_disk_status(const sony_drive_info &info)
{
	FloppyFormat fmt = get_disk_format(info);
	WriteMacInt8(info.status + dsTwoSideFmt, fmt == FMT_400K ? 0 : 0xff);
	WriteMacInt8(info.status + dsMFMDisk, (fmt == FMT_720K || fmt == FMT_1440K) ? 0xff : 0);	// MFM (0 = GCR)
	WriteMacInt8(info.status + dsTwoMegFmt, fmt == FMT_1440K ? 0xff : 0);	// 1.44MB (0 = 720K)
}

// Control(6): format the disk in the requested format, zero-extending if needed.
// csParam: 1-based number in the format list, 0 = the current format.
// Like a real double-density disk, an image takes any of the double-density
// formats: a 400K image formatted as 800K becomes an 800K image (the Finder
// always offers 800K for these disks).
static int16 format_disk(sony_drive_info &info, uint32 pb)
{
	if (ReadMacInt8(info.status + dsDiskInPlace) <= 0) {
		return offLinErr;
	}
	if (info.read_only) {
		return wPrErr;
	}

	uint16 format_num = ReadMacInt16(pb + csParam);
	FloppyFormat new_fmt = resolve_requested_format(get_disk_format(info), format_num);
	if (new_fmt == FMT_UNKNOWN) {
		return paramErr;
	}

	loff_t size = SysGetFileSize(info.fh);
	loff_t new_size = static_cast<loff_t>(format_list[new_fmt].blocks) * 512;
	if (size < new_size) {
		vector<uint8> zero(static_cast<size_t>(new_size - size), 0);
		if (Sys_write(info.fh, zero.data(), size, zero.size()) != zero.size()) {
			return writErr;
		}
	}
	if (!SysFormat(info.fh)) {
		return writErr;
	}

	info.formatted = new_fmt;
	set_disk_status(info);
	return noErr;
}

// Status(6): return the list of supported disk formats.
// Like Apple's SuperDrive driver: a double-density disk takes 400K, 800K and
// 720K, a high-density one 1440K; an empty drive reports all supported formats
// with bit 6 (current format) clear.
static int16 get_format_list(const sony_drive_info &info, uint32 pb)
{
	int16 max = static_cast<int16>(ReadMacInt16(pb + csParam));
	if (max <= 0) {
		return paramErr;
	}

	uint32 adr = ReadMacInt32(pb + csParam + 2);
	FloppyFormat cur_fmt = FMT_UNKNOWN;
	const FloppyFormatInfo *formats = format_list;
	int count = sizeof(format_list) / sizeof(format_list[0]);
	if (ReadMacInt8(info.status + dsDiskInPlace) > 0) {
		cur_fmt = get_disk_format(info);
		formats = get_format_range(cur_fmt, &count);
	}

	// Upper byte of format flags:
	//  bit #7: number of tracks, sectors, and heads is valid
	//  bit #6: current disk has this format
	//  bit #5: <unused>
	//  bit #4: high density
	//  bits #3..#0: number of heads
	int n = (count < max) ? count : max;
	for (int i = 0; i < n; i++) {
		WriteMacInt32(adr + i * 8, formats[i].blocks);
		WriteMacInt32(adr + i * 8 + 4, formats[i].flags | (formats[i].format == cur_fmt ? 0x40000000 : 0));
	}
	WriteMacInt16(pb + csParam, n);
	return noErr;
}


/*
 *  Initialization
 */

void SonyInit(void)
{
	// No drives specified in prefs? Then add defaults
	if (PrefsFindString("floppy", 0) == NULL)
		SysAddFloppyPrefs();

	// Add drives specified in preferences
	int index = 0;
	const char *str;
	while ((str = PrefsFindString("floppy", index++)) != NULL) {
		bool read_only = false;
		if (str[0] == '*') {
			read_only = true;
			str++;
		}
		void *fh = Sys_open(str, read_only);
		if (fh) {
			drives.push_back(sony_drive_info(fh, SysIsReadOnly(fh)));
		}
	}

	// Always provide at least one drive so floppy images can be inserted while running
	if (drives.empty()) {
		drives.push_back(sony_drive_info(NULL, false));
	}
}


/*
 *  Deinitialization
 */

void SonyExit(void)
{
	Sys_close(pending_insert.exchange(nullptr));
	drive_vec::iterator info, end = drives.end();
	for (info = drives.begin(); info != end; ++info)
		info->close_fh();
	drives.clear();
}


/*
 *  Disk was inserted, flag for mounting
 */

bool SonyMountVolume(void *fh)
{
	drive_vec::iterator info = drives.begin(), end = drives.end();
	while (info != end && info->fh != fh) {
		++info;
	}
	if (info != end) {
		D(bug("Looking for disk in drive %d\n", info->num));
		if (SysIsDiskInserted(info->fh)) {
			info->formatted = FMT_UNKNOWN;
			info->read_only = SysIsReadOnly(info->fh);
			set_disk_status(*info);
			WriteMacInt8(info->status + dsDiskInPlace, 1);	// Inserted removable disk
			WriteMacInt8(info->status + dsWriteProt, info->read_only ? 0xff : 0);
			D(bug(" disk inserted, mounting\n"));
			info->to_be_mounted = true;
		}
		return true;
	} else {
		return false;
	}
}


static bool is_free_drive(const sony_drive_info &info)
{
	return info.status && ReadMacInt8(info.status + dsDiskInPlace) == 0;
}

static bool is_valid_floppy_size(loff_t size)
{
	return get_format_for_size(size) != FMT_UNKNOWN;
}

int SonyInsertHandle(void *fh)
{
	// Classic Mac OS's .Sony driver only handles standard floppy geometries;
	// non-floppy sizes return SONY_INSERT_NOT_FLOPPY so callers route them to CD-ROM.
	if (!is_valid_floppy_size(SysGetFileSize(fh))) {
		return SONY_INSERT_NOT_FLOPPY;
	}
	bool free_drive = false;
	for (const auto &info : drives) {
		if (is_free_drive(info)) {
			free_drive = true;
			break;
		}
	}
	if (!free_drive) {
		return SONY_INSERT_NO_DRIVE;
	}
	Sys_close(pending_insert.exchange(fh));
	return SONY_INSERT_OK;
}

int SonyInsertImage(const char *path)
{
	void *fh = Sys_open(path, false);
	if (fh == NULL) {
		return SONY_INSERT_OPEN_FAILED;
	}
	int res = SonyInsertHandle(fh);
	if (res != SONY_INSERT_OK) {
		Sys_close(fh);
	}
	return res;
}

static void insert_pending_image(void)
{
	void *fh = pending_insert.exchange(nullptr);
	if (fh == NULL) {
		return;
	}
	for (auto &info : drives) {
		if (is_free_drive(info)) {
			// Save the drive's original handle (e.g. a configured floppy from prefs)
			// so ejecting this hot-inserted image restores it.
			info.saved_fh = info.fh;
			info.fh = fh;
			info.inserted = true;
			info.formatted = FMT_UNKNOWN;
			info.read_only = SysIsReadOnly(fh);
			set_disk_status(info);
			WriteMacInt8(info.status + dsDiskInPlace, 1);
			WriteMacInt8(info.status + dsWriteProt, info.read_only ? 0xff : 0);
			D(bug(" image inserted in drive %d\n", info.num));
			info.to_be_mounted = true;
			return;
		}
	}
	Sys_close(fh);
}


/*
 *  Mount volumes for which the to_be_mounted flag is set
 *  (called during interrupt time)
 */

static void mount_mountable_volumes(void)
{
	insert_pending_image();

	drive_vec::iterator info, end = drives.end();
	for (info = drives.begin(); info != end; ++info) {

		// Mount disk if flagged
		if (info->to_be_mounted) {
			D(bug(" mounting drive %d\n", info->num));
			M68kRegisters r;
			r.d[0] = info->num;
			r.a[0] = 7;	// diskEvent
			Execute68kTrap(0xa02f, &r);		// PostEvent()
			info->to_be_mounted = false;
		}
	}
}


/*
 *  Set error code in DskErr
 */

static int16 set_dsk_err(int16 err)
{
	D(bug("set_dsk_err(%d)\n", err));
	WriteMacInt16(0x142, err);
	return err;
}


/*
 *  Driver Open() routine
 */

int16 SonyOpen(uint32 pb, uint32 dce)
{
	D(bug("SonyOpen\n"));

	// Set up DCE
	WriteMacInt32(dce + dCtlPosition, 0);
	WriteMacInt16(dce + dCtlQHdr + qFlags, (ReadMacInt16(dce + dCtlQHdr + qFlags) & 0xff00) | 3);	// Version number, must be >=3 or System 8 will replace us
	acc_run_called = false;

	// Install driver again with refnum -2 (HD20)
	uint32 utab = ReadMacInt32(0x11c);
	WriteMacInt32(utab + 4, ReadMacInt32(utab + 16));

	// Set up fake SonyVars
	WriteMacInt32(0x134, 0xdeadbeef);

	// Clear DskErr
	set_dsk_err(0);

	// Install drives
	drive_vec::iterator info, end = drives.end();
	for (info = drives.begin(); info != end; ++info) {

		info->num = FindFreeDriveNumber(1);
		info->to_be_mounted = false;

		{	// Always register drive even when empty so images can be inserted later

			// Allocate drive status record
			M68kRegisters r;
			r.d[0] = SIZEOF_DrvSts;
			Execute68kTrap(0xa71e, &r);		// NewPtrSysClear()
			if (r.a[0] == 0)
				continue;
			info->status = r.a[0];
			D(bug(" DrvSts at %08lx\n", info->status));

			// Set up drive status
			WriteMacInt16(info->status + dsQType, sony);
			WriteMacInt8(info->status + dsInstalled, 1);
			WriteMacInt8(info->status + dsSides, 0xff);
			WriteMacInt8(info->status + dsTwoSideFmt, 0xff);
			WriteMacInt8(info->status + dsNewIntf, 0xff);
			WriteMacInt8(info->status + dsMFMDrive, 0xff);	// SuperDrive (0 = 400/800K GCR drive)
			WriteMacInt8(info->status + dsMFMDisk, 0xff);	// MFM (0 = GCR)
			WriteMacInt8(info->status + dsTwoMegFmt, 0xff);	// 1.44MB (0 = 720K)

			// Disk in drive?
			if (info->fh && SysIsDiskInserted(info->fh)) {
				set_disk_status(*info);
				WriteMacInt8(info->status + dsDiskInPlace, 1);	// Inserted removable disk
				WriteMacInt8(info->status + dsWriteProt, info->read_only ? 0xff : 0);
				D(bug(" disk inserted, flagging for mount\n"));
				info->to_be_mounted = true;
			}

			// Add drive to drive queue
			D(bug(" adding drive %d\n", info->num));
			r.d[0] = (info->num << 16) | (SonyRefNum & 0xffff);
			r.a[0] = info->status + dsQLink;
			Execute68kTrap(0xa04e, &r);	// AddDrive()
		}
	}
	return noErr;
}


/*
 *  Driver Prime() routine
 */

int16 SonyPrime(uint32 pb, uint32 dce)
{
	WriteMacInt32(pb + ioActCount, 0);

	// Drive valid and disk inserted?
	drive_vec::iterator info = get_drive_info(ReadMacInt16(pb + ioVRefNum));
	if (info == drives.end())
		return set_dsk_err(nsDrvErr);
	if (!ReadMacInt8(info->status + dsDiskInPlace))
		return set_dsk_err(offLinErr);
	WriteMacInt8(info->status + dsDiskInPlace, 2);	// Disk accessed

	// Get parameters
	void *buffer = Mac2HostAddr(ReadMacInt32(pb + ioBuffer));
	size_t length = ReadMacInt32(pb + ioReqCount);
	loff_t position = ReadMacInt32(dce + dCtlPosition);
	if ((length & 0x1ff) || (position & 0x1ff))
		return set_dsk_err(paramErr);

	size_t actual = 0;
	if ((ReadMacInt16(pb + ioTrap) & 0xff) == aRdCmd) {

		// Read
		actual = Sys_read(info->fh, buffer, position, length);
		if (actual != length)
			return set_dsk_err(readErr);

		// Clear TagBuf
		WriteMacInt32(0x2fc, 0);
		WriteMacInt32(0x300, 0);
		WriteMacInt32(0x304, 0);

	} else {

		// Write
		if (info->read_only)
			return set_dsk_err(wPrErr);
		actual = Sys_write(info->fh, buffer, position, length);
		if (actual != length)
			return set_dsk_err(writErr);
	}

	// Update ParamBlock and DCE
	WriteMacInt32(pb + ioActCount, actual);
	WriteMacInt32(dce + dCtlPosition, ReadMacInt32(dce + dCtlPosition) + actual);
	return set_dsk_err(noErr);
}


/*
 *  Driver Control() routine
 */

int16 SonyControl(uint32 pb, uint32 dce)
{
	uint16 code = ReadMacInt16(pb + csCode);
	D(bug("SonyControl %d\n", code));

	// General codes
	switch (code) {
		case 1:		// KillIO (not supported)
			return set_dsk_err(-1);

		case 9:		// Track cache control (ignore, assume that host OS does the caching)
			return set_dsk_err(noErr);

		case 65:	// Periodic action (accRun, "insert" disks on startup)
			WriteMacInt16(dce + dCtlFlags, ReadMacInt16(dce + dCtlFlags) & ~0x2000);	// Disable periodic action
			acc_run_called = true;
			mount_mountable_volumes();
			PatchAfterStartup();		// Install patches after system startup
			return noErr;
	}

	// Drive valid?
	drive_vec::iterator info = get_drive_info(ReadMacInt16(pb + ioVRefNum));
	if (info == drives.end())
		return set_dsk_err(nsDrvErr);

	// Drive-specific codes
	int16 err = noErr;
	switch (code) {
		case 5:			// Verify disk
			if (ReadMacInt8(info->status + dsDiskInPlace) <= 0) {
				err = offLinErr;
			}
			break;

		case 6:			// Format disk
			err = format_disk(*info, pb);
			break;

		case 7:			// Eject
			if (ReadMacInt8(info->status + dsDiskInPlace) > 0) {
				SysEject(info->fh);
				WriteMacInt8(info->status + dsDiskInPlace, 0);
				info->formatted = FMT_UNKNOWN;
				if (info->inserted) {
					Sys_close(info->fh);
					info->fh = info->saved_fh;
					info->saved_fh = NULL;
					info->read_only = info->fh ? SysIsReadOnly(info->fh) : false;
					info->inserted = false;
				}
			}
			break;

		case 8:			// Set tag buffer (ignore, not supported)
			break;

		case 21:		// Get drive icon
			WriteMacInt32(pb + csParam, SonyDriveIconAddr);
			break;

		case 22:		// Get disk icon
			WriteMacInt32(pb + csParam, SonyDiskIconAddr);
			break;

		case 23:		// Get drive info
			if (info->num == 1) {
				WriteMacInt32(pb + csParam, 0x0004);	// Internal SuperDrive
			} else {
				WriteMacInt32(pb + csParam, 0x0104);	// External SuperDrive
			}
			break;

//		case 0x4350:	// Enable/disable retries ('CP') (not supported)
//			break;

//		case 0x4744:	// Get raw track data ('GD') (not supported)
//			break;

		case 0x5343:	// Format and write to disk ('SC') in one pass, used by DiskCopy to speed things up
			if (!ReadMacInt8(info->status + dsDiskInPlace)) {
				err = offLinErr;
			} else if (info->read_only) {
				err = wPrErr;
			} else {
				// Assume that the disk is already formatted and only write the data
				void *data = Mac2HostAddr(ReadMacInt32(pb + csParam + 2));
				size_t actual = Sys_write(info->fh, data, 0, 2880*512);
				if (actual != 2880*512)
					err = writErr;
			}
			break;

		default:
			printf("WARNING: Unknown SonyControl(%d)\n", code);
			err = controlErr;
			break;
	}

	return set_dsk_err(err);
}


/*
 *  Driver Status() routine
 */

int16 SonyStatus(uint32 pb, uint32 dce)
{
	uint16 code = ReadMacInt16(pb + csCode);
	D(bug("SonyStatus %d\n", code));

	// Drive valid?
	drive_vec::iterator info = get_drive_info(ReadMacInt16(pb + ioVRefNum));
	if (info == drives.end())
		return set_dsk_err(nsDrvErr);

	int16 err = noErr;
	switch (code) {
		case 6:			// Return list of supported disk formats
			err = get_format_list(*info, pb);
			break;

		case 8:			// Get drive status
			Mac2Mac_memcpy(pb + csParam, info->status, 22);
			break;

		case 10:		// Get disk type and MFM info
			WriteMacInt32(pb + csParam, (ReadMacInt32(info->status + dsMFMDrive) & 0xffffff00) | 0xfe);	// 0xfe = SWIM2 controller
			break;

//		case 0x4350:	// Measure disk speed at a given track ('CP') (not supported)
//			break;

		case 0x4456:	// Duplicator (DiskCopy) version supported ('DV'), enables the 'SC' control code above
			WriteMacInt16(pb + csParam, 0x0410);	// Version 4.1 and later
			break;

//		case 0x5250:	// Get floppy info record ('RP') (not supported)
//			break;

		case 0x5343:	// Get address header format byte ('SC')
			WriteMacInt8(pb + csParam, 0x02);	// 500 kbit/s (HD) MFM
			break;

		default:
			printf("WARNING: Unknown SonyStatus(%d)\n", code);
			err = statusErr;
			break;
	}

	return set_dsk_err(err);
}


void SonyRearmPeriodicAction(void)
{
	const uint32 utable = ReadMacInt32(0x11c);		// UTableBase
	const uint32 unit = (uint32)(~SonyRefNum);
	if (utable == 0 || ReadMacInt16(0x1d2) <= unit) {	// UnitNtryCnt
		return;
	}
	const uint32 dce_handle = ReadMacInt32(utable + unit * 4);
	if (dce_handle == 0) {
		return;
	}
	const uint32 dce = ReadMacInt32(dce_handle);
	if (dce == 0) {
		return;
	}
	WriteMacInt16(dce + dCtlFlags, ReadMacInt16(dce + dCtlFlags) | 0x2000);
}


/*
 *  Driver interrupt routine (1Hz) - check for volumes to be mounted
 */

void SonyInterrupt(void)
{
	if (!acc_run_called)
		return;

	mount_mountable_volumes();
}
