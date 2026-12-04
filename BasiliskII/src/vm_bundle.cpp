/*
 *  vm_bundle.cpp - Cross-platform VM bundle (.sheepvm / .macvm / .b2vm) utilities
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

#include "vm_bundle.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>

namespace fs = std::filesystem;

static std::string ToLowerAscii(std::string s)
{
	std::transform(s.begin(), s.end(), s.begin(),
	               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

static std::string StripTrailingSeparators(const char *path)
{
	if (!path)
		return {};
	std::string s(path);
	while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) {
		// Preserve Windows drive root (e.g. "C:\" or "C:/")
		if (s.size() == 3 && std::isalpha(static_cast<unsigned char>(s[0])) && s[1] == ':')
			break;
		s.pop_back();
	}
	return s;
}

static bool EndsWithIgnoreCase(const std::string &str, const char *suffix)
{
	const size_t slen = std::strlen(suffix);
	if (str.size() < slen)
		return false;
	for (size_t i = 0; i < slen; ++i) {
		unsigned char a = static_cast<unsigned char>(str[str.size() - slen + i]);
		unsigned char b = static_cast<unsigned char>(suffix[i]);
		if (std::tolower(a) != std::tolower(b))
			return false;
	}
	return true;
}

bool HasVmBundleExtension(const char *path)
{
	std::string s = StripTrailingSeparators(path);
	return EndsWithIgnoreCase(s, ".sheepvm") ||
	       EndsWithIgnoreCase(s, ".macvm") ||
	       EndsWithIgnoreCase(s, ".b2vm") ||
	       EndsWithIgnoreCase(s, ".basiliskvm");
}

bool IsVmBundleDir(const char *path)
{
	if (!path || !*path)
		return false;

	std::error_code ec;
	fs::path p(StripTrailingSeparators(path));
	if (!fs::is_directory(p, ec))
		return false;

	if (HasVmBundleExtension(path))
		return true;

	return fs::is_regular_file(p / "prefs", ec);
}

RomInspection InspectRomFile(const std::string &rom_path)
{
	RomInspection result;
	if (rom_path.empty())
		return result;

	std::error_code ec;
	fs::path p(rom_path);
	if (!fs::is_regular_file(p, ec))
		return result;

	result.file_size = fs::file_size(p, ec);
	if (ec || result.file_size < 64)
		return result;

	std::ifstream f(p, std::ios::binary);
	if (!f)
		return result;

	unsigned char hdr[64] = {};
	f.read(reinterpret_cast<char *>(hdr), sizeof(hdr));
	if (f.gcount() < 16)
		return result;

	result.readable = true;
	const std::string kb = std::to_string(result.file_size / 1024) + " KB";

	// Check for New World PPC ROM markers ("<CHRP-BOOT>" or Open Firmware parcel)
	std::string hdr_str(reinterpret_cast<const char *>(hdr), static_cast<size_t>(f.gcount()));
	if (hdr_str.find("<CHRP-BOOT>") != std::string::npos ||
	    hdr_str.find("<COMPATIBLE>") != std::string::npos) {
		result.detected_arch = VmArch::PPC;
		result.description = "New World PowerPC ROM (" + kb + ")";
		return result;
	}

	// Old World PowerPC ROMs are 4 MB (4,194,304 bytes)
	if (result.file_size == 4u * 1024u * 1024u) {
		result.detected_arch = VmArch::PPC;
		result.description = "Old World PowerPC ROM (4 MB)";
		return result;
	}

	// 68k Mac ROMs are 64 KB, 128 KB, 256 KB, 512 KB, or 1 MB
	if (result.file_size == 64u * 1024u ||
	    result.file_size == 128u * 1024u ||
	    result.file_size == 256u * 1024u ||
	    result.file_size == 512u * 1024u ||
	    result.file_size == 1024u * 1024u) {
		result.detected_arch = VmArch::M68k;
		result.description = "68k Macintosh ROM (" + kb + ")";
		return result;
	}

	// Fallback by size threshold
	if (result.file_size <= 1024u * 1024u) {
		result.detected_arch = VmArch::M68k;
		result.description = "68k ROM (" + kb + ")";
	} else {
		result.detected_arch = VmArch::PPC;
		result.description = "PowerPC ROM (" + kb + ")";
	}
	return result;
}

VmArch DetectVmArch(const std::string &vmdir,
                    const std::string &arch_pref,
                    const std::string &rom_pref)
{
	std::string a = ToLowerAscii(arch_pref);
	if (a == "68k" || a == "m68k" || a == "basilisk" || a == "basiliskii")
		return VmArch::M68k;
	if (a == "ppc" || a == "powerpc" || a == "sheepshaver")
		return VmArch::PPC;

	if (!rom_pref.empty()) {
		std::string resolved = ResolvePathInBundle(vmdir, rom_pref);
		RomInspection info = InspectRomFile(resolved);
		if (info.readable && info.detected_arch != VmArch::Unknown)
			return info.detected_arch;
	}

	std::string dir = StripTrailingSeparators(vmdir.c_str());
	if (EndsWithIgnoreCase(dir, ".sheepvm"))
		return VmArch::PPC;
	if (EndsWithIgnoreCase(dir, ".b2vm") || EndsWithIgnoreCase(dir, ".basiliskvm"))
		return VmArch::M68k;

	return VmArch::Unknown;
}

const char *VmArchToPrefString(VmArch arch)
{
	switch (arch) {
		case VmArch::M68k: return "68k";
		case VmArch::PPC:  return "ppc";
		default:           return "";
	}
}

const char *VmArchDisplayName(VmArch arch)
{
	switch (arch) {
		case VmArch::M68k: return "68k (Basilisk II)";
		case VmArch::PPC:  return "PowerPC (SheepShaver)";
		default:           return "Unknown";
	}
}

std::string ResolvePathInBundle(const std::string &vmdir, const std::string &path)
{
	if (path.empty())
		return {};
	fs::path p(path);
	if (p.is_absolute() || vmdir.empty())
		return p.lexically_normal().string();
	return (fs::path(vmdir) / p).lexically_normal().string();
}

static fs::path WeaklyCanonicalOrNormal(const fs::path &p)
{
	std::error_code ec;
	fs::path out = fs::weakly_canonical(p, ec);
	return (!ec && !out.empty()) ? out : p.lexically_normal();
}

std::string CanonicalizeVmDir(const char *path)
{
	std::string s = StripTrailingSeparators(path);
	if (s.empty())
		return {};
	std::error_code ec;
	fs::path abs = fs::absolute(fs::path(s), ec);
	return WeaklyCanonicalOrNormal((!ec && !abs.empty()) ? abs : fs::path(s)).string();
}

std::string MakeRelativeToBundle(const std::string &vmdir, const std::string &abs_path)
{
	if (vmdir.empty() || abs_path.empty())
		return abs_path;

	fs::path base = WeaklyCanonicalOrNormal(fs::path(vmdir));
	fs::path target = WeaklyCanonicalOrNormal(fs::path(abs_path));

	fs::path rel = target.lexically_relative(base);
	if (rel.empty())
		return abs_path;

	std::string rel_str = rel.generic_string();
	if (rel_str == "." || rel_str.rfind("..", 0) == 0)
		return abs_path;

	return rel_str;
}

bool CreateRawDiskImage(const std::string &path, uint64_t size_mb, std::string *error_out)
{
	constexpr uint64_t kMaxMb = static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max()) / (1024ULL * 1024ULL);
	if (path.empty() || size_mb == 0 || size_mb > kMaxMb) {
		if (error_out)
			*error_out = "Invalid disk path or size.";
		return false;
	}

	const uint64_t total_bytes = size_mb * 1024ULL * 1024ULL;
	std::ofstream f(path, std::ios::binary | std::ios::trunc);
	if (!f) {
		if (error_out)
			*error_out = "Could not open file for writing: " + path;
		return false;
	}

	// Seek to total_bytes - 1 and write a single zero byte (creates a fast sparse file on
	// APFS/ext4/NTFS, or zero-filled on filesystems without sparse support).
	f.seekp(static_cast<std::streamoff>(total_bytes - 1), std::ios::beg);
	char zero = 0;
	f.write(&zero, 1);
	f.flush();
	f.close();
	if (!f) {
		if (error_out)
			*error_out = "Failed to size disk image to " + std::to_string(size_mb) + " MB.";
		return false;
	}

	return true;
}
