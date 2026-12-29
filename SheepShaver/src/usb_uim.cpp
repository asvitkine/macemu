// usb_uim.cpp - Paravirtual USB Interface Module (UIM) and root hub
// SPDX-License-Identifier: GPL-2.0-or-later

// Called from the UIM stub's slots with the slot number and the caller's
// argument registers r3-r10. With the ROM's USB 1.2.x stack (table
// version 4) only the root hub is simulated; passed-through host devices
// are attached once the disk-based USB stack (version 6) loads.

#include "sysdeps.h"

#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <chrono>
#include <deque>
#include <memory>
#include <utility>
#include <vector>

#include "cpu_emulation.h"
#include "main.h"
#include "macos_util.h"
#include "prefs.h"
#include "thunks.h"
#include "usb_host.h"
#include "usb_uim.h"
#include "xlowmem.h"

SS_NS_USING

USBHostBackend *USBHost = NULL;	// set by the host USB backend, if the build has one
uint32 USBUIMResult2 = 0;		// r4 on return (64-bit results)

static uint32 uim_version = 6;	// dispatch table version of the loading USB stack

// Offset of ThePluginDispatchTable in the UIM's data section (= its TOC)
static const uint32 USB_UIM_TABLE_OFFSET = 0x80;

static void put_be16(std::vector<uint8> *buf, size_t off, uint16 v)
{
	(*buf)[off] = (uint8)(v >> 8);
	(*buf)[off + 1] = (uint8)(v & 0xff);
}

static void put_be32(std::vector<uint8> *buf, size_t off, uint32 v)
{
	(*buf)[off] = (uint8)(v >> 24);
	(*buf)[off + 1] = (uint8)((v >> 16) & 0xff);
	(*buf)[off + 2] = (uint8)((v >> 8) & 0xff);
	(*buf)[off + 3] = (uint8)(v & 0xff);
}

static void append_be32(std::vector<uint8> *buf, uint32 v)
{
	size_t off = buf->size();
	buf->resize(off + 4);
	put_be32(buf, off, v);
}

static void put_pstr(std::vector<uint8> *buf, size_t off, const char *s, size_t field_size)
{
	size_t len = strlen(s);
	if (len >= field_size) {
		len = field_size - 1;
	}
	(*buf)[off] = (uint8)len;
	memcpy(&(*buf)[off + 1], s, len);
}

// Compute the PEF export hash word for a symbol name
static uint32 pef_hashword(const char *name)
{
	int32 h = 0;
	size_t len = strlen(name);
	for (size_t i = 0; i < len; i++) {
		uint32 u = (uint32)h;
		int32 shifted = (int32)((u << 1) - (uint32)(h >> 16));
		h = shifted ^ (uint8)name[i];
	}
	uint32 low = ((uint32)h ^ (uint32)(h >> 16)) & 0xffff;
	return ((uint32)len << 16) | low;
}

