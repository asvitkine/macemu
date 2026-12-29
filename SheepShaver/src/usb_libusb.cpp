// usb_libusb.cpp - Host USB devices through libusb (experimental)
// SPDX-License-Identifier: GPL-2.0-or-later

// The devices named by "usbdevice VVVV:PPPP" prefs are passed through, one
// root hub port per pref, in pref order. They may be plugged in and out
// while the emulator runs: the event thread scans the device list about
// once a second and reports arrivals and removals, which the emulator
// thread applies (changes()). A device libusb can open (on Windows: bound to
// WinUSB, e.g. with winusb-switch, or a HID device) gets its control requests
// forwarded. A device it cannot open is served in "descriptors only" mode:
// the Mac gets its real device and configuration descriptors, which the host
// has cached, and simple requests are accepted, so it can be enumerated
// without changing its host driver.
//
// Where the host has its own drivers on a device's interfaces (macOS,
// Linux), they are detached when the device is opened and attached again
// when the emulator quits, as QEMU's usb-host does. On macOS that needs
// root; without it the interfaces stay with macOS.

#include "sysdeps.h"

#ifdef HAVE_LIBUSB

#include <libusb.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "main.h"
#include "prefs.h"
#include "usb_host.h"

SS_NS_USING

class LibUSBHost : public USBHostBackend {
public:
	LibUSBHost() : ctx(NULL), started(false), quit(false) {}
	virtual ~LibUSBHost();

	virtual int count(void) { start(); return (int)devs.size(); }
	virtual bool present(int dev) { start(); return valid(dev) && devs[dev].present; }
	virtual uint32 changes(void);
	virtual bool low_speed(int dev) { return valid(dev) && devs[dev].low_speed; }
	virtual int control(int dev, const uint8 *setup, uint8 *data, int length);
	virtual bool submit(int dev, uint8 ep, int type, uint8 *data, int length, uint32 tag);
	virtual bool reap(uint32 *tag, int *result, bool *cancelled);
	virtual void cancel(int dev, uint8 ep);
	virtual void clear_halt(int dev, uint8 ep);
	virtual void shutdown(void);

private:
	struct Device {
		unsigned vid;				// from the prefs
		unsigned pid;
		bool present;
		libusb_device *dev;			// NULL when unplugged
		libusb_device_handle *handle;	// NULL: descriptors only
		bool low_speed;
		bool high_speed;			// faster than the Mac's USB 1.1 bus
		std::vector<int> detached;	// interfaces taken from a host driver
	};

	struct Pending {
		libusb_transfer *xfer;
		libusb_device_handle *handle;
		int dev;
		uint8 ep;
		uint32 tag;
	};
	struct Done {
		uint32 tag;
		int result;
		bool cancelled;
	};
	struct Event {
		int slot;
		libusb_device *dev;
	};

	void start(void);
	bool valid(int dev) { return dev >= 0 && dev < (int)devs.size(); }
	void attach(int slot, libusb_device *dev);
	void detach(int slot);
	void detach_host_drivers(Device &d);
	void attach_host_drivers(Device &d);
	bool scan(void);
	void event_loop(void);
	int cached_request(Device &d, const uint8 *setup, uint8 *data, int length);
	static int config_bytes(libusb_device *dev, int index, std::vector<uint8> &out);
	static void clamp_bulk_packets(uint8 *config, size_t len);
	static int map_error(int err) { return err == LIBUSB_ERROR_PIPE ? USB_HOST_STALL : USB_HOST_ERROR; }
	static void LIBUSB_CALL transfer_done(libusb_transfer *xfer);

	libusb_context *ctx;
	bool started;
	std::vector<Device> devs;

	// Asynchronous transfers: libusb events are handled in their own thread
	// (Windows has no pollable libusb file descriptors); finished transfers
	// wait in a queue until the emulator reaps them.
	std::mutex lock;
	std::vector<Pending> pending;
	std::deque<Done> done;
	std::thread events;
	std::atomic<bool> quit;

	// Hotplug: the event thread's view of which device is in which slot,
	// and the arrivals (dev) and removals (NULL) it found
	std::vector<libusb_device *> known;
	std::deque<Event> events_found;
	std::vector<libusb_device_handle *> closing;	// unplugged, transfers pending
};

