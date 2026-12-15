/*
 *  vm_sandbox.cpp - Cross-platform OS process sandboxing implementation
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

#include "sysdeps.h"
#include "vm_sandbox.h"
#include "vm_process.h"
#include "prefs.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <algorithm>
#  include <cwchar>
#  include <windows.h>
#else
#  include <cerrno>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#if defined(ENABLE_SANDBOX) && defined(__APPLE__)
#  include <mach-o/dyld.h>
#endif

#if defined(ENABLE_SANDBOX) && defined(__linux__)
#  include <sys/prctl.h>
#  include <sys/syscall.h>
#endif

#if defined(ENABLE_SANDBOX) && (defined(__APPLE__) || defined(__linux__))
#  include <limits.h>
#  ifndef PATH_MAX
#    define PATH_MAX 4096
#  endif
#  include <unordered_set>
extern char **environ;
#endif

namespace fs = std::filesystem;

static constexpr char kSandboxedTitleSuffix[] = " (Sandboxed)";

#ifdef ENABLE_SANDBOX
static bool g_self_sandbox_active = false;
#  ifdef _WIN32
static constexpr wchar_t kSandboxEnvVarW[] = L"MACEMU_SANDBOXED";
static constexpr wchar_t kSandboxEnvPrefixW[] = L"MACEMU_SANDBOXED=";
static constexpr wchar_t kSandboxEnvEntryW[] = L"MACEMU_SANDBOXED=1";
#  else
static constexpr char kSandboxEnvVar[] = "MACEMU_SANDBOXED";
static constexpr char kSandboxEnvPrefix[] = "MACEMU_SANDBOXED=";
static constexpr char kSandboxEnvEntry[] = "MACEMU_SANDBOXED=1";
#  endif
#  ifdef __APPLE__
static constexpr char kMacSandboxExecPath[] = "/usr/bin/sandbox-exec";
#  endif
#  if defined(__APPLE__) || defined(__linux__)
static constexpr char kSkippedRootWarning[] = "skipped rw path '/' — set extfs to a subfolder";
#  endif
#endif

[[maybe_unused]] static fs::path Utf8ToFsPath(const std::string &s)
{
#ifdef _WIN32
	return fs::u8path(s);
#else
	return fs::path(s);
#endif
}

[[maybe_unused]] static std::string FsPathToUtf8(const fs::path &p)
{
#ifdef _WIN32
	return p.u8string();
#else
	return p.string();
#endif
}

static std::string AppendDirHint(std::string p)
{
	if (!p.empty() && p.back() != '/' && p.back() != '\\') {
		p.push_back('/');
	}
	return p;
}

static std::string ResolvePrefPath(const std::string &raw, const fs::path &rel_base)
{
	if (raw.empty()) {
		return {};
	}
	fs::path p = Utf8ToFsPath(raw);
	if (p.is_relative() && !rel_base.empty()) {
		p = rel_base / p;
	}
	return FsPathToUtf8(p.lexically_normal());
}

void PlatformAppendSandboxedTitleSuffix(std::string &title)
{
	constexpr size_t kSuffixLen = sizeof(kSandboxedTitleSuffix) - 1;
	if (title.size() < kSuffixLen ||
	    title.compare(title.size() - kSuffixLen, kSuffixLen, kSandboxedTitleSuffix) != 0) {
		title.append(kSandboxedTitleSuffix, kSuffixLen);
	}
}

void PlatformDecorateSandboxedTitle(std::string &title)
{
#ifdef ENABLE_SANDBOX
	if (PlatformIsProcessSandboxed()) {
		PlatformAppendSandboxedTitleSuffix(title);
	}
#else
	(void)title;
#endif
}

void PopulateVmSandboxConfigFromPrefs(VmSandboxConfig &cfg,
                                      const SandboxPrefsReader &prefs,
                                      const std::string &base_dir,
                                      bool is_ppc)
{
	fs::path base = Utf8ToFsPath(base_dir);
	auto add_resolved = [&](const std::string &raw, std::vector<std::string> &dst, bool dir_hint = false) {
		std::string resolved = ResolvePrefPath(raw, base);
		if (!resolved.empty()) {
			dst.push_back(dir_hint ? AppendDirHint(std::move(resolved)) : std::move(resolved));
		}
	};

	std::string rom = prefs.get_string("rom");
	if (!rom.empty()) {
		add_resolved(rom, cfg.ro_paths);
	} else {
		add_resolved("ROM", cfg.ro_paths);
		if (is_ppc) {
			add_resolved("Mac OS ROM", cfg.ro_paths);
		}
	}

	add_resolved(prefs.get_string("keycodefile"), cfg.ro_paths);
	add_resolved(prefs.get_string("etherconfig"), cfg.ro_paths);
	add_resolved(prefs.get_string("xpram"), cfg.rw_paths);
	add_resolved(prefs.get_string("extfs"), cfg.rw_paths, /*dir_hint=*/true);

	for (const char *key : {"disk", "floppy"}) {
		for (const auto &entry : prefs.get_strings(key)) {
			if (entry.empty()) {
				continue;
			}
			const bool read_only = (entry[0] == '*');
			add_resolved(read_only ? entry.substr(1) : entry,
			             read_only ? cfg.ro_paths : cfg.rw_paths);
		}
	}

	for (const auto &entry : prefs.get_strings("cdrom")) {
		if (entry.empty()) {
			continue;
		}
		add_resolved(entry[0] == '*' ? entry.substr(1) : entry, cfg.ro_paths);
	}

	for (const char *pkey : {"portfile0", "portfile1", "seriala", "serialb"}) {
		std::string raw = prefs.get_string(pkey);
		if (!raw.empty() && (raw.find('/') != std::string::npos || raw.find('\\') != std::string::npos)) {
			add_resolved(raw, cfg.rw_paths);
		}
	}

	const bool net_disabled = (is_ppc && prefs.get_bool("nonet", false));
	const std::string ether = prefs.get_string("ether");
	const bool udp_tunnel = prefs.get_bool("udptunnel", false);
	cfg.allow_network = !net_disabled && (!ether.empty() || udp_tunnel);
}