// Build SheepShaver's paravirtual USB UIM: a PEF 'ndrv' code fragment that
// exports TheDriverDescription and ThePluginDispatchTable. Every table slot
// loads its slot number into r11 and jumps to NATIVE_USB_UIM via XLM_USB_UIM.
std::vector<uint8> USBBuildUIMStub(void)
{
	static const uint32 VERSION = 0x01008000;	// NumVersion 1.0.0 final
	static const uint32 TABLE_VERSION = 6;		// initial value; patched by UIMInitialize
	static const int NUM_SLOTS = 29;
	static const char DRIVER_NAME[] = "SheepUIM";

	// Implemented slots (5, 6, 9, 10, 13, 14, 17, 18 are empty in Apple's v4/v6 tables)
	static const uint8 slots[] = {
		1, 2, 3, 4, 7, 8, 11, 12, 15, 16,
		19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29
	};
	const size_t num_slots = sizeof(slots) / sizeof(slots[0]);

	// Code section: one 5-instruction (20-byte) stub per implemented slot
	std::vector<uint8> code;
	for (size_t k = 0; k < num_slots; k++) {
		append_be32(&code, 0x39600000u | (uint32)slots[k]);		// li    r11,slot
		append_be32(&code, 0x80000000u | (uint32)XLM_USB_UIM);	// lwz   r0,XLM_USB_UIM(0)
		append_be32(&code, 0x7c0903a6u);						// mtctr r0
		append_be32(&code, 0x4e800420u);						// bctr
		append_be32(&code, 0x60000000u);						// nop
	}

	// Data section: DriverDescription (128 bytes) + dispatch table + TVectors
	const uint32 table_off = USB_UIM_TABLE_OFFSET;
	const uint32 table_len = 4u * (NUM_SLOTS + 1);
	const uint32 tv_off = table_off + table_len;
	std::vector<uint8> data(tv_off + 8u * num_slots, 0);
	memcpy(&data[0], "mtej", 4);								// signature
	put_pstr(&data, 8, USB_UIM_MATCH_NAME, 32);					// DriverType.nameInfoStr
	put_be32(&data, 40, VERSION);								// DriverType.version
	put_be32(&data, 44, 0x4);									// runtime: under expert control
	put_pstr(&data, 48, DRIVER_NAME, 32);						// driver name
	put_be32(&data, 112, 1);									// 1 service
	memcpy(&data[116], "usb ", 4);
	put_be32(&data, 124, VERSION);

	put_be32(&data, table_off, TABLE_VERSION);
	std::vector<std::pair<uint32, bool> > relocs;				// (offset, is_code)
	for (size_t k = 0; k < num_slots; k++) {
		uint32 tv = tv_off + 8u * (uint32)k;
		uint32 entry_off = table_off + 4u * (uint32)slots[k];
		put_be32(&data, entry_off, tv);							// table -> TVector (data)
		relocs.push_back(std::make_pair(entry_off, false));
		put_be32(&data, tv, 20u * (uint32)k);					// TVector: code, TOC = data base
		relocs.push_back(std::make_pair(tv, true));
		relocs.push_back(std::make_pair(tv + 4, false));
	}

	// Loader section: relocations + exported symbols
	std::sort(relocs.begin(), relocs.end());
	std::vector<uint16> ri;
	uint32 pos = 0;
	for (size_t i = 0; i < relocs.size(); i++) {
		uint32 off = relocs[i].first;
		if (off != pos) {
			ri.push_back((uint16)(0xa000u | ((off >> 16) & 0x3ffu)));	// RelocSetPosition
			ri.push_back((uint16)(off & 0xffffu));
		}
		ri.push_back(relocs[i].second ? 0x4000u : 0x4200u);				// RelocBySectC / RelocBySectD
		pos = off + 4;
	}

	static const char *const export_names[2] = {"TheDriverDescription", "ThePluginDispatchTable"};
	const uint32 export_vals[2] = {0, table_off};
	std::vector<uint8> strings;
	uint32 name_offs[2];
	for (int k = 0; k < 2; k++) {
		name_offs[k] = (uint32)strings.size();
		size_t nlen = strlen(export_names[k]) + 1;
		strings.insert(strings.end(), (const uint8 *)export_names[k], (const uint8 *)export_names[k] + nlen);
	}

	const uint32 reloc_hdr_off = 56;
	const uint32 reloc_instr_off = reloc_hdr_off + 12;
	const uint32 strings_off = (reloc_instr_off + 2u * (uint32)ri.size() + 3u) & ~3u;
	const uint32 hash_off = (strings_off + (uint32)strings.size() + 3u) & ~3u;
	std::vector<uint8> loader(hash_off + 4 + 4 * 2 + 10 * 2, 0);
	put_be32(&loader, 0, 0xffffffffu);		// mainSection: none
	put_be32(&loader, 8, 0xffffffffu);		// initSection: none
	put_be32(&loader, 16, 0xffffffffu);		// termSection: none
	put_be32(&loader, 32, 1);				// relocSectionCount
	put_be32(&loader, 36, reloc_instr_off);	// relocInstrOffset
	put_be32(&loader, 40, strings_off);		// loaderStringsOffset
	put_be32(&loader, 44, hash_off);		// exportHashOffset
	put_be32(&loader, 52, 2);				// exportedSymbolCount
	put_be16(&loader, reloc_hdr_off, 1);						// sectionIndex = 1 (data)
	put_be32(&loader, reloc_hdr_off + 4, (uint32)ri.size());	// relocCount
	for (size_t k = 0; k < ri.size(); k++) {
		put_be16(&loader, reloc_instr_off + 2 * k, ri[k]);
	}
	memcpy(&loader[strings_off], &strings[0], strings.size());
	put_be32(&loader, hash_off, 2u << 18);	// 1 bucket: count = 2, first index = 0
	for (int k = 0; k < 2; k++) {
		put_be32(&loader, hash_off + 4 + 4 * k, pef_hashword(export_names[k]));
		size_t sym_off = hash_off + 12 + 10 * k;
		put_be32(&loader, sym_off, (1u << 24) | name_offs[k]);	// data symbol
		put_be32(&loader, sym_off + 4, export_vals[k]);
		put_be16(&loader, sym_off + 8, 1);						// section 1
	}

	// Container: 40-byte header + 3 section headers (28 bytes each), 16-byte aligned
	const uint32 sec_hdr_off = 40;
	const uint32 code_pos = (sec_hdr_off + 3 * 28 + 15u) & ~15u;
	const uint32 data_pos = (code_pos + (uint32)code.size() + 15u) & ~15u;
	const uint32 loader_pos = (data_pos + (uint32)data.size() + 15u) & ~15u;
	std::vector<uint8> pef(loader_pos + loader.size(), 0);
	memcpy(&pef[0], "Joy!peffpwpc", 12);
	put_be32(&pef, 12, 1);		// formatVersion
	put_be16(&pef, 32, 3);		// sectionCount
	put_be16(&pef, 34, 2);		// instSectionCount

	const struct {
		uint8 kind;
		uint8 share;
		uint32 pos;
		const std::vector<uint8> *body;
	} sections[3] = {
		{0, 4, code_pos, &code},
		{1, 1, data_pos, &data},
		{4, 4, loader_pos, &loader}
	};
	for (int k = 0; k < 3; k++) {
		size_t h = sec_hdr_off + 28 * k;
		uint32 len = (uint32)sections[k].body->size();
		uint32 inst_len = sections[k].kind != 4 ? len : 0;
		put_be32(&pef, h, 0xffffffffu);		// nameOffset: none
		put_be32(&pef, h + 8, inst_len);	// totalSize
		put_be32(&pef, h + 12, inst_len);	// unpackedSize
		put_be32(&pef, h + 16, len);		// packedSize
		put_be32(&pef, h + 20, sections[k].pos);
		pef[h + 24] = sections[k].kind;
		pef[h + 25] = sections[k].share;
		pef[h + 26] = 4;					// alignment = 16 bytes
		memcpy(&pef[sections[k].pos], &(*sections[k].body)[0], len);
	}
	return pef;
}