LibUSBHost::~LibUSBHost()
{
	shutdown();
}

void LibUSBHost::shutdown(void)
{
	if (events.joinable()) {
		quit = true;
		{
			std::lock_guard<std::mutex> g(lock);
			for (size_t i = 0; i < pending.size(); i++) {
				libusb_cancel_transfer(pending[i].xfer);
			}
		}
		events.join();
	}
	if (ctx) {
		struct timeval tv = {0, 50000};
		for (int i = 0; i < 10; i++) {
			bool any_pending = false;
			{
				std::lock_guard<std::mutex> g(lock);
				any_pending = !pending.empty();
			}
			if (!any_pending) {
				break;
			}
			libusb_handle_events_timeout_completed(ctx, &tv, NULL);
		}
	}
	for (size_t i = 0; i < closing.size(); i++) {
		libusb_close(closing[i]);
	}
	closing.clear();
	// Give the host back the interfaces we took from its drivers, then close
	for (size_t i = 0; i < devs.size(); i++) {
		if (!devs[i].present) {
			continue;
		}
		if (devs[i].handle) {
			attach_host_drivers(devs[i]);
			libusb_close(devs[i].handle);
		}
		if (devs[i].dev) {
			libusb_unref_device(devs[i].dev);
		}
		devs[i].dev = NULL;
		devs[i].handle = NULL;
		devs[i].present = false;
	}
	devs.clear();
	for (size_t i = 0; i < known.size(); i++) {
		if (known[i]) {
			libusb_unref_device(known[i]);
			known[i] = NULL;
		}
	}
	known.clear();
	for (size_t i = 0; i < events_found.size(); i++) {
		if (events_found[i].dev) {
			libusb_unref_device(events_found[i].dev);
		}
	}
	events_found.clear();
	done.clear();
	pending.clear();
	if (ctx) {
		libusb_exit(ctx);
		ctx = NULL;
	}
	started = false;
	quit = false;
}

void LibUSBHost::start(void)
{
	if (started) {
		return;
	}
	started = true;

	std::vector<USBDeviceID> wanted = USBWantedDevices();
	if (wanted.empty() || libusb_init(&ctx) != 0) {
		return;
	}

	for (size_t w = 0; w < wanted.size(); w++) {
		Device d;
		d.vid = wanted[w].vid;
		d.pid = wanted[w].pid;
		d.present = false;
		d.dev = NULL;
		d.handle = NULL;
		d.low_speed = false;
		d.high_speed = false;
		devs.push_back(d);
	}
	known.assign(devs.size(), NULL);

	// Devices plugged in now are there from the start
	scan();
	changes();

	events = std::thread(&LibUSBHost::event_loop, this);
}

// Plug a device into a slot (emulator thread; takes over the reference)
void LibUSBHost::attach(int slot, libusb_device *dev)
{
	Device &d = devs[slot];
	d.dev = dev;
	d.handle = NULL;
	int speed = libusb_get_device_speed(dev);
	d.low_speed = speed == LIBUSB_SPEED_LOW;
	d.high_speed = speed >= LIBUSB_SPEED_HIGH;
	d.detached.clear();
	if (libusb_open(dev, &d.handle) != 0) {
		d.handle = NULL;
	} else {
		detach_host_drivers(d);
	}
	d.present = true;
}

// Take the device's interfaces from the host's drivers, so that they can be
// claimed. Hosts without such drivers (Windows: WinUSB) report
// LIBUSB_ERROR_NOT_SUPPORTED, and nothing happens.
void LibUSBHost::detach_host_drivers(Device &d)
{
	libusb_config_descriptor *cd;
	if (libusb_get_active_config_descriptor(d.dev, &cd) != 0 &&
	    libusb_get_config_descriptor(d.dev, 0, &cd) != 0) {
		return;
	}
	for (int i = 0; i < cd->bNumInterfaces; i++) {
		if (cd->interface[i].num_altsetting <= 0) {
			continue;
		}
		int n = cd->interface[i].altsetting[0].bInterfaceNumber;
		if (libusb_kernel_driver_active(d.handle, n) != 1) {
			continue;
		}
		int err = libusb_detach_kernel_driver(d.handle, n);
		if (err == 0) {
			d.detached.push_back(n);
		} else {
			fprintf(stderr, "USB %04x:%04x: cannot take interface %d from the host driver (%s)%s\n",
			        d.vid, d.pid, n, libusb_error_name(err),
			        err == LIBUSB_ERROR_ACCESS ? ", run as root" : "");
		}
	}
	libusb_free_config_descriptor(cd);
}