#ifdef _WIN32

void *VmSandboxCreateWindowsJob()
{
#if defined(ENABLE_SANDBOX) && defined(JOB_OBJECT_LIMIT_ACTIVE_PROCESS)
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
#else
	return nullptr;
#endif
}

bool VmSandboxBuildWin32EnvBlockIfNeeded(bool set_sandboxed, std::vector<wchar_t> &out_block)
{
#ifdef ENABLE_SANDBOX
	if (!set_sandboxed && _wgetenv(kSandboxEnvVarW) == nullptr) {
		return false;
	}
	std::vector<std::wstring> entries;
	LPWCH env = GetEnvironmentStringsW();
	constexpr size_t kPrefixLen = (sizeof(kSandboxEnvPrefixW) / sizeof(wchar_t)) - 1;
	if (env) {
		for (const wchar_t *p = env; *p != L'\0'; ) {
			size_t len = wcslen(p);
			if (_wcsnicmp(p, kSandboxEnvPrefixW, kPrefixLen) != 0) {
				entries.emplace_back(p, len);
			}
			p += len + 1;
		}
		FreeEnvironmentStringsW(env);
	}
	if (set_sandboxed) {
		entries.emplace_back(kSandboxEnvEntryW);
	}
	std::sort(entries.begin(), entries.end(), [](const std::wstring &a, const std::wstring &b) {
		return _wcsicmp(a.c_str(), b.c_str()) < 0;
	});
	out_block.clear();
	for (const auto &e : entries) {
		out_block.insert(out_block.end(), e.begin(), e.end());
		out_block.push_back(L'\0');
	}
	if (out_block.empty()) {
		out_block.push_back(L'\0');
	}
	out_block.push_back(L'\0');
	return true;
#else
	(void)set_sandboxed;
	(void)out_block;
	return false;
#endif
}

#else // !_WIN32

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

