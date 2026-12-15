// vm_sandbox.h - Cross-platform OS process sandboxing API
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef VM_SANDBOX_H
#define VM_SANDBOX_H

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <string>
#include <vector>

struct VmSandboxConfig {
	// Whether OS sandboxing is enabled for this VM.
	bool enabled = false;
	// Allowed read-write files/directories (VM bundle, disks, ExtFS).
	std::vector<std::string> rw_paths;
	// Allowed read-only files/directories (ROM, CD-ROMs, keycodes).
	std::vector<std::string> ro_paths;
	// Allow host networking (SLiRP / Ethernet / UDP tunnel).
	bool allow_network = true;
};

#ifdef ENABLE_SANDBOX
#include <functional>
#include <memory>

struct SandboxPrefsReader {
	std::function<std::string(const char *key)> get_string;
	std::function<std::vector<std::string>(const char *key)> get_strings;
	std::function<bool(const char *key, bool default_val)> get_bool;
};

struct PlatformLaunchContext {
	std::vector<std::string> orig_argv;
	std::string orig_cwd;
};

constexpr const char *kPlatformSandboxTooltip =
	"Isolate the emulator process using OS sandboxing:\n"
	"- macOS Seatbelt: restricts writes, home/Volumes reads, child exec, and offline IP\n"
	"- Linux Landlock: restricts filesystem access, exec, and offline TCP (kernel 6.7+)\n"
	"- Windows Job Object: blocks child processes and restricts UI/desktop actions";

bool PlatformIsSandboxSupported();
void PlatformAppendSandboxedTitleSuffix(std::string &title);
void PlatformDecorateSandboxedTitle(std::string &title);
void PopulateVmSandboxConfigFromPrefs(VmSandboxConfig &cfg,
                                      const SandboxPrefsReader &prefs,
                                      const std::string &base_dir,
                                      bool is_ppc,
                                      bool add_base_dir_rw = false);
PlatformLaunchContext PlatformCaptureLaunchContext(int argc, char **argv);
void PlatformApplySelfSandbox(const PlatformLaunchContext &ctx = PlatformLaunchContext(),
                              const char *vmdir = NULL,
                              const char *config_path = NULL,
                              bool is_ppc = false,
                              bool prefs_editor_ran = false);

// Internal process-spawning hooks used by VmProcess::Spawn()
#ifdef _WIN32
void *VmSandboxCreateWindowsJob(std::string *note_out = nullptr);
bool VmSandboxAssignWindowsJob(void *hJob, void *hProcess, std::string *note_out);
bool VmSandboxBuildWin32EnvBlockIfNeeded(bool set_sandboxed, std::vector<wchar_t> &out_block);
#else
class PosixSandboxSpawnSession {
public:
	PosixSandboxSpawnSession();
	~PosixSandboxSpawnSession();
	PosixSandboxSpawnSession(const PosixSandboxSpawnSession &) = delete;
	PosixSandboxSpawnSession &operator=(const PosixSandboxSpawnSession &) = delete;

	// Must be called in the parent process BEFORE fork() so all allocations happen safely.
	void Prepare(const std::vector<std::string> &args,
	             const VmSandboxConfig *sandbox,
	             std::string *sandbox_note_out);

	// Must be called in the child process AFTER fork(); applies any post-fork sandbox
	// (e.g. Linux Landlock) and execs the target binary. Never returns.
	[[noreturn]] void ExecInChild();

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};
#endif

#else // !ENABLE_SANDBOX

struct PlatformLaunchContext {};

static inline bool PlatformIsSandboxSupported() { return false; }
static inline void PlatformAppendSandboxedTitleSuffix([[maybe_unused]] std::string &title) {}
static inline void PlatformDecorateSandboxedTitle([[maybe_unused]] std::string &title) {}
static inline PlatformLaunchContext PlatformCaptureLaunchContext([[maybe_unused]] int argc,
                                                                 [[maybe_unused]] char **argv)
{
	return PlatformLaunchContext();
}
static inline void PlatformApplySelfSandbox([[maybe_unused]] const PlatformLaunchContext &ctx = PlatformLaunchContext(),
                                            [[maybe_unused]] const char *vmdir = NULL,
                                            [[maybe_unused]] const char *config_path = NULL,
                                            [[maybe_unused]] bool is_ppc = false,
                                            [[maybe_unused]] bool prefs_editor_ran = false) {}

#endif // ENABLE_SANDBOX

#endif // VM_SANDBOX_H
