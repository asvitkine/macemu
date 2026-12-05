/*
 *  launcher_app.h - Unified Cross-Platform VM Launcher for Basilisk II & SheepShaver
 *
 *  Manages .macvm / .sheepvm / .b2vm bundles, auto-detects 68k vs PPC,
 *  embeds the shared ImGuiPrefsPanel, and spawns BasiliskII or SheepShaver.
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

#ifndef LAUNCHER_APP_H
#define LAUNCHER_APP_H

#include "imgui_backend.h"
#include "imgui_file_dialog.h"
#include "imgui_prefs_ui.h"
#include "vm_bundle.h"
#include "vm_process.h"

#include <memory>
#include <string>
#include <vector>

struct VmEntry {
	std::string bundle_path;
	std::string display_name;
	VmArch arch = VmArch::Unknown;
	std::shared_ptr<PrefsDocument> prefs = std::make_shared<PrefsDocument>();
	bool loaded = false;
	bool missing = false;
	VmProcess process;
	std::string output_log;
	bool last_exit_error = false;
};

class LauncherApp {
public:
	LauncherApp();
	~LauncherApp();

	int Run(int argc, char **argv);

private:
	void LoadConfig();
	void SaveConfig() const;
	std::string GetConfigPath() const;
	void AutoDetectBinaries();

	void AddVmBundle(const std::string &path, bool select_after = true);
	void ImportVmBundle(const std::string &path);
	void SelectVm(int index);
	void RefreshVmMetadata(VmEntry &vm);
	bool SaveVmPrefs(VmEntry &vm);
	void LaunchVm(VmEntry &vm);
	void StopVm(VmEntry &vm);
	void PollRunningProcesses();
	void RevealInFileManager(const std::string &path);

	void DrawUi();
	void DrawVmLibraryPane();
	void DrawVmWorkspacePane();
	void DrawNewVmModal();
	void DrawPathsModal();
	void DrawRenameModal();
	void DrawRemoveConfirmModal();
	void DrawQuitConfirmModal();
	void DrawLogModal();
	void HandleDroppedPath(const std::string &path);
	bool HasUnsavedChanges() const;

	void SetStatus(const std::string &msg, bool is_error = false);

	ImGuiBackend backend_;
	NativeFileDialog dialogs_;
	ImGuiPrefsPanel prefs_panel_;

	std::vector<VmEntry> vms_;
	int selected_idx_ = -1;

	std::string basilisk_bin_;
	std::string sheepshaver_bin_;
	std::string search_filter_;

	// Status toast
	std::string status_msg_;
	bool status_is_error_ = false;
	double status_until_ = 0.0;

	// New VM modal state
	bool open_new_vm_modal_ = false;
	std::string new_vm_name_ = "New Macintosh";
	int new_vm_arch_idx_ = 1; // 0 = 68k, 1 = PPC
	int new_vm_ext_idx_ = 0;  // 0 = .macvm, 1 = .sheepvm
	std::string new_vm_parent_dir_;
	std::string new_vm_rom_path_;
	bool new_vm_copy_rom_ = true;
	bool new_vm_create_disk_ = true;
	int new_vm_disk_mb_ = 512;
	std::string new_vm_error_;

	// Paths modal state
	bool open_paths_modal_ = false;
	std::string edit_basilisk_bin_;
	std::string edit_sheepshaver_bin_;
	std::string paths_error_;

	// Rename modal state
	bool open_rename_modal_ = false;
	int rename_vm_idx_ = -1;
	std::string rename_input_;
	std::string rename_error_;

	// Remove confirmation modal state
	bool open_remove_modal_ = false;
	int remove_vm_idx_ = -1;

	// Quit confirmation modal state
	bool open_quit_modal_ = false;
	bool quit_confirmed_ = false;

	// VM output log modal state
	bool open_log_modal_ = false;
	int log_vm_idx_ = -1;
};

#endif // LAUNCHER_APP_H
