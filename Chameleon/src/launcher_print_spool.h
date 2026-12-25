/*
 *  launcher_print_spool.h - Print spool broker for sandboxed Chameleon VMs
 *
 *  Copyright (C) 2026 Basilisk II / SheepShaver contributors
 *  Licensed under the GNU General Public License v2 or later.
 */

#ifndef LAUNCHER_PRINT_SPOOL_H
#define LAUNCHER_PRINT_SPOOL_H

#include "vm_sandbox.h"

#include <chrono>
#include <string>

// Manages a private per-VM print spool directory so sandboxed macOS/Linux VMs
// can hand rendered PDFs to the unsandboxed Chameleon launcher to present the
// native host Print dialog without loosening the VM sandbox.
class LauncherPrintSpool {
public:
	void StartForSandbox(VmSandboxConfig &sandbox_cfg);
	void Poll(const std::string &vm_name, bool force = false);
	void Cleanup();

private:
	std::string spool_dir_;
	std::chrono::steady_clock::time_point next_poll_{};
};

#endif // LAUNCHER_PRINT_SPOOL_H
