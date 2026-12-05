/*
 *  vm_bundle.cpp - Cross-platform VM bundle (.sheepvm / .b2vm) utilities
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

#include <cctype>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <sys/stat.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <direct.h>
#ifndef PATH_MAX
#define PATH_MAX _MAX_PATH
#endif
typedef struct _stat64 VmStatBuf;
#define VM_IS_DIR(m)   (((m) & _S_IFDIR) != 0)
#define VM_IS_REG(m)   (((m) & _S_IFREG) != 0)
#define VM_PATH_SEP    '\\'
#define VM_IS_SEP(c)   ((c) == '/' || (c) == '\\')

static std::wstring VmToWide(const char *s)
{
	if (!s || !*s) {
		return std::wstring();
	}
	// Prefer UTF-8 (SDL3/Win32 UI dialogs), fall back to CP_ACP (ANSI argv)
	UINT cp = CP_UTF8;
	DWORD flags = MB_ERR_INVALID_CHARS;
	int wlen = MultiByteToWideChar(cp, flags, s, -1, NULL, 0);
	if (wlen <= 0) {
		cp = CP_ACP;
		flags = 0;
		wlen = MultiByteToWideChar(cp, flags, s, -1, NULL, 0);
	}
	if (wlen <= 1) {
		return std::wstring();
	}
	std::wstring out(static_cast<size_t>(wlen - 1), L'\0');
	MultiByteToWideChar(cp, flags, s, -1, &out[0], wlen);
	return out;
}

static std::string VmWideToUtf8(const wchar_t *ws)
{
	if (!ws || !*ws) {
		return std::string();
	}
	int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, NULL, 0, NULL, NULL);
	if (len <= 1) {
		return std::string();
	}
	std::string out(static_cast<size_t>(len - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, ws, -1, &out[0], len, NULL, NULL);
	return out;
}

static int VmStat(const char *p, VmStatBuf *st)
{
	std::wstring wp = VmToWide(p);
	return wp.empty() ? -1 : _wstat64(wp.c_str(), st);
}

static int VmChdir(const char *p)
{
	std::wstring wp = VmToWide(p);
	return wp.empty() ? -1 : _wchdir(wp.c_str());
}
#else
#include <unistd.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
typedef struct stat VmStatBuf;
#define VM_IS_DIR(m)   S_ISDIR(m)
#define VM_IS_REG(m)   S_ISREG(m)
#define VM_PATH_SEP    '/'
#define VM_IS_SEP(c)   ((c) == '/')

static int VmStat(const char *p, VmStatBuf *st)
{
	return stat(p, st);
}

static int VmChdir(const char *p)
{
	return chdir(p);
}
#endif

static char AsciiLower(char c)
{
	return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

#ifdef _WIN32
static bool IsAsciiAlpha(char c)
{
	return std::isalpha(static_cast<unsigned char>(c)) != 0;
}
#endif

static std::string StripTrailingSeparators(const char *path)
{
	if (!path) {
		return std::string();
	}
	std::string s(path);
	while (s.size() > 1 && VM_IS_SEP(s.back())) {
#ifdef _WIN32
		// Preserve Windows drive root (e.g. "C:\" or "C:/")
		if (s.size() == 3 && IsAsciiAlpha(s[0]) && s[1] == ':') {
			break;
		}
#endif
		s.pop_back();
	}
	return s;
}

static bool IsAbsoluteOrDrivePath(const std::string &path)
{
	if (path.empty()) {
		return false;
	}
#ifdef _WIN32
	if (path.size() >= 2 && IsAsciiAlpha(path[0]) && path[1] == ':') {
		return true;
	}
#endif
	return VM_IS_SEP(path[0]);
}

static bool EndsWithIgnoreCase(const std::string &str, const char *suffix)
{
	const size_t slen = std::strlen(suffix);
	if (str.size() < slen) {
		return false;
	}
	for (size_t i = 0; i < slen; ++i) {
		if (AsciiLower(str[str.size() - slen + i]) != AsciiLower(suffix[i])) {
			return false;
		}
	}
	return true;
}

bool HasVmBundleExtension(const char *path)
{
	std::string s = StripTrailingSeparators(path);
	return EndsWithIgnoreCase(s, ".sheepvm") ||
	       EndsWithIgnoreCase(s, ".b2vm");
}

bool IsVmBundleDir(const char *path)
{
	if (!path || !*path) {
		return false;
	}

	std::string dir = StripTrailingSeparators(path);
	VmStatBuf st;
	if (VmStat(dir.c_str(), &st) != 0 || !VM_IS_DIR(st.st_mode)) {
		return false;
	}

	if (HasVmBundleExtension(path)) {
		return true;
	}

	std::string prefs = ResolvePathInBundle(dir, "prefs");
	return VmStat(prefs.c_str(), &st) == 0 && VM_IS_REG(st.st_mode);
}

std::string ResolvePathInBundle(const std::string &vmdir, const std::string &path)
{
	if (path.empty() || vmdir.empty() || IsAbsoluteOrDrivePath(path)) {
		return path;
	}
	if (VM_IS_SEP(vmdir.back())) {
		return vmdir + path;
	}
	return vmdir + VM_PATH_SEP + path;
}

std::string CanonicalizeVmDir(const char *path)
{
	std::string s = StripTrailingSeparators(path);
	if (s.empty()) {
		return std::string();
	}
#ifdef _WIN32
	std::wstring ws = VmToWide(s.c_str());
	wchar_t resolved[PATH_MAX];
	if (!ws.empty() && _wfullpath(resolved, ws.c_str(), PATH_MAX)) {
		return StripTrailingSeparators(VmWideToUtf8(resolved).c_str());
	}
#else
	char resolved[PATH_MAX];
	if (realpath(s.c_str(), resolved)) {
		return std::string(resolved);
	}
#endif
	return s;
}

static std::string g_active_vmdir;

const char *EnterVmBundleDir(const char *path)
{
	g_active_vmdir = CanonicalizeVmDir(path);
	const char *vmdir = g_active_vmdir.c_str();
	std::printf("Using %s as vmdir.\n", vmdir);
	if (VmChdir(vmdir) != 0) {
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
	if (!argv[i]) {
		return false;
	}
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
