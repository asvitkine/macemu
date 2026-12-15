/*
 *  vm_sandbox.h - Cross-platform OS process sandboxing API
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

#ifndef VM_SANDBOX_H
#define VM_SANDBOX_H

#include <string>
#include <vector>

#ifdef ENABLE_IMGUI
#include <functional>
#include <memory>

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

struct SandboxPrefsReader {
	std::function<std::string(const char *key)> get_string;
	std::function<std::vector<std::string>(const char *key)> get_strings;
	std::function<bool(const char *key, bool default_val)> get_bool;
};

constexpr const char *kPlatformSandboxTooltip =
	"Isolate the emulator process using OS sandboxing:\n"
	"- macOS Seatbelt: restricts writes, home/Volumes reads, child exec, and offline IP\n"
	"- Linux Landlock: restricts filesystem access, exec, and offline TCP (kernel 6.7+)\n"
	"- Windows Job Object: blocks child processes and restricts UI/desktop actions";

bool PlatformIsSandboxSupported();
bool PlatformIsProcessSandboxed();
void PlatformAppendSandboxedTitleSuffix(std::string &title);
void PopulateVmSandboxConfigFromPrefs(VmSandboxConfig &cfg,
                                      const SandboxPrefsReader &prefs,
                                      const std::string &base_dir,
                                      bool is_ppc);

// Internal process-spawning hooks used by VmProcess::Spawn()
#ifdef _WIN32
void *VmSandboxCreateWindowsJob();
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
	[[noreturn]] void ExecInChild() const;

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};
#endif
#endif // ENABLE_IMGUI

#ifdef ENABLE_SANDBOX
struct PlatformLaunchContext {
	std::vector<std::string> orig_argv;
	std::string orig_cwd;
};

void PlatformDecorateSandboxedTitle(std::string &title);
PlatformLaunchContext PlatformCaptureLaunchContext(int argc, char **argv);
void PlatformApplySelfSandbox(const PlatformLaunchContext &ctx,
                              const char *vmdir,
                              const char *config_path,
                              bool is_ppc,
                              bool prefs_editor_ran);
#else
struct PlatformLaunchContext {};

static inline void PlatformDecorateSandboxedTitle(std::string &) {}
static inline PlatformLaunchContext PlatformCaptureLaunchContext(int, char **)
{
	return PlatformLaunchContext();
}
static inline void PlatformApplySelfSandbox(const PlatformLaunchContext &,
                                            const char *,
                                            const char *,
                                            bool,
                                            bool) {}
#endif // ENABLE_SANDBOX

#endif // VM_SANDBOX_H