static void BuildPosixEnvWithSandbox(bool set_sandboxed,
                                     std::vector<std::string> &storage,
                                     std::vector<char *> &envp)
{
	storage.clear();
	envp.clear();
	constexpr size_t kPrefixLen = sizeof(kSandboxEnvPrefix) - 1;
	if (environ) {
		for (char **ep = environ; *ep != nullptr; ++ep) {
			if (std::strncmp(*ep, kSandboxEnvPrefix, kPrefixLen) != 0) {
				storage.emplace_back(*ep);
			}
		}
	}
	if (set_sandboxed) {
		storage.emplace_back(kSandboxEnvEntry);
	}
	envp.reserve(storage.size() + 1);
	for (auto &s : storage) {
		envp.push_back(&s[0]);
	}
	envp.push_back(nullptr);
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
	char buf[PATH_MAX];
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
	auto emit_read_rules = [&](const std::vector<SbplPathEntry> &entries) {
		for (const auto &e : entries) {
			const char *matcher = e.is_dir ? "subpath" : "literal";
			std::string sp = EscapeSbplString(e.path);
			prof += std::string("(allow file-read-data (") + matcher + " \"" + sp + "\"))\n";
			prof += std::string("(allow file-read-xattr (") + matcher + " \"" + sp + "\"))\n";
		}
	};
	emit_read_rules(rw_entries);
	emit_read_rules(ro_entries);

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
// Strictly async-signal-safe: may be called in child after fork() before execve()
static void AddLandlockPathRule(int ruleset_fd,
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

// Strictly async-signal-safe: may be called in child after fork() or in-process
static bool ApplyLinuxLandlock(const LinuxLandlockPlan &plan)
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
		AddLandlockPathRule(ruleset_fd, p.c_str(), ro_exec_dir, ro_exec_file);
	}
	for (const auto &p : plan.ro_paths) {
		AddLandlockPathRule(ruleset_fd, p.c_str(), ro_dir, ro_file);
	}
	for (const auto &p : plan.rw_paths) {
		AddLandlockPathRule(ruleset_fd, p.c_str(), rw_dir, rw_file);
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

	if (vmdir && *vmdir) {
		cfg.rw_paths.push_back(AppendDirHint(vmdir));
	} else {
		if (config_path && *config_path) {
			fs::path cwd_base = !orig_cwd.empty() ? Utf8ToFsPath(orig_cwd) : base_dir;
			std::string resolved_cfg = ResolvePrefPath(config_path, cwd_base);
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
				std::string alt_cfg = ResolvePrefPath(config_path, base_dir);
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
			cfg.rw_paths.push_back(AppendDirHint(xdg_base + (is_ppc ? "/SheepShaver" : "/BasiliskII")));
#endif
		}
	}

	SandboxPrefsReader reader;
	reader.get_string = [](const char *key) -> std::string {
		const char *v = PrefsFindString(key);
		return v ? std::string(v) : std::string();
	};
	reader.get_strings = [](const char *key) -> std::vector<std::string> {
		std::vector<std::string> out;
		for (int i = 0; ; ++i) {
			const char *v = PrefsFindString(key, i);
			if (!v) {
				break;
			}
			out.emplace_back(v);
		}
		return out;
	};
	reader.get_bool = [](const char *key, bool /*def*/) -> bool {
		return PrefsFindBool(key);
	};
	PopulateVmSandboxConfigFromPrefs(cfg, reader, FsPathToUtf8(base_dir), is_ppc);
	return cfg;
}
#endif // ENABLE_SANDBOX && (__APPLE__ || __linux__)

struct PosixSandboxSpawnSession::Impl {
	std::vector<std::string> exec_args;
	std::vector<char *> argv;
#if defined(ENABLE_SANDBOX) && (defined(__APPLE__) || defined(__linux__))
	bool use_sandbox = false;
	bool mark_sandboxed_env = false;
	bool parent_had_sandbox_env = false;
	std::string resolved_exec_path;
	std::vector<std::string> sandboxed_env_storage;
	std::vector<char *> sandboxed_envp;
	std::vector<std::string> clean_env_storage;
	std::vector<char *> clean_envp;
#  ifdef __linux__
	LinuxLandlockPlan ll_plan;
#  endif
#endif
};

PosixSandboxSpawnSession::PosixSandboxSpawnSession() : impl_(std::make_unique<Impl>()) {}
PosixSandboxSpawnSession::~PosixSandboxSpawnSession() = default;

void PosixSandboxSpawnSession::Prepare(const std::vector<std::string> &args,
                                       const VmSandboxConfig *sandbox,
                                       std::string *sandbox_note_out)
{
	if (args.empty()) {
		return;
	}
	impl_->exec_args = args;
	const bool use_sandbox = (sandbox != nullptr && sandbox->enabled);

#if defined(ENABLE_SANDBOX) && defined(__APPLE__)
	impl_->use_sandbox = use_sandbox;
	if (use_sandbox) {
		if (access(kMacSandboxExecPath, X_OK) == 0) {
			bool skipped_root = false;
			std::string profile = BuildMacSandboxProfile(args[0], *sandbox, &skipped_root);
			impl_->exec_args.clear();
			impl_->exec_args.reserve(args.size() + 3);
			impl_->exec_args.push_back(kMacSandboxExecPath);
			impl_->exec_args.push_back("-p");
			impl_->exec_args.push_back(std::move(profile));
			impl_->exec_args.insert(impl_->exec_args.end(), args.begin(), args.end());
			impl_->mark_sandboxed_env = true;
			if (sandbox_note_out) {
				*sandbox_note_out = std::string("macOS Seatbelt (writes & home/Volumes reads restricted, no child exec") +
				                    (sandbox->allow_network ? ")" : ", IP network blocked)");
				if (skipped_root) {
					*sandbox_note_out += std::string(" [WARNING: ") + kSkippedRootWarning + "]";
				}
			}
		} else if (sandbox_note_out) {
			*sandbox_note_out = std::string("unavailable (") + kMacSandboxExecPath + " not found)";
		}
	}
#elif defined(ENABLE_SANDBOX) && defined(__linux__)
	impl_->use_sandbox = use_sandbox;
	if (use_sandbox) {
		impl_->ll_plan = PrepareLinuxLandlockPlan(args[0], *sandbox);
		impl_->mark_sandboxed_env = (impl_->ll_plan.abi >= 1);
		if (sandbox_note_out) {
			if (impl_->ll_plan.abi >= 1) {
				*sandbox_note_out = "Linux Landlock ABI v" + std::to_string(impl_->ll_plan.abi) +
				                    " + no_new_privs (" + std::to_string(sandbox->rw_paths.size()) +
				                    " rw, " + std::to_string(sandbox->ro_paths.size()) + " ro VM paths";
				if (!sandbox->allow_network) {
					*sandbox_note_out += impl_->ll_plan.block_tcp ? ", TCP blocked)" : ", network not restricted on ABI < 4)";
				} else {
					*sandbox_note_out += ")";
				}
				if (impl_->ll_plan.skipped_root) {
					*sandbox_note_out += std::string(" [WARNING: ") + kSkippedRootWarning + "]";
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

	impl_->argv = BuildArgv(impl_->exec_args);
#if defined(ENABLE_SANDBOX) && (defined(__APPLE__) || defined(__linux__))
	impl_->parent_had_sandbox_env = (std::getenv(kSandboxEnvVar) != nullptr);
	if (impl_->mark_sandboxed_env || impl_->parent_had_sandbox_env) {
		impl_->resolved_exec_path = ResolveExecutableOnPath(impl_->exec_args[0]);
		if (impl_->mark_sandboxed_env) {
			BuildPosixEnvWithSandbox(true, impl_->sandboxed_env_storage, impl_->sandboxed_envp);
		}
		if (impl_->parent_had_sandbox_env) {
			BuildPosixEnvWithSandbox(false, impl_->clean_env_storage, impl_->clean_envp);
		}
	}
#endif
}

[[noreturn]] void PosixSandboxSpawnSession::ExecInChild() const
{
	if (impl_->argv.size() < 2) {
		_exit(127);
	}
#if defined(ENABLE_SANDBOX) && (defined(__APPLE__) || defined(__linux__))
	bool sandbox_applied = impl_->mark_sandboxed_env;
#  ifdef __linux__
	if (impl_->use_sandbox) {
		sandbox_applied = ApplyLinuxLandlock(impl_->ll_plan);
	}
#  endif
	if (sandbox_applied && !impl_->resolved_exec_path.empty() && !impl_->sandboxed_envp.empty()) {
		execve(impl_->resolved_exec_path.c_str(), impl_->argv.data(), impl_->sandboxed_envp.data());
	} else if (!sandbox_applied && impl_->parent_had_sandbox_env &&
	           !impl_->resolved_exec_path.empty() && !impl_->clean_envp.empty()) {
		execve(impl_->resolved_exec_path.c_str(), impl_->argv.data(), impl_->clean_envp.data());
	} else {
		execvp(impl_->argv[0], impl_->argv.data());
	}
#else
	execvp(impl_->argv[0], impl_->argv.data());
#endif
	_exit(127);
}

#endif // _WIN32

bool PlatformIsSandboxSupported()
{
#if defined(ENABLE_SANDBOX) && defined(__APPLE__)
	return access(kMacSandboxExecPath, X_OK) == 0;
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
	const wchar_t *v = _wgetenv(kSandboxEnvVarW);
	return v != nullptr && wcscmp(v, L"1") == 0;
#  else
	const char *v = std::getenv(kSandboxEnvVar);
	return v != nullptr && std::strcmp(v, "1") == 0;
#  endif
#else
	return false;
#endif
}

PlatformLaunchContext PlatformCaptureLaunchContext([[maybe_unused]] int argc,
                                                   [[maybe_unused]] char **argv)
{
	PlatformLaunchContext ctx;
#if defined(ENABLE_SANDBOX) && (defined(__APPLE__) || defined(__linux__))
	ctx.orig_argv.reserve(argc > 0 ? static_cast<size_t>(argc) : 0);
	for (int i = 0; i < argc; ++i) {
		ctx.orig_argv.emplace_back(argv[i] ? argv[i] : "");
	}
	char cwd_buf[PATH_MAX];
	if (getcwd(cwd_buf, sizeof(cwd_buf)) != nullptr) {
		ctx.orig_cwd = cwd_buf;
	}
#endif
	return ctx;
}

void PlatformApplySelfSandbox([[maybe_unused]] const PlatformLaunchContext &ctx,
                              [[maybe_unused]] const char *vmdir,
                              [[maybe_unused]] const char *config_path,
                              [[maybe_unused]] bool is_ppc,
                              [[maybe_unused]] bool prefs_editor_ran)
{
#ifdef ENABLE_SANDBOX
	if (PlatformIsProcessSandboxed() || !PrefsFindBool("sandbox")) {
		return;
	}

#if defined(__APPLE__)
	VmSandboxConfig cfg = BuildSelfSandboxConfig(ctx.orig_cwd, vmdir, config_path, is_ppc);
	if (access(kMacSandboxExecPath, X_OK) != 0) {
		return;
	}
	std::string self_exe = ResolveSelfExecutablePath(ctx.orig_argv);
	if (self_exe.empty()) {
		return;
	}
	bool skipped_root = false;
	std::string profile = BuildMacSandboxProfile(self_exe, cfg, &skipped_root);
	if (skipped_root) {
		std::fprintf(stderr, "Sandbox: WARNING %s\n", kSkippedRootWarning);
	}
	std::vector<std::string> exec_args;
	exec_args.reserve(ctx.orig_argv.size() + 7);
	exec_args.push_back(kMacSandboxExecPath);
	exec_args.push_back("-p");
	exec_args.push_back(std::move(profile));
	exec_args.push_back(self_exe);
	for (size_t i = 1; i < ctx.orig_argv.size(); ++i) {
		const std::string &arg = ctx.orig_argv[i];
		if (arg == "--nogui") {
			if (i + 1 < ctx.orig_argv.size() &&
			    (ctx.orig_argv[i + 1] == "true" || ctx.orig_argv[i + 1] == "false")) {
				++i;
			}
			continue;
		}
		if (arg == "--gui" || arg == "--settings") {
			continue;
		}
		if (vmdir && *vmdir && arg == "--vmdir") {
			if (i + 1 < ctx.orig_argv.size()) {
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
				if (i + 1 < ctx.orig_argv.size()) {
					exec_args.push_back(ctx.orig_argv[++i]);
				}
				continue;
			}
			if (arg == "--rominfo" || arg == "--cdboot") {
				exec_args.push_back(arg);
				continue;
			}
			if (arg.rfind("--", 0) == 0) {
				if (i + 1 < ctx.orig_argv.size()) {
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
	if (!ctx.orig_cwd.empty()) {
		(void)chdir(ctx.orig_cwd.c_str());
	}
	auto argv = BuildArgv(exec_args);
	std::vector<std::string> env_storage;
	std::vector<char *> envp;
	BuildPosixEnvWithSandbox(true, env_storage, envp);
	execve(kMacSandboxExecPath, argv.data(), envp.data());

	// Only reached if execve failed
	int err = errno;
	if (!pre_exec_cwd.empty()) {
		(void)chdir(pre_exec_cwd.c_str());
	}
	std::fprintf(stderr, "WARNING: failed to re-exec under sandbox-exec (%s); continuing unsandboxed\n",
	             std::strerror(err));
#elif defined(__linux__)
	VmSandboxConfig cfg = BuildSelfSandboxConfig(ctx.orig_cwd, vmdir, config_path, is_ppc);
	std::string self_exe = ResolveSelfExecutablePath(ctx.orig_argv);
	LinuxLandlockPlan plan = PrepareLinuxLandlockPlan(self_exe, cfg);
	if (plan.skipped_root) {
		std::fprintf(stderr, "Sandbox: WARNING %s\n", kSkippedRootWarning);
	}
	if (ApplyLinuxLandlock(plan)) {
		g_self_sandbox_active = true;
	}
#elif defined(_WIN32) && defined(JOB_OBJECT_LIMIT_ACTIVE_PROCESS)
	static HANDLE s_self_job = nullptr;
	if (!s_self_job) {
		HANDLE hJob = static_cast<HANDLE>(VmSandboxCreateWindowsJob());
		if (hJob) {
			if (AssignProcessToJobObject(hJob, GetCurrentProcess())) {
				s_self_job = hJob;
				g_self_sandbox_active = true;
			} else {
				CloseHandle(hJob);
			}
		}
	}
#endif
#endif // ENABLE_SANDBOX
}