// Hand the interfaces we took back to the host's drivers
void LibUSBHost::attach_host_drivers(Device &d)
{
	for (size_t i = 0; i < d.detached.size(); i++) {
		libusb_release_interface(d.handle, d.detached[i]);
		libusb_attach_kernel_driver(d.handle, d.detached[i]);
	}
	d.detached.clear();
}

// Unplug a slot's device: its transfers are cancelled, and its handle is
// closed once none are left (emulator thread)
void LibUSBHost::detach(int slot)
{
	Device &d = devs[slot];
	libusb_device_handle *close_now = NULL;
	if (d.handle) {
		std::lock_guard<std::mutex> g(lock);
		bool busy = false;
		for (size_t i = 0; i < pending.size(); i++) {
			if (pending[i].handle == d.handle) {
				libusb_cancel_transfer(pending[i].xfer);
				busy = true;
			}
		}
		if (busy) {
			closing.push_back(d.handle);
		} else {
			close_now = d.handle;
		}
	}
	if (close_now) {
		libusb_close(close_now);
	}
	if (d.dev) {
		libusb_unref_device(d.dev);
	}
	d.dev = NULL;
	d.handle = NULL;
	d.detached.clear();
	d.present = false;
}

// Compare the device list with the slots and queue arrivals and removals
// (event thread, and once from start()). Returns true if any new events were queued.
bool LibUSBHost::scan(void)
{
	libusb_device **list;
	ssize_t n = libusb_get_device_list(ctx, &list);
	if (n < 0) {
		return false;
	}
	std::vector<Event> found;
	for (size_t s = 0; s < known.size(); s++) {
		if (known[s] == NULL) {
			continue;
		}
		bool still = false;
		for (ssize_t i = 0; i < n && !still; i++) {
			still = list[i] == known[s];
		}
		if (!still) {
			libusb_unref_device(known[s]);
			known[s] = NULL;
			Event e = {(int)s, NULL};
			found.push_back(e);
		}
	}
	for (size_t s = 0; s < known.size(); s++) {
		if (known[s] != NULL) {
			continue;
		}
		for (ssize_t i = 0; i < n; i++) {
			libusb_device_descriptor dd;
			if (libusb_get_device_descriptor(list[i], &dd) != 0 ||
			    dd.idVendor != devs[s].vid || dd.idProduct != devs[s].pid) {
				continue;
			}
			bool used = false;
			for (size_t o = 0; o < known.size(); o++) {
				used |= known[o] == list[i];
			}
			if (used) {
				continue;
			}
			known[s] = libusb_ref_device(list[i]);
			Event e = {(int)s, libusb_ref_device(list[i])};
			found.push_back(e);
			break;
		}
	}
	libusb_free_device_list(list, 1);
	if (found.empty()) {
		return false;
	}
	std::lock_guard<std::mutex> g(lock);
	bool was_empty = events_found.empty();
	events_found.insert(events_found.end(), found.begin(), found.end());
	return was_empty;
}

uint32 LibUSBHost::changes(void)
{
	std::deque<Event> ev;
	{
		std::lock_guard<std::mutex> g(lock);
		ev.swap(events_found);
	}
	uint32 mask = 0;
	for (size_t i = 0; i < ev.size(); i++) {
		int slot = ev[i].slot;
		if (!valid(slot)) {
			if (ev[i].dev) {
				libusb_unref_device(ev[i].dev);
			}
			continue;
		}
		if (devs[slot].present) {
			detach(slot);
		}
		if (ev[i].dev) {
			attach(slot, ev[i].dev);
		}
		if (slot < 32) {
			mask |= 1u << slot;
		}
	}
	return mask;
}

