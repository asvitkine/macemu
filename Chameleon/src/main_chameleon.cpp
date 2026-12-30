// main_chameleon.cpp - Unified entry point for Chameleon (Basilisk II + SheepShaver)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "sysdeps.h"
#include "my_sdl.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "emu_mode.h"
#include "emu_runtime.h"
#include "imgui_backend.h"
#include "imgui_prefs_ui.h"
#include "launcher_app.h"
#include "vm_bundle.h"

#ifndef PACKAGE_VERSION
#define PACKAGE_VERSION "1.1"
#endif

const char *ChameleonBuildDateYmd()
{
	static char buf[16] = {};
	if (buf[0] == '\0') {
		static const char *kMonths[12] = {
			"Jan", "Feb", "Mar", "Apr", "May", "Jun",
			"Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
		};
		const char *d = __DATE__; // "Mmm dd yyyy"
		int month = 1;
		for (int i = 0; i < 12; ++i) {
			if (std::strncmp(d, kMonths[i], 3) == 0) {
				month = i + 1;
				break;
			}
		}
		int day = (d[4] == ' ' ? 0 : (d[4] - '0') * 10) + (d[5] - '0');
		std::snprintf(buf, sizeof(buf), "%.4s%02d%02d", d + 7, month, day);
	}
	return buf;
}

static void PrintChameleonBanner()
{
	printf(
		"Chameleon V%s (built %s) by Alexei Svitkine\n"
		"Based on Basilisk II and SheepShaver by Christian Bauer, Mar\"c\" Hellwig, et al.\n",
		PACKAGE_VERSION, ChameleonBuildDateYmd());
}

static void PrintChameleonUsage(const char *prg)
{
	printf(
		"Chameleon - Unified Basilisk II (68k) & SheepShaver (PowerPC) Emulator\n"
		"Usage: %s [options] <vm_bundle>\n"
		"       %s [--launcher]\n\n"
		"Chameleon options:\n"
		"  --launcher              open the unified VM launcher (default with no args)\n"
		"  --help                  display this help\n\n"
		"The architecture (68k or PowerPC) is detected from the VM bundle (.b2vm / .sheepvm\n"
		"or the 'arch' / 'rom' keys in its prefs file). All other flags are forwarded to the core.\n",
		prg, prg);
}

int main(int argc, char **argv)
{
	// Ensure VM child output reaches the launcher's log pipe immediately even if
	// the process is force-stopped (pipes default to full block buffering, and
	// Windows MSVCRT treats _IOLBF as _IOFBF).
#ifdef _WIN32
	std::setvbuf(stdout, NULL, _IONBF, 0);
#else
	std::setvbuf(stdout, NULL, _IOLBF, 0);
#endif
	PrintChameleonBanner();

	bool want_launcher = false;
	std::string vmdir;
	std::vector<char *> forwarded_argv;
	forwarded_argv.reserve(static_cast<size_t>(argc) + 1);
	forwarded_argv.push_back(argv[0]);

	for (int i = 1; i < argc; ++i) {
		const char *arg = argv[i];
#ifdef __APPLE__
		// Ignore macOS LaunchServices / Xcode arguments so .app double-click opens the launcher
		if (std::strncmp(arg, "-psn_", 5) == 0) {
			continue;
		}
		if (std::strcmp(arg, "-NSDocumentRevisionsDebugMode") == 0) {
			if (i + 1 < argc) {
				++i;
			}
			continue;
		}
#endif
		if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
			PrintChameleonUsage(argv[0]);
			return 0;
		}
		if (std::strcmp(arg, "--launcher") == 0) {
			want_launcher = true;
			continue;
		}
		if (std::strcmp(arg, "--vmdir") == 0 && i + 1 < argc) {
			vmdir = argv[i + 1];
			forwarded_argv.push_back(argv[i]);
			forwarded_argv.push_back(argv[++i]);
			continue;
		}
		if (vmdir.empty() && arg[0] != '-') {
			const bool is_positional = (forwarded_argv.size() == 1 || forwarded_argv.back()[0] != '-');
			if (IsVmBundleDir(arg) ||
			    (is_positional && !GetBundleAccessDeniedMessage(arg).empty())) {
				vmdir = arg;
			}
		}
		forwarded_argv.push_back(argv[i]);
	}

	std::vector<std::string> startup_opened;
	static char vmdir_flag[] = "--vmdir";
	if (!want_launcher && forwarded_argv.size() == 1) {
		startup_opened = ImGuiBackend::ProbeStartupOpenedPaths();
		if (startup_opened.size() == 1 && IsVmBundleDir(startup_opened[0].c_str())) {
			vmdir = startup_opened[0];
			forwarded_argv.push_back(vmdir_flag);
			forwarded_argv.push_back(vmdir.data());
		} else if (!startup_opened.empty()) {
			want_launcher = true;
			for (auto &path : startup_opened) {
				forwarded_argv.push_back(path.data());
			}
		}
	}

	forwarded_argv.push_back(NULL);
	int fwd_argc = static_cast<int>(forwarded_argv.size()) - 1;

	if (want_launcher || fwd_argc == 1) {
		return RunMacEmuLauncher(fwd_argc, forwarded_argv.data());
	}

	if (vmdir.empty()) {
		fprintf(stderr, "ERROR: Chameleon requires a VM bundle (.b2vm / .sheepvm) or --launcher.\n\n");
		PrintChameleonUsage(argv[0]);
		return 1;
	}

	std::string denied = GetBundleAccessDeniedMessage(vmdir);
	if (!denied.empty()) {
		if (!startup_opened.empty()) {
			return RunMacEmuLauncher(fwd_argc, forwarded_argv.data());
		}
		fprintf(stderr, "ERROR: %s\n", denied.c_str());
		return 1;
	}

	PrefsDocument prefs;
	prefs.LoadFromFile(ResolvePathInBundle(vmdir.c_str(), "prefs"));
	VmArch detected = DetectVmArch(vmdir, prefs.GetString("arch"), prefs.GetString("rom"));
	if (detected == VmArch::Unknown) {
		if (!startup_opened.empty()) {
			return RunMacEmuLauncher(fwd_argc, forwarded_argv.data(),
			                         "Cannot determine architecture for VM bundle '" + vmdir + "'.");
		}
		fprintf(stderr, "ERROR: cannot determine architecture for VM bundle '%s'.\n", vmdir.c_str());
		return 1;
	}

	g_emu_arch = (detected == VmArch::PPC) ? EmuArch::PPC : EmuArch::M68k;
	if (g_emu_arch == EmuArch::PPC) {
		ss::RegisterRuntime(g_emu);
	} else {
		b2::RegisterRuntime(g_emu);
	}

	return g_emu.run_emulator(fwd_argc, forwarded_argv.data());
}
