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
#include "imgui_prefs_ui.h"
#include "launcher_app.h"
#include "vm_bundle.h"

#if defined(__APPLE__) && SDL_VERSION_ATLEAST(2, 0, 0)
// On macOS, double-clicking a .b2vm/.sheepvm bundle in Finder launches
// Chameleon.app with no bundle path in argv and delivers the path via
// application:openFile: (turned into SDL_DROPFILE / SDL_EVENT_DROP_FILE
// during SDL_Init + event pump). Probe for those events before opening the
// Launcher so direct VM opens honor nogui.
static std::vector<std::string> ProbeMacOsOpenFiles()
{
	std::vector<std::string> opened;
	if (!sdl_init_subsystems(SDL_INIT_VIDEO)) {
		return opened;
	}
	SDL_PumpEvents();
	SDL_Event ev;
	while (SDL_PollEvent(&ev)) {
#if SDL_VERSION_ATLEAST(3, 0, 0)
		if (ev.type == SDL_EVENT_DROP_FILE && ev.drop.data) {
			opened.emplace_back(ev.drop.data);
		}
#else
		if (ev.type == SDL_DROPFILE && ev.drop.file) {
			opened.emplace_back(ev.drop.file);
			SDL_free(ev.drop.file);
		}
#endif
	}
	SDL_Quit();
	return opened;
}
#endif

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

	std::vector<std::string> initial_drops;
#if defined(__APPLE__) && SDL_VERSION_ATLEAST(2, 0, 0)
	static char vmdir_flag[] = "--vmdir";
	if (!want_launcher && forwarded_argv.size() == 1) {
		initial_drops = ProbeMacOsOpenFiles();
		if (initial_drops.size() == 1 &&
		    IsVmBundleDir(initial_drops[0].c_str()) &&
		    GetBundleAccessDeniedMessage(initial_drops[0]).empty()) {
			vmdir = initial_drops[0];
			forwarded_argv.push_back(vmdir_flag);
			forwarded_argv.push_back(vmdir.data());
		}
	}
#endif

	if (want_launcher || forwarded_argv.size() == 1) {
		return RunMacEmuLauncher(argc, argv, initial_drops);
	}

	if (vmdir.empty()) {
		fprintf(stderr, "ERROR: Chameleon requires a VM bundle (.b2vm / .sheepvm) or --launcher.\n\n");
		PrintChameleonUsage(argv[0]);
		return 1;
	}

	std::string denied = GetBundleAccessDeniedMessage(vmdir);
	if (!denied.empty()) {
		fprintf(stderr, "ERROR: %s\n", denied.c_str());
		return 1;
	}

	PrefsDocument prefs;
	prefs.LoadFromFile(ResolvePathInBundle(vmdir.c_str(), "prefs"));
	VmArch detected = DetectVmArch(vmdir, prefs.GetString("arch"), prefs.GetString("rom"));
	if (detected == VmArch::Unknown) {
		if (!initial_drops.empty()) {
			return RunMacEmuLauncher(argc, argv, initial_drops,
			                         "Cannot determine architecture for VM bundle '" + vmdir + "'.");
		}
		fprintf(stderr, "ERROR: cannot determine architecture for VM bundle '%s'.\n", vmdir.c_str());
		return 1;
	}

	forwarded_argv.push_back(NULL);
	int fwd_argc = static_cast<int>(forwarded_argv.size()) - 1;

	g_emu_arch = (detected == VmArch::PPC) ? EmuArch::PPC : EmuArch::M68k;
	if (g_emu_arch == EmuArch::PPC) {
		ss::RegisterRuntime(g_emu);
	} else {
		b2::RegisterRuntime(g_emu);
	}

	return g_emu.run_emulator(fwd_argc, forwarded_argv.data());
}
