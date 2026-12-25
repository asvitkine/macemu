/*
 *  imagewriter.cpp - Virtual Apple ImageWriter II serial printer
 *
 *  Copyright (C) 2026 Basilisk II / SheepShaver contributors
 *  Licensed under the GNU General Public License v2 or later.
 */

#ifndef IMAGEWRITER_STANDALONE_TEST
#include "sysdeps.h"
#include "cpu_emulation.h"
#include "main.h"
#include "macos_util.h"
#include "serial.h"
#include "serial_defs.h"
#include "imagewriter.h"
#if defined(__APPLE__) && defined(USE_SDL_VIDEO)
#include "utils_macosx.h"
#endif
#else
#include <stdint.h>
#include <stddef.h>
typedef uint8_t uint8;
typedef uint16_t uint16;
typedef uint32_t uint32;
typedef int16_t int16;
typedef int32_t int32;
#endif

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <deque>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#define DEBUG 0
#ifndef IMAGEWRITER_STANDALONE_TEST
#include "debug.h"
#else
#define D(x) ;
#endif

namespace {

// Internal raster grid: 144 DPI in both X and Y.
// ImageWriter II line spacing (ESC T nn) is natively in 1/144 inch units,
// Faster mode is 72 DPI (2 px/dot), and Best mode is 144 DPI (1 px/dot).
const int kCanvasDpi = 144;
const int kDefaultWidthPx = 85 * kCanvasDpi / 10;	// 8.5" = 1224 px
const int kDefaultHeightPx = 11 * kCanvasDpi;		// 11.0" = 1584 px
const int kMinHeightPx = 1 * kCanvasDpi;			// 1.0"
const int kMaxHeightPx = 30 * kCanvasDpi;			// 30.0"
const int kMaxPagesPerJob = 256;
const size_t kMaxJobBytes = 128u * 1024u * 1024u;	// 128 MB compressed cap
const size_t kMaxResponseBytes = 4096u;
const int kMaxTabSkipBytes = 256;
const int kCharCellDots = 8;						// ImageWriter II 8-dot pitch

// 8x8 bitmap font for printable ASCII 0x20..0x7E.
//
// NOTE: This built-in font is ONLY used for legacy Draft-mode raw ASCII text.
// In Faster and Best modes (the default in Classic Mac OS apps), the Mac OS
// ImageWriter driver rasterizes all arbitrary Mac fonts via QuickDraw into
// 8-pin graphics strips (ESC G / ESC g / ESC V), so this table is never used.
//
// Glyph data: font8x8_basic by Daniel Hepper (Public Domain / CC0).
// Each glyph is 8 rows (row 0 = top, row 7 = bottom), bit 0 = leftmost column.
static const uint8 kFont8x8[95][8] = {
	{0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' ' (0x20)
	{0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, // '!'
	{0x36,0x36,0x00,0x00,0x00,0x00,0x00,0x00}, // '"'
	{0x36,0x36,0x7F,0x36,0x7F,0x36,0x36,0x00}, // '#'
	{0x0C,0x3E,0x03,0x1E,0x30,0x1F,0x0C,0x00}, // '$'
	{0x00,0x63,0x33,0x18,0x0C,0x66,0x63,0x00}, // '%'
	{0x1C,0x36,0x1C,0x6E,0x3B,0x33,0x6E,0x00}, // '&'
	{0x06,0x06,0x03,0x00,0x00,0x00,0x00,0x00}, // '''
	{0x18,0x0C,0x06,0x06,0x06,0x0C,0x18,0x00}, // '('
	{0x06,0x0C,0x18,0x18,0x18,0x0C,0x06,0x00}, // ')'
	{0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, // '*'
	{0x00,0x0C,0x0C,0x3F,0x0C,0x0C,0x00,0x00}, // '+'
	{0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x06}, // ','
	{0x00,0x00,0x00,0x3F,0x00,0x00,0x00,0x00}, // '-'
	{0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x00}, // '.'
	{0x60,0x30,0x18,0x0C,0x06,0x03,0x01,0x00}, // '/'
	{0x3E,0x63,0x73,0x7B,0x6F,0x67,0x3E,0x00}, // '0'
	{0x0C,0x0E,0x0C,0x0C,0x0C,0x0C,0x3F,0x00}, // '1'
	{0x1E,0x33,0x30,0x1C,0x06,0x33,0x3F,0x00}, // '2'
	{0x1E,0x33,0x30,0x1C,0x30,0x33,0x1E,0x00}, // '3'
	{0x38,0x3C,0x36,0x33,0x7F,0x30,0x78,0x00}, // '4'
	{0x3F,0x03,0x1F,0x30,0x30,0x33,0x1E,0x00}, // '5'
	{0x1C,0x06,0x03,0x1F,0x33,0x33,0x1E,0x00}, // '6'
	{0x3F,0x33,0x30,0x18,0x0C,0x0C,0x0C,0x00}, // '7'
	{0x1E,0x33,0x33,0x1E,0x33,0x33,0x1E,0x00}, // '8'
	{0x1E,0x33,0x33,0x3E,0x30,0x18,0x0E,0x00}, // '9'
	{0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x00}, // ':'
	{0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x06}, // ';'
	{0x18,0x0C,0x06,0x03,0x06,0x0C,0x18,0x00}, // '<'
	{0x00,0x00,0x3F,0x00,0x00,0x3F,0x00,0x00}, // '='
	{0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00}, // '>'
	{0x1E,0x33,0x30,0x18,0x0C,0x00,0x0C,0x00}, // '?'
	{0x3E,0x63,0x7B,0x7B,0x7B,0x03,0x1E,0x00}, // '@'
	{0x0C,0x1E,0x33,0x33,0x3F,0x33,0x33,0x00}, // 'A'
	{0x3F,0x66,0x66,0x3E,0x66,0x66,0x3F,0x00}, // 'B'
	{0x3C,0x66,0x03,0x03,0x03,0x66,0x3C,0x00}, // 'C'
	{0x1F,0x36,0x66,0x66,0x66,0x36,0x1F,0x00}, // 'D'
	{0x7F,0x46,0x16,0x1E,0x16,0x46,0x7F,0x00}, // 'E'
	{0x7F,0x46,0x16,0x1E,0x16,0x06,0x0F,0x00}, // 'F'
	{0x3C,0x66,0x03,0x03,0x73,0x66,0x7C,0x00}, // 'G'
	{0x33,0x33,0x33,0x3F,0x33,0x33,0x33,0x00}, // 'H'
	{0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'I'
	{0x78,0x30,0x30,0x30,0x33,0x33,0x1E,0x00}, // 'J'
	{0x67,0x66,0x36,0x1E,0x36,0x66,0x67,0x00}, // 'K'
	{0x0F,0x06,0x06,0x06,0x46,0x66,0x7F,0x00}, // 'L'
	{0x63,0x77,0x7F,0x7F,0x6B,0x63,0x63,0x00}, // 'M'
	{0x63,0x67,0x6F,0x7B,0x73,0x63,0x63,0x00}, // 'N'
	{0x1C,0x36,0x63,0x63,0x63,0x36,0x1C,0x00}, // 'O'
	{0x3F,0x66,0x66,0x3E,0x06,0x06,0x0F,0x00}, // 'P'
	{0x1E,0x33,0x33,0x33,0x3B,0x1E,0x38,0x00}, // 'Q'
	{0x3F,0x66,0x66,0x3E,0x36,0x66,0x67,0x00}, // 'R'
	{0x1E,0x33,0x07,0x0E,0x38,0x33,0x1E,0x00}, // 'S'
	{0x3F,0x2D,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'T'
	{0x33,0x33,0x33,0x33,0x33,0x33,0x3F,0x00}, // 'U'
	{0x33,0x33,0x33,0x33,0x33,0x1E,0x0C,0x00}, // 'V'
	{0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00}, // 'W'
	{0x63,0x63,0x36,0x1C,0x1C,0x36,0x63,0x00}, // 'X'
	{0x33,0x33,0x33,0x1E,0x0C,0x0C,0x1E,0x00}, // 'Y'
	{0x7F,0x63,0x31,0x18,0x4C,0x66,0x7F,0x00}, // 'Z'
	{0x1E,0x06,0x06,0x06,0x06,0x06,0x1E,0x00}, // '['
	{0x03,0x06,0x0C,0x18,0x30,0x60,0x40,0x00}, // '\'
	{0x1E,0x18,0x18,0x18,0x18,0x18,0x1E,0x00}, // ']'
	{0x08,0x1C,0x36,0x63,0x00,0x00,0x00,0x00}, // '^'
	{0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, // '_'
	{0x0C,0x0C,0x18,0x00,0x00,0x00,0x00,0x00}, // '`'
	{0x00,0x00,0x1E,0x30,0x3E,0x33,0x6E,0x00}, // 'a'
	{0x07,0x06,0x06,0x3E,0x66,0x66,0x3B,0x00}, // 'b'
	{0x00,0x00,0x1E,0x33,0x03,0x33,0x1E,0x00}, // 'c'
	{0x38,0x30,0x30,0x3E,0x33,0x33,0x6E,0x00}, // 'd'
	{0x00,0x00,0x1E,0x33,0x3F,0x03,0x1E,0x00}, // 'e'
	{0x1C,0x36,0x06,0x0F,0x06,0x06,0x0F,0x00}, // 'f'
	{0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x1F}, // 'g'
	{0x07,0x06,0x36,0x6E,0x66,0x66,0x67,0x00}, // 'h'
	{0x0C,0x00,0x0E,0x0C,0x0C,0x0C,0x1E,0x00}, // 'i'
	{0x30,0x00,0x30,0x30,0x30,0x33,0x33,0x1E}, // 'j'
	{0x07,0x06,0x66,0x36,0x1E,0x36,0x67,0x00}, // 'k'
	{0x0E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'l'
	{0x00,0x00,0x33,0x7F,0x7F,0x6B,0x63,0x00}, // 'm'
	{0x00,0x00,0x1F,0x33,0x33,0x33,0x33,0x00}, // 'n'
	{0x00,0x00,0x1E,0x33,0x33,0x33,0x1E,0x00}, // 'o'
	{0x00,0x00,0x3B,0x66,0x66,0x3E,0x06,0x0F}, // 'p'
	{0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x78}, // 'q'
	{0x00,0x00,0x3B,0x6E,0x66,0x06,0x0F,0x00}, // 'r'
	{0x00,0x00,0x3E,0x03,0x1E,0x30,0x1F,0x00}, // 's'
	{0x08,0x0C,0x3E,0x0C,0x0C,0x2C,0x18,0x00}, // 't'
	{0x00,0x00,0x33,0x33,0x33,0x33,0x6E,0x00}, // 'u'
	{0x00,0x00,0x33,0x33,0x33,0x1E,0x0C,0x00}, // 'v'
	{0x00,0x00,0x63,0x6B,0x7F,0x7F,0x36,0x00}, // 'w'
	{0x00,0x00,0x63,0x36,0x1C,0x36,0x63,0x00}, // 'x'
	{0x00,0x00,0x33,0x33,0x33,0x3E,0x30,0x1F}, // 'y'
	{0x00,0x00,0x3F,0x19,0x0C,0x26,0x3F,0x00}, // 'z'
	{0x38,0x0C,0x0C,0x07,0x0C,0x0C,0x38,0x00}, // '{'
	{0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00}, // '|'
	{0x07,0x0C,0x0C,0x38,0x0C,0x0C,0x07,0x00}, // '}'
	{0x6E,0x3B,0x00,0x00,0x00,0x00,0x00,0x00}  // '~' (0x7E)
};

struct Rgb {
	uint8 r, g, b;
};

static Rgb make_rgb(uint8 r, uint8 g, uint8 b)
{
	Rgb c;
	c.r = r;
	c.g = g;
	c.b = b;
	return c;
}

static Rgb ribbon_color(int idx)
{
	switch (idx) {
	case 1: return make_rgb(255, 230, 0);	// Yellow
	case 2: return make_rgb(230, 0, 126);	// Magenta
	case 3: return make_rgb(0, 174, 239);	// Cyan
	case 4: return make_rgb(245, 130, 32);	// Orange (Y+M)
	case 5: return make_rgb(0, 166, 81);	// Green (Y+C)
	case 6: return make_rgb(102, 45, 145);	// Purple (M+C)
	default: return make_rgb(0, 0, 0);		// Black
	}
}

struct RenderedPage {
	int width;
	int height;
	std::vector<uint8> rle_rgb;		// PDF /RunLengthDecode compressed RGB stream
};

// PDF RunLengthDecode (PackBits) encoder with EOD marker (0x80).
static std::vector<uint8> encode_pdf_rle(const uint8 *data, size_t len)
{
	std::vector<uint8> out;
	out.reserve(len / 8 + 64);

	size_t i = 0;
	while (i < len) {
		size_t run = 1;
		while (i + run < len && run < 128 && data[i + run] == data[i]) {
			run++;
		}
		if (run >= 3) {
			out.push_back((uint8)(257 - run));
			out.push_back(data[i]);
			i += run;
		} else {
			size_t lit_start = i;
			size_t lit_len = 0;
			while (i < len && lit_len < 128) {
				size_t next_run = 1;
				while (i + next_run < len && next_run < 3 && data[i + next_run] == data[i]) {
					next_run++;
				}
				if (next_run >= 3 && lit_len > 0) {
					break;
				}
				i++;
				lit_len++;
			}
			out.push_back((uint8)(lit_len - 1));
			out.insert(out.end(), data + lit_start, data + lit_start + lit_len);
		}
	}
	out.push_back(0x80);	// EOD
	return out;
}

#if defined(_WIN32) || defined(IMAGEWRITER_STANDALONE_TEST)
// PDF RunLengthDecode (PackBits) decoder for Windows GDI printing & unit tests.
static bool decode_pdf_rle(const std::vector<uint8> &rle, std::vector<uint8> &out, size_t expected_len)
{
	out.clear();
	out.reserve(expected_len);
	size_t i = 0;
	while (i < rle.size()) {
		uint8 b = rle[i++];
		if (b == 0x80) {
			break;
		} else if (b < 0x80) {
			size_t count = (size_t)b + 1;
			if (i + count > rle.size() || out.size() + count > expected_len) {
				return false;
			}
			out.insert(out.end(), &rle[i], &rle[i] + count);
			i += count;
		} else {
			size_t count = (size_t)(257 - b);
			if (i >= rle.size() || out.size() + count > expected_len) {
				return false;
			}
			out.insert(out.end(), count, rle[i++]);
		}
	}
	return out.size() == expected_len;
}
#endif

static void append_bytes(std::vector<uint8> &buf, const void *data, size_t len)
{
	if (len > 0) {
		const uint8 *p = (const uint8 *)data;
		buf.insert(buf.end(), p, p + len);
	}
}

static void append_fmt(std::vector<uint8> &buf, const char *fmt, ...)
{
	char tmp[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (n > 0) {
		size_t count = (size_t)n;
		if (count >= sizeof(tmp)) {
			count = sizeof(tmp) - 1;
		}
		append_bytes(buf, tmp, count);
	}
}

// Formats a 144-DPI pixel dimension in PDF points (px * 72 / 144 = px / 2)
// without relying on locale-dependent floating-point formatting.
static void format_points_144(char *dst, size_t dst_size, int px)
{
	if ((px & 1) == 0) {
		snprintf(dst, dst_size, "%d", px / 2);
	} else {
		snprintf(dst, dst_size, "%d.5", px / 2);
	}
}

static bool build_pdf_document(const std::vector<RenderedPage> &pages, std::vector<uint8> &pdf)
{
	pdf.clear();
	if (pages.empty()) {
		return false;
	}

	const int n = (int)pages.size();
	// Object IDs:
	//   1: Catalog
	//   2: Pages
	//   For page i (0..n-1):
	//     3 + 3*i + 0: Page
	//     3 + 3*i + 1: Content stream
	//     3 + 3*i + 2: Image XObject
	const int total_objs = 2 + 3 * n;
	std::vector<unsigned long> offsets((size_t)(total_objs + 1), 0);

	append_fmt(pdf, "%%PDF-1.4\n%%\xE2\xE3\xCF\xD3\n");

	// 1: Catalog
	offsets[1] = (unsigned long)pdf.size();
	append_fmt(pdf, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");

	// 2: Pages
	offsets[2] = (unsigned long)pdf.size();
	append_fmt(pdf, "2 0 obj\n<< /Type /Pages /Kids [");
	for (int i = 0; i < n; i++) {
		append_fmt(pdf, " %d 0 R", 3 + 3 * i);
	}
	append_fmt(pdf, " ] /Count %d >>\nendobj\n", n);

	for (int i = 0; i < n; i++) {
		const RenderedPage &p = pages[(size_t)i];
		const int page_obj = 3 + 3 * i;
		const int content_obj = page_obj + 1;
		const int img_obj = page_obj + 2;

		char w_pt[32];
		char h_pt[32];
		format_points_144(w_pt, sizeof(w_pt), p.width);
		format_points_144(h_pt, sizeof(h_pt), p.height);

		offsets[(size_t)page_obj] = (unsigned long)pdf.size();
		append_fmt(pdf,
			"%d 0 obj\n"
			"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %s %s] "
			"/Resources << /XObject << /Im0 %d 0 R >> >> "
			"/Contents %d 0 R >>\n"
			"endobj\n",
			page_obj, w_pt, h_pt, img_obj, content_obj);

		char content[128];
		int clen = snprintf(content, sizeof(content), "q %s 0 0 %s 0 0 cm /Im0 Do Q\n", w_pt, h_pt);
		if (clen < 0 || (size_t)clen >= sizeof(content)) {
			return false;
		}
		offsets[(size_t)content_obj] = (unsigned long)pdf.size();
		append_fmt(pdf, "%d 0 obj\n<< /Length %d >>\nstream\n", content_obj, clen);
		append_bytes(pdf, content, (size_t)clen);
		append_fmt(pdf, "endstream\nendobj\n");

		offsets[(size_t)img_obj] = (unsigned long)pdf.size();
		append_fmt(pdf,
			"%d 0 obj\n"
			"<< /Type /XObject /Subtype /Image /Width %d /Height %d "
			"/ColorSpace /DeviceRGB /BitsPerComponent 8 "
			"/Filter /RunLengthDecode /Length %lu >>\n"
			"stream\n",
			img_obj, p.width, p.height, (unsigned long)p.rle_rgb.size());
		if (!p.rle_rgb.empty()) {
			append_bytes(pdf, &p.rle_rgb[0], p.rle_rgb.size());
		}
		append_fmt(pdf, "\nendstream\nendobj\n");
	}

	unsigned long xref_pos = (unsigned long)pdf.size();
	append_fmt(pdf, "xref\n0 %d\n", total_objs + 1);
	append_fmt(pdf, "0000000000 65535 f \n");
	for (int i = 1; i <= total_objs; i++) {
		append_fmt(pdf, "%010lu 00000 n \n", offsets[(size_t)i]);
	}
	append_fmt(pdf,
		"trailer\n<< /Size %d /Root 1 0 R >>\n"
		"startxref\n%lu\n%%%%EOF\n",
		total_objs + 1, xref_pos);

	return true;
}

#ifndef IMAGEWRITER_STANDALONE_TEST

#ifndef _WIN32
static bool spool_pdf_to_dir(const char *spool_dir, const std::vector<uint8> &pdf)
{
	static unsigned long job_seq = 0;
	unsigned long seq = ++job_seq;
	unsigned long pid = (unsigned long)getpid();

	std::string dir(spool_dir);
	if (!dir.empty() && dir[dir.size() - 1] != '/') {
		dir += "/";
	}

	char base[128];
	snprintf(base, sizeof(base), "job_%lu_%06lu.pdf", pid, seq);
	std::string final_path = dir + base;
	std::string tmp_path = final_path + ".tmp";

	int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (fd < 0) {
		return false;
	}
	size_t written = 0;
	while (written < pdf.size()) {
		ssize_t n = ::write(fd, &pdf[written], pdf.size() - written);
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}
		written += (size_t)n;
	}
	bool ok = (written == pdf.size());
	if (::close(fd) != 0) {
		ok = false;
	}
	if (!ok || rename(tmp_path.c_str(), final_path.c_str()) != 0) {
		unlink(tmp_path.c_str());
		return false;
	}
	return true;
}
#endif

#if defined(_WIN32)

// Windows: present native Win32 Print dialog on a worker thread and print pages via GDI.
typedef BOOL (WINAPI *PrintDlgAProc)(LPPRINTDLGA);

struct WinPrintJob {
	std::vector<RenderedPage> pages;
};

static DWORD WINAPI win_print_thread(LPVOID param)
{
	WinPrintJob *job = (WinPrintJob *)param;
	if (!job) {
		return 0;
	}

	HMODULE comdlg = LoadLibraryA("comdlg32.dll");
	if (!comdlg) {
		fprintf(stderr, "ImageWriter II: failed to load comdlg32.dll\n");
		delete job;
		return 0;
	}
	PrintDlgAProc print_dlg = (PrintDlgAProc)GetProcAddress(comdlg, "PrintDlgA");
	if (!print_dlg) {
		FreeLibrary(comdlg);
		fprintf(stderr, "ImageWriter II: PrintDlgA not available\n");
		delete job;
		return 0;
	}

	PRINTDLGA pd;
	memset(&pd, 0, sizeof(pd));
	pd.lStructSize = sizeof(pd);
	pd.Flags = PD_RETURNDC | PD_NOPAGENUMS | PD_NOSELECTION | PD_USEDEVMODECOPIESANDCOLLATE;
	pd.nMinPage = 1;
	pd.nMaxPage = (WORD)job->pages.size();
	pd.nFromPage = 1;
	pd.nToPage = (WORD)job->pages.size();
	pd.nCopies = 1;

	if (print_dlg(&pd) && pd.hDC) {
		HDC hdc = pd.hDC;
		DOCINFOA di;
		memset(&di, 0, sizeof(di));
		di.cbSize = sizeof(di);
		di.lpszDocName = "ImageWriter II Document";

		if (StartDocA(hdc, &di) > 0) {
			const int dev_w = GetDeviceCaps(hdc, HORZRES);
			const int dev_h = GetDeviceCaps(hdc, VERTRES);
			const int dpi_x = GetDeviceCaps(hdc, LOGPIXELSX);
			const int dpi_y = GetDeviceCaps(hdc, LOGPIXELSY);
			std::vector<uint8> rgb;
			std::vector<uint8> bgr;

			for (size_t idx = 0; idx < job->pages.size(); idx++) {
				const RenderedPage &p = job->pages[idx];
				const size_t raw_len = (size_t)p.width * (size_t)p.height * 3u;
				if (!decode_pdf_rle(p.rle_rgb, rgb, raw_len)) {
					continue;
				}

				// GDI 24-bit DIB expects BGR with 4-byte-aligned rows
				const size_t stride = (((size_t)p.width * 3u) + 3u) & ~3u;
				bgr.assign(stride * (size_t)p.height, 255);
				for (int y = 0; y < p.height; y++) {
					const uint8 *src = &rgb[(size_t)y * (size_t)p.width * 3u];
					uint8 *dst = &bgr[(size_t)y * stride];
					for (int x = 0; x < p.width; x++) {
						dst[x * 3 + 0] = src[x * 3 + 2];
						dst[x * 3 + 1] = src[x * 3 + 1];
						dst[x * 3 + 2] = src[x * 3 + 0];
					}
				}

				// Compute aspect-preserving destination rect in printer device units
				double target_w = (dpi_x > 0) ? ((double)p.width * (double)dpi_x / (double)kCanvasDpi) : (double)dev_w;
				double target_h = (dpi_y > 0) ? ((double)p.height * (double)dpi_y / (double)kCanvasDpi) : (double)dev_h;
				double scale = 1.0;
				if (target_w > (double)dev_w && target_w > 0.0) {
					double sx = (double)dev_w / target_w;
					if (sx < scale) {
						scale = sx;
					}
				}
				if (target_h > (double)dev_h && target_h > 0.0) {
					double sy = (double)dev_h / target_h;
					if (sy < scale) {
						scale = sy;
					}
				}
				int dst_w = (int)(target_w * scale + 0.5);
				int dst_h = (int)(target_h * scale + 0.5);
				if (dst_w < 1) {
					dst_w = 1;
				}
				if (dst_h < 1) {
					dst_h = 1;
				}

				BITMAPINFO bmi;
				memset(&bmi, 0, sizeof(bmi));
				bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
				bmi.bmiHeader.biWidth = p.width;
				bmi.bmiHeader.biHeight = -p.height;		// Top-down DIB
				bmi.bmiHeader.biPlanes = 1;
				bmi.bmiHeader.biBitCount = 24;
				bmi.bmiHeader.biCompression = BI_RGB;

				if (StartPage(hdc) > 0) {
					SetStretchBltMode(hdc, HALFTONE);
					SetBrushOrgEx(hdc, 0, 0, NULL);
					StretchDIBits(hdc, 0, 0, dst_w, dst_h,
						0, 0, p.width, p.height,
						&bgr[0], &bmi, DIB_RGB_COLORS, SRCCOPY);
					EndPage(hdc);
				}
			}
			EndDoc(hdc);
		}
		DeleteDC(hdc);
	}

	if (pd.hDevMode) {
		GlobalFree(pd.hDevMode);
	}
	if (pd.hDevNames) {
		GlobalFree(pd.hDevNames);
	}
	FreeLibrary(comdlg);
	delete job;
	return 0;
}

static void present_print_job(std::vector<RenderedPage> &pages)
{
	WinPrintJob *job = new WinPrintJob();
	job->pages.swap(pages);
	HANDLE th = CreateThread(NULL, 0, win_print_thread, job, 0, NULL);
	if (th) {
		CloseHandle(th);
	} else {
		win_print_thread(job);
	}
}

#elif defined(__APPLE__) && defined(USE_SDL_VIDEO)

// macOS: hand off to the unsandboxed Chameleon launcher when sandboxed,
// otherwise present the native AppKit NSPrintOperation dialog directly.
static void present_print_job(std::vector<RenderedPage> &pages)
{
	std::vector<uint8> pdf;
	if (!build_pdf_document(pages, pdf) || pdf.empty()) {
		fprintf(stderr, "ImageWriter II: failed to build PDF for printing\n");
		return;
	}
	const char *spool_dir = getenv("CHAMELEON_PRINT_SPOOL_DIR");
	if (spool_dir != NULL && spool_dir[0] != '\0') {
		if (!spool_pdf_to_dir(spool_dir, pdf)) {
			fprintf(stderr, "ImageWriter II: failed to spool PDF to %s\n", spool_dir);
		}
		return;
	}
	if (!MacOSXPrintPDFData(&pdf[0], pdf.size(), "ImageWriter II Document")) {
		fprintf(stderr, "ImageWriter II: failed to open macOS Print dialog\n");
	}
}

#else

// Linux / other Unix: hand off to the unsandboxed Chameleon launcher when sandboxed,
// otherwise write a unique temporary PDF and open it in the host viewer.
static void present_print_job(std::vector<RenderedPage> &pages)
{
	std::vector<uint8> pdf;
	if (!build_pdf_document(pages, pdf) || pdf.empty()) {
		fprintf(stderr, "ImageWriter II: failed to build PDF\n");
		return;
	}
	const char *spool_dir = getenv("CHAMELEON_PRINT_SPOOL_DIR");
	if (spool_dir != NULL && spool_dir[0] != '\0') {
		if (!spool_pdf_to_dir(spool_dir, pdf)) {
			fprintf(stderr, "ImageWriter II: failed to spool PDF to %s\n", spool_dir);
		}
		return;
	}

	const char *tmp_dir = getenv("TMPDIR");
	if (!tmp_dir || !*tmp_dir) {
		tmp_dir = "/tmp";
	}

	time_t now = time(NULL);
	struct tm tm_buf;
	memset(&tm_buf, 0, sizeof(tm_buf));
	localtime_r(&now, &tm_buf);

	int fd = -1;
	std::string path;
	for (int attempt = 0; attempt < 1000 && fd < 0; attempt++) {
		char name[128];
		if (attempt == 0) {
			snprintf(name, sizeof(name), "ImageWriter_%04d%02d%02d_%02d%02d%02d.pdf",
				tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
				tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
		} else {
			snprintf(name, sizeof(name), "ImageWriter_%04d%02d%02d_%02d%02d%02d_%d.pdf",
				tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
				tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec, attempt);
		}
		path = std::string(tmp_dir);
		if (!path.empty() && path[path.size() - 1] != '/') {
			path += "/";
		}
		path += name;
		fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
		if (fd < 0 && errno != EEXIST) {
			break;
		}
	}
	if (fd < 0) {
		fprintf(stderr, "ImageWriter II: failed to create temporary PDF\n");
		return;
	}

	size_t written = 0;
	while (written < pdf.size()) {
		ssize_t n = ::write(fd, &pdf[written], pdf.size() - written);
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}
		written += (size_t)n;
	}
	bool ok = (written == pdf.size());
	if (::close(fd) != 0) {
		ok = false;
	}
	if (!ok) {
		unlink(path.c_str());
		fprintf(stderr, "ImageWriter II: failed to write PDF to %s\n", path.c_str());
		return;
	}

	printf("ImageWriter II: wrote %lu page(s) to %s\n", (unsigned long)pages.size(), path.c_str());

	// Double-fork so the launched viewer is adopted by init and never leaves a zombie.
	pid_t pid = fork();
	if (pid == 0) {
		pid_t pid2 = fork();
		if (pid2 == 0) {
			long max_fd = sysconf(_SC_OPEN_MAX);
			if (max_fd < 0 || max_fd > 4096) {
				max_fd = 1024;
			}
			for (int f = 3; f < (int)max_fd; f++) {
				::close(f);
			}
#ifdef __APPLE__
			const char *opener = "open";
#else
			const char *opener = "xdg-open";
#endif
			execlp(opener, opener, path.c_str(), (char *)NULL);
			_exit(127);
		}
		_exit(0);
	} else if (pid > 0) {
		int status = 0;
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
		}
	} else {
		fprintf(stderr, "ImageWriter II: fork() failed while launching PDF viewer\n");
	}
}

#endif // platform present_print_job

#endif // IMAGEWRITER_STANDALONE_TEST

class ImageWriterDecoder {
public:
	ImageWriterDecoder()
	{
		reset_all();
	}

	void reset_all()
	{
		pages_.clear();
		total_job_bytes_ = 0;
		response_.clear();
		reset_printer();
	}

	void reset_printer()
	{
		page_width_ = kDefaultWidthPx;
		page_height_ = kDefaultHeightPx;
		horiz_dpi_ = 72;			// Default 9 cpi / 72 DPI
		line_feed_144_ = 24;		// Default 1/6 inch (24/144")
		reverse_feed_ = false;
		auto_lf_on_cr_ = false;
		left_margin_px_ = 0;
		cursor_x_ = 0.0;
		cursor_y_ = 0;
		color_idx_ = 0;				// Black
		bold_ = false;
		underline_ = false;
		double_width_ = false;
		state_ = kStateNormal;
		digit_cmd_ = 0;
		digits_needed_ = 0;
		digits_got_ = 0;
		digits_seen_ = false;
		digits_value_ = 0;
		graphics_remaining_ = 0;
		skip_remaining_ = 0;
		sw_cmd_ = 0;
		sw_got_ = 0;
		sw_b1_ = 0;
		release_canvas();
	}

	void feed(const uint8 *data, size_t len)
	{
		for (size_t i = 0; i < len; i++) {
			process_byte(data[i]);
		}
	}

	size_t response_available() const
	{
		return response_.size();
	}

	size_t read_response(uint8 *dst, size_t max_len)
	{
		size_t n = 0;
		while (n < max_len && !response_.empty()) {
			dst[n++] = response_.front();
			response_.pop_front();
		}
		return n;
	}

	void clear_response()
	{
		response_.clear();
	}

	// Finalize any non-empty current page and move all accumulated pages out,
	// resetting printer state for the next job.
	void take_completed_pages(std::vector<RenderedPage> &out_pages)
	{
		out_pages.clear();
		if (page_dirty_) {
			commit_current_page();
		}
		out_pages.swap(pages_);
		total_job_bytes_ = 0;
		reset_printer();
	}

	// Accessors for unit tests
	int page_count() const { return (int)pages_.size() + (page_dirty_ ? 1 : 0); }
	bool current_page_dirty() const { return page_dirty_; }
	bool auto_lf_on_cr() const { return auto_lf_on_cr_; }
	int cursor_y() const { return cursor_y_; }
	Rgb pixel_at(int x, int y) const
	{
		if (canvas_.empty() || x < 0 || x >= page_width_ || y < 0 || y >= page_height_) {
			return make_rgb(255, 255, 255);
		}
		size_t off = ((size_t)y * (size_t)page_width_ + (size_t)x) * 3u;
		return make_rgb(canvas_[off], canvas_[off + 1], canvas_[off + 2]);
	}

private:
	enum ParseState {
		kStateNormal,
		kStateEsc,
		kStateDigits,
		kStateGraphicsData,
		kStateRepeatByte,
		kStateColorDigit,
		kStateSkipBytes,
		kStateSkipUntilDot,
		kStateSoftwareSwitch
	};

	void ensure_canvas()
	{
		const size_t needed = (size_t)page_width_ * (size_t)page_height_ * 3u;
		if (canvas_.size() != needed) {
			canvas_.assign(needed, 255);
		}
	}

	void clear_canvas()
	{
		if (!canvas_.empty()) {
			memset(&canvas_[0], 255, canvas_.size());
		}
		page_dirty_ = false;
	}

	void release_canvas()
	{
		std::vector<uint8>().swap(canvas_);
		page_dirty_ = false;
	}

	void commit_current_page()
	{
		if (!canvas_.empty() && (int)pages_.size() < kMaxPagesPerJob && total_job_bytes_ < kMaxJobBytes) {
			std::vector<uint8> rle = encode_pdf_rle(&canvas_[0], canvas_.size());
			if (total_job_bytes_ + rle.size() <= kMaxJobBytes) {
				pages_.push_back(RenderedPage());
				RenderedPage &p = pages_.back();
				p.width = page_width_;
				p.height = page_height_;
				p.rle_rgb.swap(rle);
				total_job_bytes_ += p.rle_rgb.size();
			}
		}
		clear_canvas();
		cursor_x_ = (double)left_margin_px_;
		cursor_y_ = 0;
	}

	void plot_pixel(int x, int y, Rgb col)
	{
		if (x < 0 || x >= page_width_ || y < 0 || y >= page_height_) {
			return;
		}
		ensure_canvas();
		size_t off = ((size_t)y * (size_t)page_width_ + (size_t)x) * 3u;
		// Subtractive multiplicative blend for realistic CMYK ribbon overprinting
		canvas_[off]     = (uint8)(((int)canvas_[off] * (int)col.r) / 255);
		canvas_[off + 1] = (uint8)(((int)canvas_[off + 1] * (int)col.g) / 255);
		canvas_[off + 2] = (uint8)(((int)canvas_[off + 2] * (int)col.b) / 255);
		page_dirty_ = true;
	}

	void advance_cursor_x(double step)
	{
		cursor_x_ += step;
		const double max_x = (double)(page_width_ + 16);
		if (cursor_x_ > max_x) {
			cursor_x_ = max_x;
		}
	}

	// Draws a single 8-pin vertical column at the current cursor_x_ and advances cursor_x_.
	void draw_pin_column(uint8 col_bits, double step_x, int pin_h, bool double_strike)
	{
		if (col_bits != 0 && cursor_x_ < (double)page_width_) {
			const int x0 = (int)(cursor_x_ + 0.5);
			int x1 = (int)(cursor_x_ + step_x + 0.5);
			if (x1 <= x0) {
				x1 = x0 + 1;
			}
			const Rgb col = ribbon_color(color_idx_);
			for (int pin = 0; pin < 8; pin++) {
				if (col_bits & (1u << pin)) {
					int y0 = cursor_y_ + pin * 2;
					for (int py = y0; py < y0 + pin_h; py++) {
						for (int px = x0; px < x1; px++) {
							plot_pixel(px, py, col);
							if (double_strike) {
								plot_pixel(px + 1, py, col);
							}
						}
					}
				}
			}
		}
		advance_cursor_x(step_x);
	}

	void draw_graphics_column(uint8 col_bits)
	{
		const double step_x = (double)kCanvasDpi / (double)horiz_dpi_;
		// In Best mode (144/160 DPI or 1/144" interleaved feed), each pin paints
		// 1 canvas row so interleaved passes don't overlap and double-darken.
		const int pin_h = (horiz_dpi_ >= 144 || line_feed_144_ == 1) ? 1 : 2;
		draw_pin_column(col_bits, step_x, pin_h, false);
	}

	void draw_ascii_char(uint8 ch)
	{
		if (ch < 0x20 || ch > 0x7E) {
			return;
		}
		const int scale_x = double_width_ ? 2 : 1;
		const double step_x = (double)kCanvasDpi / (double)horiz_dpi_;
		const uint8 *rows = kFont8x8[ch - 0x20];

		for (int c = 0; c < kCharCellDots; c++) {
			uint8 col_bits = 0;
			const uint8 mask = (uint8)(1u << c);
			for (int row = 0; row < 8; row++) {
				if (rows[row] & mask) {
					col_bits |= (uint8)(1u << row);
				}
			}
			if (underline_) {
				col_bits |= 0x80;
			}
			for (int rep = 0; rep < scale_x; rep++) {
				draw_pin_column(col_bits, step_x, 2, bold_);
			}
		}
	}

	void do_line_feed()
	{
		if (reverse_feed_) {
			cursor_y_ -= line_feed_144_;
			if (cursor_y_ < 0) {
				cursor_y_ = 0;
			}
		} else {
			cursor_y_ += line_feed_144_;
			if (cursor_y_ >= page_height_) {
				int overflow = (page_height_ > 0) ? (cursor_y_ - page_height_) : 0;
				if (page_dirty_) {
					commit_current_page();
				}
				if (page_height_ > 0) {
					cursor_y_ = overflow % page_height_;
				}
			}
		}
	}

	void begin_digits(uint8 cmd, int count)
	{
		digit_cmd_ = cmd;
		digits_needed_ = count;
		digits_got_ = 0;
		digits_seen_ = false;
		digits_value_ = 0;
		state_ = kStateDigits;
	}

	void finish_digits()
	{
		state_ = kStateNormal;
		if (!digits_seen_) {
			return;
		}
		switch (digit_cmd_) {
		case 'G':
		case 'S':
			if (digits_value_ > 0) {
				graphics_remaining_ = digits_value_;
				state_ = kStateGraphicsData;
			}
			break;
		case 'g':
			if (digits_value_ > 0) {
				graphics_remaining_ = digits_value_ * 8;
				state_ = kStateGraphicsData;
			}
			break;
		case 'V':
			if (digits_value_ > 0) {
				graphics_remaining_ = digits_value_;
				state_ = kStateRepeatByte;
			}
			break;
		case 'T':
			line_feed_144_ = digits_value_;
			break;
		case 'F': {
			double x = (double)left_margin_px_ + (double)digits_value_ * ((double)kCanvasDpi / (double)horiz_dpi_);
			const double max_x = (double)(page_width_ + 16);
			cursor_x_ = (x > max_x) ? max_x : x;
			break;
		}
		case 'L': {
			// Left margin in characters (8 dots per char at current pitch)
			double char_w = (double)kCharCellDots * ((double)kCanvasDpi / (double)horiz_dpi_);
			left_margin_px_ = (int)((double)digits_value_ * char_w + 0.5);
			if (left_margin_px_ >= page_width_) {
				left_margin_px_ = 0;
			}
			break;
		}
		case 'H': {
			// Form length in 1/144 inch units
			int new_h = digits_value_;
			if (new_h >= kMinHeightPx && new_h <= kMaxHeightPx && new_h != page_height_) {
				if (page_dirty_) {
					commit_current_page();
				}
				page_height_ = new_h;
				release_canvas();
				cursor_y_ = 0;
			}
			break;
		}
		default:
			break;
		}
	}

	void process_esc(uint8 b)
	{
		state_ = kStateNormal;
		switch (b) {
		// Graphics
		case 'G':
		case 'S':
			begin_digits(b, 4);
			break;
		case 'g':
			begin_digits('g', 3);
			break;
		case 'V':
			begin_digits('V', 4);
			break;

		// Horizontal density / pitch
		case 'n': horiz_dpi_ = 72;  break;	// 9 cpi (Mac Faster)
		case 'N': horiz_dpi_ = 80;  break;	// 10 cpi
		case 'E': horiz_dpi_ = 96;  break;	// 12 cpi
		case 'e': horiz_dpi_ = 107; break;	// 12 cpi elite
		case 'q': horiz_dpi_ = 120; break;	// 15 cpi
		case 'Q': horiz_dpi_ = 136; break;	// 17 cpi
		case 'p': horiz_dpi_ = 144; break;	// 12 cpi prop (Mac Best)
		case 'P': horiz_dpi_ = 160; break;	// 10 cpi prop

		// Vertical spacing & direction
		case 'T': begin_digits('T', 2); break;
		case 'A': line_feed_144_ = 24;  break;	// 1/6 inch
		case 'B': line_feed_144_ = 18;  break;	// 1/8 inch
		case 'f': reverse_feed_ = false; break;
		case 'r': reverse_feed_ = true;  break;

		// Horizontal positioning & margins
		case 'F': begin_digits('F', 4); break;
		case 'L': begin_digits('L', 3); break;
		case 'H': begin_digits('H', 4); break;

		// Color ribbon
		case 'K':
			state_ = kStateColorDigit;
			break;

		// Printer ID query ("IW10C\r" = ImageWriter II, 10" carriage, Color ribbon)
		case '?': {
			const char *id = "IW10C\r";
			for (const char *p = id; *p; p++) {
				if (response_.size() < kMaxResponseBytes) {
					response_.push_back((uint8)*p);
				}
			}
			break;
		}

		// Text style attributes
		case '!': bold_ = true; break;
		case '"': bold_ = false; break;
		case 'X': underline_ = true; break;
		case 'Y': underline_ = false; break;

		// Reset
		case 'c':
			if (page_dirty_) {
				commit_current_page();
			}
			reset_printer();
			break;

		// Software switches: ESC Z <b1> <b2> (set) / ESC D <b1> <b2> (clear)
		case 'Z':
		case 'D':
			sw_cmd_ = b;
			sw_got_ = 0;
			sw_b1_ = 0;
			state_ = kStateSoftwareSwitch;
			break;

		// Print quality: ESC a <'0'|'1'|'2'> (1 argument byte)
		case 'a':
			skip_remaining_ = 1;
			state_ = kStateSkipBytes;
			break;

		// Horizontal tab stop lists: ESC ( ... . / ESC ) ... .
		case '(':
		case ')':
			skip_remaining_ = kMaxTabSkipBytes;
			state_ = kStateSkipUntilDot;
			break;

		// Single-byte control commands that need no raster action
		case '>': // Unidirectional
		case '<': // Bidirectional
		case 'v': // Top of form
		case 'w':
		case 'O': // Paper-out sensor off
		case 'o': // Paper-out sensor on
		case 's':
		case 'u':
		case 'x':
		case 'y':
		case 'z':
		case '0':
			break;

		default:
			break;
		}
	}

	void process_byte(uint8 b)
	{
		switch (state_) {
		case kStateGraphicsData:
			draw_graphics_column(b);
			graphics_remaining_--;
			if (graphics_remaining_ <= 0) {
				state_ = kStateNormal;
			}
			return;

		case kStateRepeatByte:
			for (int i = 0; i < graphics_remaining_; i++) {
				draw_graphics_column(b);
				if (cursor_x_ >= (double)page_width_) {
					break;
				}
			}
			graphics_remaining_ = 0;
			state_ = kStateNormal;
			return;

		case kStateColorDigit:
			if (b >= '0' && b <= '6') {
				color_idx_ = b - '0';
			}
			state_ = kStateNormal;
			return;

		case kStateSoftwareSwitch:
			if (sw_got_ == 0) {
				sw_b1_ = b;
				sw_got_ = 1;
			} else {
				// Bit 0x20 of byte 1 controls Auto-LF on CR
				if (sw_b1_ & 0x20) {
					auto_lf_on_cr_ = (sw_cmd_ == 'Z');
				}
				state_ = kStateNormal;
			}
			return;

		case kStateSkipBytes:
			skip_remaining_--;
			if (skip_remaining_ <= 0) {
				state_ = kStateNormal;
			}
			return;

		case kStateSkipUntilDot:
			skip_remaining_--;
			if (b == '.' || skip_remaining_ <= 0) {
				state_ = kStateNormal;
			}
			return;

		case kStateDigits:
			if (b >= '0' && b <= '9') {
				digits_value_ = digits_value_ * 10 + (b - '0');
				digits_got_++;
				digits_seen_ = true;
				if (digits_got_ >= digits_needed_) {
					finish_digits();
				}
			} else if (b == ' ' && !digits_seen_) {
				// Allow leading spaces in numeric args (e.g. "ESC F   5")
				digits_got_++;
				if (digits_got_ >= digits_needed_) {
					finish_digits();
				}
			} else {
				// Non-digit terminates parameter early; re-process byte in new state
				finish_digits();
				process_byte(b);
			}
			return;

		case kStateEsc:
			process_esc(b);
			return;

		case kStateNormal:
		default:
			break;
		}

		// Normal mode byte handling
		switch (b) {
		case 0x1B:	// ESC
			state_ = kStateEsc;
			break;
		case 0x0D:	// CR
			cursor_x_ = (double)left_margin_px_;
			if (auto_lf_on_cr_) {
				do_line_feed();
			}
			break;
		case 0x0A:	// LF
			do_line_feed();
			break;
		case 0x0C:	// FF (Form Feed)
			if (page_dirty_) {
				commit_current_page();
			} else {
				cursor_x_ = (double)left_margin_px_;
				cursor_y_ = 0;
			}
			break;
		case 0x08: { // BS
			double char_w = (double)kCharCellDots * ((double)kCanvasDpi / (double)horiz_dpi_);
			cursor_x_ -= char_w;
			if (cursor_x_ < (double)left_margin_px_) {
				cursor_x_ = (double)left_margin_px_;
			}
			break;
		}
		case 0x09: { // HT (8-char tab stops)
			double tab_w = (double)(kCharCellDots * 8) * ((double)kCanvasDpi / (double)horiz_dpi_);
			int next_tab = (int)(cursor_x_ / tab_w) + 1;
			cursor_x_ = (double)next_tab * tab_w;
			const double max_x = (double)(page_width_ + 16);
			if (cursor_x_ > max_x) {
				cursor_x_ = max_x;
			}
			break;
		}
		case 0x0E:	// SO (double width on)
			double_width_ = true;
			break;
		case 0x0F:	// SI (double width off)
			double_width_ = false;
			break;
		default:
			if (b >= 0x20 && b <= 0x7E) {
				draw_ascii_char(b);
			}
			break;
		}
	}

	int page_width_;
	int page_height_;
	int horiz_dpi_;
	int line_feed_144_;
	bool reverse_feed_;
	bool auto_lf_on_cr_;
	int left_margin_px_;
	double cursor_x_;
	int cursor_y_;
	int color_idx_;
	bool bold_;
	bool underline_;
	bool double_width_;

	ParseState state_;
	uint8 digit_cmd_;
	int digits_needed_;
	int digits_got_;
	bool digits_seen_;
	int digits_value_;
	int graphics_remaining_;
	int skip_remaining_;
	uint8 sw_cmd_;
	int sw_got_;
	uint8 sw_b1_;

	std::vector<uint8> canvas_;
	bool page_dirty_;
	std::vector<RenderedPage> pages_;
	size_t total_job_bytes_;
	std::deque<uint8> response_;
};

#ifndef IMAGEWRITER_STANDALONE_TEST

class ImageWriterSERDPort : public SERDPort {
public:
	ImageWriterSERDPort()
		: input_pb_(0), input_buf_(0), input_req_(0)
	{
		read_pending = false;
		read_done = false;
		write_pending = false;
		write_done = false;
		cum_errors = 0;
	}

	virtual ~ImageWriterSERDPort()
	{
		// Do not call close() during emulator teardown (SerialExit):
		// popping a Print dialog or writing to guest RAM on exit is unsafe.
		decoder_.reset_all();
		read_pending = false;
		read_done = false;
	}

	virtual int16 open(uint16 config)
	{
		(void)config;
		D(bug("ImageWriterSERDPort::open()\n"));
		read_pending = false;
		write_pending = false;
		read_done = false;
		write_done = false;
		cum_errors = 0;
		input_pb_ = 0;
		input_buf_ = 0;
		input_req_ = 0;
		decoder_.reset_all();
		return noErr;
	}

	virtual int16 prime_in(uint32 pb, uint32 dce)
	{
		int32 length = (int32)ReadMacInt32(pb + ioReqCount);
		uint32 buf_addr = ReadMacInt32(pb + ioBuffer);
		if (length <= 0 || buf_addr == 0) {
			WriteMacInt32(pb + ioActCount, 0);
			return noErr;
		}
		if (decoder_.response_available() > 0) {
			size_t actual = decoder_.read_response(Mac2HostAddr(buf_addr), (size_t)length);
			WriteMacInt32(pb + ioActCount, (uint32)actual);
			return noErr;
		}
		// No data available yet: leave read pending until prime_out generates a response
		// or KillIO / close aborts it.
		input_pb_ = pb;
		input_buf_ = buf_addr;
		input_req_ = (size_t)length;
		read_done = false;
		read_pending = true;
		WriteMacInt32(input_dt + serdtDCE, dce);
		return 1;
	}

	virtual int16 prime_out(uint32 pb, uint32 dce)
	{
		(void)dce;
		int32 length = (int32)ReadMacInt32(pb + ioReqCount);
		uint32 buf_addr = ReadMacInt32(pb + ioBuffer);
		if (length <= 0 || buf_addr == 0) {
			WriteMacInt32(pb + ioActCount, 0);
			return noErr;
		}
		decoder_.feed(Mac2HostAddr(buf_addr), (size_t)length);
		WriteMacInt32(pb + ioActCount, (uint32)length);

		// Complete any pending read if the printer generated a response (e.g. ESC ?)
		if (read_pending && !read_done && decoder_.response_available() > 0) {
			size_t actual = decoder_.read_response(Mac2HostAddr(input_buf_), input_req_);
			WriteMacInt32(input_pb_ + ioActCount, (uint32)actual);
			WriteMacInt32(input_dt + serdtResult, noErr);
			read_done = true;
			SetInterruptFlag(INTFLAG_SERIAL);
			TriggerInterrupt();
		}
		return noErr;
	}

	virtual int16 control(uint32 pb, uint32 dce, uint16 code)
	{
		(void)pb;
		(void)dce;
		switch (code) {
		case 1:						// KillIO
			abort_pending_read();
			decoder_.clear_response();
			return noErr;
		case kSERDConfiguration:
		case kSERDInputBuffer:
		case kSERDSerHShake:
		case kSERDClearBreak:
		case kSERDSetBreak:
		case kSERDBaudRate:
		case kSERDHandshake:
		case kSERDMiscOptions:
		case kSERDAssertDTR:
		case kSERDNegateDTR:
		case kSERDSetPEChar:
		case kSERDSetPEAltChar:
		case kSERDSetXOffFlag:
		case kSERDClearXOffFlag:
		case kSERDSendXOn:
		case kSERDSendXOnOut:
		case kSERDSendXOff:
		case kSERDSendXOffOut:
		case kSERDResetChannel:
		case kSERDHandshakeRS232:
		case kSERDStickParity:
		case kSERDAssertRTS:
		case kSERDNegateRTS:
		case kSERD115KBaud:
		case kSERD230KBaud:
		case kSERDSetHighSpeed:
			return noErr;
		default:
			return controlErr;
		}
	}

	virtual int16 status(uint32 pb, uint32 dce, uint16 code)
	{
		(void)dce;
		switch (code) {
		case kSERDInputCount:
			WriteMacInt32(pb + csParam, (uint32)decoder_.response_available());
			return noErr;

		case kSERDStatus: {
			uint32 p = pb + csParam;
			WriteMacInt8(p + staCumErrs, cum_errors);
			cum_errors = 0;
			WriteMacInt8(p + staXOffSent, 0);
			WriteMacInt8(p + staRdPend, read_pending ? 1 : 0);
			WriteMacInt8(p + staWrPend, 0);
			WriteMacInt8(p + staCtsHold, 0);
			WriteMacInt8(p + staXOffHold, 0);
			WriteMacInt8(p + staDsrHold, 0);
			WriteMacInt8(p + staModemStatus, dsrEvent | dcdEvent | ctsEvent);
			return noErr;
		}

		case kSERDGetDCD:
			WriteMacInt8(pb + csParam, 1);
			return noErr;

		default:
			return statusErr;
		}
	}

	virtual int16 close(void)
	{
		D(bug("ImageWriterSERDPort::close()\n"));
		abort_pending_read();
		std::vector<RenderedPage> pages;
		decoder_.take_completed_pages(pages);
		if (!pages.empty()) {
			present_print_job(pages);
		}
		return noErr;
	}

private:
	void abort_pending_read()
	{
		if (read_pending) {
			WriteMacInt16(input_pb_ + ioResult, uint16(abortErr));
			WriteMacInt32(input_pb_ + ioActCount, 0);
			read_pending = false;
			read_done = false;
		}
	}

	ImageWriterDecoder decoder_;
	uint32 input_pb_;
	uint32 input_buf_;
	size_t input_req_;
};

#endif // IMAGEWRITER_STANDALONE_TEST

} // namespace

#ifndef IMAGEWRITER_STANDALONE_TEST

bool IsImageWriterSerialSpec(const char *spec)
{
	if (spec == NULL) {
		return false;
	}
	const char prefix[] = "imagewriter";
	const size_t n = sizeof(prefix) - 1;
	for (size_t i = 0; i < n; i++) {
		if (tolower((unsigned char)spec[i]) != prefix[i]) {
			return false;
		}
	}
	return spec[n] == '\0';
}

SERDPort *CreateImageWriterSERDPort()
{
	return new ImageWriterSERDPort();
}

#else

#include <assert.h>

int main()
{
	ImageWriterDecoder dec;

	// 1. Test ESC ? printer identification query & response cap
	const uint8 query[] = { 0x1B, '?' };
	dec.feed(query, sizeof(query));
	assert(dec.response_available() == 6);
	uint8 resp[16] = {0};
	size_t got = dec.read_response(resp, sizeof(resp));
	assert(got == 6 && memcmp(resp, "IW10C\r", 6) == 0);

	// 2. Test ESC a <1 byte> and ESC ( ... . don't print argument bytes
	const uint8 ctrl_seqs[] = {
		0x1B, 'a', '2',
		0x1B, '(', '0', '1', '0', ',', '0', '2', '0', '.',
		0x1B, ')', '0', '1', '0', '.'
	};
	dec.feed(ctrl_seqs, sizeof(ctrl_seqs));
	assert(!dec.current_page_dirty());

	// 3. Test ESC Z / ESC D auto-LF on CR (bit 0x20 of byte 1)
	const uint8 set_autolf[] = { 0x1B, 'Z', 0x20, 0x00, 0x0D };
	dec.feed(set_autolf, sizeof(set_autolf));
	assert(dec.auto_lf_on_cr());
	assert(dec.cursor_y() == 24);
	const uint8 clr_autolf[] = { 0x1B, 'D', 0x20, 0x00, 0x0D };
	dec.feed(clr_autolf, sizeof(clr_autolf));
	assert(!dec.auto_lf_on_cr());
	assert(dec.cursor_y() == 24);

	// 4. Test Draft ASCII text with 8x8 font (including descender on 'g')
	const char *hello = "\x1B" "n\x1B" "T24Agpqy\r\n";
	dec.feed((const uint8 *)hello, strlen(hello));
	assert(dec.current_page_dirty());
	// 'g' is at char index 1 (x = 16..31 at 72 DPI = 2 px/dot); row 7 descender at y = 24 + 14..15
	bool found_descender = false;
	for (int x = 16; x < 32; x++) {
		Rgb c = dec.pixel_at(x, 24 + 14);
		if (c.r == 0 && c.g == 0 && c.b == 0) {
			found_descender = true;
			break;
		}
	}
	assert(found_descender);

	// 5. Test Best mode (144 DPI) 1-row pin height + ESC K color overprinting (Cyan + Yellow -> Green)
	const uint8 color_strip[] = {
		0x1B, 'p',							// 144 DPI
		0x1B, 'F', '0', '1', '0', '0',		// X = 100
		0x1B, 'K', '3',						// Cyan
		0x1B, 'V', '0', '0', '1', '0', 0xFF,// 10 columns solid 8-pin bar
		0x1B, 'F', '0', '1', '0', '0',		// Return X = 100
		0x1B, 'K', '1',						// Yellow overprint
		0x1B, 'V', '0', '0', '1', '0', 0xFF
	};
	dec.feed(color_strip, sizeof(color_strip));
	// Pin 0 is at y = 48 (row 48 painted, row 49 untouched in 144 DPI Best mode!)
	Rgb px_on = dec.pixel_at(105, 48);
	Rgb px_gap = dec.pixel_at(105, 49);
	assert(px_on.r == 0 && px_on.g > 140 && px_on.g < 170 && px_on.b == 0);
	assert(px_gap.r == 255 && px_gap.g == 255 && px_gap.b == 255);

	// 6. Test ESC V 9999 clamp (must not overflow or hang)
	const uint8 huge_rep[] = { 0x1B, 'V', '9', '9', '9', '9', 0x01 };
	dec.feed(huge_rep, sizeof(huge_rep));

	// 7. Form feed + page 2 graphics via ESC g (1 * 8 = 8 bytes)
	const uint8 page2[] = {
		0x0C,								// FF -> commits page 1
		0x1B, 'K', '0',						// Black
		0x1B, 'g', '0', '0', '1',
		0xAA, 0x55, 0xAA, 0x55, 0xAA, 0x55, 0xAA, 0x55
	};
	dec.feed(page2, sizeof(page2));
	assert(dec.page_count() == 2);

	// 8. Test PackBits RLE round-trip at 128/129 run & literal boundaries
	std::vector<uint8> pattern;
	pattern.insert(pattern.end(), 129, 0xAB);
	for (int i = 0; i < 135; i++) {
		pattern.push_back((uint8)(i * 7 + 1));
	}
	pattern.insert(pattern.end(), 3, 0xFF);
	std::vector<uint8> enc = encode_pdf_rle(&pattern[0], pattern.size());
	std::vector<uint8> dec_rle;
	assert(decode_pdf_rle(enc, dec_rle, pattern.size()));
	assert(dec_rle == pattern);

	// 9. Take completed pages and build PDF in memory
	std::vector<RenderedPage> pages;
	dec.take_completed_pages(pages);
	assert(pages.size() == 2);
	std::vector<uint8> pdf;
	assert(build_pdf_document(pages, pdf));
	assert(pdf.size() > 200);
	assert(memcmp(&pdf[0], "%PDF-1.4\n", 9) == 0);

	printf("ImageWriter standalone test passed (%lu pages, %lu PDF bytes)\n",
		(unsigned long)pages.size(), (unsigned long)pdf.size());
	return 0;
}

#endif
