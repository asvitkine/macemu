/*
 *  scsi_target.cpp - SCSI disks and CD-ROM drives backed by image files
 *
 *  Basilisk II (C) Christian Bauer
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
 *  A SCSI disk per "scsidisk" image and a SCSI CD-ROM drive per "scsicdrom"
 *  image (IDs 0..6). The disk images are whole disks with an Apple partition
 *  map and driver partition, as Drive Setup or HD SC Setup make them; the Mac
 *  OS loads the driver from the disk. The devices answer the SCSI commands
 *  Apple's drivers and utilities use.
 *
 *  They are reached through the old SCSI Manager calls (_SCSIDispatch,
 *  scsi.cpp) and, in SheepShaver, through the SCSI Manager 4.3 (scsi_sim.cpp).
 */

#include <stdio.h>
#include <string.h>
#include <vector>

#include "sysdeps.h"
#include "cpu_emulation.h"
#include "main.h"
#include "prefs.h"
#include "sys.h"
#include "scsi_target.h"

#define DEBUG 0
#include "debug.h"


typedef ScsiSegment segment;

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

const int MAX_TARGETS = SCSI_MAX_TARGETS;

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


/*
 *  Initialization: open the images given by the "scsidisk" and "scsicdrom" prefs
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

void ScsiTargetInit(void)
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


/*
 *  Data transfer between the image and the request's buffer or S/G list
 */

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


/*
 *  Interface
 */

void ScsiTargetExit(void)
{
	for (int i = 0; i < MAX_TARGETS; i++) {
		if (targets[i].fh)
			Sys_close(targets[i].fh);
		targets[i].fh = NULL;
	}
	num_targets = 0;
}

int ScsiTargetCount(void)
{
	return num_targets;
}

bool ScsiTargetPresent(int id)
{
	return id >= 0 && id < MAX_TARGETS && targets[id].fh != NULL;
}

bool ScsiTargetIsCDROM(int id)
{
	return ScsiTargetPresent(id) && targets[id].cdrom;
}

int ScsiTargetBootID(void)
{
	int id = PrefsFindInt32("bootscsi");
	return ScsiTargetPresent(id) ? id : -1;
}

uint8 ScsiTargetCommand(int id, const uint8 *cdb, int cdb_len, const std::vector<ScsiSegment> &segs, bool data_in, uint32 &transferred)
{
	transferred = 0;
	if (!ScsiTargetPresent(id))
		return STATUS_CHECK_CONDITION;
	std::vector<uint8> in;
	uint8 status = execute_cdb(targets[id], cdb, cdb_len, segs, in, transferred);
	if (!in.empty() && data_in)
		transferred = copy_to_mac(segs, &in[0], in.size());
	return status;
}

void ScsiTargetSense(int id, uint8 *sense)
{
	if (!ScsiTargetPresent(id)) {
		memset(sense, 0, 18);
		return;
	}
	make_sense_data(targets[id], sense);
	set_sense(targets[id], SENSE_NO_SENSE, 0);
}


/*
 *  Old SCSI Manager calls (SCSIGet/SCSISelect/SCSICmd/SCSIRead/SCSIComplete,
 *  emulated in scsi.cpp, which collects the TIB's transfers into an S/G list)
 */

bool ScsiTargetOldCommand(int id, int lun, const uint8 *cdb, int cdb_len, bool reading,
                          int sg_size, uint8 **sg_ptr, uint32 *sg_len, uint16 *stat)
{
	*stat = 0;
	if (!ScsiTargetPresent(id) || lun != 0)
		return false;

	std::vector<segment> segs;
	for (int i = 0; i < sg_size; i++) {
		segment s = {Host2MacAddr(sg_ptr[i]), sg_len[i]};
		segs.push_back(s);
	}
	uint32 transferred = 0;
	uint8 status = ScsiTargetCommand(id, cdb, cdb_len, segs, reading, transferred);
	D(bug(" old call ID %d cmd %02x -> status %d, %u bytes\n", id, cdb[0], status, transferred));
	*stat = status;
	return true;
}