// Number of ports on the simulated root hub
static const int RH_PORTS = 4;

// Parse "usbdevice VVVV:PPPP" prefs entries (capped to the root hub port count)
std::vector<USBDeviceID> USBWantedDevices(void)
{
	std::vector<USBDeviceID> wanted;
	const char *str;
	for (int i = 0; wanted.size() < (size_t)RH_PORTS && (str = PrefsFindString("usbdevice", i)) != NULL; i++) {
		USBDeviceID id;
		if (sscanf(str, "%x:%x", &id.vid, &id.pid) == 2) {
			wanted.push_back(id);
		}
	}
	return wanted;
}

// USB frame number: one full-speed frame per millisecond since start
static uint64 usb_frame_number(void)
{
	static const auto t0 = std::chrono::steady_clock::now();
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
}

// Completions: a transfer's completion routine is called as
// proc(refcon, status, bytes remaining). They are queued and delivered on
// the USB stack's next polling call (frame number, periodic task), never
// from inside the transfer call that queued them.
struct usb_completion {
	uint32 proc;			// TVector
	uint32 refcon;
	int32 status;
	uint32 remaining;		// bytes not transferred
};
static std::deque<usb_completion> usb_done;

static void usb_complete(uint32 proc, uint32 refcon, int32 status, uint32 remaining)
{
	if (proc == 0) {
		return;
	}
	usb_completion c = {proc, refcon, status, remaining};
	usb_done.push_back(c);
}

static void usb_deliver_completions(void)
{
	static bool busy = false;	// completions run Mac code, which may be interrupted
	if (busy) {
		return;
	}
	busy = true;
	while (!usb_done.empty()) {
		usb_completion c = usb_done.front();
		usb_done.pop_front();
		CallMacOS3(uint32 (*)(uint32, int32, uint32), c.proc, c.refcon, c.status, c.remaining);
	}
	busy = false;
}

// Root hub simulation: a full-speed hub with RH_PORTS ports. It answers
// standard and hub class requests on its control endpoint and reports port
// changes on interrupt endpoint 1.
enum {	// wPortStatus / wPortChange bits
	PORT_CONNECTION = 0x0001,
	PORT_ENABLE = 0x0002,
	PORT_SUSPEND = 0x0004,
	PORT_OVER_CURRENT = 0x0008,
	PORT_RESET = 0x0010,
	PORT_POWER = 0x0100,
	PORT_LOW_SPEED = 0x0200
};

enum {	// hub port feature selectors
	F_PORT_ENABLE = 1,
	F_PORT_SUSPEND = 2,
	F_PORT_RESET = 4,
	F_PORT_POWER = 8,
	F_C_PORT_CONNECTION = 16,
	F_C_PORT_ENABLE = 17,
	F_C_PORT_SUSPEND = 18,
	F_C_PORT_OVER_CURRENT = 19,
	F_C_PORT_RESET = 20
};

