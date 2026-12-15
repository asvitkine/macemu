// vm_sandbox_linux.cpp - Linux Landlock LSM (ABI v1-v4) sandboxing backend
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <limits.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_set>

#include "sysdeps.h"
#include "prefs.h"
#include "vm_process.h"
#include "vm_sandbox_internal.h"

#ifndef PATH_MAX
#  define PATH_MAX 4096
#endif

using namespace vm_sandbox_internal;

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

namespace vm_sandbox_internal {

struct LinuxLandlockPlan {
	int abi = -1;
	bool block_tcp = false;
	bool skipped_root = false;
	std::vector<std::string> ro_exec_paths;
	std::vector<std::string> ro_paths;
	std::vector<std::string> rw_paths;
};

void LinuxLandlockPlanDeleter::operator()(LinuxLandlockPlan *p) const
{
	delete p;
}

} // namespace vm_sandbox_internal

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
	for (const auto &ep : plan.ro_exec_paths) {
		if (ep.rfind("/nix/store/", 0) == 0) {
			AddPathVariants("/nix/store", plan.ro_exec_paths, exec_seen);
			break;
		}
	}

	std::unordered_set<std::string> ro_seen;
	static const char *kSysRoDirs[] = {
		"/etc", "/proc", "/sys", "/run", "/usr/share", "/var/cache", "/var/lib", "/opt", "/nix/store"
	};
	for (const char *d : kSysRoDirs) {
		AddPathVariants(d, plan.ro_paths, ro_seen);
	}
	if (std::string sib_dir = GetRunnerSiblingDir(resolved_runner, home); !sib_dir.empty()) {
		AddPathVariants(sib_dir, plan.ro_paths, ro_seen);
	}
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
template <size_t N>
static void WriteChildWarning(const char (&msg)[N])
{
	ssize_t ignored = write(STDERR_FILENO, msg, N - 1);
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

static std::string ResolveSelfExecutablePath(const std::vector<std::string> &orig_argv)
{
	char buf[PATH_MAX];
	ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
	if (len > 0) {
		buf[len] = '\0';
		return std::string(buf);
	}
	return orig_argv.empty() ? std::string() : orig_argv[0];
}

namespace vm_sandbox_internal {

LinuxLandlockPlanPtr PrepareLinuxSandboxSpawn(const std::string &runner_exe,
                                              const VmSandboxConfig &cfg,
                                              bool *out_active,
                                              std::string *note_out)
{
	auto plan = LinuxLandlockPlanPtr(new LinuxLandlockPlan(PrepareLinuxLandlockPlan(runner_exe, cfg)));
	if (out_active) {
		*out_active = (plan->abi >= 1);
	}
	if (note_out) {
		if (plan->abi >= 1) {
			*note_out = "Linux Landlock ABI v" + std::to_string(plan->abi) +
			            " + no_new_privs (" + std::to_string(cfg.rw_paths.size()) +
			            " rw, " + std::to_string(cfg.ro_paths.size()) + " ro VM paths";
			if (!cfg.allow_network) {
				*note_out += plan->block_tcp ? ", TCP blocked)" : ", network not restricted on ABI < 4)";
			} else {
				*note_out += ")";
			}
			if (plan->skipped_root) {
				*note_out += std::string(" [WARNING: ") + kSkippedRootWarning + "]";
			}
		} else {
#ifdef PR_SET_NO_NEW_PRIVS
			*note_out = "Linux no_new_privs only (kernel Landlock unavailable)";
#else
			*note_out = "unavailable (kernel Landlock and no_new_privs unavailable)";
#endif
		}
	}
	return plan;
}

bool ApplyLinuxSandboxInChild(const LinuxLandlockPlan &plan)
{
	return ApplyLinuxLandlock(plan);
}

} // namespace vm_sandbox_internal

bool PlatformIsSandboxSupported()
{
#if HAVE_LINUX_LANDLOCK_SYSCALLS
	return syscall(__NR_landlock_create_ruleset, nullptr, 0, kLandlockCreateRulesetVersion) > 0;
#else
	return false;
#endif
}

void PlatformApplySelfSandbox(const PlatformLaunchContext &ctx,
                              const char *vmdir,
                              const char *config_path,
                              bool is_ppc,
                              [[maybe_unused]] bool prefs_editor_ran)
{
	if (IsProcessSandboxed() || !PrefsFindBool("sandbox")) {
		return;
	}
	VmSandboxConfig cfg = BuildSelfSandboxConfig(ctx.orig_cwd, vmdir, config_path, is_ppc);
	std::string self_exe = ResolveSelfExecutablePath(ctx.orig_argv);
	LinuxLandlockPlan plan = PrepareLinuxLandlockPlan(self_exe, cfg);
	if (plan.skipped_root) {
		std::fprintf(stderr, "Sandbox: WARNING %s\n", kSkippedRootWarning);
	}
	if (ApplyLinuxLandlock(plan)) {
		SetSelfSandboxActive();
	}
}
