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
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <vector>

#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#ifndef PATH_MAX
#define PATH_MAX _MAX_PATH
#endif
#else
#include <unistd.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#endif

static bool IsPathSep(char c)
{
#ifdef _WIN32
	return c == '/' || c == '\\';
#else
	return c == '/';
#endif
}

static char PreferredSep()
{
#ifdef _WIN32
	return '\\';
#else
	return '/';
#endif
}

static std::string ToLowerAscii(std::string s)
{
	std::transform(s.begin(), s.end(), s.begin(),
	               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

static std::string StripTrailingSeparators(const char *path)
{
	if (!path)
		return std::string();
	std::string s(path);
	while (s.size() > 1 && IsPathSep(s.back())) {
#ifdef _WIN32
		// Preserve Windows drive root (e.g. "C:\" or "C:/")
		if (s.size() == 3 && std::isalpha(static_cast<unsigned char>(s[0])) && s[1] == ':')
			break;
#endif
		s.pop_back();
	}
	return s;
}

static bool IsDriveRelativePath(const std::string &path)
{
#ifdef _WIN32
	return path.size() >= 2 &&
	       std::isalpha(static_cast<unsigned char>(path[0])) &&
	       path[1] == ':' &&
	       (path.size() == 2 || !IsPathSep(path[2]));
#else
	(void)path;
	return false;
#endif
}

static bool IsAbsolutePath(const std::string &path)
{
	if (path.empty())
		return false;
#ifdef _WIN32
	if (path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':' && IsPathSep(path[2]))
		return true;
	return IsPathSep(path[0]);
#else
	return path[0] == '/';
#endif
}

static std::string JoinPath(const std::string &a, const std::string &b)
{
	if (a.empty())
		return b;
	if (b.empty())
		return a;
	if (IsPathSep(a.back()))
		return a + b;
	return a + PreferredSep() + b;
}

static std::string NormalizeLexicalPath(const std::string &path)
{
	if (path.empty())
		return std::string();

	std::string prefix;
	size_t pos = 0;

#ifdef _WIN32
	if (path.size() >= 2 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':') {
		prefix = path.substr(0, 2);
		pos = 2;
		if (pos < path.size() && IsPathSep(path[pos])) {
			prefix += PreferredSep();
			while (pos < path.size() && IsPathSep(path[pos]))
				++pos;
		}
	} else if (path.size() >= 2 && IsPathSep(path[0]) && IsPathSep(path[1])) {
		prefix = std::string(2, PreferredSep());
		pos = 2;
		while (pos < path.size() && IsPathSep(path[pos]))
			++pos;
		// Preserve UNC \\server\share as part of the unpoppable root prefix
		for (int comp = 0; comp < 2 && pos < path.size(); ++comp) {
			size_t next = pos;
			while (next < path.size() && !IsPathSep(path[next]))
				++next;
			if (comp > 0)
				prefix += PreferredSep();
			prefix += path.substr(pos, next - pos);
			pos = next;
			while (pos < path.size() && IsPathSep(path[pos]))
				++pos;
		}
		if (pos < path.size())
			prefix += PreferredSep();
	} else if (IsPathSep(path[0])) {
		prefix = std::string(1, PreferredSep());
		while (pos < path.size() && IsPathSep(path[pos]))
			++pos;
	}
#else
	if (path[0] == '/') {
		prefix = "/";
		while (pos < path.size() && path[pos] == '/')
			++pos;
	}
#endif

	const bool rooted = !prefix.empty() && IsPathSep(prefix.back());
	std::vector<std::string> parts;

	while (pos < path.size()) {
		size_t next = pos;
		while (next < path.size() && !IsPathSep(path[next]))
			++next;
		std::string seg = path.substr(pos, next - pos);
		pos = next;
		while (pos < path.size() && IsPathSep(path[pos]))
			++pos;

		if (seg.empty() || seg == ".")
			continue;
		if (seg == "..") {
			if (!parts.empty() && parts.back() != "..") {
				parts.pop_back();
			} else if (!rooted) {
				parts.push_back(seg);
			}
		} else {
			parts.push_back(seg);
		}
	}

	std::string out = prefix;
	for (size_t i = 0; i < parts.size(); ++i) {
		if (i > 0)
			out += PreferredSep();
		out += parts[i];
	}
	if (out.empty())
		return ".";
	return out;
}

static std::string GetCurrentDirString()
{
	char buf[PATH_MAX];
#ifdef _WIN32
	if (_getcwd(buf, sizeof(buf)))
		return std::string(buf);
#else
	if (getcwd(buf, sizeof(buf)))
		return std::string(buf);
#endif
	return std::string();
}

static std::string WeaklyCanonicalPath(const std::string &path)
{
	if (path.empty())
		return std::string();

	std::string abs = path;
	if (!IsAbsolutePath(abs) && !IsDriveRelativePath(abs)) {
		std::string cwd = GetCurrentDirString();
		if (!cwd.empty())
			abs = JoinPath(cwd, abs);
	}

#ifdef _WIN32
	char resolved[PATH_MAX];
	if (_fullpath(resolved, abs.c_str(), sizeof(resolved)))
		return NormalizeLexicalPath(resolved);
	return NormalizeLexicalPath(abs);
#else
	char resolved[PATH_MAX];
	// Resolve symlinks before lexical normalization so "symlink/../x" follows POSIX semantics.
	if (realpath(abs.c_str(), resolved))
		return std::string(resolved);

	abs = NormalizeLexicalPath(abs);
	if (realpath(abs.c_str(), resolved))
		return std::string(resolved);

	// Walk up to the deepest existing ancestor so non-existent leaf paths still resolve symlinks
	std::string cur = abs;
	std::vector<std::string> tail;
	while (cur.size() > 1) {
		size_t slash = cur.find_last_of('/');
		if (slash == std::string::npos)
			break;
		std::string leaf = cur.substr(slash + 1);
		std::string parent = (slash == 0) ? "/" : cur.substr(0, slash);
		if (!leaf.empty())
			tail.push_back(leaf);
		cur = parent;
		if (realpath(cur.c_str(), resolved)) {
			std::string out(resolved);
			for (auto it = tail.rbegin(); it != tail.rend(); ++it)
				out = JoinPath(out, *it);
			return NormalizeLexicalPath(out);
		}
		if (cur == "/")
			break;
	}
	return abs;
#endif
}

static bool IsDirectory(const std::string &path)
{
	if (path.empty())
		return false;
#ifdef _WIN32
	struct _stat64 st;
	if (_stat64(path.c_str(), &st) != 0)
		return false;
	return (st.st_mode & _S_IFDIR) != 0;
#else
	struct stat st;
	if (stat(path.c_str(), &st) != 0)
		return false;
	return S_ISDIR(st.st_mode);
#endif
}

static bool IsRegularFile(const std::string &path, uint64_t *size_out = nullptr)
{
	if (path.empty())
		return false;
#ifdef _WIN32
	struct _stat64 st;
	if (_stat64(path.c_str(), &st) != 0)
		return false;
	if ((st.st_mode & _S_IFREG) == 0)
		return false;
	if (size_out)
		*size_out = st.st_size >= 0 ? static_cast<uint64_t>(st.st_size) : 0;
	return true;
#else
	struct stat st;
	if (stat(path.c_str(), &st) != 0)
		return false;
	if (!S_ISREG(st.st_mode))
		return false;
	if (size_out)
		*size_out = st.st_size >= 0 ? static_cast<uint64_t>(st.st_size) : 0;
	return true;
#endif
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

	std::string dir = StripTrailingSeparators(path);
	if (!IsDirectory(dir))
		return false;

	if (HasVmBundleExtension(path))
		return true;

	return IsRegularFile(JoinPath(dir, "prefs"));
}

RomInspection InspectRomFile(const std::string &rom_path)
{
	RomInspection result;
	if (rom_path.empty())
		return result;

	uint64_t file_size = 0;
	if (!IsRegularFile(rom_path, &file_size))
		return result;

	result.file_size = file_size;
	if (result.file_size < 64)
		return result;

	std::ifstream f(rom_path.c_str(), std::ios::binary);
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
		return std::string();
	if (IsAbsolutePath(path) || IsDriveRelativePath(path) || vmdir.empty())
		return NormalizeLexicalPath(path);
	return NormalizeLexicalPath(JoinPath(vmdir, path));
}

std::string CanonicalizeVmDir(const char *path)
{
	std::string s = StripTrailingSeparators(path);
	if (s.empty())
		return std::string();
	return WeaklyCanonicalPath(s);
}

static std::string g_active_vmdir;

const char *EnterVmBundleDir(const char *path)
{
	g_active_vmdir = CanonicalizeVmDir(path);
	const char *vmdir = g_active_vmdir.c_str();
	std::printf("Using %s as vmdir.\n", vmdir);
#ifdef _WIN32
	if (_chdir(vmdir) != 0) {
#else
	if (chdir(vmdir) != 0) {
#endif
		std::fprintf(stderr, "Failed to chdir to %s.\n", vmdir);
		std::exit(1);
	}
	return vmdir;
}

const char *GetActiveVmBundleDir()
{
	return g_active_vmdir.empty() ? nullptr : g_active_vmdir.c_str();
}

bool TryConsumeVmDirArg(int argc, char **argv, int &i, const char **vmdir_out)
{
	if (!argv[i])
		return false;
	if (std::strcmp(argv[i], "--vmdir") == 0) {
		argv[i++] = nullptr;
		if (i >= argc || !argv[i] || !*argv[i]) {
			std::fprintf(stderr, "ERROR: --vmdir requires a directory path.\n");
			std::exit(1);
		}
		g_active_vmdir = CanonicalizeVmDir(argv[i]);
		*vmdir_out = g_active_vmdir.c_str();
		argv[i] = nullptr;
		return true;
	}
	if (argv[i][0] != '-' && *vmdir_out == nullptr &&
	    (i == 1 || argv[i - 1] == nullptr || argv[i - 1][0] != '-') &&
	    IsVmBundleDir(argv[i])) {
		g_active_vmdir = CanonicalizeVmDir(argv[i]);
		*vmdir_out = g_active_vmdir.c_str();
		argv[i] = nullptr;
		return true;
	}
	return false;
}

std::string MakeRelativeToBundle(const std::string &vmdir, const std::string &abs_path)
{
	if (vmdir.empty() || abs_path.empty())
		return abs_path;

	std::string base = StripTrailingSeparators(WeaklyCanonicalPath(vmdir).c_str());
	std::string target = WeaklyCanonicalPath(abs_path);
	if (base.empty() || target.size() <= base.size())
		return abs_path;

	auto chars_equal = [](char a, char b) {
#ifdef _WIN32
		if (IsPathSep(a) && IsPathSep(b))
			return true;
		return std::tolower(static_cast<unsigned char>(a)) ==
		       std::tolower(static_cast<unsigned char>(b));
#else
		return a == b;
#endif
	};

	for (size_t i = 0; i < base.size(); ++i) {
		if (!chars_equal(base[i], target[i]))
			return abs_path;
	}

	size_t rel_start = base.size();
	if (!IsPathSep(base.back())) {
		if (!IsPathSep(target[rel_start]))
			return abs_path;
		++rel_start;
	}
	if (rel_start >= target.size())
		return abs_path;

	std::string rel = target.substr(rel_start);
#ifdef _WIN32
	std::replace(rel.begin(), rel.end(), '\\', '/');
#endif
	if (rel.empty() || rel == "." || rel == ".." || rel.rfind("../", 0) == 0)
		return abs_path;

	return rel;
}

bool CreateRawDiskImage(const std::string &path, uint64_t size_mb, std::string *error_out)
{
	const uint64_t kMaxMb = static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max()) / (1024ULL * 1024ULL);
	if (path.empty() || size_mb == 0 || size_mb > kMaxMb) {
		if (error_out)
			*error_out = "Invalid disk path or size.";
		return false;
	}

	const uint64_t total_bytes = size_mb * 1024ULL * 1024ULL;
	std::ofstream f(path.c_str(), std::ios::binary | std::ios::trunc);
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
		std::remove(path.c_str());
		if (error_out)
			*error_out = "Failed to size disk image to " + std::to_string(size_mb) + " MB.";
		return false;
	}

	return true;
}