static const uint8 rh_device_desc[18] = {
	18, 1, 0x10, 0x01,		// USB 1.1
	9, 0, 0,				// class hub
	8,						// max packet size 0
	0xac, 0x05, 0x05, 0x80,	// vendor 0x05ac, product 0x8005 (root hub)
	0x00, 0x01,				// release 1.00
	0, 0, 0,				// no strings
	1						// one configuration
};

static const uint8 rh_config_desc[25] = {
	9, 2, 25, 0, 1, 1, 0, 0xc0, 0,			// configuration: 1 interface, self-powered
	9, 4, 0, 0, 1, 9, 0, 0, 0,				// interface: 1 endpoint, class hub
	7, 5, 0x81, 3, 8, 0, 255				// endpoint 1 IN, interrupt, 8 bytes
};

static const uint8 rh_hub_desc[9] = {
	9, 0x29, RH_PORTS,
	0x02, 0x00,				// no power switching, ganged over-current
	1, 0,					// power-on to power-good 2 ms, no controller current
	0x00, 0xff				// no fixed devices, port power control mask
};

static struct {
	uint8 address;			// 0 until SET_ADDRESS completes
	uint8 pending_address;
	bool have_pending_address;
	uint8 config;
	uint8 setup[8];
	uint8 response[64];
	uint32 response_len;
	uint16 port_status[RH_PORTS];
	uint16 port_change[RH_PORTS];
	bool int_pending;		// status change interrupt transfer waiting
	uint32 int_proc;
	uint32 int_refcon;
	uint32 int_buffer;
	uint32 int_size;
	int reset_port;			// port reset last: its device answers address 0
} rh;

static void usb_dev_port_reset(int port);

// Passed-through devices are connected only for the USB stack of the "USB
// Support" extension (table version 6). The ROM's USB 1.2.x stack (version
// 4) runs before the Toolbox is up: for a device it has no driver for (a
// webcam, an audio device) it puts up its "software needed ... cannot be
// found" notice, which ends in an unimplemented trap before the icon
// parade. Until version 6 the host side is not even started, so the
// devices stay with the host while Mac OS starts up.
static USBHostBackend *usb_host(void)
{
	return uim_version >= 6 ? USBHost : NULL;
}

static void rh_reset(void)
{
	memset(&rh, 0, sizeof(rh));
	rh.reset_port = -1;
	for (int i = 0; i < RH_PORTS; i++) {
		rh.port_status[i] = PORT_POWER;
	}

	// Passed-through host devices: one port each, connected if plugged in
	USBHostBackend *host = usb_host();
	int n = host ? host->count() : 0;
	for (int i = 0; i < n && i < RH_PORTS; i++) {
		if (!host->present(i)) {
			continue;
		}
		rh.port_status[i] |= PORT_CONNECTION | (host->low_speed(i) ? PORT_LOW_SPEED : 0);
		rh.port_change[i] |= PORT_CONNECTION;
	}
}

static void rh_respond(const uint8 *data, uint32 len, uint16 wLength)
{
	rh.response_len = len < wLength ? len : wLength;
	if (rh.response_len > sizeof(rh.response)) {
		rh.response_len = sizeof(rh.response);
	}
	memcpy(rh.response, data, rh.response_len);
}