void LibUSBHost::event_loop(void)
{
	int ticks = 0;
	while (!quit) {
		struct timeval tv = {0, 100000};
		libusb_handle_events_timeout_completed(ctx, &tv, NULL);
		if (++ticks >= 10) {		// hotplug: Windows libusb has no callbacks
			ticks = 0;
			if (scan() && !quit) {
				SetInterruptFlag(INTFLAG_USB);
				TriggerInterrupt();
			}
		}
	}
}

void LIBUSB_CALL LibUSBHost::transfer_done(libusb_transfer *xfer)
{
	LibUSBHost *self = (LibUSBHost *)xfer->user_data;
	Done d;
	d.cancelled = xfer->status == LIBUSB_TRANSFER_CANCELLED;
	switch (xfer->status) {
		case LIBUSB_TRANSFER_COMPLETED:
			d.result = xfer->actual_length;
			break;
		case LIBUSB_TRANSFER_STALL:
			d.result = USB_HOST_STALL;
			break;
		case LIBUSB_TRANSFER_CANCELLED:
			d.result = xfer->actual_length;
			break;
		default:
			d.result = USB_HOST_ERROR;
			break;
	}
	std::lock_guard<std::mutex> g(self->lock);
	for (size_t i = 0; i < self->pending.size(); i++) {
		if (self->pending[i].xfer == xfer) {
			d.tag = self->pending[i].tag;
			self->pending.erase(self->pending.begin() + i);
			if (!self->quit) {
				self->done.push_back(d);
				SetInterruptFlag(INTFLAG_USB);		// like a host controller interrupt
				TriggerInterrupt();
			}
			break;
		}
	}
	libusb_free_transfer(xfer);
}

bool LibUSBHost::submit(int dev, uint8 ep, int type, uint8 *data, int length, uint32 tag)
{
	start();
	if (!valid(dev) || !devs[dev].present || devs[dev].handle == NULL) {
		return false;
	}
	libusb_transfer *xfer = libusb_alloc_transfer(0);
	if (xfer == NULL) {
		return false;
	}
	if (type == INTERRUPT) {
		libusb_fill_interrupt_transfer(xfer, devs[dev].handle, ep, data, length, transfer_done, this, 0);
	} else {
		libusb_fill_bulk_transfer(xfer, devs[dev].handle, ep, data, length, transfer_done, this, 0);
	}
	Pending p = {xfer, devs[dev].handle, dev, ep, tag};
	{
		std::lock_guard<std::mutex> g(lock);
		pending.push_back(p);
	}
	if (libusb_submit_transfer(xfer) != 0) {
		std::lock_guard<std::mutex> g(lock);
		for (size_t i = 0; i < pending.size(); i++) {
			if (pending[i].xfer == xfer) {
				pending.erase(pending.begin() + i);
				break;
			}
		}
		libusb_free_transfer(xfer);
		return false;
	}
	return true;
}

bool LibUSBHost::reap(uint32 *tag, int *result, bool *cancelled)
{
	std::vector<libusb_device_handle *> to_close;
	bool got = false;
	{
		std::lock_guard<std::mutex> g(lock);
		// Close the handles of unplugged devices once their transfers are gone
		for (size_t c = 0; c < closing.size(); ) {
			bool busy = false;
			for (size_t i = 0; i < pending.size() && !busy; i++) {
				busy = pending[i].handle == closing[c];
			}
			if (busy) {
				c++;
			} else {
				to_close.push_back(closing[c]);
				closing.erase(closing.begin() + c);
			}
		}
		if (!done.empty()) {
			*tag = done.front().tag;
			*result = done.front().result;
			*cancelled = done.front().cancelled;
			done.pop_front();
			got = true;
		}
	}
	for (size_t i = 0; i < to_close.size(); i++) {
		libusb_close(to_close[i]);
	}
	return got;
}

void LibUSBHost::cancel(int dev, uint8 ep)
{
	if (!valid(dev)) {
		return;
	}
	std::lock_guard<std::mutex> g(lock);
	for (size_t i = 0; i < pending.size(); i++) {
		if (pending[i].dev == dev && pending[i].ep == ep && pending[i].handle == devs[dev].handle) {
			libusb_cancel_transfer(pending[i].xfer);
		}
	}
}

