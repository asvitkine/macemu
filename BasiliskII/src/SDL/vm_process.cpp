/*
 *  vm_process.cpp - Cross-platform VM process, sandboxing & OS path helpers (SDL3 or SDL2)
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

#include "vm_process.h"
#include "my_sdl.h"
#ifdef ENABLE_SANDBOX
#  include "sysdeps.h"
#  include "prefs.h"
#  include <cstdio>
#endif

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#if defined(ENABLE_SANDBOX) && (defined(__APPLE__) || defined(__linux__))
#  include <unordered_set>
#endif

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <cwchar>
#  include <windows.h>
#  include <shellapi.h>
#else
#  include <cerrno>
#  include <csignal>
#  include <cstring>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

#if defined(ENABLE_SANDBOX) && defined(__APPLE__)
#  include <mach-o/dyld.h>
#  include <limits.h>
#  ifndef PATH_MAX
#    define PATH_MAX 4096
#  endif
#endif

#if defined(ENABLE_SANDBOX) && (defined(__APPLE__) || defined(__linux__))
extern char **environ;
#endif

#if defined(ENABLE_SANDBOX) && defined(__linux__)
#  include <sys/prctl.h>
#  include <sys/syscall.h>
#  include <limits.h>
#  ifndef PATH_MAX
#    define PATH_MAX 4096
#  endif
#endif

namespace fs = std::filesystem;

#if !SDL_VERSION_ATLEAST(3, 0, 0) || (!defined(__APPLE__) && !defined(_WIN32)) || (defined(ENABLE_SANDBOX) && defined(__APPLE__))
static fs::path Utf8ToFsPath(const std::string &s)
{
#ifdef _WIN32
	return fs::u8path(s);
#else
	return fs::path(s);
#endif
}

static std::string FsPathToUtf8(const fs::path &p)
{
#ifdef _WIN32
	return p.u8string();
#else
	return p.string();
#endif
}
#endif

#ifdef _WIN32
static std::wstring Utf8ToWide(const std::string &s)
{
	if (s.empty()) {
		return {};
	}
	int wlen = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
	if (wlen <= 1) {
		return {};
	}
	std::wstring out(static_cast<size_t>(wlen - 1), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &out[0], wlen);
	return out;
}

static std::string WideToUtf8(const wchar_t *ws)
{
	if (!ws || !*ws) {
		return {};
	}
	int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
	if (len <= 1) {
		return {};
	}
	std::string out(static_cast<size_t>(len - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, ws, -1, &out[0], len, nullptr, nullptr);
	return out;
}

static std::string BuildWin32CommandLine(const std::vector<std::string> &args)
{
	std::string cmdline;
	for (size_t i = 0; i < args.size(); ++i) {
		if (i > 0) {
			cmdline.push_back(' ');
		}
		const std::string &arg = args[i];
		bool needs_quote = arg.empty() || (arg.find_first_of(" \t\"") != std::string::npos);
		if (!needs_quote) {
			cmdline += arg;
			continue;
		}
		cmdline.push_back('"');
		size_t backslashes = 0;
		for (char c : arg) {
			if (c == '\\') {
				++backslashes;
			} else if (c == '"') {
				cmdline.append(backslashes * 2 + 1, '\\');
				cmdline.push_back('"');
				backslashes = 0;
			} else {
				if (backslashes > 0) {
					cmdline.append(backslashes, '\\');
					backslashes = 0;
				}
				cmdline.push_back(c);
			}
		}
		if (backslashes > 0) {
			cmdline.append(backslashes * 2, '\\');
		}
		cmdline.push_back('"');
	}
	return cmdline;
}

#if defined(ENABLE_SANDBOX) && defined(JOB_OBJECT_LIMIT_ACTIVE_PROCESS)
static HANDLE CreateWindowsSandboxJob()
{
	HANDLE hJob = CreateJobObjectW(nullptr, nullptr);
	if (!hJob) {
		return nullptr;
	}

	// Restrict to a single active process (blocks spawning cmd.exe/powershell.exe).
	// Intentionally omit JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE so closing the launcher
	// detaches without hard-killing running VMs; kernel keeps job limits until exit.
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION ext = {};
	ext.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
	ext.BasicLimitInformation.ActiveProcessLimit = 1;
	if (!SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &ext, sizeof(ext))) {
		CloseHandle(hJob);
		return nullptr;
	}

#if defined(JOB_OBJECT_UILIMIT_EXITWINDOWS) && defined(JOB_OBJECT_UILIMIT_DESKTOP)
	// Keep SDL fullscreen, clipboard, keyboard grab, and OLE/IME working
	JOBOBJECT_BASIC_UI_RESTRICTIONS ui = {};
	ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_EXITWINDOWS | JOB_OBJECT_UILIMIT_DESKTOP;
	SetInformationJobObject(hJob, JobObjectBasicUIRestrictions, &ui, sizeof(ui));
#endif
	return hJob;
}
#endif // ENABLE_SANDBOX && JOB_OBJECT_LIMIT_ACTIVE_PROCESS
#else

static std::vector<char *> BuildArgv(const std::vector<std::string> &args)
{
	std::vector<char *> argv;
	argv.reserve(args.size() + 1);
	for (const auto &a : args) {
		argv.push_back(const_cast<char *>(a.c_str()));
	}
	argv.push_back(nullptr);
	return argv;
}

#if defined(ENABLE_SANDBOX) && (defined(__APPLE__) || defined(__linux__))
static std::string StripTrailingSlash(std::string p)
{
	while (p.size() > 1 && p.back() == '/') {
		p.pop_back();
	}
	return p;
}

static std::string ResolveExecutableOnPath(const std::string &exe)
{
	if (exe.empty() || exe.find('/') != std::string::npos) {
		return exe;
	}
	const char *path_env = std::getenv("PATH");
	if (!path_env || !*path_env) {
		return exe;
	}
	std::string path_str(path_env);
	size_t start = 0;
	while (start <= path_str.size()) {
		size_t colon = path_str.find(':', start);
		std::string dir = (colon == std::string::npos)
			? path_str.substr(start)
			: path_str.substr(start, colon - start);
		if (dir.empty()) {
			dir = ".";
		}
		std::string candidate = StripTrailingSlash(dir) + "/" + exe;
		if (access(candidate.c_str(), X_OK) == 0) {
			return candidate;
		}
		if (colon == std::string::npos) {
			break;
		}
		start = colon + 1;
	}
	return exe;
}

static bool IsSamePath(const std::string &a, const std::string &b)
{
	return !a.empty() && !b.empty() && StripTrailingSlash(a) == StripTrailingSlash(b);
}

static bool IsRootPath(const std::string &raw)
{
	std::string clean = StripTrailingSlash(raw);
	if (clean == "/") {
		return true;
	}
	std::error_code ec;
	fs::path canon = fs::weakly_canonical(Utf8ToFsPath(clean), ec);
	return (!ec && StripTrailingSlash(FsPathToUtf8(canon)) == "/");
}

static void AddPathVariants(const std::string &raw,
                            std::vector<std::string> &out,
                            std::unordered_set<std::string> &seen)
{
	if (raw.empty()) {
		return;
	}
	std::string clean = StripTrailingSlash(raw);
	if (!clean.empty() && clean[0] == '/' && seen.insert(clean).second) {
		out.push_back(clean);
	}
	std::error_code ec;
	fs::path canon = fs::weakly_canonical(Utf8ToFsPath(clean), ec);
	if (!ec && !canon.empty()) {
		std::string cs = StripTrailingSlash(FsPathToUtf8(canon));
		if (!cs.empty() && cs[0] == '/' && seen.insert(cs).second) {
			out.push_back(cs);
		}
	}
}

static void AddRunnerSiblingDir(const std::string &runner_exe,
                                const std::string &home,
                                std::vector<std::string> &ro_paths,
                                std::unordered_set<std::string> &ro_seen)
{
	std::error_code ec;
	fs::path p = fs::weakly_canonical(Utf8ToFsPath(runner_exe), ec);
	if (ec || p.empty()) {
		p = Utf8ToFsPath(runner_exe);
	}
	fs::path parent = p.parent_path();
	if (parent.empty()) {
		return;
	}
	std::string dir = StripTrailingSlash(FsPathToUtf8(parent));
	if (dir.empty() || dir[0] != '/' || dir == "/" || IsSamePath(dir, home)) {
		return;
	}
	if (!home.empty()) {
		fs::path home_canon = fs::weakly_canonical(Utf8ToFsPath(home), ec);
		if (!ec && !home_canon.empty() && IsSamePath(dir, FsPathToUtf8(home_canon))) {
			return;
		}
	}
	AddPathVariants(dir, ro_paths, ro_seen);
}

#ifdef __APPLE__
struct SbplPathEntry {
	std::string path;
	bool is_dir = false;
};

static bool IsValidSbplPath(const std::string &s)
{
	if (s.empty() || s[0] != '/') {
		return false;
	}
	for (char c : s) {
		if (c == '\0' || c == '\r' || c == '\n') {
			return false;
		}
	}
	return true;
}

static std::string EscapeSbplString(const std::string &s)
{
	std::string out;
	out.reserve(s.size() + 4);
	for (char c : s) {
		if (c == '\\' || c == '"') {
			out.push_back('\\');
		}
		out.push_back(c);
	}
	return out;
}

static bool IsDirectoryPath(const std::string &path)
{
	std::error_code ec;
	return fs::is_directory(Utf8ToFsPath(path), ec);
}

static std::string FindEnclosingAppBundle(const std::string &exe_path)
{
	fs::path p = Utf8ToFsPath(exe_path);
	for (fs::path cur = p.parent_path(); !cur.empty() && cur != cur.parent_path(); cur = cur.parent_path()) {
		if (cur.extension() == ".app") {
			return StripTrailingSlash(FsPathToUtf8(cur));
		}
	}
	return {};
}

#if defined(_CS_DARWIN_USER_TEMP_DIR) && defined(_CS_DARWIN_USER_CACHE_DIR)
static std::string GetDarwinConfstrDir(int name)
{
	char buf[4096];
	size_t n = confstr(name, buf, sizeof(buf));
	if (n == 0 || n >= sizeof(buf)) {
		return {};
	}
	return StripTrailingSlash(std::string(buf));
}
#endif

static void AddSbplPathVariants(const std::string &raw,
                                std::vector<SbplPathEntry> &out,
                                std::unordered_set<std::string> &seen)
{
	if (raw.empty()) {
		return;
	}
	const bool hint_dir = (raw.size() > 1 && raw.back() == '/');
	std::string clean = StripTrailingSlash(raw);
	const bool is_dir = hint_dir || IsDirectoryPath(clean);
	if (IsValidSbplPath(clean) && seen.insert(clean).second) {
		out.push_back({clean, is_dir});
	}
	std::error_code ec;
	fs::path canon = fs::weakly_canonical(Utf8ToFsPath(clean), ec);
	if (!ec && !canon.empty()) {
		std::string cs = StripTrailingSlash(FsPathToUtf8(canon));
		if (IsValidSbplPath(cs) && seen.insert(cs).second) {
			out.push_back({cs, is_dir || IsDirectoryPath(cs)});
		}
	}
}

static std::string BuildMacSandboxProfile(const std::string &runner_exe,
                                          const VmSandboxConfig &cfg,
                                          bool *skipped_root_out)
{
	if (skipped_root_out) {
		*skipped_root_out = false;
	}

	std::string resolved_runner = ResolveExecutableOnPath(runner_exe);
	std::string home = PlatformGetHomeDir();

	std::vector<std::string> exec_paths;
	std::unordered_set<std::string> exec_seen;
	AddPathVariants(resolved_runner, exec_paths, exec_seen);

	std::vector<SbplPathEntry> rw_entries;
	std::unordered_set<std::string> rw_seen;
	for (const auto &p : cfg.rw_paths) {
		if (IsRootPath(p)) {
			if (skipped_root_out) {
				*skipped_root_out = true;
			}
			continue;
		}
		AddSbplPathVariants(p, rw_entries, rw_seen);
	}

	std::vector<SbplPathEntry> ro_entries;
	std::unordered_set<std::string> ro_seen;
	for (const auto &p : cfg.ro_paths) {
		if (IsRootPath(p)) {
			continue;
		}
		AddSbplPathVariants(p, ro_entries, ro_seen);
	}
	for (const auto &ep : exec_paths) {
		AddSbplPathVariants(ep, ro_entries, ro_seen);
		std::string app = FindEnclosingAppBundle(ep);
		if (!app.empty()) {
			AddSbplPathVariants(app + "/", ro_entries, ro_seen);
		}
	}
	// Allow standalone runners inside $HOME to load sibling .dylibs / keycodes
	{
		std::vector<std::string> sib_dirs;
		std::unordered_set<std::string> sib_seen;
		AddRunnerSiblingDir(resolved_runner, home, sib_dirs, sib_seen);
		for (const auto &sd : sib_dirs) {
			AddSbplPathVariants(sd + "/", ro_entries, ro_seen);
		}
	}

	std::string prof;
	prof.reserve(2048);
	prof += "(version 1)\n";
	prof += "(allow default)\n";

	// Block executing any binary other than the configured emulator runner
	prof += "(deny process-exec* (subpath \"/\"))\n";
	for (const auto &ep : exec_paths) {
		if (IsValidSbplPath(ep)) {
			prof += "(allow process-exec* (literal \"" + EscapeSbplString(ep) + "\"))\n";
		}
	}
	// Block indirect app launches via LaunchServices / AppleEvents
	prof += "(deny appleevent-send)\n";
	prof += "(deny lsopen)\n";

	// Block filesystem writes outside VM bundle, configured disks/ExtFS, and user's temp/GPU caches
	prof += "(deny file-write* (subpath \"/\"))\n";
	prof += "(allow file-write* (subpath \"/dev\"))\n";
#if defined(_CS_DARWIN_USER_TEMP_DIR) && defined(_CS_DARWIN_USER_CACHE_DIR)
	std::string darwin_tmp = GetDarwinConfstrDir(_CS_DARWIN_USER_TEMP_DIR);
	std::string darwin_cache = GetDarwinConfstrDir(_CS_DARWIN_USER_CACHE_DIR);
#else
	std::string darwin_tmp;
	std::string darwin_cache;
#endif
	if (!darwin_tmp.empty() || !darwin_cache.empty()) {
		std::vector<std::string> cache_dirs;
		std::unordered_set<std::string> cache_seen;
		AddPathVariants(darwin_tmp, cache_dirs, cache_seen);
		AddPathVariants(darwin_cache, cache_dirs, cache_seen);
		for (const auto &cd : cache_dirs) {
			if (IsValidSbplPath(cd)) {
				prof += "(allow file-write* (subpath \"" + EscapeSbplString(cd) + "\"))\n";
			}
		}
	} else {
		prof += "(allow file-write* (subpath \"/private/var/folders\"))\n";
		prof += "(allow file-write* (subpath \"/var/folders\"))\n";
	}
	for (const auto &e : rw_entries) {
		const char *matcher = e.is_dir ? "subpath" : "literal";
		prof += std::string("(allow file-write* (") + matcher + " \"" + EscapeSbplString(e.path) + "\"))\n";
	}

	// Block reading external volumes and user's home directory except configured VM/runner paths
	// and minimal macOS UI/audio/GPU directories (file-read-metadata stays allowed for traversal).
	prof += "(deny file-read-data (subpath \"/Volumes\"))\n";
	prof += "(deny file-read-xattr (subpath \"/Volumes\"))\n";
	if (!home.empty()) {
		std::vector<std::string> home_variants;
		std::unordered_set<std::string> home_seen;
		AddPathVariants(home, home_variants, home_seen);

		for (const auto &hv : home_variants) {
			if (IsValidSbplPath(hv)) {
				prof += "(deny file-read-data (subpath \"" + EscapeSbplString(hv) + "\"))\n";
				prof += "(deny file-read-xattr (subpath \"" + EscapeSbplString(hv) + "\"))\n";
			}
		}
		static const char *kAllowedHomeSubdirs[] = {
			"/Library/Preferences",
			"/Library/Caches",
			"/Library/Fonts",
			"/Library/Audio",
			"/Library/Keyboard Layouts",
			"/Library/Input Methods",
			"/Library/ColorSync",
		};
		for (const auto &hv : home_variants) {
			if (!IsValidSbplPath(hv)) {
				continue;
			}
			for (const char *sub : kAllowedHomeSubdirs) {
				std::string sp = EscapeSbplString(hv + sub);
				prof += "(allow file-read-data (subpath \"" + sp + "\"))\n";
				prof += "(allow file-read-xattr (subpath \"" + sp + "\"))\n";
			}
		}
	}
	for (const auto &e : rw_entries) {
		const char *matcher = e.is_dir ? "subpath" : "literal";
		std::string sp = EscapeSbplString(e.path);
		prof += std::string("(allow file-read-data (") + matcher + " \"" + sp + "\"))\n";
		prof += std::string("(allow file-read-xattr (") + matcher + " \"" + sp + "\"))\n";
	}
	for (const auto &e : ro_entries) {
		const char *matcher = e.is_dir ? "subpath" : "literal";
		std::string sp = EscapeSbplString(e.path);
		prof += std::string("(allow file-read-data (") + matcher + " \"" + sp + "\"))\n";
		prof += std::string("(allow file-read-xattr (") + matcher + " \"" + sp + "\"))\n";
	}

	if (!cfg.allow_network) {
		// Scope to IP only so local AF_UNIX sockets (CoreAudio/WindowServer/IPC) stay working
		prof += "(deny network-outbound (remote ip))\n";
		prof += "(deny network-inbound (local ip))\n";
		prof += "(deny network-bind (local ip))\n";
	}
	return prof;
}
#endif // __APPLE__

#ifdef __linux__
// Self-contained Landlock LSM syscall definitions (Linux 5.13+, zero external header dependency)
#if defined(__x86_64__) || defined(__i386__) || defined(__aarch64__) || \
    defined(__arm__) || defined(__powerpc__) || defined(__riscv) || defined(__s390x__)
#  ifndef __NR_landlock_create_ruleset
#    define __NR_landlock_create_ruleset 444
#  endif
#  ifndef __NR_landlock_add_rule
#    define __NR_landlock_add_rule 445
#  endif
#  ifndef __NR_landlock_restrict_self
#    define __NR_landlock_restrict_self 446
#  endif
#endif

#if defined(__NR_landlock_create_ruleset) && defined(__NR_landlock_add_rule) && \
    defined(__NR_landlock_restrict_self) && defined(PR_SET_NO_NEW_PRIVS) && defined(O_PATH)
#  define HAVE_LINUX_LANDLOCK_SYSCALLS 1
#else
#  define HAVE_LINUX_LANDLOCK_SYSCALLS 0
#endif

static constexpr uint32_t kLandlockCreateRulesetVersion = 1U << 0;
static constexpr uint32_t kLandlockRulePathBeneath = 1U;

static constexpr uint64_t kLlFsExecute    = 1ULL << 0;
static constexpr uint64_t kLlFsWriteFile  = 1ULL << 1;
static constexpr uint64_t kLlFsReadFile   = 1ULL << 2;
static constexpr uint64_t kLlFsReadDir    = 1ULL << 3;
static constexpr uint64_t kLlFsRemoveDir  = 1ULL << 4;
static constexpr uint64_t kLlFsRemoveFile = 1ULL << 5;
static constexpr uint64_t kLlFsMakeChar   = 1ULL << 6;
static constexpr uint64_t kLlFsMakeDir    = 1ULL << 7;
static constexpr uint64_t kLlFsMakeReg    = 1ULL << 8;
static constexpr uint64_t kLlFsMakeSock   = 1ULL << 9;
static constexpr uint64_t kLlFsMakeFifo   = 1ULL << 10;
static constexpr uint64_t kLlFsMakeBlock  = 1ULL << 11;
static constexpr uint64_t kLlFsMakeSym    = 1ULL << 12;
static constexpr uint64_t kLlFsRefer      = 1ULL << 13; // ABI v2 (Linux 5.19+)
static constexpr uint64_t kLlFsTruncate   = 1ULL << 14; // ABI v3 (Linux 6.2+)

static constexpr uint64_t kLlNetBindTcp    = 1ULL << 0; // ABI v4 (Linux 6.7+)
static constexpr uint64_t kLlNetConnectTcp = 1ULL << 1; // ABI v4 (Linux 6.7+)

struct B2LandlockRulesetAttr {
	uint64_t handled_access_fs;
	uint64_t handled_access_net; // ABI v4+ (pass sizeof=8 for v1..v3, sizeof=16 for v4+)
};

struct B2LandlockPathBeneathAttr {
	uint64_t allowed_access;
	int32_t parent_fd;
} __attribute__((packed));

struct LinuxLandlockPlan {
	int abi = -1;
	bool block_tcp = false;
	bool skipped_root = false;
	std::vector<std::string> ro_exec_paths;
	std::vector<std::string> ro_paths;
	std::vector<std::string> rw_paths;
};

static LinuxLandlockPlan PrepareLinuxLandlockPlan(const std::string &runner_exe,
                                                  const VmSandboxConfig &cfg)
{
	LinuxLandlockPlan plan;
#if HAVE_LINUX_LANDLOCK_SYSCALLS
	long abi = syscall(__NR_landlock_create_ruleset, nullptr, 0, kLandlockCreateRulesetVersion);
	plan.abi = (abi > 0) ? static_cast<int>(abi) : -1;
#endif
	if (plan.abi < 1) {
		return plan;
	}
	plan.block_tcp = (plan.abi >= 4 && !cfg.allow_network);

	std::string resolved_runner = ResolveExecutableOnPath(runner_exe);
	std::string home = PlatformGetHomeDir();

	// Only grant EXECUTE on library directories (for dynamic linker / shared libs) and the runner binary.
	// /bin, /sbin, and /usr/bin are intentionally excluded to block execve("/bin/sh", ...).
	std::unordered_set<std::string> exec_seen;
	static const char *kSysExecLibDirs[] = {
		"/lib", "/lib64", "/lib32", "/usr/lib", "/usr/lib64", "/usr/lib32", "/usr/local/lib"
	};
	for (const char *d : kSysExecLibDirs) {
		AddPathVariants(d, plan.ro_exec_paths, exec_seen);
	}
	AddPathVariants(resolved_runner, plan.ro_exec_paths, exec_seen);
	bool is_nix_runner = false;
	for (const auto &ep : plan.ro_exec_paths) {
		if (ep.rfind("/nix/store/", 0) == 0) {
			is_nix_runner = true;
			break;
		}
	}
	if (is_nix_runner) {
		AddPathVariants("/nix/store", plan.ro_exec_paths, exec_seen);
	}

	std::unordered_set<std::string> ro_seen;
	static const char *kSysRoDirs[] = {
		"/etc", "/proc", "/sys", "/run", "/usr/share", "/var/cache", "/var/lib", "/opt", "/nix/store"
	};
	for (const char *d : kSysRoDirs) {
		AddPathVariants(d, plan.ro_paths, ro_seen);
	}
	AddRunnerSiblingDir(resolved_runner, home, plan.ro_paths, ro_seen);
	for (const auto &p : cfg.ro_paths) {
		if (!IsRootPath(p)) {
			AddPathVariants(p, plan.ro_paths, ro_seen);
		}
	}
	if (const char *xauth = std::getenv("XAUTHORITY"); xauth && *xauth) {
		AddPathVariants(xauth, plan.ro_paths, ro_seen);
	}

	std::unordered_set<std::string> rw_seen;
	static const char *kSysRwDirs[] = {"/dev", "/tmp/.X11-unix"};
	for (const char *d : kSysRwDirs) {
		AddPathVariants(d, plan.rw_paths, rw_seen);
	}
	if (const char *xdg_rt = std::getenv("XDG_RUNTIME_DIR"); xdg_rt && *xdg_rt) {
		AddPathVariants(xdg_rt, plan.rw_paths, rw_seen);
	}
	if (const char *xdg_cache = std::getenv("XDG_CACHE_HOME"); xdg_cache && *xdg_cache) {
		AddPathVariants(xdg_cache, plan.rw_paths, rw_seen);
	}
	if (const char *xdg_cfg = std::getenv("XDG_CONFIG_HOME"); xdg_cfg && *xdg_cfg) {
		AddPathVariants(std::string(xdg_cfg) + "/pulse", plan.rw_paths, rw_seen);
	}
	if (!home.empty()) {
		AddPathVariants(home + "/.cache", plan.rw_paths, rw_seen);
		AddPathVariants(home + "/.config/pulse", plan.rw_paths, rw_seen);
		AddPathVariants(home + "/.Xauthority", plan.ro_paths, ro_seen);
	}
	for (const auto &p : cfg.rw_paths) {
		if (IsRootPath(p)) {
			plan.skipped_root = true;
			continue;
		}
		AddPathVariants(p, plan.rw_paths, rw_seen);
	}
	return plan;
}

#if defined(PR_SET_NO_NEW_PRIVS) || HAVE_LINUX_LANDLOCK_SYSCALLS
static void WriteChildWarning(const char *msg)
{
	if (!msg) {
		return;
	}
	size_t len = 0;
	while (msg[len] != '\0') {
		++len;
	}
	ssize_t ignored = write(STDERR_FILENO, msg, len);
	(void)ignored;
}
#endif

#if HAVE_LINUX_LANDLOCK_SYSCALLS
// Strictly async-signal-safe: called in child after fork() before execvp()
static void AddLandlockPathRuleInChild(int ruleset_fd,
                                       const char *path,
                                       uint64_t dir_access,
                                       uint64_t file_access)
{
	int fd = open(path, O_PATH | O_CLOEXEC);
	if (fd < 0) {
		return;
	}
	struct stat st;
	if (fstat(fd, &st) == 0) {
		B2LandlockPathBeneathAttr attr;
		attr.allowed_access = S_ISDIR(st.st_mode) ? dir_access : file_access;
		attr.parent_fd = fd;
		if (attr.allowed_access != 0) {
			syscall(__NR_landlock_add_rule, ruleset_fd, kLandlockRulePathBeneath, &attr, 0);
		}
	}
	close(fd);
}
#endif

static bool ApplyLinuxLandlockInChild(const LinuxLandlockPlan &plan)
{
#ifdef PR_SET_NO_NEW_PRIVS
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
		WriteChildWarning("WARNING: prctl(PR_SET_NO_NEW_PRIVS) failed; Landlock sandbox disabled\n");
		return false;
	}
#endif
#if HAVE_LINUX_LANDLOCK_SYSCALLS
	if (plan.abi < 1) {
		return false;
	}

	uint64_t handled =
		kLlFsExecute | kLlFsWriteFile | kLlFsReadFile | kLlFsReadDir |
		kLlFsRemoveDir | kLlFsRemoveFile | kLlFsMakeChar | kLlFsMakeDir |
		kLlFsMakeReg | kLlFsMakeSock | kLlFsMakeFifo | kLlFsMakeBlock | kLlFsMakeSym;
	if (plan.abi >= 2) {
		handled |= kLlFsRefer;
	}
	if (plan.abi >= 3) {
		handled |= kLlFsTruncate;
	}

	B2LandlockRulesetAttr rs_attr = {};
	rs_attr.handled_access_fs = handled;
	size_t attr_size = sizeof(rs_attr.handled_access_fs);
	if (plan.block_tcp) {
		rs_attr.handled_access_net = kLlNetBindTcp | kLlNetConnectTcp;
		attr_size = sizeof(rs_attr);
	}

	int ruleset_fd = static_cast<int>(
		syscall(__NR_landlock_create_ruleset, &rs_attr, attr_size, 0));
	if (ruleset_fd < 0) {
		WriteChildWarning("WARNING: landlock_create_ruleset failed; running without Landlock\n");
		return false;
	}

	const uint64_t ro_file = kLlFsReadFile;
	const uint64_t ro_dir = kLlFsReadFile | kLlFsReadDir;
	const uint64_t ro_exec_file = kLlFsReadFile | kLlFsExecute;
	const uint64_t ro_exec_dir = kLlFsReadFile | kLlFsReadDir | kLlFsExecute;
	const uint64_t rw_file = (kLlFsReadFile | kLlFsWriteFile | kLlFsTruncate) & handled;
	const uint64_t rw_dir = (handled & ~kLlFsExecute);

	for (const auto &p : plan.ro_exec_paths) {
		AddLandlockPathRuleInChild(ruleset_fd, p.c_str(), ro_exec_dir, ro_exec_file);
	}
	for (const auto &p : plan.ro_paths) {
		AddLandlockPathRuleInChild(ruleset_fd, p.c_str(), ro_dir, ro_file);
	}
	for (const auto &p : plan.rw_paths) {
		AddLandlockPathRuleInChild(ruleset_fd, p.c_str(), rw_dir, rw_file);
	}

	bool ok = true;
	if (syscall(__NR_landlock_restrict_self, ruleset_fd, 0) != 0) {
		WriteChildWarning("WARNING: landlock_restrict_self failed; running without Landlock\n");
		ok = false;
	}
	close(ruleset_fd);
	return ok;
#else
	(void)plan;
	return false;
#endif
}
#endif // __linux__

#endif // ENABLE_SANDBOX && (__APPLE__ || __linux__)

#endif // _WIN32

#ifdef _WIN32
static std::vector<wchar_t> BuildWin32EnvBlock(bool set_sandboxed)
{
	std::vector<std::wstring> entries;
	LPWCH env = GetEnvironmentStringsW();
	if (env) {
		for (const wchar_t *p = env; *p != L'\0'; ) {
			size_t len = wcslen(p);
			if (_wcsnicmp(p, L"MACEMU_SANDBOXED=", 17) != 0) {
				entries.emplace_back(p, len);
			}
			p += len + 1;
		}
		FreeEnvironmentStringsW(env);
	}
	if (set_sandboxed) {
		entries.emplace_back(L"MACEMU_SANDBOXED=1");
	}
	std::sort(entries.begin(), entries.end(), [](const std::wstring &a, const std::wstring &b) {
		return _wcsicmp(a.c_str(), b.c_str()) < 0;
	});
	std::vector<wchar_t> block;
	for (const auto &e : entries) {
		block.insert(block.end(), e.begin(), e.end());
		block.push_back(L'\0');
	}
	if (block.empty()) {
		block.push_back(L'\0');
	}
	block.push_back(L'\0');
	return block;
}
#endif

#if defined(ENABLE_SANDBOX) && (defined(__APPLE__) || defined(__linux__))
static void BuildPosixEnvWithSandbox(bool set_sandboxed,
                                     std::vector<std::string> &storage,
                                     std::vector<char *> &envp)
{
	storage.clear();
	envp.clear();
	if (environ) {
		for (char **ep = environ; *ep != nullptr; ++ep) {
			if (std::strncmp(*ep, "MACEMU_SANDBOXED=", 17) != 0) {
				storage.emplace_back(*ep);
			}
		}
	}
	if (set_sandboxed) {
		storage.emplace_back("MACEMU_SANDBOXED=1");
	}
	envp.reserve(storage.size() + 1);
	for (auto &s : storage) {
		envp.push_back(&s[0]);
	}
	envp.push_back(nullptr);
}
#endif

std::string VmProcess::DrainOutputTail()
{
	constexpr size_t kMaxTail = 65536;
	std::string out;
	for (int iter = 0; iter < 64; ++iter) {
		std::string chunk = ReadOutput();
		if (chunk.empty()) {
			break;
		}
		out += chunk;
		if (out.size() > kMaxTail) {
			out.erase(0, out.size() - kMaxTail);
		}
	}
	return out;
}

struct VmProcess::Impl {
#ifdef _WIN32
	HANDLE hProcess = nullptr;
	HANDLE hOutRead = nullptr;
	HANDLE hJob = nullptr;
	void Reset() {
		if (hProcess) {
			CloseHandle(hProcess);
			hProcess = nullptr;
		}
		if (hJob) {
			CloseHandle(hJob);
			hJob = nullptr;
		}
		if (hOutRead) {
			CloseHandle(hOutRead);
			hOutRead = nullptr;
		}
	}
#else
	pid_t pid = -1;
	int out_fd = -1;
	void Reset() {
		if (pid > 0) {
			waitpid(pid, nullptr, WNOHANG);
			pid = -1;
		}
		if (out_fd >= 0) {
			close(out_fd);
			out_fd = -1;
		}
	}
#endif
	~Impl() { Reset(); }
};

bool VmProcess::Spawn(const std::vector<std::string> &args,
                      std::string *error_out,
                      const VmSandboxConfig *sandbox,
                      std::string *sandbox_note_out)
{
	Close();
	if (!impl_) {
		impl_ = std::make_unique<Impl>();
	}
	if (sandbox_note_out) {
		sandbox_note_out->clear();
	}
	if (args.empty()) {
		return false;
	}

	const bool use_sandbox = (sandbox != nullptr && sandbox->enabled);

#ifdef _WIN32
	std::wstring wcmdline = Utf8ToWide(BuildWin32CommandLine(args));
	SECURITY_ATTRIBUTES sa = {};
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = TRUE;
	HANDLE hRead = nullptr, hWrite = nullptr;
	bool has_pipe = (CreatePipe(&hRead, &hWrite, &sa, 0) != 0);
	if (has_pipe) {
		SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);
	}

	HANDLE hJob = nullptr;
#if defined(ENABLE_SANDBOX) && defined(JOB_OBJECT_LIMIT_ACTIVE_PROCESS)
	if (use_sandbox) {
		hJob = CreateWindowsSandboxJob();
	}
#endif

	STARTUPINFOW si = {};
	si.cb = sizeof(si);
	if (has_pipe) {
		si.dwFlags = STARTF_USESTDHANDLES;
		si.hStdOutput = hWrite;
		si.hStdError = hWrite;
		si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	}
	PROCESS_INFORMATION pi = {};
	std::vector<wchar_t> mutable_cmd(wcmdline.begin(), wcmdline.end());
	mutable_cmd.push_back(L'\0');
	DWORD create_flags = (hJob ? CREATE_SUSPENDED : 0) | CREATE_UNICODE_ENVIRONMENT;
	std::vector<wchar_t> env_block = BuildWin32EnvBlock(hJob != nullptr);
	BOOL ok = CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, has_pipe ? TRUE : FALSE,
	                         create_flags, env_block.data(), nullptr, &si, &pi);
	DWORD create_err = ok ? 0 : GetLastError();
	if (has_pipe) {
		CloseHandle(hWrite);
	}
	if (!ok) {
		if (has_pipe) {
			CloseHandle(hRead);
		}
		if (hJob) {
			CloseHandle(hJob);
		}
		if (error_out) {
			*error_out = "CreateProcess failed (error " + std::to_string(create_err) + ")";
		}
		return false;
	}

	if (hJob) {
		if (AssignProcessToJobObject(hJob, pi.hProcess)) {
			if (sandbox_note_out) {
				*sandbox_note_out = "Win32 Job Object (no child processes, UI restrictions)";
			}
		} else {
			CloseHandle(hJob);
			hJob = nullptr;
			if (sandbox_note_out) {
				*sandbox_note_out = "unavailable (AssignProcessToJobObject failed)";
			}
		}
		ResumeThread(pi.hThread);
	} else if (use_sandbox && sandbox_note_out) {
#if defined(ENABLE_SANDBOX) && defined(JOB_OBJECT_LIMIT_ACTIVE_PROCESS)
		*sandbox_note_out = "unavailable (CreateJobObject failed)";
#else
		*sandbox_note_out = "disabled at build time";
#endif
	}

	CloseHandle(pi.hThread);
	impl_->hProcess = pi.hProcess;
	impl_->hJob = hJob;
	impl_->hOutRead = has_pipe ? hRead : nullptr;
	return true;
#else
	std::vector<std::string> exec_args = args;
	bool mark_sandboxed_env = false;
#if defined(ENABLE_SANDBOX) && defined(__APPLE__)
	if (use_sandbox) {
		if (access("/usr/bin/sandbox-exec", X_OK) == 0) {
			bool skipped_root = false;
			std::string profile = BuildMacSandboxProfile(args[0], *sandbox, &skipped_root);
			exec_args.clear();
			exec_args.reserve(args.size() + 3);
			exec_args.push_back("/usr/bin/sandbox-exec");
			exec_args.push_back("-p");
			exec_args.push_back(std::move(profile));
			exec_args.insert(exec_args.end(), args.begin(), args.end());
			mark_sandboxed_env = true;
			if (sandbox_note_out) {
				*sandbox_note_out = std::string("macOS Seatbelt (writes & home/Volumes reads restricted, no child exec") +
				                    (sandbox->allow_network ? ")" : ", IP network blocked)");
				if (skipped_root) {
					*sandbox_note_out += " [WARNING: skipped rw path '/' — set extfs to a subfolder]";
				}
			}
		} else if (sandbox_note_out) {
			*sandbox_note_out = "unavailable (/usr/bin/sandbox-exec not found)";
		}
	}
#elif defined(ENABLE_SANDBOX) && defined(__linux__)
	LinuxLandlockPlan ll_plan;
	if (use_sandbox) {
		ll_plan = PrepareLinuxLandlockPlan(args[0], *sandbox);
		mark_sandboxed_env = (ll_plan.abi >= 1);
		if (sandbox_note_out) {
			if (ll_plan.abi >= 1) {
				*sandbox_note_out = "Linux Landlock ABI v" + std::to_string(ll_plan.abi) +
				                    " + no_new_privs (" + std::to_string(sandbox->rw_paths.size()) +
				                    " rw, " + std::to_string(sandbox->ro_paths.size()) + " ro VM paths";
				if (!sandbox->allow_network) {
					*sandbox_note_out += ll_plan.block_tcp ? ", TCP blocked)" : ", network not restricted on ABI < 4)";
				} else {
					*sandbox_note_out += ")";
				}
				if (ll_plan.skipped_root) {
					*sandbox_note_out += " [WARNING: skipped rw path '/' — set extfs to a subfolder]";
				}
			} else {
#ifdef PR_SET_NO_NEW_PRIVS
				*sandbox_note_out = "Linux no_new_privs only (kernel Landlock unavailable)";
#else
				*sandbox_note_out = "unavailable (kernel Landlock and no_new_privs unavailable)";
#endif
			}
		}
	}
#else
	if (use_sandbox && sandbox_note_out) {
#ifdef ENABLE_SANDBOX
		*sandbox_note_out = "not implemented on this platform";
#else
		*sandbox_note_out = "disabled at build time";
#endif
	}
#endif

	// Build argv (and optional envp) before fork() to stay async-signal-safe in multithreaded processes
	auto argv = BuildArgv(exec_args);
#if defined(ENABLE_SANDBOX) && (defined(__APPLE__) || defined(__linux__))
	const bool parent_had_sandbox_env = (std::getenv("MACEMU_SANDBOXED") != nullptr);
	const bool need_custom_env = (mark_sandboxed_env || parent_had_sandbox_env);
	std::string resolved_exec_path;
	std::vector<std::string> sandboxed_env_storage;
	std::vector<char *> sandboxed_envp;
	std::vector<std::string> clean_env_storage;
	std::vector<char *> clean_envp;
	if (need_custom_env) {
		resolved_exec_path = ResolveExecutableOnPath(exec_args[0]);
		if (mark_sandboxed_env) {
			BuildPosixEnvWithSandbox(true, sandboxed_env_storage, sandboxed_envp);
		}
		if (parent_had_sandbox_env || !mark_sandboxed_env) {
			BuildPosixEnvWithSandbox(false, clean_env_storage, clean_envp);
		}
	}
#else
	(void)mark_sandboxed_env;
#endif

	int pipefd[2] = {-1, -1};
	bool has_pipe = (pipe(pipefd) == 0);
	if (has_pipe) {
		fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
		fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
	}
	pid_t pid = fork();
	if (pid < 0) {
		int fork_err = errno;
		if (has_pipe) {
			close(pipefd[0]);
			close(pipefd[1]);
		}
		if (error_out) {
			*error_out = std::strerror(fork_err);
		}
		return false;
	}
	if (pid == 0) {
		if (has_pipe) {
			if (pipefd[0] != pipefd[1]) {
				close(pipefd[0]);
			}
			if (pipefd[1] != STDOUT_FILENO) {
				dup2(pipefd[1], STDOUT_FILENO);
			} else {
				int fdflags = fcntl(STDOUT_FILENO, F_GETFD, 0);
				if (fdflags >= 0) {
					fcntl(STDOUT_FILENO, F_SETFD, fdflags & ~FD_CLOEXEC);
				}
			}
			if (pipefd[1] != STDERR_FILENO) {
				dup2(pipefd[1], STDERR_FILENO);
			} else {
				int fdflags = fcntl(STDERR_FILENO, F_GETFD, 0);
				if (fdflags >= 0) {
					fcntl(STDERR_FILENO, F_SETFD, fdflags & ~FD_CLOEXEC);
				}
			}
			if (pipefd[1] != STDOUT_FILENO && pipefd[1] != STDERR_FILENO) {
				close(pipefd[1]);
			}
		}
		bool sandbox_applied_in_child = mark_sandboxed_env;
#if defined(ENABLE_SANDBOX) && defined(__linux__)
		if (use_sandbox) {
			sandbox_applied_in_child = ApplyLinuxLandlockInChild(ll_plan);
		}
#endif
#if defined(ENABLE_SANDBOX) && (defined(__APPLE__) || defined(__linux__))
		if (sandbox_applied_in_child && !resolved_exec_path.empty() && !sandboxed_envp.empty()) {
			execve(resolved_exec_path.c_str(), argv.data(), sandboxed_envp.data());
		} else if (!sandbox_applied_in_child && parent_had_sandbox_env &&
		           !resolved_exec_path.empty() && !clean_envp.empty()) {
			execve(resolved_exec_path.c_str(), argv.data(), clean_envp.data());
		} else {
			execvp(argv[0], argv.data());
		}
#else
		(void)sandbox_applied_in_child;
		execvp(argv[0], argv.data());
#endif
		_exit(127);
	}
	if (has_pipe) {
		close(pipefd[1]);
		int flags = fcntl(pipefd[0], F_GETFL, 0);
		if (flags >= 0) {
			fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
		}
		impl_->out_fd = pipefd[0];
	}
	impl_->pid = pid;
	return true;
#endif
}

bool VmProcess::SpawnDetached(const std::vector<std::string> &args)
{
	if (args.empty()) {
		return false;
	}
#ifdef _WIN32
	std::wstring wcmdline = Utf8ToWide(BuildWin32CommandLine(args));
	STARTUPINFOW si = {};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi = {};
	std::vector<wchar_t> mutable_cmd(wcmdline.begin(), wcmdline.end());
	mutable_cmd.push_back(L'\0');
	if (!CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE,
	                    0, nullptr, nullptr, &si, &pi)) {
		return false;
	}
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return true;
#else
	auto argv = BuildArgv(args);

	// Double-fork so init/launchd reaps the grandchild (no zombie processes)
	pid_t pid = fork();
	if (pid < 0) {
		return false;
	}
	if (pid == 0) {
		pid_t grand = fork();
		if (grand == 0) {
			execvp(argv[0], argv.data());
			_exit(127);
		}
		_exit(0);
	}
	int status = 0;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
	return true;
#endif
}

bool VmProcess::IsRunning() const
{
	if (!impl_) {
		return false;
	}
#ifdef _WIN32
	return impl_->hProcess != nullptr;
#else
	return impl_->pid > 0;
#endif
}

std::string VmProcess::ReadOutput()
{
	std::string out;
	if (!impl_) {
		return out;
	}
#ifdef _WIN32
	if (!impl_->hOutRead) {
		return out;
	}
	char buf[4096];
	for (;;) {
		DWORD avail = 0;
		if (!PeekNamedPipe(impl_->hOutRead, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) {
			break;
		}
		DWORD to_read = (avail < sizeof(buf)) ? avail : static_cast<DWORD>(sizeof(buf));
		DWORD got = 0;
		if (!ReadFile(impl_->hOutRead, buf, to_read, &got, nullptr) || got == 0) {
			break;
		}
		out.append(buf, got);
		if (out.size() >= 65536) {
			break;
		}
	}
#else
	if (impl_->out_fd < 0) {
		return out;
	}
	char buf[4096];
	for (;;) {
		ssize_t n = read(impl_->out_fd, buf, sizeof(buf));
		if (n > 0) {
			out.append(buf, static_cast<size_t>(n));
			if (out.size() >= 65536) {
				break;
			}
		} else if (n == 0) {
			close(impl_->out_fd);
			impl_->out_fd = -1;
			break;
		} else {
			if (errno == EINTR) {
				continue;
			}
			break; // EAGAIN / EWOULDBLOCK
		}
	}
#endif
	return out;
}

bool VmProcess::PollExited(int *exit_code_out, std::string *final_output_out)
{
	if (!IsRunning()) {
		return false;
	}
#ifdef _WIN32
	DWORD wait = WaitForSingleObject(impl_->hProcess, 0);
	if (wait == WAIT_OBJECT_0) {
		if (final_output_out) {
			*final_output_out = DrainOutputTail();
		}
		DWORD code = 0;
		GetExitCodeProcess(impl_->hProcess, &code);
		impl_->Reset();
		if (exit_code_out) {
			*exit_code_out = static_cast<int>(code);
		}
		return true;
	}
	return false;
#else
	int status = 0;
	pid_t r = waitpid(impl_->pid, &status, WNOHANG);
	if (r == impl_->pid || (r < 0 && errno == ECHILD)) {
		const bool reaped = (r == impl_->pid);
		if (final_output_out) {
			*final_output_out = DrainOutputTail();
		}
		impl_->pid = -1;
		impl_->Reset();
		if (exit_code_out) {
			if (reaped && WIFEXITED(status)) {
				*exit_code_out = WEXITSTATUS(status);
			} else if (reaped && WIFSIGNALED(status)) {
				*exit_code_out = 128 + WTERMSIG(status);
			} else {
				*exit_code_out = -1;
			}
		}
		return true;
	}
	return false;
#endif
}

void VmProcess::Terminate()
{
	if (!IsRunning()) {
		return;
	}
#ifdef _WIN32
	if (impl_->hJob && TerminateJobObject(impl_->hJob, 1)) {
		return;
	}
	TerminateProcess(impl_->hProcess, 1);
#else
	kill(impl_->pid, SIGTERM);
#endif
}

VmProcess::VmProcess() : impl_(std::make_unique<Impl>()) {}
VmProcess::~VmProcess() { Close(); }
VmProcess::VmProcess(VmProcess &&) noexcept = default;
VmProcess &VmProcess::operator=(VmProcess &&) noexcept = default;

void VmProcess::Close()
{
	if (impl_) {
		impl_->Reset();
	}
}

std::string PlatformGetPrefPath(const char *org, const char *app)
{
	char *p = SDL_GetPrefPath(org, app);
	if (!p) {
		return {};
	}
	std::string out(p);
	SDL_free(p);
	return out;
}

#if SDL_VERSION_ATLEAST(3, 0, 0)
std::string PlatformGetBasePath()
{
	const char *p = SDL_GetBasePath();
	return p ? std::string(p) : std::string();
}

std::string PlatformGetDocumentsDir()
{
	if (const char *docs = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS)) {
		return docs;
	}
	if (const char *home = SDL_GetUserFolder(SDL_FOLDER_HOME)) {
		return home;
	}
	return PlatformGetHomeDir();
}
#else
std::string PlatformGetBasePath()
{
	char *p = SDL_GetBasePath();
	if (!p) {
		return {};
	}
	std::string out(p);
	SDL_free(p);
	return out;
}

std::string PlatformGetDocumentsDir()
{
	std::string home = PlatformGetHomeDir();
	if (home.empty()) {
		return {};
	}
	std::error_code ec;
	fs::path docs = Utf8ToFsPath(home) / "Documents";
	return fs::is_directory(docs, ec) ? FsPathToUtf8(docs) : home;
}
#endif

std::string PlatformGetHomeDir()
{
#ifdef _WIN32
	const wchar_t *home = _wgetenv(L"USERPROFILE");
	return WideToUtf8(home);
#else
	const char *home = std::getenv("HOME");
	return (home && *home) ? std::string(home) : std::string();
#endif
}

bool PlatformRevealInFileManager(const std::string &path)
{
	if (path.empty()) {
		return false;
	}
#ifdef __APPLE__
	return VmProcess::SpawnDetached({"/usr/bin/open", "-R", path});
#elif defined(_WIN32)
	std::wstring wpath = Utf8ToWide(path);
	if (wpath.empty()) {
		return false;
	}
	for (wchar_t &c : wpath) {
		if (c == L'/') {
			c = L'\\';
		}
	}
	// Avoid trailing backslash escaping the closing quote in /select,"..."
	while (wpath.size() > 3 && wpath.back() == L'\\') {
		wpath.pop_back();
	}
	std::wstring params = L"/select,\"" + wpath + L"\"";
	HINSTANCE res = ShellExecuteW(nullptr, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
	return reinterpret_cast<intptr_t>(res) > 32;
#else
	std::error_code ec;
	fs::path p = Utf8ToFsPath(path);
	fs::path target = fs::is_directory(p, ec) ? p : p.parent_path();
	std::string dir = target.empty() ? std::string(".") : FsPathToUtf8(target);
	return VmProcess::SpawnDetached({"xdg-open", dir});
#endif
}

#ifdef ENABLE_SANDBOX
static bool g_self_sandbox_active = false;
#endif

bool PlatformIsSandboxSupported()
{
#if defined(ENABLE_SANDBOX) && defined(__APPLE__)
	return access("/usr/bin/sandbox-exec", X_OK) == 0;
#elif defined(ENABLE_SANDBOX) && defined(__linux__) && HAVE_LINUX_LANDLOCK_SYSCALLS
	return syscall(__NR_landlock_create_ruleset, nullptr, 0, kLandlockCreateRulesetVersion) > 0;
#elif defined(ENABLE_SANDBOX) && defined(_WIN32) && defined(JOB_OBJECT_LIMIT_ACTIVE_PROCESS)
	return true;
#else
	return false;
#endif
}

bool PlatformIsProcessSandboxed()
{
#ifdef ENABLE_SANDBOX
	if (g_self_sandbox_active) {
		return true;
	}
#  ifdef _WIN32
	const wchar_t *v = _wgetenv(L"MACEMU_SANDBOXED");
	return v != nullptr && wcscmp(v, L"1") == 0;
#  else
	const char *v = std::getenv("MACEMU_SANDBOXED");
	return v != nullptr && std::strcmp(v, "1") == 0;
#  endif
#else
	return false;
#endif
}

#if defined(ENABLE_SANDBOX) && (defined(__APPLE__) || defined(__linux__))
static std::string ResolveSelfExecutablePath(const std::vector<std::string> &orig_argv)
{
#ifdef __APPLE__
	uint32_t size = 0;
	_NSGetExecutablePath(nullptr, &size);
	if (size > 0) {
		std::string buf(size, '\0');
		if (_NSGetExecutablePath(&buf[0], &size) == 0) {
			buf.resize(std::strlen(buf.c_str()));
			char resolved[PATH_MAX];
			if (realpath(buf.c_str(), resolved)) {
				return std::string(resolved);
			}
			return buf;
		}
	}
#elif defined(__linux__)
	char buf[PATH_MAX];
	ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
	if (len > 0) {
		buf[len] = '\0';
		return std::string(buf);
	}
#endif
	if (!orig_argv.empty()) {
		return orig_argv[0];
	}
	return {};
}

static VmSandboxConfig BuildSelfSandboxConfig(const std::string &orig_cwd,
                                              const char *vmdir,
                                              const char *config_path,
                                              bool is_ppc)
{
	VmSandboxConfig cfg;
	cfg.enabled = true;

	std::error_code ec;
	fs::path base_dir = (vmdir && *vmdir) ? Utf8ToFsPath(vmdir) : fs::current_path(ec);
	auto resolve_pref_path = [&](const char *raw, const fs::path &rel_base) -> std::string {
		if (!raw || !*raw) {
			return {};
		}
		fs::path p = Utf8ToFsPath(raw);
		if (p.is_relative() && !rel_base.empty()) {
			p = rel_base / p;
		}
		fs::path norm = p.lexically_normal();
		return FsPathToUtf8(norm);
	};
	auto append_dir_hint = [](std::string p) -> std::string {
		if (!p.empty() && p.back() != '/') {
			p.push_back('/');
		}
		return p;
	};

	if (vmdir && *vmdir) {
		cfg.rw_paths.push_back(append_dir_hint(vmdir));
	} else {
		if (config_path && *config_path) {
			fs::path cwd_base = !orig_cwd.empty() ? Utf8ToFsPath(orig_cwd) : base_dir;
			std::string resolved_cfg = resolve_pref_path(config_path, cwd_base);
			if (!resolved_cfg.empty()) {
				cfg.rw_paths.push_back(resolved_cfg);
#ifdef __linux__
				fs::path cfg_dir = Utf8ToFsPath(resolved_cfg).parent_path();
				if (!cfg_dir.empty()) {
					cfg.rw_paths.push_back(FsPathToUtf8(cfg_dir / (is_ppc ? ".sheepshaver_nvram" : ".basilisk_ii_xpram")));
				}
#endif
			}
			if (Utf8ToFsPath(config_path).is_relative() && !base_dir.empty() && base_dir != cwd_base) {
				std::string alt_cfg = resolve_pref_path(config_path, base_dir);
				if (!alt_cfg.empty() && alt_cfg != resolved_cfg) {
					cfg.rw_paths.push_back(std::move(alt_cfg));
				}
			}
		}
		std::string home = PlatformGetHomeDir();
		if (!home.empty()) {
			cfg.rw_paths.push_back(home + (is_ppc ? "/.sheepshaver_prefs" : "/.basilisk_ii_prefs"));
			cfg.rw_paths.push_back(home + (is_ppc ? "/.sheepshaver_nvram" : "/.basilisk_ii_xpram"));
#ifdef __linux__
			const char *xdg = std::getenv("XDG_CONFIG_HOME");
			std::string xdg_base = (xdg && *xdg) ? std::string(xdg) : (home + "/.config");
			cfg.rw_paths.push_back(append_dir_hint(xdg_base + (is_ppc ? "/SheepShaver" : "/BasiliskII")));
#endif
		}
	}

	auto add_disk_list = [&](const char *key) {
		for (int i = 0; ; ++i) {
			const char *val = PrefsFindString(key, i);
			if (!val) {
				break;
			}
			if (!*val) {
				continue;
			}
			bool ro = (val[0] == '*');
			std::string resolved = resolve_pref_path(ro ? (val + 1) : val, base_dir);
			if (!resolved.empty()) {
				(ro ? cfg.ro_paths : cfg.rw_paths).push_back(std::move(resolved));
			}
		}
	};
	add_disk_list("disk");
	add_disk_list("floppy");

	for (int i = 0; ; ++i) {
		const char *val = PrefsFindString("cdrom", i);
		if (!val) {
			break;
		}
		if (!*val) {
			continue;
		}
		const char *path_str = (val[0] == '*') ? (val + 1) : val;
		std::string resolved = resolve_pref_path(path_str, base_dir);
		if (!resolved.empty()) {
			cfg.ro_paths.push_back(std::move(resolved));
		}
	}

	const char *rom = PrefsFindString("rom");
	if (rom && *rom) {
		std::string rom_path = resolve_pref_path(rom, base_dir);
		if (!rom_path.empty()) {
			cfg.ro_paths.push_back(std::move(rom_path));
		}
	} else {
		std::string rom_path = resolve_pref_path("ROM", base_dir);
		if (!rom_path.empty()) {
			cfg.ro_paths.push_back(std::move(rom_path));
		}
		if (is_ppc) {
			std::string rom_path2 = resolve_pref_path("Mac OS ROM", base_dir);
			if (!rom_path2.empty()) {
				cfg.ro_paths.push_back(std::move(rom_path2));
			}
		}
	}

	std::string extfs = resolve_pref_path(PrefsFindString("extfs"), base_dir);
	if (!extfs.empty()) {
		cfg.rw_paths.push_back(append_dir_hint(std::move(extfs)));
	}
	std::string xpram = resolve_pref_path(PrefsFindString("xpram"), base_dir);
	if (!xpram.empty()) {
		cfg.rw_paths.push_back(std::move(xpram));
	}
	std::string keycodes = resolve_pref_path(PrefsFindString("keycodefile"), base_dir);
	if (!keycodes.empty()) {
		cfg.ro_paths.push_back(std::move(keycodes));
	}
	std::string etherconfig = resolve_pref_path(PrefsFindString("etherconfig"), base_dir);
	if (!etherconfig.empty()) {
		cfg.ro_paths.push_back(std::move(etherconfig));
	}
	for (const char *pkey : {"portfile0", "portfile1", "seriala", "serialb"}) {
		const char *raw = PrefsFindString(pkey);
		if (raw && *raw && (std::strchr(raw, '/') != nullptr || std::strchr(raw, '\\') != nullptr)) {
			std::string p = resolve_pref_path(raw, base_dir);
			if (!p.empty()) {
				cfg.rw_paths.push_back(std::move(p));
			}
		}
	}

	const bool net_disabled = (is_ppc && PrefsFindBool("nonet"));
	const char *ether = PrefsFindString("ether");
	const bool udp_tunnel = PrefsFindBool("udptunnel");
	cfg.allow_network = !net_disabled && ((ether && *ether) || udp_tunnel);
	return cfg;
}
#endif // ENABLE_SANDBOX && (__APPLE__ || __linux__)

void PlatformApplySelfSandbox(const std::vector<std::string> &orig_argv,
                              const std::string &orig_cwd,
                              const char *vmdir,
                              const char *config_path,
                              bool is_ppc,
                              bool prefs_editor_ran)
{
#ifndef ENABLE_SANDBOX
	(void)orig_argv;
	(void)orig_cwd;
	(void)vmdir;
	(void)config_path;
	(void)is_ppc;
	(void)prefs_editor_ran;
	return;
#else
	if (PlatformIsProcessSandboxed()) {
		return;
	}
	if (!PrefsFindBool("sandbox")) {
		return;
	}

#if defined(__APPLE__)
	VmSandboxConfig cfg = BuildSelfSandboxConfig(orig_cwd, vmdir, config_path, is_ppc);
	if (access("/usr/bin/sandbox-exec", X_OK) != 0) {
		return;
	}
	std::string self_exe = ResolveSelfExecutablePath(orig_argv);
	if (self_exe.empty()) {
		return;
	}
	bool skipped_root = false;
	std::string profile = BuildMacSandboxProfile(self_exe, cfg, &skipped_root);
	if (skipped_root) {
		std::fprintf(stderr, "Sandbox: WARNING skipped rw path '/' — set extfs to a subfolder\n");
	}
	std::vector<std::string> exec_args;
	exec_args.reserve(orig_argv.size() + 7);
	exec_args.push_back("/usr/bin/sandbox-exec");
	exec_args.push_back("-p");
	exec_args.push_back(std::move(profile));
	exec_args.push_back(self_exe);
	for (size_t i = 1; i < orig_argv.size(); ++i) {
		const std::string &arg = orig_argv[i];
		if (arg == "--nogui") {
			if (i + 1 < orig_argv.size() &&
			    (orig_argv[i + 1] == "true" || orig_argv[i + 1] == "false")) {
				++i;
			}
			continue;
		}
		if (arg == "--gui" || arg == "--settings") {
			continue;
		}
		if (vmdir && *vmdir && arg == "--vmdir") {
			if (i + 1 < orig_argv.size()) {
				++i;
			}
			continue;
		}
		if (prefs_editor_ran) {
			// PrefsEditor() already saved all merged prefs (including CLI overrides and user edits).
			// Only forward non-pref main_unix.cpp flags so stale CLI pref overrides don't revert edits.
			if (arg == "--config" || arg == "--break" || arg == "--loadbreak" ||
			    arg == "--switch" || arg == "--display" || arg == "--gui-connection") {
				exec_args.push_back(arg);
				if (i + 1 < orig_argv.size()) {
					exec_args.push_back(orig_argv[++i]);
				}
				continue;
			}
			if (arg == "--rominfo" || arg == "--cdboot") {
				exec_args.push_back(arg);
				continue;
			}
			if (arg.rfind("--", 0) == 0) {
				if (i + 1 < orig_argv.size()) {
					++i;
				}
				continue;
			}
			continue;
		}
		exec_args.push_back(arg);
	}
	if (vmdir && *vmdir) {
		exec_args.push_back("--vmdir");
		exec_args.push_back(vmdir);
	}
	exec_args.push_back("--nogui");
	exec_args.push_back("true");

	std::string pre_exec_cwd;
	{
		char cwd_buf[PATH_MAX];
		if (getcwd(cwd_buf, sizeof(cwd_buf)) != nullptr) {
			pre_exec_cwd = cwd_buf;
		}
	}
	if (!orig_cwd.empty()) {
		(void)chdir(orig_cwd.c_str());
	}
	auto argv = BuildArgv(exec_args);
	std::vector<std::string> env_storage;
	std::vector<char *> envp;
	BuildPosixEnvWithSandbox(true, env_storage, envp);
	execve("/usr/bin/sandbox-exec", argv.data(), envp.data());

	// Only reached if execve failed
	int err = errno;
	if (!pre_exec_cwd.empty()) {
		(void)chdir(pre_exec_cwd.c_str());
	}
	std::fprintf(stderr, "WARNING: failed to re-exec under sandbox-exec (%s); continuing unsandboxed\n",
	             std::strerror(err));
#elif defined(__linux__)
	(void)prefs_editor_ran;
	VmSandboxConfig cfg = BuildSelfSandboxConfig(orig_cwd, vmdir, config_path, is_ppc);
	std::string self_exe = ResolveSelfExecutablePath(orig_argv);
	LinuxLandlockPlan plan = PrepareLinuxLandlockPlan(self_exe, cfg);
	if (plan.skipped_root) {
		std::fprintf(stderr, "Sandbox: WARNING skipped rw path '/' — set extfs to a subfolder\n");
	}
	if (ApplyLinuxLandlockInChild(plan)) {
		g_self_sandbox_active = true;
	}
#elif defined(_WIN32) && defined(JOB_OBJECT_LIMIT_ACTIVE_PROCESS)
	(void)orig_argv;
	(void)orig_cwd;
	(void)vmdir;
	(void)config_path;
	(void)is_ppc;
	(void)prefs_editor_ran;
	static HANDLE s_self_job = nullptr;
	if (!s_self_job) {
		HANDLE hJob = CreateWindowsSandboxJob();
		if (hJob) {
			if (AssignProcessToJobObject(hJob, GetCurrentProcess())) {
				s_self_job = hJob;
				g_self_sandbox_active = true;
			} else {
				CloseHandle(hJob);
			}
		}
	}
#else
	(void)orig_argv;
	(void)orig_cwd;
	(void)vmdir;
	(void)config_path;
	(void)is_ppc;
	(void)prefs_editor_ran;
#endif
#endif // ENABLE_SANDBOX
}