// Decode a setup packet and prepare the data stage, applying side effects
static void rh_setup(const uint8 *s)
{
	uint8 type = s[0];
	uint8 req = s[1];
	uint16 value = usb_le16(s + 2);
	uint16 index = usb_le16(s + 4);
	uint16 length = usb_le16(s + 6);
	rh.response_len = 0;
	int port = index - 1;
	bool port_ok = port >= 0 && port < RH_PORTS;
	uint8 buf[4] = {};

	switch ((type << 8) | req) {
		case 0x8006:		// GET_DESCRIPTOR (device)
		case 0xa006:		// GET_DESCRIPTOR (hub class)
			switch (value >> 8) {
				case 1:
					rh_respond(rh_device_desc, sizeof(rh_device_desc), length);
					break;
				case 2:
					rh_respond(rh_config_desc, sizeof(rh_config_desc), length);
					break;
				case 0x29:
				case 0:
					rh_respond(rh_hub_desc, sizeof(rh_hub_desc), length);
					break;
			}
			break;
		case 0x8000:		// GET_STATUS (device): self-powered
			buf[0] = 1;
			rh_respond(buf, 2, length);
			break;
		case 0x8100:
		case 0x8200:		// GET_STATUS (interface, endpoint)
			rh_respond(buf, 2, length);
			break;
		case 0xa000:		// GET_STATUS (hub)
			rh_respond(buf, 4, length);
			break;
		case 0xa300:		// GET_STATUS (port)
			if (port_ok) {
				usb_put_le16(buf, rh.port_status[port]);
				usb_put_le16(buf + 2, rh.port_change[port]);
				rh_respond(buf, 4, length);
			}
			break;
		case 0x8008:		// GET_CONFIGURATION
			rh_respond(&rh.config, 1, length);
			break;
		case 0x0005:		// SET_ADDRESS, effective after the status stage
			rh.pending_address = value & 0x7f;
			rh.have_pending_address = true;
			break;
		case 0x0009:		// SET_CONFIGURATION
			rh.config = value & 0xff;
			break;
		case 0x2303:		// SET_FEATURE (port)
			if (port_ok) {
				if (value == F_PORT_POWER) {
					rh.port_status[port] |= PORT_POWER;
				} else if (value == F_PORT_RESET && (rh.port_status[port] & PORT_CONNECTION)) {
					rh.port_status[port] |= PORT_ENABLE;
					rh.port_change[port] |= PORT_RESET;	// reset done at once
					rh.reset_port = port;				// its device is at address 0 now
					usb_dev_port_reset(port);
				} else if (value == F_PORT_SUSPEND) {
					rh.port_status[port] |= PORT_SUSPEND;
				}
			}
			break;
		case 0x2301:		// CLEAR_FEATURE (port)
			if (port_ok) {
				switch (value) {
					case F_PORT_ENABLE:
						rh.port_status[port] &= ~PORT_ENABLE;
						break;
					case F_PORT_SUSPEND:
						rh.port_status[port] &= ~PORT_SUSPEND;
						break;
					case F_PORT_POWER:
						rh.port_status[port] &= ~PORT_POWER;
						break;
					case F_C_PORT_CONNECTION:
						rh.port_change[port] &= ~PORT_CONNECTION;
						break;
					case F_C_PORT_ENABLE:
						rh.port_change[port] &= ~PORT_ENABLE;
						break;
					case F_C_PORT_SUSPEND:
						rh.port_change[port] &= ~PORT_SUSPEND;
						break;
					case F_C_PORT_OVER_CURRENT:
						rh.port_change[port] &= ~PORT_OVER_CURRENT;
						break;
					case F_C_PORT_RESET:
						rh.port_change[port] &= ~PORT_RESET;
						break;
				}
			}
			break;
		default:			// SET_FEATURE/CLEAR_FEATURE (device, hub) and others: accept
			break;
	}
}

// Complete the status change interrupt transfer if a port has changed
static void rh_check_status_change(void)
{
	if (!rh.int_pending) {
		return;
	}
	uint8 bitmap = 0;
	for (int i = 0; i < RH_PORTS; i++) {
		if (rh.port_change[i]) {
			bitmap |= (uint8)(1u << (i + 1));
		}
	}
	if (bitmap == 0) {
		return;
	}
	uint32 n = rh.int_size ? 1 : 0;
	if (n) {
		WriteMacInt8(rh.int_buffer, bitmap);
	}
	rh.int_pending = false;
	usb_complete(rh.int_proc, rh.int_refcon, 0, rh.int_size - n);
}

// Is this transfer for the root hub? Address 0 belongs to it until it has
// been given its own address (no real devices are attached yet).
static bool rh_addressed(uint32 address)
{
	return address == rh.address;
}

// v4 UIMControlTransfer(refcon, completion, buffer, rounding, address, endpoint, size, direction)
// direction: 0 OUT, 1 IN, 2 SETUP
static void rh_control_transfer(uint32 refcon, uint32 proc, uint32 buffer, uint32 size, uint32 direction)
{
	uint32 remaining = 0;
	if (direction == 2) {					// setup stage
		for (int i = 0; i < 8; i++) {
			rh.setup[i] = ReadMacInt8(buffer + i);
		}
		rh_setup(rh.setup);
		remaining = size > 8 ? size - 8 : 0;
	} else if (size > 0 && direction == 1) {	// IN data stage
		uint32 n = rh.response_len < size ? rh.response_len : size;
		Host2Mac_memcpy(buffer, rh.response, n);
		remaining = size - n;
	} else if (size > 0) {					// OUT data stage: ignored
		remaining = 0;
	} else {								// status stage
		if (rh.have_pending_address) {
			rh.address = rh.pending_address;
			rh.have_pending_address = false;
		}
	}
	usb_complete(proc, refcon, 0, remaining);
	rh_check_status_change();		// a port feature may have changed something
}