void LibUSBHost::clear_halt(int dev, uint8 ep)
{
	if (valid(dev) && devs[dev].present && devs[dev].handle) {
		libusb_clear_halt(devs[dev].handle, ep);
	}
}

// Configuration descriptor as the device sends it, rebuilt from libusb's
// parsed copy (available without opening the device)
int LibUSBHost::config_bytes(libusb_device *dev, int index, std::vector<uint8> &out)
{
	libusb_config_descriptor *cd;
	if (libusb_get_config_descriptor(dev, index, &cd) != 0) {
		return USB_HOST_STALL;
	}
	out.clear();
	uint8 head[9] = {9, LIBUSB_DT_CONFIG, 0, 0, cd->bNumInterfaces, cd->bConfigurationValue,
	                 cd->iConfiguration, cd->bmAttributes, cd->MaxPower};
	out.insert(out.end(), head, head + 9);
	out.insert(out.end(), cd->extra, cd->extra + cd->extra_length);
	for (int i = 0; i < cd->bNumInterfaces; i++) {
		const libusb_interface &itf = cd->interface[i];
		for (int a = 0; a < itf.num_altsetting; a++) {
			const libusb_interface_descriptor &id = itf.altsetting[a];
			uint8 ib[9] = {9, LIBUSB_DT_INTERFACE, id.bInterfaceNumber, id.bAlternateSetting,
			               id.bNumEndpoints, id.bInterfaceClass, id.bInterfaceSubClass,
			               id.bInterfaceProtocol, id.iInterface};
			out.insert(out.end(), ib, ib + 9);
			out.insert(out.end(), id.extra, id.extra + id.extra_length);
			for (int e = 0; e < id.bNumEndpoints; e++) {
				const libusb_endpoint_descriptor &ed = id.endpoint[e];
				uint8 elen = ed.bLength >= 9 ? 9 : 7;
				uint8 eb[9] = {elen, LIBUSB_DT_ENDPOINT, ed.bEndpointAddress, ed.bmAttributes,
				               0, 0, ed.bInterval, ed.bRefresh, ed.bSynchAddress};
				usb_put_le16(eb + 4, ed.wMaxPacketSize);
				out.insert(out.end(), eb, eb + elen);
				out.insert(out.end(), ed.extra, ed.extra + ed.extra_length);
			}
		}
	}
	usb_put_le16(&out[2], (uint16)out.size());
	libusb_free_config_descriptor(cd);
	return (int)out.size();
}

// A high-speed device on the Mac's full-speed bus: its configuration lists
// bulk endpoints with 512-byte packets, which full speed does not allow
// (Mac OS's OHCI stack builds them with a max packet size of 0). Clamp
// them to 64, as in QEMU's host-libusb.
void LibUSBHost::clamp_bulk_packets(uint8 *config, size_t len)
{
	for (size_t i = 0; i + 6 < len && config[i]; i += config[i]) {
		if (config[i + 1] == LIBUSB_DT_ENDPOINT &&
		    (config[i + 3] & 3) == LIBUSB_TRANSFER_TYPE_BULK &&
		    usb_le16(config + i + 4) > 64) {
			usb_put_le16(config + i + 4, 64);
		}
	}
}

