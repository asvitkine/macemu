/*
 *  launcher_app.cpp - Unified Cross-Platform VM Launcher for Basilisk II & SheepShaver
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

#include "launcher_app.h"

#include "imgui.h"
#include "misc/cpp/imgui_stdlib.h"

#include <algorithm>
#include <cctype>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

static volatile std::sig_atomic_t g_sigint_requested = 0;

static void HandleLauncherSignal(int)
{
	g_sigint_requested = 1;
}

static const ImVec4 kErrorTextCol(0.95f, 0.42f, 0.42f, 1.0f);
static const ImVec4 kSuccessTextCol(0.38f, 0.82f, 0.52f, 1.0f);
static constexpr const char *kArchLabels[] = {"68k (Basilisk II)", "PowerPC (SheepShaver)"};

static std::string ToLowerStr(std::string s)
{
	std::transform(s.begin(), s.end(), s.begin(),
	               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

static std::string TrimPathInput(std::string s)
{
	auto trim_ws = [](std::string &str) {
		auto is_ws = [](unsigned char c) { return std::isspace(c) != 0; };
		auto first = std::find_if_not(str.begin(), str.end(), is_ws);
		auto last = std::find_if_not(str.rbegin(), str.rend(), is_ws).base();
		if (first >= last)
			str.clear();
		else
			str = std::string(first, last);
	};

	trim_ws(s);
	if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
		s = s.substr(1, s.size() - 2);
		trim_ws(s);
	}
#ifdef __APPLE__
	while (s.size() > 1 && (s.back() == '/' || s.back() == '\\'))
		s.pop_back();
	std::error_code ec;
	fs::path p(s);
	if (!s.empty() && fs::is_directory(p, ec) && ToLowerStr(p.extension().string()) == ".app") {
		fs::path inner = p / "Contents" / "MacOS" / p.stem();
		if (fs::is_regular_file(inner, ec))
			s = inner.string();
	}
#endif
	return s;
}

static bool ValidateBinaryPath(const std::string &raw_path, std::string *error_out = nullptr)
{
	std::string path = TrimPathInput(raw_path);
	if (path.empty())
		return true;

	std::error_code ec;
	fs::path p(path);
	if (!fs::exists(p, ec)) {
		if (error_out) *error_out = "File not found: " + path;
		return false;
	}
	if (fs::is_directory(p, ec)) {
		if (error_out) *error_out = "Path is a directory, not an executable: " + path;
		return false;
	}
	if (!fs::is_regular_file(p, ec)) {
		if (error_out) *error_out = "Path is not a regular executable file: " + path;
		return false;
	}
#ifndef _WIN32
	auto perms = fs::status(p, ec).permissions();
	if (!ec && (perms & (fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec)) == fs::perms::none) {
		if (error_out) *error_out = "File does not have execute permission: " + path;
		return false;
	}
#endif
	return true;
}

static std::string BundleDisplayName(const std::string &bundle_path)
{
	std::string p = bundle_path;
	while (p.size() > 1 && (p.back() == '/' || p.back() == '\\'))
		p.pop_back();
	fs::path fp(p);
	if (HasVmBundleExtension(p.c_str())) {
		std::string stem = fp.stem().string();
		if (!stem.empty())
			return stem;
	}
	std::string name = fp.filename().string();
	return name.empty() ? p : name;
}

static std::string DetectEmulatorBinary(const char *name)
{
	std::string base_dir = PlatformGetBasePath();
#ifdef _WIN32
	std::string exe = std::string(name) + ".exe";
#else
	std::string exe(name);
#endif
	std::vector<std::string> cands;
	if (!base_dir.empty()) {
		cands.push_back((fs::path(base_dir) / exe).string());
		cands.push_back((fs::path(base_dir) / ".." / exe).string());
#ifdef __APPLE__
		// Inside a macOS .app bundle, SDL_GetBasePath() returns Contents/Resources/
		cands.push_back((fs::path(base_dir) / ".." / "MacOS" / exe).string());
#endif
		cands.push_back((fs::path(base_dir) / (std::string(name) + ".app/Contents/MacOS/" + name)).string());
	}
#ifdef __APPLE__
	cands.push_back(std::string("/Applications/") + name + ".app/Contents/MacOS/" + name);
#endif
	cands.push_back(std::string("/usr/local/bin/") + name);
	cands.push_back(std::string("/usr/bin/") + name);

	std::error_code ec;
	for (const auto &c : cands) {
		fs::path p(c);
		if (fs::is_regular_file(p, ec))
			return fs::weakly_canonical(p, ec).string();
	}
	return {};
}

#if !defined(__APPLE__) && !defined(_WIN32)
static std::string FilePathToFileUrl(const std::string &path)
{
	std::string normalized = path;
	std::replace(normalized.begin(), normalized.end(), '\\', '/');

	std::string url = "file://";
	if (!normalized.empty() && normalized[0] != '/')
		url.push_back('/');

	static const char kHex[] = "0123456789ABCDEF";
	for (unsigned char c : normalized) {
		const bool unreserved =
			(c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
			c == '-' || c == '_' || c == '.' || c == '~' || c == '/' || c == ':';
		if (unreserved) {
			url.push_back(static_cast<char>(c));
		} else {
			url.push_back('%');
			url.push_back(kHex[(c >> 4) & 0xF]);
			url.push_back(kHex[c & 0xF]);
		}
	}
	return url;
}
#endif

static bool BeginCenteredModal(const char *title, bool &open_flag, float width)
{
	if (open_flag) {
		ImGui::OpenPopup(title);
		open_flag = false;
	}
	ImVec2 center = ImGui::GetMainViewport()->GetCenter();
	ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Appearing);
	return ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize);
}

static void DrawErrorText(const std::string &err)
{
	if (err.empty())
		return;
	ImGui::Spacing();
	ImGui::PushStyleColor(ImGuiCol_Text, kErrorTextCol);
	ImGui::TextWrapped("%s", err.c_str());
	ImGui::PopStyleColor();
}

static bool DrawStyledButton(const char *label, ImVec2 size,
                             ImVec4 bg, ImVec4 hovered, ImVec4 active)
{
	ImGui::PushStyleColor(ImGuiCol_Button, bg);
	ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hovered);
	ImGui::PushStyleColor(ImGuiCol_ButtonActive, active);
	ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
	bool clicked = ImGui::Button(label, size);
	ImGui::PopStyleColor(4);
	return clicked;
}

static bool DrawPrimaryButton(const char *label, ImVec2 size)
{
	return DrawStyledButton(label, size,
	                        ImVec4(0.18f, 0.49f, 0.88f, 1.0f),
	                        ImVec4(0.24f, 0.56f, 0.96f, 1.0f),
	                        ImVec4(0.14f, 0.41f, 0.78f, 1.0f));
}

static bool DrawDangerButton(const char *label, ImVec2 size)
{
	return DrawStyledButton(label, size,
	                        ImVec4(0.78f, 0.22f, 0.22f, 1.0f),
	                        ImVec4(0.88f, 0.28f, 0.28f, 1.0f),
	                        ImVec4(0.65f, 0.16f, 0.16f, 1.0f));
}

static bool IsValidBundleName(const std::string &trimmed)
{
	return !trimmed.empty() && trimmed != "." && trimmed != ".." &&
	       trimmed.find('/') == std::string::npos &&
	       trimmed.find('\\') == std::string::npos;
}

static void BeginTransparentChild(const char *id, ImVec2 size)
{
	ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
	ImGui::BeginChild(id, size, ImGuiChildFlags_None,
	                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
	ImGui::PopStyleColor();
}

LauncherApp::LauncherApp() = default;
LauncherApp::~LauncherApp() = default;

std::string LauncherApp::GetConfigPath() const
{
	std::string pref_dir = PlatformGetPrefPath("macemu", "Launcher");
	if (!pref_dir.empty())
		return (fs::path(pref_dir) / "launcher.cfg").string();
	return "macemu_launcher.cfg";
}

void LauncherApp::AutoDetectBinaries()
{
	if (basilisk_bin_.empty())
		basilisk_bin_ = DetectEmulatorBinary("BasiliskII");
	if (sheepshaver_bin_.empty())
		sheepshaver_bin_ = DetectEmulatorBinary("SheepShaver");
}

void LauncherApp::LoadConfig()
{
	std::ifstream f(GetConfigPath());
	if (!f)
		return;

	std::string line;
	while (std::getline(f, line)) {
		while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
			line.pop_back();
		if (line.empty() || line[0] == '#')
			continue;

		size_t sp = line.find(' ');
		if (sp == std::string::npos)
			continue;
		std::string key = line.substr(0, sp);
		std::string val = line.substr(sp + 1);

		if (key == "basilisk_bin")
			basilisk_bin_ = TrimPathInput(val);
		else if (key == "sheepshaver_bin")
			sheepshaver_bin_ = TrimPathInput(val);
		else if (key == "theme")
			backend_.ApplyTheme(val == "light" ? ImGuiTheme::Light : ImGuiTheme::Dark);
		else if (key == "vm" && !val.empty())
			AddVmBundle(val, false);
	}
}

static std::string SanitizeConfigValue(std::string s)
{
	s.erase(std::remove_if(s.begin(), s.end(),
	                       [](char c) { return c == '\n' || c == '\r'; }),
	        s.end());
	return s;
}

void LauncherApp::SaveConfig() const
{
	std::string cfg_path = GetConfigPath();
	std::error_code ec;
	fs::path p(cfg_path);
	if (p.has_parent_path())
		fs::create_directories(p.parent_path(), ec);

	fs::path tmp_path = p;
	tmp_path += ".tmp";
	{
		std::ofstream f(tmp_path, std::ios::trunc);
		if (!f)
			return;

		f << "theme " << (backend_.GetTheme() == ImGuiTheme::Light ? "light" : "dark") << "\n";
		if (!basilisk_bin_.empty())
			f << "basilisk_bin " << SanitizeConfigValue(basilisk_bin_) << "\n";
		if (!sheepshaver_bin_.empty())
			f << "sheepshaver_bin " << SanitizeConfigValue(sheepshaver_bin_) << "\n";
		for (const auto &vm : vms_)
			f << "vm " << SanitizeConfigValue(vm.bundle_path) << "\n";
		f.flush();
		if (!f)
			return;
	}
	fs::rename(tmp_path, p, ec);
	if (ec) {
		// Fallback on platforms where rename over existing file may fail
		fs::copy_file(tmp_path, p, fs::copy_options::overwrite_existing, ec);
		fs::remove(tmp_path, ec);
	}
}

void LauncherApp::RefreshVmMetadata(VmEntry &vm)
{
	vm.display_name = BundleDisplayName(vm.bundle_path);
	std::error_code ec;
	vm.missing = !fs::is_directory(vm.bundle_path, ec);
	if (!vm.prefs)
		vm.prefs = std::make_shared<PrefsDocument>();
	if (!vm.loaded && !vm.missing) {
		fs::path prefs_file = fs::path(vm.bundle_path) / "prefs";
		if (!vm.prefs->LoadFromFile(prefs_file.string())) {
			VmArch guessed = DetectVmArch(vm.bundle_path, "", "");
			vm.prefs->PopulateDefaults(guessed == VmArch::Unknown ? VmArch::PPC : guessed);
		}
		vm.loaded = true;
	}
	VmArch detected = DetectVmArch(vm.bundle_path,
	                               vm.prefs->GetString("arch"),
	                               vm.prefs->GetString("rom"));
	vm.arch = (detected != VmArch::Unknown) ? detected : VmArch::PPC;
}

void LauncherApp::AddVmBundle(const std::string &path, bool select_after)
{
	if (path.empty())
		return;

	std::string norm = CanonicalizeVmDir(path.c_str());
	if (norm.empty())
		return;

	for (int i = 0; i < static_cast<int>(vms_.size()); ++i) {
		if (vms_[i].bundle_path == norm) {
			if (select_after)
				SelectVm(i);
			return;
		}
	}

	VmEntry entry;
	entry.bundle_path = norm;
	RefreshVmMetadata(entry);
	vms_.push_back(std::move(entry));
	if (select_after)
		SelectVm(static_cast<int>(vms_.size()) - 1);
}

static bool IsLegacyPrefsFilename(const std::string &name, VmArch *hint_arch = nullptr)
{
	std::string lc = ToLowerStr(name);
	if (lc == "basiliskii_prefs" || lc == ".basilisk_ii_prefs" || lc == "basilisk_ii_prefs") {
		if (hint_arch) *hint_arch = VmArch::M68k;
		return true;
	}
	if (lc == "sheepshaver_prefs" || lc == ".sheepshaver_prefs") {
		if (hint_arch) *hint_arch = VmArch::PPC;
		return true;
	}
	return false;
}

static bool IsDiskImageExt(const std::string &ext_lc)
{
	return ext_lc == ".dsk" || ext_lc == ".img" || ext_lc == ".hfv" ||
	       ext_lc == ".hda" || ext_lc == ".hdv" || ext_lc == ".raw" || ext_lc == ".dmg";
}

static bool IsCdromImageExt(const std::string &ext_lc)
{
	return ext_lc == ".iso" || ext_lc == ".toast" || ext_lc == ".cdr" || ext_lc == ".cue";
}

static bool IsRomCandidateFile(const fs::path &p)
{
	std::string name_lc = ToLowerStr(p.filename().string());
	std::string ext_lc = ToLowerStr(p.extension().string());
	if (ext_lc == ".rom")
		return true;
	if (name_lc == "rom" || name_lc == "mac os rom" || name_lc == "macos rom" || name_lc == "newworld86.rom")
		return true;
	return false;
}

static std::string NormalizeImportedPath(const fs::path &src_dir, const std::string &raw, bool allow_ro_star)
{
	if (raw.empty())
		return raw;
	std::string prefix;
	std::string val = raw;
	if (allow_ro_star && !val.empty() && val[0] == '*') {
		prefix = "*";
		val.erase(0, 1);
	}
	while (!val.empty() && (val.back() == '\r' || val.back() == '\n' || val.back() == ' ' || val.back() == '\t'))
		val.pop_back();
	if (val.empty())
		return raw;

	// Normalize Windows backslashes to forward slashes
	for (char &c : val) {
		if (c == '\\')
			c = '/';
	}
	if (val.size() >= 2 && val[0] == '.' && val[1] == '/')
		val.erase(0, 2);

	std::error_code ec;
	fs::path p(val);
	if (p.is_absolute() && fs::exists(p, ec))
		return prefix + val;
	if (!p.is_absolute() && fs::exists(src_dir / p, ec))
		return prefix + val;

	// Stale or Windows drive-letter path (e.g. C:/.../Quadra.rom): search src_dir and immediate subdirs by filename
	size_t slash = val.find_last_of('/');
	std::string base = (slash != std::string::npos) ? val.substr(slash + 1) : val;
	std::string base_lc = ToLowerStr(base);
	if (!base_lc.empty() && fs::is_directory(src_dir, ec)) {
		// Check direct child first
		for (const auto &entry : fs::directory_iterator(src_dir, ec)) {
			if (entry.is_regular_file(ec) && ToLowerStr(entry.path().filename().string()) == base_lc)
				return prefix + entry.path().filename().string();
		}
		// Check one level of subdirectories (e.g. ROM/, Disks/)
		for (const auto &entry : fs::directory_iterator(src_dir, ec)) {
			if (!entry.is_directory(ec))
				continue;
			for (const auto &sub : fs::directory_iterator(entry.path(), ec)) {
				if (sub.is_regular_file(ec) && ToLowerStr(sub.path().filename().string()) == base_lc) {
					fs::path rel = fs::relative(sub.path(), src_dir, ec);
					if (!ec)
						return prefix + rel.generic_string();
				}
			}
		}
	}
	return prefix + val;
}

template <typename Fn>
static void TransformPrefsPaths(PrefsDocument &doc, Fn &&fn)
{
	for (const char *key : {"rom", "keycodefile"}) {
		std::string cur = doc.GetString(key);
		if (!cur.empty()) {
			std::string updated = fn(cur, false);
			if (updated != cur)
				doc.SetString(key, updated);
		}
	}
	for (const char *key : {"disk", "cdrom"}) {
		auto items = doc.GetStrings(key);
		bool changed = false;
		const bool allow_ro = (std::strcmp(key, "disk") == 0);
		for (auto &item : items) {
			std::string updated = fn(item, allow_ro);
			if (updated != item) {
				item = std::move(updated);
				changed = true;
			}
		}
		if (changed)
			doc.SetStrings(key, items);
	}
}

static void NormalizeImportedPrefsPaths(PrefsDocument &doc, const fs::path &src_dir)
{
	TransformPrefsPaths(doc, [&](const std::string &raw, bool allow_ro_star) {
		return NormalizeImportedPath(src_dir, raw, allow_ro_star);
	});
}

static void ResolveRelativePrefsPathsToAbsolute(PrefsDocument &doc, const fs::path &src_dir)
{
	TransformPrefsPaths(doc, [&](const std::string &raw, bool allow_ro_star) -> std::string {
		if (raw.empty())
			return raw;
		std::string prefix;
		std::string val = raw;
		if (allow_ro_star && val[0] == '*') {
			prefix = "*";
			val.erase(0, 1);
		}
		if (val.empty() || fs::path(val).is_absolute())
			return raw;
		std::error_code ec;
		fs::path abs = fs::weakly_canonical(src_dir / val, ec);
		if (ec || abs.empty())
			abs = (src_dir / val).lexically_normal();
		return prefix + abs.string();
	});
}

void LauncherApp::ImportVmBundle(const std::string &path)
{
	std::error_code ec;
	fs::path p(path);
	fs::path abs_p = fs::absolute(p, ec);
	if (!ec && !abs_p.empty())
		p = abs_p;

	// 1. Direct VM bundle (.macvm / .sheepvm / .b2vm / folder with "prefs")
	if (IsVmBundleDir(p.string().c_str())) {
		AddVmBundle(p.string(), true);
		SaveConfig();
		SetStatus("Imported VM: " + BundleDisplayName(p.string()));
		return;
	}

	// 2. User picked/dropped a prefs file directly (prefs, BasiliskII_prefs, .basilisk_ii_prefs, etc.)
	if (fs::is_regular_file(p, ec)) {
		std::string fname = p.filename().string();
		VmArch hint_arch = VmArch::Unknown;
		if (fname == "prefs") {
			std::string dir = p.parent_path().string();
			if (IsVmBundleDir(dir.c_str())) {
				AddVmBundle(dir, true);
				SaveConfig();
				SetStatus("Imported VM: " + BundleDisplayName(dir));
				return;
			}
		} else if (IsLegacyPrefsFilename(fname, &hint_arch)) {
			fs::path src_dir = p.parent_path();
			PrefsDocument doc;
			if (!doc.LoadFromFile(p.string())) {
				SetStatus("Could not read prefs file: " + path, true);
				return;
			}
			NormalizeImportedPrefsPaths(doc, src_dir);
			VmArch arch = DetectVmArch(src_dir.string(), doc.GetString("arch"), doc.GetString("rom"));
			if (arch == VmArch::Unknown)
				arch = (hint_arch != VmArch::Unknown) ? hint_arch : VmArch::M68k;
			doc.SetString("arch", VmArchToPrefString(arch));

			// Avoid writing a loose 'prefs' file directly into $HOME / %USERPROFILE%
			// or overwriting an existing 'prefs' file; create a clean .macvm bundle instead.
#ifdef _WIN32
			const char *home_env = std::getenv("USERPROFILE");
#else
			const char *home_env = std::getenv("HOME");
#endif
			fs::path home_path = home_env ? fs::weakly_canonical(fs::path(home_env), ec) : fs::path();
			fs::path canon_src = fs::weakly_canonical(src_dir, ec);
			const bool is_home_dir = (!home_path.empty() && canon_src == home_path);
			const bool has_existing_prefs = fs::exists(src_dir / "prefs", ec);
			if (is_home_dir || has_existing_prefs) {
				ResolveRelativePrefsPathsToAbsolute(doc, src_dir);
				std::string base_name = (arch == VmArch::M68k) ? "BasiliskII_Imported" : "SheepShaver_Imported";
				fs::path parent = fs::path(new_vm_parent_dir_.empty() ? src_dir.string() : new_vm_parent_dir_);
				fs::path bundle = parent / (base_name + ".macvm");
				for (int n = 2; fs::exists(bundle, ec) && n < 100; ++n)
					bundle = parent / (base_name + "_" + std::to_string(n) + ".macvm");
				if (!fs::create_directories(bundle, ec)) {
					SetStatus("Failed to create bundle directory: " + bundle.string(), true);
					return;
				}
				if (!doc.SaveToFile((bundle / "prefs").string())) {
					fs::remove_all(bundle, ec);
					SetStatus("Failed to save prefs into " + bundle.string(), true);
					return;
				}
				AddVmBundle(bundle.string(), true);
				SaveConfig();
				SetStatus("Imported " + fname + " into " + bundle.filename().string() + ".");
				return;
			}

			if (!doc.SaveToFile((src_dir / "prefs").string())) {
				SetStatus("Failed to write prefs file in " + src_dir.string(), true);
				return;
			}
			AddVmBundle(src_dir.string(), true);
			SaveConfig();
			SetStatus("Imported " + std::string(VmArchDisplayName(arch)) + " setup: " + BundleDisplayName(src_dir.string()));
			return;
		}
		SetStatus("Not a valid VM bundle or prefs file: " + path, true);
		return;
	}

	// 3. Plain folder: check for a legacy prefs file inside it first
	if (!fs::is_directory(p, ec)) {
		SetStatus("Not a valid VM bundle: " + path, true);
		return;
	}

	for (const auto &entry : fs::directory_iterator(p, ec)) {
		if (!entry.is_regular_file(ec))
			continue;
		VmArch hint_arch = VmArch::Unknown;
		if (IsLegacyPrefsFilename(entry.path().filename().string(), &hint_arch)) {
			ImportVmBundle(entry.path().string());
			return;
		}
	}

	// 4. Plain folder with no prefs file: auto-discover ROM, disks, CD-ROMs, and keycodes
	std::vector<fs::path> files;
	for (const auto &entry : fs::directory_iterator(p, ec)) {
		if (entry.is_regular_file(ec))
			files.push_back(entry.path());
	}
	std::sort(files.begin(), files.end());

	std::string found_rom;
	VmArch rom_arch = VmArch::Unknown;
	std::vector<std::string> found_disks;
	std::vector<std::string> found_cdroms;
	std::string found_keycodes;

	for (const auto &fp : files) {
		std::string fname = fp.filename().string();
		std::string name_lc = ToLowerStr(fname);
		std::string ext_lc = ToLowerStr(fp.extension().string());

		if (found_rom.empty() && IsRomCandidateFile(fp)) {
			RomInspection info = InspectRomFile(fp.string());
			if (info.readable) {
				found_rom = fname;
				rom_arch = info.detected_arch;
				continue;
			}
		}
		if (IsDiskImageExt(ext_lc)) {
			found_disks.push_back(fname);
		} else if (IsCdromImageExt(ext_lc)) {
			found_cdroms.push_back(fname);
		} else if (found_keycodes.empty() && (name_lc == "keycodes" || name_lc == "basiliskii_keycodes")) {
			found_keycodes = fname;
		}
	}

	if (found_rom.empty() && found_disks.empty() && found_cdroms.empty()) {
		SetStatus("No VM prefs, ROM, or disk images found in: " + path, true);
		return;
	}

	VmArch arch = rom_arch;
	if (arch == VmArch::Unknown) {
		std::string dir_lc = ToLowerStr(p.filename().string());
		if (dir_lc.find("sheep") != std::string::npos || dir_lc.find("ppc") != std::string::npos ||
		    dir_lc.find("os9") != std::string::npos || dir_lc.find("os 9") != std::string::npos)
			arch = VmArch::PPC;
		else
			arch = VmArch::M68k;
	}

	PrefsDocument doc;
	doc.PopulateDefaults(arch);
	if (!found_rom.empty())
		doc.SetString("rom", found_rom);
	if (!found_disks.empty())
		doc.SetStrings("disk", found_disks);
	if (!found_cdroms.empty())
		doc.SetStrings("cdrom", found_cdroms);
	if (!found_keycodes.empty()) {
		doc.SetBool("keycodes", true);
		doc.SetString("keycodefile", found_keycodes);
	}

	if (!doc.SaveToFile((p / "prefs").string())) {
		SetStatus("Failed to create prefs in: " + path, true);
		return;
	}

	AddVmBundle(p.string(), true);
	SaveConfig();
	SetStatus("Auto-imported " + std::string(VmArchDisplayName(arch)) + " folder '" +
	          BundleDisplayName(p.string()) + "' (" +
	          (found_rom.empty() ? "no ROM" : "1 ROM") + ", " +
	          std::to_string(found_disks.size()) + " disk(s)).");
}

void LauncherApp::SelectVm(int index)
{
	if (index < 0 || index >= static_cast<int>(vms_.size())) {
		selected_idx_ = -1;
		return;
	}
	if (selected_idx_ != index) {
		selected_idx_ = index;
		prefs_panel_.ResetTransientState();
		RefreshVmMetadata(vms_[selected_idx_]);
	}
}

bool LauncherApp::SaveVmPrefs(VmEntry &vm)
{
	std::error_code ec;
	if (!fs::is_directory(vm.bundle_path, ec)) {
		vm.missing = true;
		SetStatus("Cannot save: VM bundle folder is missing (" + vm.bundle_path + ").", true);
		return false;
	}
	vm.missing = false;
	vm.prefs->SetString("arch", VmArchToPrefString(vm.arch));
	fs::path prefs_file = fs::path(vm.bundle_path) / "prefs";
	if (!vm.prefs->SaveToFile(prefs_file.string())) {
		SetStatus("Failed to save prefs to " + prefs_file.string(), true);
		return false;
	}
	vm.prefs->ClearDirty();
	SetStatus("Saved " + vm.display_name + " settings.");
	return true;
}

static constexpr size_t kMaxVmLogBytes = 65536;

static void AppendVmLog(std::string &log, const std::string &chunk)
{
	if (chunk.empty())
		return;
	log += chunk;
	if (log.size() > kMaxVmLogBytes) {
		size_t cut = log.size() - kMaxVmLogBytes;
		size_t nl = log.find('\n', cut);
		if (nl != std::string::npos && nl + 1 < log.size())
			cut = nl + 1;
		log.erase(0, cut);
	}
}

static std::string ExtractLastErrorLine(const std::string &log)
{
	std::string best;
	size_t pos = 0;
	while (pos < log.size()) {
		size_t nl = log.find('\n', pos);
		if (nl == std::string::npos)
			nl = log.size();
		std::string line = log.substr(pos, nl - pos);
		while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
			line.pop_back();
		if (!line.empty() && line[0] != '$') {
			if (line.find("ERROR:") != std::string::npos ||
			    line.find("FATAL:") != std::string::npos ||
			    line.find("Unsupported ") != std::string::npos ||
			    line.find("Cannot ") != std::string::npos ||
			    line.find("Failed to ") != std::string::npos ||
			    line.find("dyld") != std::string::npos ||
			    line.find("SIGSEGV") != std::string::npos) {
				best = line;
			}
		}
		pos = nl + 1;
	}
	return best;
}

void LauncherApp::LaunchVm(VmEntry &vm)
{
	if (vm.process.IsRunning()) {
		SetStatus(vm.display_name + " is already running.", false);
		return;
	}

	std::error_code ec;
	if (!fs::is_directory(vm.bundle_path, ec)) {
		vm.missing = true;
		SetStatus("Cannot launch: VM bundle cannot be found on disk.", true);
		return;
	}
	vm.missing = false;

	if (vm.prefs->IsDirty() && !SaveVmPrefs(vm))
		return;

	const std::string &bin = (vm.arch == VmArch::M68k) ? basilisk_bin_ : sheepshaver_bin_;
	std::string err;
	if (bin.empty() || !ValidateBinaryPath(bin, &err)) {
		SetStatus(bin.empty()
		          ? (std::string("No binary configured for ") + VmArchDisplayName(vm.arch) + ". Click 'Paths...' to configure.")
		          : err, true);
		open_paths_modal_ = true;
		return;
	}

	vm.output_log.clear();
	vm.last_exit_error = false;
	vm.output_log = "$ \"" + bin + "\" --nogui true \"" + vm.bundle_path + "\"\n";

	if (!vm.process.Spawn({bin, "--nogui", "true", vm.bundle_path}, &err)) {
		vm.last_exit_error = true;
		AppendVmLog(vm.output_log, "Failed to spawn process: " + err + "\n");
		SetStatus("Failed to launch " + vm.display_name + ": " + err, true);
		return;
	}
	SetStatus("Launched " + vm.display_name + " (" + VmArchDisplayName(vm.arch) + ").");
}

void LauncherApp::StopVm(VmEntry &vm)
{
	if (!vm.process.IsRunning())
		return;
	vm.process.Terminate();
	SetStatus("Sent stop signal to " + vm.display_name + ".");
}

void LauncherApp::PollRunningProcesses()
{
	for (auto &vm : vms_) {
		if (!vm.process.IsRunning())
			continue;
		AppendVmLog(vm.output_log, vm.process.ReadOutput());
		int exit_code = 0;
		std::string final_out;
		if (vm.process.PollExited(&exit_code, &final_out)) {
			AppendVmLog(vm.output_log, final_out);
			if (!vm.output_log.empty() && vm.output_log.back() != '\n')
				vm.output_log.push_back('\n');
			AppendVmLog(vm.output_log, "[Process exited with code " + std::to_string(exit_code) + "]\n");

			std::string err_line = ExtractLastErrorLine(vm.output_log);
			if (exit_code != 0 || !err_line.empty()) {
				vm.last_exit_error = true;
				std::string summary = !err_line.empty()
					? err_line
					: ("exited with code " + std::to_string(exit_code));
				SetStatus(vm.display_name + ": " + summary + " (click Log for details)", true);
			} else {
				SetStatus(vm.display_name + " exited.");
			}
		}
	}
}

void LauncherApp::RevealInFileManager(const std::string &path)
{
	std::error_code ec;
	if (!fs::exists(path, ec)) {
		SetStatus("Cannot reveal: path no longer exists on disk.", true);
		return;
	}
#ifdef __APPLE__
	// Use 'open -R' detached so .sheepvm/.macvm packages are highlighted in Finder without zombies
	VmProcess::SpawnDetached({"/usr/bin/open", "-R", path});
#elif defined(_WIN32)
	PlatformRevealPathWindows(path);
#else
	fs::path parent = fs::path(path).parent_path();
	PlatformOpenUrl(FilePathToFileUrl(parent.empty() ? path : parent.string()));
#endif
}

bool LauncherApp::HasUnsavedChanges() const
{
	for (const auto &vm : vms_) {
		if (!vm.missing && vm.prefs && vm.prefs->IsDirty())
			return true;
	}
	return false;
}

void LauncherApp::HandleDroppedPath(const std::string &path)
{
	std::error_code ec;
	fs::path p(path);

	// Directories (VM bundles, downloaded setups with BasiliskII_prefs, or raw ROM+disk folders)
	if (fs::is_directory(p, ec)) {
		ImportVmBundle(path);
		return;
	}

	// Legacy or standard prefs files dropped directly
	if (fs::is_regular_file(p, ec)) {
		std::string fname = p.filename().string();
		if (fname == "prefs" || IsLegacyPrefsFilename(fname)) {
			ImportVmBundle(path);
			return;
		}
	}

	// If a VM is selected and not running, attach dropped disk/CD/ROM images directly
	if (selected_idx_ >= 0 && selected_idx_ < static_cast<int>(vms_.size())) {
		auto &vm = vms_[selected_idx_];
		if (!vm.missing && !vm.process.IsRunning()) {
			std::string ext = ToLowerStr(p.extension().string());
			if (IsDiskImageExt(ext)) {
				std::string rel = MakeRelativeToBundle(vm.bundle_path, path);
				auto disks = vm.prefs->GetStrings("disk");
				bool dup = false;
				for (const auto &existing : disks) {
					std::string stripped = (!existing.empty() && existing[0] == '*') ? existing.substr(1) : existing;
					if (stripped == rel) {
						dup = true;
						break;
					}
				}
				if (!dup) {
					disks.push_back(rel);
					vm.prefs->SetStrings("disk", disks);
					SetStatus("Attached disk to " + vm.display_name + ": " + rel);
				}
				return;
			}
			if (IsCdromImageExt(ext)) {
				std::string rel = MakeRelativeToBundle(vm.bundle_path, path);
				auto cds = vm.prefs->GetStrings("cdrom");
				if (std::find(cds.begin(), cds.end(), rel) == cds.end()) {
					cds.push_back(rel);
					vm.prefs->SetStrings("cdrom", cds);
					SetStatus("Attached CD-ROM to " + vm.display_name + ": " + rel);
				}
				return;
			}
			if (IsRomCandidateFile(p)) {
				std::string rel = MakeRelativeToBundle(vm.bundle_path, path);
				vm.prefs->SetString("rom", rel);
				SetStatus("Set ROM for " + vm.display_name + ": " + rel);
				return;
			}
		}
	}

	ImportVmBundle(path);
}

void LauncherApp::SetStatus(const std::string &msg, bool is_error)
{
	status_msg_ = msg;
	status_is_error_ = is_error;
	status_until_ = ImGui::GetTime() + 5.0;
}

int LauncherApp::Run(int argc, char **argv)
{
	ImGuiBackendConfig cfg;
	cfg.title = "MacEmu Launcher - Basilisk II & SheepShaver";
	cfg.width = 1120;
	cfg.height = 700;
	cfg.min_width = 860;
	cfg.min_height = 540;
	cfg.ini_filename = nullptr;

	if (!backend_.Init(cfg))
		return 1;

	g_sigint_requested = 0;
	std::signal(SIGINT, HandleLauncherSignal);
	std::signal(SIGTERM, HandleLauncherSignal);

	LoadConfig();
	AutoDetectBinaries();

	for (int i = 1; i < argc; ++i) {
		if (IsVmBundleDir(argv[i]))
			AddVmBundle(argv[i], true);
	}
	if (selected_idx_ < 0 && !vms_.empty())
		SelectVm(0);

	new_vm_parent_dir_ = PlatformGetDocumentsDir();

	while (!quit_confirmed_ && !g_sigint_requested) {
		if (!backend_.PollEvents()) {
			if (HasUnsavedChanges()) {
				open_quit_modal_ = true;
			} else {
				break;
			}
		}

		for (const auto &dropped : backend_.TakeDroppedPaths())
			HandleDroppedPath(dropped);

		dialogs_.PumpCallbacks();
		PollRunningProcesses();

		backend_.BeginFrame();
		DrawUi();
		backend_.EndFrame();
	}

	SaveConfig();
	for (auto &vm : vms_)
		vm.process.Close();
	backend_.Shutdown();
	return 0;
}

void LauncherApp::DrawUi()
{
	const ImGuiViewport *vp = ImGui::GetMainViewport();
	ImGui::SetNextWindowPos(vp->WorkPos);
	ImGui::SetNextWindowSize(vp->WorkSize);
	ImGuiWindowFlags root_flags =
		ImGuiWindowFlags_NoDecoration |
		ImGuiWindowFlags_NoMove |
		ImGuiWindowFlags_NoResize |
		ImGuiWindowFlags_NoBringToFrontOnFocus;

	ImGui::Begin("##LauncherRoot", nullptr, root_flags);

	const float lib_w = 250.0f;
	ImGui::BeginChild("##VmLibraryPane", ImVec2(lib_w, 0.0f), ImGuiChildFlags_Borders,
	                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
	DrawVmLibraryPane();
	ImGui::EndChild();

	ImGui::SameLine();

	BeginTransparentChild("##VmWorkspacePane", ImVec2(0.0f, 0.0f));
	DrawVmWorkspacePane();
	ImGui::EndChild();

	ImGui::End();

	// Global keyboard shortcuts when no popup/text input is active
	const ImGuiIO &io = ImGui::GetIO();
	const bool mod = io.KeySuper || io.KeyCtrl;
	if (!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
		if (mod && ImGui::IsKeyPressed(ImGuiKey_N, false)) {
			new_vm_error_.clear();
			open_new_vm_modal_ = true;
		}
		if (mod && ImGui::IsKeyPressed(ImGuiKey_S, false) &&
		    selected_idx_ >= 0 && selected_idx_ < static_cast<int>(vms_.size())) {
			auto &vm = vms_[selected_idx_];
			if (!vm.missing && !vm.process.IsRunning() && vm.prefs->IsDirty())
				SaveVmPrefs(vm);
		}
		if (!io.WantTextInput &&
		    (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false)) &&
		    selected_idx_ >= 0 && selected_idx_ < static_cast<int>(vms_.size())) {
			if (!vms_[selected_idx_].process.IsRunning()) {
				remove_vm_idx_ = selected_idx_;
				open_remove_modal_ = true;
			}
		}
	}

	DrawNewVmModal();
	DrawPathsModal();
	DrawRenameModal();
	DrawRemoveConfirmModal();
	DrawQuitConfirmModal();
	DrawLogModal();
}

void LauncherApp::DrawVmLibraryPane()
{
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted("Virtual Machines");
	const float paths_btn_w = ImGui::CalcTextSize("Paths...").x + ImGui::GetStyle().FramePadding.x * 2.0f;
	ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - paths_btn_w);
	if (ImGui::SmallButton("Paths..."))
		open_paths_modal_ = true;

	ImGui::Spacing();
	ImGui::SetNextItemWidth(-1.0f);
	ImGui::InputTextWithHint("##VmFilter", "Filter VMs...", &search_filter_);
	ImGui::Spacing();

	const float footer_h = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y + 4.0f;
	ImGui::BeginChild("##VmListScroll", ImVec2(0.0f, -footer_h), ImGuiChildFlags_None);

	const std::string filter_lc = ToLowerStr(search_filter_);
	int swap_a = -1, swap_b = -1;

	ImDrawList *dl = ImGui::GetWindowDrawList();
	for (int i = 0; i < static_cast<int>(vms_.size()); ++i) {
		auto &vm = vms_[i];
		if (!filter_lc.empty() && ToLowerStr(vm.display_name).find(filter_lc) == std::string::npos)
			continue;

		ImGui::PushID(i);
		const bool selected = (selected_idx_ == i);
		const bool is_running = vm.process.IsRunning();
		ImVec2 pos = ImGui::GetCursorScreenPos();
		float avail_w = ImGui::GetContentRegionAvail().x;
		float row_h = 44.0f;

		if (selected) {
			ImGui::PushStyleColor(ImGuiCol_Header, ImGui::GetStyleColorVec4(ImGuiCol_TabSelected));
			ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImGui::GetStyleColorVec4(ImGuiCol_TabSelected));
		}

		if (ImGui::Selectable("##vm_row", selected, 0, ImVec2(avail_w, row_h)))
			SelectVm(i);

		if (selected)
			ImGui::PopStyleColor(2);

		if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0) && !vm.missing)
			LaunchVm(vm);

		if (ImGui::BeginPopupContextItem("##vm_ctx")) {
			if (!is_running) {
				if (ImGui::MenuItem("Launch Virtual Machine", nullptr, false, !vm.missing))
					LaunchVm(vm);
			} else {
				if (ImGui::MenuItem("Stop Virtual Machine"))
					StopVm(vm);
			}
			ImGui::Separator();
			if (ImGui::MenuItem("Rename...", nullptr, false, !is_running && !vm.missing)) {
				rename_vm_idx_ = i;
				rename_input_ = vm.display_name;
				rename_error_.clear();
				open_rename_modal_ = true;
			}
			if (ImGui::MenuItem("View Output Log...")) {
				log_vm_idx_ = i;
				open_log_modal_ = true;
			}
			if (ImGui::MenuItem("Reveal in File Manager", nullptr, false, !vm.missing))
				RevealInFileManager(vm.bundle_path);
			if (ImGui::MenuItem("Copy Bundle Path")) {
				ImGui::SetClipboardText(vm.bundle_path.c_str());
				SetStatus("Copied bundle path to clipboard.");
			}
			ImGui::Separator();
			if (ImGui::MenuItem("Move Up", nullptr, false, i > 0)) {
				swap_a = i;
				swap_b = i - 1;
			}
			if (ImGui::MenuItem("Move Down", nullptr, false, i + 1 < static_cast<int>(vms_.size()))) {
				swap_a = i;
				swap_b = i + 1;
			}
			ImGui::Separator();
			if (ImGui::MenuItem("Remove from List...", nullptr, false, !is_running)) {
				remove_vm_idx_ = i;
				open_remove_modal_ = true;
			}
			ImGui::EndPopup();
		}

		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", vm.bundle_path.c_str());

		const bool is_68k = (vm.arch == VmArch::M68k);
		ImU32 text_col = selected ? IM_COL32(255, 255, 255, 255) : ImGui::GetColorU32(ImGuiCol_Text);
		ImU32 sub_col  = selected ? IM_COL32(225, 236, 255, 220) : ImGui::GetColorU32(ImGuiCol_TextDisabled);

		std::string title = vm.display_name + (vm.prefs->IsDirty() ? " *" : "");
		dl->AddText(ImVec2(pos.x + 10.0f, pos.y + 5.0f), text_col, title.c_str());

		const char *arch_tag = is_68k ? "68K" : "PPC";
		ImVec2 tag_sz = ImGui::CalcTextSize(arch_tag);
		const float pill_w = tag_sz.x + 12.0f;
		const float pill_h = tag_sz.y + 2.0f;
		ImVec2 pill_min(pos.x + 10.0f, pos.y + 23.0f);
		ImVec2 pill_max(pill_min.x + pill_w, pill_min.y + pill_h);
		ImU32 pill_bg = selected
			? IM_COL32(255, 255, 255, 48)
			: (is_68k ? IM_COL32(48, 118, 200, 220) : IM_COL32(132, 74, 184, 220));
		dl->AddRectFilled(pill_min, pill_max, pill_bg, 3.5f);
		if (selected)
			dl->AddRect(pill_min, pill_max, IM_COL32(255, 255, 255, 90), 3.5f);
		dl->AddText(ImVec2(pill_min.x + 6.0f, pill_min.y + 1.0f), IM_COL32(255, 255, 255, 250), arch_tag);

		const float sub_x = pill_max.x + 8.0f;
		if (vm.missing) {
			ImU32 miss_col = selected ? IM_COL32(255, 190, 190, 255) : IM_COL32(242, 108, 108, 255);
			dl->AddText(ImVec2(sub_x, pill_min.y + 1.0f), miss_col, "Missing");
		} else if (is_running) {
			ImU32 run_col = selected ? IM_COL32(140, 255, 175, 255) : IM_COL32(72, 210, 115, 255);
			dl->AddCircleFilled(ImVec2(sub_x + 4.0f, pill_min.y + pill_h * 0.5f), 3.5f, run_col);
			dl->AddText(ImVec2(sub_x + 12.0f, pill_min.y + 1.0f), run_col, "Running");
		} else {
			dl->AddText(ImVec2(sub_x, pill_min.y + 1.0f), sub_col,
			            is_68k ? "Basilisk II" : "SheepShaver");
		}

		ImGui::PopID();
	}

	if (swap_a >= 0 && swap_b >= 0 &&
	    swap_a < static_cast<int>(vms_.size()) && swap_b < static_cast<int>(vms_.size())) {
		std::swap(vms_[swap_a], vms_[swap_b]);
		for (int *idx : {&selected_idx_, &rename_vm_idx_, &remove_vm_idx_, &log_vm_idx_}) {
			if (*idx == swap_a) *idx = swap_b;
			else if (*idx == swap_b) *idx = swap_a;
		}
		SaveConfig();
	}

	ImGui::EndChild();

	ImGui::Separator();
	ImGui::Spacing();

	const float half_w = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
	if (ImGui::Button("+ New VM", ImVec2(half_w, 0.0f))) {
		new_vm_error_.clear();
		open_new_vm_modal_ = true;
	}
	ImGui::SameLine();
	if (ImGui::Button("Import...", ImVec2(half_w, 0.0f))) {
#ifdef __APPLE__
		ImGui::OpenPopup("##ImportMenu");
#else
		dialogs_.OpenFolder(
			backend_.GetNativeWindowHandle(),
			new_vm_parent_dir_,
			[this](const std::string &path) { ImportVmBundle(path); });
#endif
	}
#ifdef __APPLE__
	if (ImGui::BeginPopup("##ImportMenu")) {
		if (ImGui::MenuItem("Import VM Package / Prefs File...")) {
			dialogs_.OpenFile(
				backend_.GetNativeWindowHandle(),
				new_vm_parent_dir_,
				{{"MacEmu VM Bundles", "sheepvm;macvm;b2vm;basiliskvm"}, {"All Files", "*"}},
				[this](const std::string &path) { ImportVmBundle(path); });
		}
		if (ImGui::MenuItem("Import Existing Setup Folder...")) {
			dialogs_.OpenFolder(
				backend_.GetNativeWindowHandle(),
				new_vm_parent_dir_,
				[this](const std::string &path) { ImportVmBundle(path); });
		}
		ImGui::EndPopup();
	}
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("Import a .sheepvm/.macvm package, a legacy prefs file, or a folder containing a ROM & disk images.\nYou can also drag-and-drop any VM folder onto this window.");
#endif
}

void LauncherApp::DrawVmWorkspacePane()
{
	if (selected_idx_ < 0 || selected_idx_ >= static_cast<int>(vms_.size())) {
		ImGui::BeginChild("##EmptyState", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders);
		ImVec2 avail = ImGui::GetContentRegionAvail();
		ImGui::SetCursorPos(ImVec2(avail.x * 0.5f - 180.0f, avail.y * 0.5f - 40.0f));
		ImGui::BeginGroup();
		ImGui::TextUnformatted("Welcome to MacEmu Launcher");
		ImGui::Spacing();
		ImGui::TextDisabled("Create a new 68k or PowerPC VM, or drag a .macvm / .sheepvm bundle here.");
		ImGui::Spacing();
		if (ImGui::Button("+ Create New Virtual Machine", ImVec2(240.0f, 34.0f))) {
			new_vm_error_.clear();
			open_new_vm_modal_ = true;
		}
		ImGui::EndGroup();
		ImGui::EndChild();
		return;
	}

	auto &vm = vms_[selected_idx_];
	const bool is_running = vm.process.IsRunning();
	const bool read_only = is_running || vm.missing;

	const float header_h = ImGui::GetFrameHeight() + ImGui::GetStyle().WindowPadding.y * 2.0f;
	ImGui::BeginChild("##VmHeader", ImVec2(0.0f, header_h), ImGuiChildFlags_Borders,
	                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
	{
		ImGui::AlignTextToFramePadding();
		ImGui::Text("%s", vm.display_name.c_str());
		ImGui::SameLine();

		ImGui::BeginDisabled(read_only);
		int arch_idx = (vm.arch == VmArch::M68k) ? 0 : 1;
		ImGui::SetNextItemWidth(210.0f);
		if (ImGui::Combo("##VmArch", &arch_idx, kArchLabels, IM_ARRAYSIZE(kArchLabels))) {
			vm.arch = (arch_idx == 0) ? VmArch::M68k : VmArch::PPC;
			vm.prefs->SetString("arch", VmArchToPrefString(vm.arch));
		}
		ImGui::EndDisabled();

		if (is_running) {
			ImGui::SameLine();
			ImGui::TextColored(kSuccessTextCol, "(Running - read-only)");
		} else if (vm.missing) {
			ImGui::SameLine();
			ImGui::TextColored(kErrorTextCol, "(Bundle missing)");
		}

		const float btn_log_w = 56.0f;
		const float btn_reload_w = 74.0f;
		const float btn_save_w = 76.0f;
		const float btn_launch_w = 104.0f;
		const float sp = ImGui::GetStyle().ItemSpacing.x;
		const float right_w = btn_log_w + btn_reload_w + btn_save_w + btn_launch_w + sp * 3.0f;
		ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - right_w);

		bool log_clicked = vm.last_exit_error
			? DrawDangerButton("Log", ImVec2(btn_log_w, 0.0f))
			: ImGui::Button("Log", ImVec2(btn_log_w, 0.0f));
		if (log_clicked) {
			log_vm_idx_ = selected_idx_;
			open_log_modal_ = true;
		}
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("View stdout/stderr output from the emulator");

		ImGui::SameLine();
		ImGui::BeginDisabled(is_running);
		if (ImGui::Button(vm.prefs->IsDirty() ? "Revert" : "Reload", ImVec2(btn_reload_w, 0.0f))) {
			vm.loaded = false;
			RefreshVmMetadata(vm);
			prefs_panel_.ResetTransientState();
			SetStatus(vm.missing ? "VM bundle is still missing on disk." : "Reloaded settings from disk.", vm.missing);
		}
		ImGui::EndDisabled();

		ImGui::SameLine();
		ImGui::BeginDisabled(read_only || !vm.prefs->IsDirty());
		if (ImGui::Button("Save", ImVec2(btn_save_w, 0.0f)))
			SaveVmPrefs(vm);
		ImGui::EndDisabled();

		ImGui::SameLine();
		if (!is_running) {
			ImGui::BeginDisabled(vm.missing);
			if (DrawPrimaryButton("Launch", ImVec2(btn_launch_w, 0.0f)))
				LaunchVm(vm);
			ImGui::EndDisabled();
		} else {
			if (DrawDangerButton("Stop", ImVec2(btn_launch_w, 0.0f)))
				StopVm(vm);
		}
	}
	ImGui::EndChild();

	const float status_pad_y = 6.0f;
	const float status_bar_h = ImGui::GetTextLineHeight() + status_pad_y * 2.0f + 2.0f;
	const float reserve_bottom = status_bar_h + ImGui::GetStyle().ItemSpacing.y;
	BeginTransparentChild("##VmPrefsHost", ImVec2(0.0f, -reserve_bottom));
	PrefsPanelCallbacks cbs;
	cbs.is_dark_theme = (backend_.GetTheme() == ImGuiTheme::Dark);
	cbs.read_only = read_only;
	cbs.on_toggle_theme = [this]() {
		ImGuiTheme next = (backend_.GetTheme() == ImGuiTheme::Dark)
			? ImGuiTheme::Light : ImGuiTheme::Dark;
		backend_.ApplyTheme(next);
		SaveConfig();
	};
	cbs.on_zap_pram = [this, &vm]() {
		if (vm.process.IsRunning() || vm.missing)
			return;
		std::error_code ec;
		fs::path pram = fs::path(vm.bundle_path) / (vm.arch == VmArch::M68k ? "xpram" : "nvram");
		fs::remove(pram, ec);
		SetStatus("Cleared " + pram.filename().string() + " for " + vm.display_name + ".");
	};
	prefs_panel_.Draw(vm.prefs, vm.arch, vm.bundle_path, dialogs_, backend_.GetNativeWindowHandle(), cbs);
	ImGui::EndChild();

	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, status_pad_y));
	ImGui::BeginChild("##VmStatusBar", ImVec2(0.0f, status_bar_h), ImGuiChildFlags_Borders,
	                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
	if (ImGui::GetTime() < status_until_ && !status_msg_.empty()) {
		ImGui::TextColored(status_is_error_ ? kErrorTextCol : kSuccessTextCol, "%s", status_msg_.c_str());
	} else {
		ImGui::TextDisabled("Bundle: %s", vm.bundle_path.c_str());
	}
	ImGui::EndChild();
	ImGui::PopStyleVar();
}

void LauncherApp::DrawNewVmModal()
{
	if (!BeginCenteredModal("New Virtual Machine", open_new_vm_modal_, 520.0f))
		return;

	ImGui::SetNextItemWidth(320.0f);
	ImGui::InputText("VM Name", &new_vm_name_);

	ImGui::SetNextItemWidth(220.0f);
	if (ImGui::Combo("Architecture", &new_vm_arch_idx_, kArchLabels, IM_ARRAYSIZE(kArchLabels)))
		new_vm_disk_mb_ = (new_vm_arch_idx_ == 0) ? 128 : 512;

	const char *ext_opts[] = {".macvm (Unified)", ".sheepvm (Legacy SheepShaver)"};
	ImGui::SetNextItemWidth(220.0f);
	ImGui::Combo("Bundle Format", &new_vm_ext_idx_, ext_opts, IM_ARRAYSIZE(ext_opts));

	ImGui::TextUnformatted("Location");
	ImGui::SetNextItemWidth(-104.0f);
	ImGui::InputText("##new_vm_loc", &new_vm_parent_dir_);
	ImGui::SameLine();
	if (ImGui::Button("Browse...##loc", ImVec2(-1.0f, 0.0f))) {
		dialogs_.OpenFolder(backend_.GetNativeWindowHandle(), new_vm_parent_dir_,
		                    [this](const std::string &p) { new_vm_parent_dir_ = p; });
	}

	ImGui::Separator();
	ImGui::TextUnformatted("ROM File (Optional)");
	ImGui::SetNextItemWidth(-104.0f);
	ImGui::InputText("##new_vm_rom", &new_vm_rom_path_);
	ImGui::SameLine();
	if (ImGui::Button("Browse...##newrom", ImVec2(-1.0f, 0.0f))) {
		dialogs_.OpenFile(backend_.GetNativeWindowHandle(), new_vm_parent_dir_,
		                  {{"Mac ROM Files", "rom;ROM;bin"}, {"All Files", "*"}},
		                  [this](const std::string &p) {
			                  new_vm_rom_path_ = p;
			                  RomInspection info = InspectRomFile(p);
			                  if (info.readable && info.detected_arch == VmArch::M68k)
				                  new_vm_arch_idx_ = 0;
			                  else if (info.readable && info.detected_arch == VmArch::PPC)
				                  new_vm_arch_idx_ = 1;
		                  });
	}
	if (!new_vm_rom_path_.empty())
		ImGui::Checkbox("Copy ROM into VM bundle", &new_vm_copy_rom_);

	ImGui::Checkbox("Create initial blank disk image", &new_vm_create_disk_);
	if (new_vm_create_disk_) {
		ImGui::SetNextItemWidth(140.0f);
		ImGui::InputInt("Disk Size (MB)", &new_vm_disk_mb_, 64, 256);
		new_vm_disk_mb_ = std::clamp(new_vm_disk_mb_, 8, 32768);
	}

	DrawErrorText(new_vm_error_);

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	if (ImGui::Button("Create VM", ImVec2(120.0f, 0.0f))) {
		std::string trimmed_name = TrimPathInput(new_vm_name_);
		if (!IsValidBundleName(trimmed_name)) {
			new_vm_error_ = "Please enter a valid VM name (no slashes or '..').";
		} else if (new_vm_parent_dir_.empty()) {
			new_vm_error_ = "Please provide a location folder.";
		} else {
			std::string ext = (new_vm_ext_idx_ == 0) ? ".macvm" : ".sheepvm";
			fs::path bundle = fs::path(new_vm_parent_dir_) / (trimmed_name + ext);
			std::error_code ec;
			if (fs::exists(bundle, ec)) {
				new_vm_error_ = "A bundle already exists at: " + bundle.string();
			} else if (!fs::create_directories(bundle, ec)) {
				new_vm_error_ = "Failed to create directory: " + bundle.string();
			} else {
				VmArch arch = (new_vm_arch_idx_ == 0) ? VmArch::M68k : VmArch::PPC;
				PrefsDocument doc;
				doc.PopulateDefaults(arch);

				if (!new_vm_rom_path_.empty()) {
					if (new_vm_copy_rom_) {
						fs::path dst_rom = bundle / fs::path(new_vm_rom_path_).filename();
						fs::copy_file(new_vm_rom_path_, dst_rom, fs::copy_options::overwrite_existing, ec);
						doc.SetString("rom", !ec ? dst_rom.filename().string() : new_vm_rom_path_);
					} else {
						doc.SetString("rom", new_vm_rom_path_);
					}
				}

				bool ok = true;
				if (new_vm_create_disk_) {
					fs::path dsk = bundle / "MacOS.dsk";
					std::string derr;
					if (CreateRawDiskImage(dsk.string(), static_cast<uint64_t>(new_vm_disk_mb_), &derr)) {
						doc.SetStrings("disk", {"MacOS.dsk"});
					} else {
						new_vm_error_ = "Failed to create disk image: " + derr;
						ok = false;
					}
				}

				if (ok && !doc.SaveToFile((bundle / "prefs").string())) {
					new_vm_error_ = "Failed to save prefs file in: " + bundle.string();
					ok = false;
				}

				if (!ok) {
					fs::remove_all(bundle, ec);
				} else {
					AddVmBundle(bundle.string(), true);
					SaveConfig();
					SetStatus("Created VM: " + trimmed_name);
					ImGui::CloseCurrentPopup();
				}
			}
		}
	}
	ImGui::SameLine();
	if (ImGui::Button("Cancel", ImVec2(90.0f, 0.0f)))
		ImGui::CloseCurrentPopup();

	ImGui::EndPopup();
}

void LauncherApp::DrawPathsModal()
{
	if (open_paths_modal_) {
		edit_basilisk_bin_ = basilisk_bin_;
		edit_sheepshaver_bin_ = sheepshaver_bin_;
		paths_error_.clear();
	}
	if (!BeginCenteredModal("Emulator Binary Paths", open_paths_modal_, 560.0f))
		return;

	ImGui::TextWrapped("Configure the Basilisk II (68k) and SheepShaver (PowerPC) executables used to launch VMs.");
	ImGui::Spacing();

	auto draw_bin_row = [this](const char *label, const char *id, std::string &path) {
		ImGui::PushID(id);
		ImGui::TextUnformatted(label);
		ImGui::SetNextItemWidth(-104.0f);
		if (ImGui::InputText("##bin_input", &path))
			paths_error_.clear();
		ImGui::SameLine();
		if (ImGui::Button("Browse...", ImVec2(-1.0f, 0.0f))) {
			dialogs_.OpenFile(backend_.GetNativeWindowHandle(), "", {{"All Files", "*"}},
			                  [this, &path](const std::string &p) {
				                  path = TrimPathInput(p);
				                  paths_error_.clear();
			                  });
		}
		std::string trimmed = TrimPathInput(path);
		if (!trimmed.empty()) {
			std::string err;
			if (ValidateBinaryPath(trimmed, &err))
				ImGui::TextColored(kSuccessTextCol, "Valid executable");
			else
				DrawErrorText(err);
		}
		ImGui::PopID();
	};

	draw_bin_row("Basilisk II (68k)", "b2bin", edit_basilisk_bin_);
	ImGui::Spacing();
	draw_bin_row("SheepShaver (PowerPC)", "ssbin", edit_sheepshaver_bin_);

	ImGui::Spacing();
	if (ImGui::Button("Auto-Detect")) {
		edit_basilisk_bin_ = DetectEmulatorBinary("BasiliskII");
		edit_sheepshaver_bin_ = DetectEmulatorBinary("SheepShaver");
		paths_error_.clear();
	}

	DrawErrorText(paths_error_);

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	if (ImGui::Button("Save", ImVec2(100.0f, 0.0f))) {
		edit_basilisk_bin_ = TrimPathInput(edit_basilisk_bin_);
		edit_sheepshaver_bin_ = TrimPathInput(edit_sheepshaver_bin_);

		std::string err;
		if (!ValidateBinaryPath(edit_basilisk_bin_, &err)) {
			paths_error_ = "Basilisk II: " + err;
		} else if (!ValidateBinaryPath(edit_sheepshaver_bin_, &err)) {
			paths_error_ = "SheepShaver: " + err;
		} else {
			basilisk_bin_ = edit_basilisk_bin_;
			sheepshaver_bin_ = edit_sheepshaver_bin_;
			SaveConfig();
			SetStatus("Saved emulator binary paths.");
			ImGui::CloseCurrentPopup();
		}
	}
	ImGui::SameLine();
	if (ImGui::Button("Close", ImVec2(90.0f, 0.0f)))
		ImGui::CloseCurrentPopup();

	ImGui::EndPopup();
}

void LauncherApp::DrawRenameModal()
{
	if (!BeginCenteredModal("Rename Virtual Machine", open_rename_modal_, 420.0f))
		return;

	ImGui::SetNextItemWidth(300.0f);
	bool submitted = ImGui::InputText("New Name", &rename_input_, ImGuiInputTextFlags_EnterReturnsTrue);
	DrawErrorText(rename_error_);

	ImGui::Spacing();
	if (ImGui::Button("Rename", ImVec2(100.0f, 0.0f)) || submitted) {
		std::string trimmed = TrimPathInput(rename_input_);
		if (!IsValidBundleName(trimmed)) {
			rename_error_ = "Please enter a valid folder name (no slashes or '..').";
		} else if (rename_vm_idx_ >= 0 && rename_vm_idx_ < static_cast<int>(vms_.size())) {
			auto &vm = vms_[rename_vm_idx_];
			fs::path old_path(vm.bundle_path);
			std::string keep_ext = HasVmBundleExtension(vm.bundle_path.c_str()) ? old_path.extension().string() : std::string();
			fs::path new_path = old_path.parent_path() / (trimmed + keep_ext);
			std::error_code ec;
			if (vm.process.IsRunning()) {
				rename_error_ = "Cannot rename a running virtual machine.";
			} else if (!fs::exists(old_path, ec)) {
				vm.missing = true;
				rename_error_ = "Original bundle no longer exists on disk.";
			} else if (new_path != old_path) {
				bool collision = fs::exists(new_path, ec);
				if (collision) {
					std::error_code eq_ec;
					if (fs::equivalent(old_path, new_path, eq_ec) && !eq_ec)
						collision = false; // Allow case-only rename on case-insensitive FS
				}
				if (collision) {
					rename_error_ = "A bundle with that name already exists.";
				} else {
					fs::rename(old_path, new_path, ec);
					if (ec) {
						rename_error_ = "Could not rename bundle: " + ec.message();
					} else {
						vm.bundle_path = new_path.string();
						vm.display_name = BundleDisplayName(vm.bundle_path);
						SaveConfig();
						ImGui::CloseCurrentPopup();
					}
				}
			} else {
				ImGui::CloseCurrentPopup();
			}
		}
	}
	ImGui::SameLine();
	if (ImGui::Button("Cancel", ImVec2(90.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
		ImGui::CloseCurrentPopup();

	ImGui::EndPopup();
}

void LauncherApp::DrawRemoveConfirmModal()
{
	if (!BeginCenteredModal("Remove Virtual Machine", open_remove_modal_, 440.0f))
		return;

	if (remove_vm_idx_ < 0 || remove_vm_idx_ >= static_cast<int>(vms_.size())) {
		ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		return;
	}

	const auto &vm = vms_[remove_vm_idx_];
	ImGui::TextWrapped("Remove '%s' from the launcher list?", vm.display_name.c_str());
	ImGui::Spacing();
	ImGui::TextDisabled("The VM bundle on disk will NOT be deleted.");
	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	if (DrawDangerButton("Remove", ImVec2(100.0f, 0.0f))) {
		std::string name = vm.display_name;
		vms_.erase(vms_.begin() + remove_vm_idx_);
		if (selected_idx_ == remove_vm_idx_)
			selected_idx_ = vms_.empty() ? -1 : std::min(remove_vm_idx_, static_cast<int>(vms_.size()) - 1);
		else if (selected_idx_ > remove_vm_idx_)
			--selected_idx_;
		if (log_vm_idx_ == remove_vm_idx_)
			log_vm_idx_ = -1;
		else if (log_vm_idx_ > remove_vm_idx_)
			--log_vm_idx_;
		if (rename_vm_idx_ == remove_vm_idx_)
			rename_vm_idx_ = -1;
		else if (rename_vm_idx_ > remove_vm_idx_)
			--rename_vm_idx_;
		remove_vm_idx_ = -1;
		prefs_panel_.ResetTransientState();
		SaveConfig();
		SetStatus("Removed '" + name + "' from list.");
		ImGui::CloseCurrentPopup();
	}
	ImGui::SameLine();
	if (ImGui::Button("Cancel", ImVec2(90.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
		ImGui::CloseCurrentPopup();

	ImGui::EndPopup();
}

void LauncherApp::DrawQuitConfirmModal()
{
	if (!BeginCenteredModal("Unsaved Changes", open_quit_modal_, 440.0f))
		return;

	ImGui::TextWrapped("One or more virtual machines have unsaved settings changes.");
	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	if (DrawPrimaryButton("Save & Quit", ImVec2(118.0f, 0.0f))) {
		bool all_saved = true;
		for (auto &vm : vms_) {
			if (!vm.missing && vm.prefs && vm.prefs->IsDirty()) {
				if (!SaveVmPrefs(vm))
					all_saved = false;
			}
		}
		if (all_saved) {
			quit_confirmed_ = true;
			ImGui::CloseCurrentPopup();
		}
	}
	ImGui::SameLine();
	if (ImGui::Button("Discard & Quit", ImVec2(124.0f, 0.0f))) {
		quit_confirmed_ = true;
		ImGui::CloseCurrentPopup();
	}
	ImGui::SameLine();
	if (ImGui::Button("Cancel", ImVec2(88.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
		ImGui::CloseCurrentPopup();

	ImGui::EndPopup();
}

void LauncherApp::DrawLogModal()
{
	if (!BeginCenteredModal("VM Output Log", open_log_modal_, 680.0f))
		return;

	if (log_vm_idx_ < 0 || log_vm_idx_ >= static_cast<int>(vms_.size())) {
		ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		return;
	}

	auto &vm = vms_[log_vm_idx_];
	ImGui::Text("%s", vm.display_name.c_str());
	ImGui::SameLine();
	if (vm.process.IsRunning())
		ImGui::TextColored(kSuccessTextCol, "(Running)");
	else if (vm.last_exit_error)
		ImGui::TextColored(kErrorTextCol, "(Exited with error)");
	else
		ImGui::TextDisabled("(Stopped)");

	ImGui::Spacing();

	std::string display_text = vm.output_log.empty()
		? std::string("(No output captured yet. Launch the VM to capture stdout/stderr.)")
		: vm.output_log;
	ImGui::InputTextMultiline("##VmLogText", &display_text, ImVec2(-1.0f, 340.0f),
	                          ImGuiInputTextFlags_ReadOnly);

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	ImGui::BeginDisabled(vm.output_log.empty());
	if (ImGui::Button("Copy All", ImVec2(96.0f, 0.0f))) {
		ImGui::SetClipboardText(vm.output_log.c_str());
		SetStatus("Copied VM log to clipboard.");
	}
	ImGui::SameLine();
	if (ImGui::Button("Clear", ImVec2(76.0f, 0.0f))) {
		vm.output_log.clear();
		vm.last_exit_error = false;
	}
	ImGui::EndDisabled();

	const float close_w = 88.0f;
	ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - close_w);
	if (ImGui::Button("Close", ImVec2(close_w, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
		ImGui::CloseCurrentPopup();

	ImGui::EndPopup();
}