// Passed-through devices: control transfers are forwarded to the host
// device, one phase per call like for the root hub. SET_ADDRESS is handled
// here (the host device keeps its own address).
enum {
	kUSBEndpointStallErr = -6912,
	kUSBNotRespondingErr = -6911,
	kUSBAbortedErr = -6982
};

static struct usb_dev_state {
	uint8 address;			// assigned by the Mac (0 = default address)
	uint8 pending_address;
	bool have_pending_address;
	uint8 setup[8];
	int32 status;			// result of a request without data stage
} usb_devs[RH_PORTS];

// A port reset puts its device back at the default address
static void usb_dev_port_reset(int port)
{
	usb_devs[port].address = 0;
	usb_devs[port].have_pending_address = false;
}

// Port whose device has this address, or -1
static int usb_dev_port(uint32 address)
{
	if (address == 0) {
		return rh.reset_port >= 0 && usb_devs[rh.reset_port].address == 0 ? rh.reset_port : -1;
	}
	for (int i = 0; i < RH_PORTS; i++) {
		if (usb_devs[i].address == address && (rh.port_status[i] & PORT_CONNECTION)) {
			return i;
		}
	}
	return -1;
}

static int32 usb_host_status(int r)
{
	return r == USB_HOST_STALL ? kUSBEndpointStallErr : kUSBNotRespondingErr;
}

static void usb_dev_control_transfer(int port, uint32 refcon, uint32 proc, uint32 buffer, uint32 size, uint32 direction)
{
	usb_dev_state &d = usb_devs[port];
	uint16 length = usb_le16(d.setup + 6);

	if (direction == 2) {					// setup stage
		for (int i = 0; i < 8; i++) {
			d.setup[i] = ReadMacInt8(buffer + i);
		}
		length = usb_le16(d.setup + 6);
		d.status = 0;
		if (d.setup[0] == 0x00 && d.setup[1] == 0x05) {		// SET_ADDRESS
			d.pending_address = d.setup[2] & 0x7f;
			d.have_pending_address = true;
		} else if (length == 0) {			// no data stage: run it now
			int r = USBHost->control(port, d.setup, NULL, 0);
			if (r < 0) {
				d.status = usb_host_status(r);
			}
		}
		usb_complete(proc, refcon, d.status, 0);
		return;
	}

	if (size > 0) {							// data stage
		uint32 n = size < length ? size : length;
		std::vector<uint8> data(n ? n : 1);
		if (direction == 0 && n > 0) {
			Mac2Host_memcpy(&data[0], buffer, n);
		}
		int r = USBHost->control(port, d.setup, &data[0], n);
		if (r < 0) {
			usb_complete(proc, refcon, usb_host_status(r), size);
			return;
		}
		uint32 transferred = (uint32)r;
		if (transferred > n) {
			transferred = n;
		}
		if (direction == 1 && transferred > 0) {
			Host2Mac_memcpy(buffer, &data[0], transferred);
		}
		usb_complete(proc, refcon, 0, size - transferred);
		return;
	}

	// status stage
	if (d.have_pending_address) {
		d.address = d.pending_address;
		d.have_pending_address = false;
	}
	usb_complete(proc, refcon, 0, 0);
}

// Bulk and interrupt transfers to passed-through devices run
// asynchronously on the host; finished ones are collected on the USB
// stack's polling calls and completed with their data.
struct usb_xfer {
	uint32 tag;
	int port;
	uint8 ep;				// endpoint address, bit 7 = IN
	uint32 proc;			// completion
	uint32 refcon;
	uint32 buffer;			// Mac buffer
	uint32 size;
	bool discarded;			// cancelled on UIMInitialize; free once reaped
	std::vector<uint8> data;
};
static std::deque<std::unique_ptr<usb_xfer> > usb_xfers;
static uint32 usb_next_tag = 1;

// Cancel any in-flight host transfers (e.g. on UIMInitialize); keep the
// buffers alive until libusb finishes cancelling and usb_reap_transfers() reaps them
static void usb_reset_xfers(void)
{
	for (size_t i = 0; i < usb_xfers.size(); i++) {
		usb_xfer *x = usb_xfers[i].get();
		if (!x->discarded) {
			x->discarded = true;
			if (USBHost) {
				USBHost->cancel(x->port, x->ep);
			}
		}
	}
}

// Build a USB endpoint address byte (bit 7 = IN when direction == 1)
static uint8 usb_ep_addr(uint32 endpoint, uint32 direction)
{
	return (uint8)((endpoint & 0x0f) | (direction == 1 ? 0x80 : 0));
}

