/*
 *  vm_process.h - Cross-platform VM process & OS path helpers (SDL3 or SDL2)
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

#ifndef VM_PROCESS_H
#define VM_PROCESS_H

#include <memory>
#include <string>
#include <vector>

struct VmSandboxConfig {
	bool enabled = false;
	std::vector<std::string> rw_paths; // Allowed read-write files/directories (VM bundle, disks, ExtFS)
	std::vector<std::string> ro_paths; // Allowed read-only files/directories (ROM, CD-ROMs, keycodes, runner)
	bool allow_network = true;         // Allow host networking (SLiRP / Ethernet / UDP tunnel)
};

class VmProcess {
public:
	VmProcess();
	~VmProcess();

	VmProcess(const VmProcess &) = delete;
	VmProcess &operator=(const VmProcess &) = delete;
	VmProcess(VmProcess &&) noexcept;
	VmProcess &operator=(VmProcess &&) noexcept;

	bool Spawn(const std::vector<std::string> &args,
	           std::string *error_out = nullptr,
	           const VmSandboxConfig *sandbox = nullptr,
	           std::string *sandbox_note_out = nullptr);
	static bool SpawnDetached(const std::vector<std::string> &args);
	bool IsRunning() const;
	// Non-blocking read of any currently available stdout+stderr output from the child process.
	std::string ReadOutput();
	// Non-blocking poll: returns true if process has exited (drains final output, sets exit_code, cleans up handle).
	bool PollExited(int *exit_code_out = nullptr, std::string *final_output_out = nullptr);
	void Terminate();
	void Close();

private:
	std::string DrainOutputTail();

	struct Impl;
	std::unique_ptr<Impl> impl_;
};

// Cross-platform OS path / file-manager helpers (work on both SDL3 and SDL2)
std::string PlatformGetPrefPath(const char *org, const char *app);
std::string PlatformGetBasePath();
std::string PlatformGetDocumentsDir();
std::string PlatformGetHomeDir();
bool PlatformRevealInFileManager(const std::string &path);

// Cross-platform OS sandboxing helpers
bool PlatformIsSandboxSupported();
bool PlatformIsProcessSandboxed();
void PlatformApplySelfSandbox(const std::vector<std::string> &orig_argv,
                              const std::string &orig_cwd,
                              const char *vmdir,
                              const char *config_path,
                              bool is_ppc,
                              bool prefs_editor_ran);

#endif // VM_PROCESS_H