// Descriptors-only mode: answer from the host's cached descriptors
int LibUSBHost::cached_request(Device &d, const uint8 *setup, uint8 *data, int length)
{
	uint8 type = setup[0];
	uint8 req = setup[1];
	uint16 value = usb_le16(setup + 2);

	if (type == 0x80 && req == LIBUSB_REQUEST_GET_DESCRIPTOR) {
		std::vector<uint8> bytes;
		if ((value >> 8) == LIBUSB_DT_DEVICE) {
			libusb_device_descriptor dd;
			if (libusb_get_device_descriptor(d.dev, &dd) != 0) {
				return USB_HOST_ERROR;
			}
			uint8 b[18] = {18, LIBUSB_DT_DEVICE, 0, 0,
			               dd.bDeviceClass, dd.bDeviceSubClass, dd.bDeviceProtocol, dd.bMaxPacketSize0,
			               0, 0, 0, 0, 0, 0,
			               0, 0, 0,		// no string descriptors in this mode
			               dd.bNumConfigurations};
			usb_put_le16(b + 2, dd.bcdUSB);
			usb_put_le16(b + 8, dd.idVendor);
			usb_put_le16(b + 10, dd.idProduct);
			usb_put_le16(b + 12, dd.bcdDevice);
			bytes.assign(b, b + 18);
		} else if ((value >> 8) == LIBUSB_DT_CONFIG) {
			int r = config_bytes(d.dev, value & 0xff, bytes);
			if (r < 0) {
				return r;
			}
			if (d.high_speed && !bytes.empty()) {
				clamp_bulk_packets(&bytes[0], bytes.size());
			}
			for (size_t i = 0; i + 1 < bytes.size(); i += bytes[i] ? bytes[i] : bytes.size()) {
				if (bytes[i + 1] == LIBUSB_DT_CONFIG && i + 6 < bytes.size()) {
					bytes[i + 6] = 0;		// iConfiguration
				}
				if (bytes[i + 1] == LIBUSB_DT_INTERFACE && i + 8 < bytes.size()) {
					bytes[i + 8] = 0;		// iInterface
				}
			}
		} else {
			return USB_HOST_STALL;		// strings and class descriptors are not cached
		}
		int n = (int)bytes.size() < length ? (int)bytes.size() : length;
		if (n > 0 && data != NULL) {
			memcpy(data, &bytes[0], n);
		}
		return n;
	}
	if (type == 0x80 && req == LIBUSB_REQUEST_GET_STATUS) {
		if (length >= 2 && data != NULL) {
			data[0] = 0;
			data[1] = 0;
			return 2;
		}
		return 0;
	}
	if (type & 0x80) {				// other IN requests have no cached answer
		return USB_HOST_STALL;
	}
	return 0;						// OUT requests (configuration, features, ...) are accepted
}

int LibUSBHost::control(int dev, const uint8 *setup, uint8 *data, int length)
{
	start();
	if (!valid(dev) || !devs[dev].present) {
		return USB_HOST_ERROR;
	}
	Device &d = devs[dev];
	if (d.handle == NULL) {
		return cached_request(d, setup, data, length);
	}

	uint8 type = setup[0];
	uint8 req = setup[1];
	uint16 value = usb_le16(setup + 2);
	uint16 index = usb_le16(setup + 4);

	if (type == 0x00 && req == LIBUSB_REQUEST_SET_CONFIGURATION) {
		// Let libusb select the configuration and claim its interfaces, so
		// that transfers to their endpoints work later
		int err = libusb_set_configuration(d.handle, value);
		if (err != 0 && err != LIBUSB_ERROR_NOT_SUPPORTED) {
			return map_error(err);
		}
		libusb_config_descriptor *cd;
		if (value && libusb_get_active_config_descriptor(d.dev, &cd) == 0) {
			for (int i = 0; i < cd->bNumInterfaces; i++) {
				if (cd->interface[i].num_altsetting > 0) {
					libusb_claim_interface(d.handle, cd->interface[i].altsetting[0].bInterfaceNumber);
				}
			}
			libusb_free_config_descriptor(cd);
		}
		return 0;
	}
	if (type == 0x01 && req == LIBUSB_REQUEST_SET_INTERFACE) {
		int err = libusb_set_interface_alt_setting(d.handle, index, value);
		return err == 0 ? 0 : map_error(err);
	}
	if (type == 0x02 && req == LIBUSB_REQUEST_CLEAR_FEATURE && value == 0) {
		int err = libusb_clear_halt(d.handle, index & 0xff);
		return err == 0 ? 0 : map_error(err);
	}
	int r = libusb_control_transfer(d.handle, type, req, value, index, data, length, 2000);
	if (r > 0 && d.high_speed && type == 0x80 && req == LIBUSB_REQUEST_GET_DESCRIPTOR &&
	    (value >> 8) == LIBUSB_DT_CONFIG) {
		clamp_bulk_packets(data, (size_t)r);
	}
	return r >= 0 ? r : map_error(r);
}

// Register as the backend (USBHost itself lives in usb_uim.cpp, so
// builds without libusb link too)
static LibUSBHost the_libusb_host;
static struct LibUSBHostRegister {
	LibUSBHostRegister() { USBHost = &the_libusb_host; }
} the_libusb_host_register;

#endif