// v4 bulk/interrupt transfer(address, endpoint, refcon, completion, buffer, rounding, size, direction)
static void usb_dev_data_transfer(int type, uint32 address, uint32 endpoint, uint32 refcon, uint32 proc,
                                  uint32 buffer, uint32 size, uint32 direction)
{
	int port = usb_dev_port(address);
	if (port < 0) {
		usb_complete(proc, refcon, kUSBNotRespondingErr, size);
		return;
	}
	std::unique_ptr<usb_xfer> x(new usb_xfer);
	x->tag = usb_next_tag++;
	x->port = port;
	x->ep = usb_ep_addr(endpoint, direction);
	x->proc = proc;
	x->refcon = refcon;
	x->buffer = buffer;
	x->size = size;
	x->discarded = false;
	x->data.resize(size ? size : 1);
	if (direction != 1 && size) {
		Mac2Host_memcpy(&x->data[0], buffer, size);
	}
	if (!USBHost->submit(port, x->ep, type, &x->data[0], size, x->tag)) {
		// An interrupt endpoint we cannot reach (a device opened for its
		// descriptors only) never has data: leave the transfer pending, like
		// a device that keeps NAKing, instead of failing it (the class driver
		// would retry at once, forever). Bulk transfers fail.
		if (type != USBHostBackend::INTERRUPT) {
			usb_complete(proc, refcon, kUSBNotRespondingErr, size);
		}
		return;
	}
	usb_xfers.push_back(std::move(x));
}

// Collect finished host transfers and queue their completions
static void usb_reap_transfers(void)
{
	static bool busy = false;	// the USB interrupt may arrive during a UIM call
	if (busy) {
		return;
	}
	busy = true;
	uint32 tag;
	int result;
	bool cancelled;
	while (USBHost && USBHost->reap(&tag, &result, &cancelled)) {
		for (size_t i = 0; i < usb_xfers.size(); i++) {
			if (usb_xfers[i]->tag != tag) {
				continue;
			}
			std::unique_ptr<usb_xfer> x = std::move(usb_xfers[i]);
			usb_xfers.erase(usb_xfers.begin() + i);
			if (!x->discarded) {
				int32 status = cancelled ? kUSBAbortedErr : result >= 0 ? 0 : usb_host_status(result);
				uint32 n = result >= 0 ? (uint32)result : 0;
				if (n > x->size) {
					n = x->size;
				}
				if ((x->ep & 0x80) && n > 0) {
					Host2Mac_memcpy(x->buffer, &x->data[0], n);
				}
				usb_complete(x->proc, x->refcon, status, x->size - n);
			}
			break;
		}
	}
	busy = false;
}

// Devices plugged in or out on the host become root hub port connection
// changes; Mac OS's hub driver then enumerates or removes them
static void usb_hotplug(void)
{
	if (usb_host() == NULL) {
		return;
	}
	uint32 mask = USBHost->changes();
	if (mask == 0) {
		return;
	}
	int n = USBHost->count();
	for (int i = 0; i < n && i < RH_PORTS; i++) {
		if (!(mask & (1u << i))) {
			continue;
		}
		rh.port_status[i] &= ~(PORT_CONNECTION | PORT_ENABLE | PORT_SUSPEND | PORT_LOW_SPEED);
		if (USBHost->present(i)) {
			rh.port_status[i] |= PORT_CONNECTION | (USBHost->low_speed(i) ? PORT_LOW_SPEED : 0);
		}
		rh.port_change[i] |= PORT_CONNECTION;
		usb_devs[i].address = 0;
		usb_devs[i].have_pending_address = false;
		if (rh.reset_port == i) {
			rh.reset_port = -1;
		}
	}
	rh_check_status_change();
}

// USB interrupt (INTFLAG_USB): host transfers have finished. Mac OS may be
// waiting for one without calling the USB stack, so complete them now, as a
// host controller's interrupt would.
void USBInterrupt(void)
{
	usb_hotplug();
	usb_reap_transfers();
	usb_deliver_completions();
}

// Shut down the host USB backend and release any pending transfer buffers
void USBExit(void)
{
	if (USBHost) {
		USBHost->shutdown();
	}
	usb_xfers.clear();
	usb_done.clear();
}

// Cancel the host transfers of an endpoint (address, endpoint, direction)
static void usb_dev_abort(uint32 address, uint32 endpoint, uint32 direction)
{
	int port = usb_dev_port(address);
	if (port < 0 || (endpoint & 0x0f) == 0) {
		return;
	}
	USBHost->cancel(port, usb_ep_addr(endpoint, direction));
}

uint32 USBUIMCall(uint32 slot, uint32 toc, uint32 ret, uint32 a1, uint32 a2, uint32 a3, uint32 a4, uint32 a5, uint32 a6, uint32 a7, uint32 a8)
{
	// Polling calls from the USB stack deliver finished transfers
	if (slot == 22 || slot == 24 || slot == 25 || (slot == 28 && uim_version == 6)) {
		usb_hotplug();
		usb_reap_transfers();
		usb_deliver_completions();
	}

	switch (slot) {
		case 1: {			// UIMInitialize
			// Give the dispatch table the version the loading USB stack
			// expects: the ROM's USB 1.2.x Expert runs from the ROM
			// (version 4), disk-based USB 1.4-1.5.9 from RAM (version 6)
			uint32 version = (ret >= ROMBase && ret < ROMBase + ROM_SIZE) ? 4 : 6;
			WriteMacInt32(toc + USB_UIM_TABLE_OFFSET, version);
			uim_version = version;
			usb_reset_xfers();
			rh_reset();
			memset(usb_devs, 0, sizeof(usb_devs));
			usb_done.clear();
			// The USB-to-ADB shim that Mac OS starts once a USB bus exists
			// calls the keyboard hook in ExpandMem+0x294 and chains to it.
			// SheepShaver's emulated ADB never sets that hook, so give it a
			// routine that does nothing (68k RTS) instead of NULL.
			uint32 em = ReadMacInt32(0x2b6);
			if (em && ReadMacInt32(em + 0x294) == 0) {
				static uint32 rts_proc = 0;
				if (rts_proc == 0) {
					rts_proc = SheepMem::ReserveProc(4);
					WriteMacInt16(rts_proc, 0x4e75);	// rts
				}
				WriteMacInt32(em + 0x294, rts_proc);
			}
			return 0;
		}
		case 25: {			// current frame number (64-bit)
			uint64 frame = usb_frame_number();
			if (uim_version == 4) {			// v4: UIMGetFrameNumber(UInt64 *)
				if (RAMSize >= 8 && a1 >= RAMBase && a1 - RAMBase <= RAMSize - 8) {
					WriteMacInt32(a1, (uint32)(frame >> 32));
					WriteMacInt32(a1 + 4, (uint32)frame);
				}
				return 0;
			}
			USBUIMResult2 = (uint32)frame;	// v6: returned in r3:r4
			return (uint32)(frame >> 32);
		}
		case 4:				// UIMControlTransfer: same layout in v4 and v6
			if (rh_addressed(a5)) {
				rh_control_transfer(a1, a2, a3, a7, a8);
			} else {
				int port = USBHost ? usb_dev_port(a5) : -1;
				if (port >= 0) {
					usb_dev_control_transfer(port, a1, a2, a3, a7, a8);
				} else {
					usb_complete(a2, a1, kUSBNotRespondingErr, a7);	// nothing at that address
				}
			}
			return 0;
		case 8:				// UIMBulkTransfer(refcon, completion, buffer, rounding, address, endpoint, size, direction)
			if (USBHost) {		// same layout as control, unlike interrupt
				usb_dev_data_transfer(USBHostBackend::BULK, a5, a6, a1, a2, a3, a7, a8);
			}
			return 0;
		case 19:			// UIMAbortEndpoint(address, endpoint, direction)
		case 20:			// UIMEDDelete
			if (USBHost && !rh_addressed(a1)) {
				usb_dev_abort(a1, a2, a3);
			}
			return 0;
		case 21:			// UIMClearEndPointStall(address, endpoint, direction)
			if (USBHost && !rh_addressed(a1)) {
				int port = usb_dev_port(a1);
				if (port >= 0 && (a2 & 0x0f)) {
					USBHost->clear_halt(port, usb_ep_addr(a2, a3));
				}
			}
			return 0;
		case 12:			// UIMInterruptTransfer, v4 and v6 (address, endpoint, refcon, completion, buffer, rounding, size, direction)
			if (!rh_addressed(a1) && USBHost) {
				usb_dev_data_transfer(USBHostBackend::INTERRUPT, a1, a2, a3, a4, a5, a7, a8);
				return 0;
			}
			if (rh_addressed(a1) && a2 == 1) {
				rh.int_pending = true;
				rh.int_refcon = a3;
				rh.int_proc = a4;
				rh.int_buffer = a5;
				rh.int_size = a7;
				rh_check_status_change();
			}
			return 0;
		case 29:			// available bandwidth (bytes per frame), full-speed bus
			return 1500;
		default:			// noErr; transfers stay pending for now
			return 0;
	}
}
