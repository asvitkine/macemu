/*
 *  imgui_prefs_ui.cpp - Shared Dear ImGui Preferences UI for Basilisk II & SheepShaver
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

#include "imgui_prefs_ui.h"
#include "imagewriter.h"
#include "imgui_file_dialog.h"
#include "imgui_style.h"
#include "vm_process.h"

#include "imgui.h"
#include "misc/cpp/imgui_stdlib.h"

#include "sysdeps.h"
#include "ascii_ctype.h"
#include "prefs.h"
#include "disk_generic.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string_view>

namespace fs = std::filesystem;

static fs::path Utf8ToPath(const std::string &s)
{
	return fs::u8path(s);
}

static std::string ToLowerAscii(std::string s)
{
	std::transform(s.begin(), s.end(), s.begin(), AsciiToLower);
	return s;
}

static bool EndsWithIgnoreCase(const std::string &str, const char *suffix)
{
	const size_t slen = std::strlen(suffix);
	if (str.size() < slen) {
		return false;
	}
	for (size_t i = 0; i < slen; ++i) {
		if (AsciiToLower(str[str.size() - slen + i]) != AsciiToLower(suffix[i])) {
			return false;
		}
	}
	return true;
}

RomInspection InspectRomFile(const std::string &rom_path)
{
	RomInspection result;
	if (rom_path.empty()) {
		return result;
	}

	std::error_code ec;
	fs::path p = Utf8ToPath(rom_path);
	if (!fs::is_regular_file(p, ec)) {
		return result;
	}

	result.file_size = fs::file_size(p, ec);
	if (ec || result.file_size < 64) {
		return result;
	}

	std::ifstream f(p, std::ios::binary);
	if (!f) {
		return result;
	}

	unsigned char hdr[64] = {};
	f.read(reinterpret_cast<char *>(hdr), sizeof(hdr));
	if (f.gcount() < 16) {
		return result;
	}

	result.readable = true;
	const std::string kb = std::to_string(result.file_size / 1024) + " KB";

	std::string hdr_str(reinterpret_cast<const char *>(hdr), static_cast<size_t>(f.gcount()));
	if (hdr_str.find("<CHRP-BOOT>") != std::string::npos ||
	    hdr_str.find("<COMPATIBLE>") != std::string::npos) {
		result.detected_arch = VmArch::PPC;
		result.description = "New World PowerPC ROM (" + kb + ")";
		return result;
	}

	if (result.file_size == 4u * 1024u * 1024u) {
		result.detected_arch = VmArch::PPC;
		result.description = "Old World PowerPC ROM (4 MB)";
		return result;
	}

	constexpr uint64_t kMin68kRomSize = 64u * 1024u;
	constexpr uint64_t kMax68kRomSize = 1024u * 1024u;
	constexpr unsigned int kRomVersionClassic = 0x0276; // ROM_VERSION_CLASSIC
	const bool is_power_of_two = (result.file_size & (result.file_size - 1)) == 0;
	if (result.file_size >= kMin68kRomSize && result.file_size <= kMax68kRomSize && is_power_of_two) {
		result.detected_arch = VmArch::M68k;
		const unsigned int rom_version = (static_cast<unsigned int>(hdr[8]) << 8) | hdr[9];
		if (rom_version == kRomVersionClassic) {
			result.description = "68k Mac Classic / SE 24-bit ROM (" + kb + ")";
		} else {
			result.description = "68k Macintosh ROM (" + kb + ")";
		}
		return result;
	}

	if (result.file_size <= 1024u * 1024u) {
		result.detected_arch = VmArch::M68k;
		result.description = "68k ROM (" + kb + ")";
	} else {
		result.detected_arch = VmArch::PPC;
		result.description = "PowerPC ROM (" + kb + ")";
	}
	return result;
}

VmArch DetectVmArch(const std::string &vmdir,
                    const std::string &arch_pref,
                    const std::string &rom_pref)
{
	std::string a = ToLowerAscii(arch_pref);
	if (a == "68k" || a == "m68k" || a == "basilisk" || a == "basiliskii") {
		return VmArch::M68k;
	}
	if (a == "ppc" || a == "powerpc" || a == "sheepshaver") {
		return VmArch::PPC;
	}

	if (!rom_pref.empty()) {
		RomInspection info = InspectRomFile(ResolvePathInBundle(vmdir, rom_pref));
		if (info.readable && info.detected_arch != VmArch::Unknown) {
			return info.detected_arch;
		}
	}

	std::string dir = vmdir;
	while (dir.size() > 1 && (dir.back() == '/' || dir.back() == '\\')) {
		dir.pop_back();
	}
	if (EndsWithIgnoreCase(dir, ".sheepvm")) {
		return VmArch::PPC;
	}
	if (EndsWithIgnoreCase(dir, ".b2vm")) {
		return VmArch::M68k;
	}
	return VmArch::Unknown;
}

const char *VmArchToPrefString(VmArch arch)
{
	switch (arch) {
		case VmArch::M68k: return "68k";
		case VmArch::PPC:  return "ppc";
		default:           return "";
	}
}

const char *VmArchDisplayName(VmArch arch)
{
	switch (arch) {
		case VmArch::M68k: return "68k (Basilisk II)";
		case VmArch::PPC:  return "PowerPC (SheepShaver)";
		default:           return "Unknown";
	}
}

std::string MakeRelativeToBundle(const std::string &vmdir, const std::string &abs_path)
{
	if (vmdir.empty() || abs_path.empty()) {
		return abs_path;
	}

	std::error_code ec;
	fs::path base = fs::weakly_canonical(Utf8ToPath(vmdir), ec);
	if (ec || base.empty()) {
		base = Utf8ToPath(vmdir).lexically_normal();
	}
	ec.clear();
	fs::path target = fs::weakly_canonical(Utf8ToPath(abs_path), ec);
	if (ec || target.empty()) {
		target = Utf8ToPath(abs_path).lexically_normal();
	}

	fs::path rel = target.lexically_relative(base);
	if (rel.empty()) {
		return abs_path;
	}
	std::string rel_str = rel.generic_u8string();
	if (rel_str.empty() || rel_str == "." || rel_str == ".." || rel_str.rfind("../", 0) == 0) {
		return abs_path;
	}
	return rel_str;
}

static std::string StripTrailingPathSlashes(std::string p)
{
	while (p.size() > 1 && (p.back() == '/' || p.back() == '\\')) {
#ifdef _WIN32
		if (p.size() == 3 && p[1] == ':') {
			break;
		}
#endif
		p.pop_back();
	}
	return p;
}

static bool IsRawDiskExtension(const std::string &ext)
{
	return ext == ".dsk" || ext == ".img" || ext == ".hfv" ||
	       ext == ".hda" || ext == ".hdv" || ext == ".raw" || ext == ".dmg";
}

static bool IsSparseBundleImage(const std::string &path, uint64_t *size_out = nullptr)
{
	std::string clean = StripTrailingPathSlashes(path);
	std::error_code ec;
	fs::path p = Utf8ToPath(clean);
	loff_t total = 0;
	if (!fs::is_directory(p, ec) || !fs::is_regular_file(p / "token", ec) ||
	    !disk_sparsebundle_inspect(clean.c_str(), nullptr, &total)) {
		return false;
	}
	if (size_out) {
		*size_out = static_cast<uint64_t>(total);
	}
	return true;
}

static fs::path UniqueChildPath(const fs::path &dir, const std::string &stem, const char *ext)
{
	std::error_code ec;
	fs::path cand = dir / Utf8ToPath(stem + ext);
	for (int n = 2; fs::exists(cand, ec) && !ec && n < 1000; ++n) {
		cand = dir / Utf8ToPath(stem + std::to_string(n) + ext);
		ec.clear();
	}
	return cand;
}

bool CreateDiskImage(const std::string &path, uint64_t size_mb, bool sparse, std::string *error_out)
{
	auto fail = [&](const std::string &msg) {
		if (error_out) {
			*error_out = msg;
		}
		return false;
	};

	constexpr uint64_t kMaxMb = 1024ULL * 1024ULL; // 1 TB
	std::string clean = StripTrailingPathSlashes(path);
	if (clean.empty() || size_mb == 0 || size_mb > kMaxMb) {
		return fail("Invalid disk path or size.");
	}

	std::error_code ec;
	fs::path p = Utf8ToPath(clean);
	fs::file_status st = fs::symlink_status(p, ec);
	if (fs::exists(st)) {
		if (fs::is_directory(st)) {
			if (!IsSparseBundleImage(clean)) {
				return fail("Refusing to overwrite a non-sparse-bundle directory.");
			}
			std::unique_ptr<disk_generic> probe;
			if (disk_sparsebundle_factory(clean.c_str(), false, &probe) != disk_generic::DISK_VALID ||
			    probe->is_read_only()) {
				return fail("Cannot overwrite sparse bundle (in use or read-only).");
			}
			probe.reset();
			fs::remove_all(p, ec);
		} else {
			fs::remove(p, ec);
		}
		if (ec) {
			return fail("Could not overwrite existing item: " + ec.message());
		}
	}

	const uint64_t total_bytes = size_mb * 1024ULL * 1024ULL;
	if (p.has_parent_path()) {
		fs::create_directories(p.parent_path(), ec);
	}
	if (sparse) {
		if (!disk_sparsebundle_create(clean.c_str(), static_cast<loff_t>(total_bytes))) {
			return fail("Could not create sparse bundle at: " + clean);
		}
		return true;
	}

	std::ofstream f(p, std::ios::binary | std::ios::trunc);
	if (!f) {
		return fail("Could not open file for writing: " + clean);
	}
	f.seekp(static_cast<std::streamoff>(total_bytes - 1), std::ios::beg);
	char zero = 0;
	f.write(&zero, 1);
	f.flush();
	f.close();
	if (!f) {
		fs::remove(p, ec);
		return fail("Failed to size disk image to " + std::to_string(size_mb) + " MB.");
	}
	return true;
}

static std::string ResolveAbsoluteDialogPath(const std::string &bundle_dir, const std::string &path)
{
	std::string resolved = path.empty() ? bundle_dir : ResolvePathInBundle(bundle_dir, path);
	if (resolved.empty()) {
		return {};
	}
	std::error_code ec;
	fs::path abs = fs::absolute(Utf8ToPath(resolved), ec);
	return (!ec && !abs.empty()) ? abs.u8string() : resolved;
}

#ifdef __APPLE__
static constexpr const char *kRevealInFileManagerLabel = "Reveal in Finder";
#elif defined(_WIN32)
static constexpr const char *kRevealInFileManagerLabel = "Show in Explorer";
#else
static constexpr const char *kRevealInFileManagerLabel = "Show in Folder";
#endif

static void RevealInFileManager(const std::string &path)
{
	if (path.empty()) {
		return;
	}
	std::error_code ec;
	fs::path p = Utf8ToPath(path);
	fs::path abs = fs::absolute(p, ec);
	fs::path target_path = (!ec && !abs.empty()) ? abs : p;
	PlatformRevealInFileManager(target_path.u8string());
}

static constexpr int kCdromBootDriver = -62;
static ImVec4 ColorWarning() { return macemu_ui::GetSemanticColors().warning; }
static ImVec4 ColorError()   { return macemu_ui::GetSemanticColors().error; }
static ImVec4 ColorSuccess() { return macemu_ui::GetSemanticColors().success; }

// ============================================================================
// PrefsDocument
// ============================================================================

#ifdef _WIN32
static constexpr const char *kSerialDisabledValue = "";
static constexpr const char *kSerialCustomDefaults[2] = {"COM1", "COM2"};
#elif defined(__APPLE__)
static constexpr const char *kSerialDisabledValue = "/dev/null";
static constexpr const char *kSerialCustomDefaults[2] = {"/dev/null", "/dev/null"};
#else
static constexpr const char *kSerialDisabledValue = "/dev/null";
static constexpr const char *kSerialCustomDefaults[2] = {"/dev/ttyS0", "/dev/ttyS1"};
#endif

void PrefsDocument::Clear()
{
	entries_.clear();
	dirty_ = false;
}

void PrefsDocument::PopulateDefaults(VmArch arch)
{
	Clear();
	if (arch != VmArch::Unknown) {
		SetString("arch", VmArchToPrefString(arch));
	}

	SetInt("bootdrive", 0);
	SetInt("bootdriver", 0);
	SetInt("bootscsi", -1);
	SetBool("nocdrom", false);
	SetBool("nosound", false);
	SetBool("noclipconversion", false);
	SetBool("nogui", false);
	SetBool("ignoresegv", true);
	SetBool("idlewait", true);
	SetInt("keyboardtype", 5);
	SetBool("keycodes", false);
	SetInt("mousewheelmode", 1);
	SetInt("mousewheellines", 3);
	SetInt("hotkey", 0);
	SetBool("scale_nearest", false);
	SetBool("scale_integer", false);
	SetBool("init_grab", false);
	SetString("ether", "slirp");
	SetBool("udptunnel", false);
	SetInt("udpport", 6066);
	SetBool("udpappletalkonly", false);
	SetString("screen", "win/1024/768");

#ifdef __APPLE__
	SetBool("swap_opt_cmd", false);
#else
	SetBool("swap_opt_cmd", true);
#endif

	if (arch == VmArch::M68k) {
		SetInt("ramsize", 64 * 1024 * 1024);
		SetInt("frameskip", 0);
		SetInt("modelid", 14); // Quadra 900
		SetInt("cpu", 4);      // 68040
		SetBool("fpu", true);
		SetInt("displaycolordepth", 0);
		SetBool("jit", true);
		SetBool("jitfpu", true);
		SetBool("jitdebug", false);
		SetInt("jitcachesize", 8192);
		SetBool("jitlazyflush", true);
		SetBool("jitinline", true);
	} else {
		SetInt("ramsize", 256 * 1024 * 1024);
		SetInt("frameskip", 0);
		SetBool("gfxaccel", true);
		SetBool("raveaccel", true);
		SetBool("nonet", false);
		SetBool("ignoreillegal", true);
		SetBool("jit", true);
		SetBool("jit68k", false);
		SetBool("hardcursor", false);
		SetInt("cpuclock", 0);
	}

	SetString("seriala", kSerialDisabledValue);
	SetString("serialb", kSerialDisabledValue);

	dirty_ = false;
}

bool PrefsDocument::LoadFromFile(const std::string &path)
{
	std::ifstream f(Utf8ToPath(path));
	if (!f) {
		return false;
	}

	entries_.clear();
	std::string line;
	while (std::getline(f, line)) {
		while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
			line.pop_back();
		}
		if (line.empty() || line[0] == '#' || line[0] == ';') {
			continue;
		}

		size_t pos = 0;
		while (pos < line.size() && !IsAsciiSpace(line[pos])) {
			++pos;
		}
		std::string key = line.substr(0, pos);
		while (pos < line.size() && IsAsciiSpace(line[pos])) {
			++pos;
		}
		std::string val = (pos < line.size()) ? line.substr(pos) : "";
		if (!key.empty()) {
			entries_.push_back({std::move(key), std::move(val)});
		}
	}
	dirty_ = false;
	return true;
}

bool PrefsDocument::SaveToFile(const std::string &path) const
{
	std::error_code ec;
	fs::path p = Utf8ToPath(path);
	if (p.has_parent_path()) {
		fs::create_directories(p.parent_path(), ec);
	}

	std::ofstream f(p, std::ios::trunc);
	if (!f) {
		return false;
	}

	for (const auto &e : entries_) {
		if (e.value.empty()) {
			f << e.key << "\n";
		} else {
			f << e.key << " " << e.value << "\n";
		}
	}
	return f.good();
}

static const std::vector<std::string> &VolumePrefKeys()
{
	static const std::vector<std::string> kKeys = {"disk", "floppy", "cdrom", "scsidisk", "scsicdrom"};
	return kKeys;
}

static bool IsVolumePrefKey(std::string_view key)
{
	return key == "disk" || key == "floppy" || key == "cdrom" ||
	       key == "scsidisk" || key == "scsicdrom";
}

static void LoadDescList(PrefsDocument &doc, const prefs_desc *list)
{
	while (list && list->type != TYPE_END) {
		if (IsVolumePrefKey(list->name)) {
			++list;
			continue;
		}
		switch (list->type) {
			case TYPE_STRING:
				if (list->multiple) {
					std::vector<std::string> vals;
					int idx = 0;
					const char *s = nullptr;
					while ((s = PrefsFindString(list->name, idx++)) != nullptr) {
						vals.emplace_back(s);
					}
					if (!vals.empty()) {
						doc.SetStrings(list->name, vals);
					}
				} else if (const char *s = PrefsFindString(list->name)) {
					doc.SetString(list->name, s);
				}
				break;
			case TYPE_BOOLEAN:
				doc.SetBool(list->name, PrefsFindBool(list->name));
				break;
			case TYPE_INT32:
				doc.SetInt(list->name, PrefsFindInt32(list->name));
				break;
			default:
				break;
		}
		++list;
	}
}

static void CommitDescList(const PrefsDocument &doc, const prefs_desc *list)
{
	while (list && list->type != TYPE_END) {
		if (IsVolumePrefKey(list->name)) {
			++list;
			continue;
		}
		switch (list->type) {
			case TYPE_STRING:
				if (list->multiple) {
					while (PrefsFindString(list->name, 0) != nullptr) {
						PrefsRemoveItem(list->name, 0);
					}
					for (const auto &v : doc.GetStrings(list->name)) {
						if (!v.empty()) {
							PrefsAddString(list->name, v.c_str());
						}
					}
				} else if (doc.HasKey(list->name)) {
					std::string v = doc.GetString(list->name);
					PrefsReplaceString(list->name, v.c_str());
				} else {
					PrefsRemoveItem(list->name);
				}
				break;
			case TYPE_BOOLEAN:
				if (doc.HasKey(list->name)) {
					PrefsReplaceBool(list->name, doc.GetBool(list->name));
				} else {
					PrefsRemoveItem(list->name);
				}
				break;
			case TYPE_INT32:
				if (doc.HasKey(list->name)) {
					PrefsReplaceInt32(list->name, doc.GetInt(list->name));
				} else {
					PrefsRemoveItem(list->name);
				}
				break;
			default:
				break;
		}
		++list;
	}
}

void PrefsDocument::LoadFromGlobalPrefs(VmArch /*arch*/)
{
	Clear();
	PrefsForEachString([](const char *name, const char *value, void *user) {
		if (IsVolumePrefKey(name)) {
			static_cast<std::vector<Entry> *>(user)->push_back({name, value});
		}
	}, &entries_);
	LoadDescList(*this, common_prefs_items);
	LoadDescList(*this, platform_prefs_items);
	dirty_ = false;
}

void PrefsDocument::CommitToGlobalPrefs(VmArch /*arch*/) const
{
	for (const auto &key : VolumePrefKeys()) {
		while (PrefsFindString(key.c_str(), 0) != nullptr) {
			PrefsRemoveItem(key.c_str(), 0);
		}
	}
	for (const auto &e : GetEntriesForKeys(VolumePrefKeys())) {
		if (!e.value.empty()) {
			PrefsAddString(e.key.c_str(), e.value.c_str());
		}
	}
	CommitDescList(*this, common_prefs_items);
	CommitDescList(*this, platform_prefs_items);
}

const PrefsDocument::Entry *PrefsDocument::FindEntry(const std::string &key) const
{
	// Match macemu's last-wins semantics when a prefs file contains duplicate single-value keys
	for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
		if (it->key == key) {
			return &(*it);
		}
	}
	return nullptr;
}

bool PrefsDocument::EraseKey(const std::string &key)
{
	const size_t before = entries_.size();
	entries_.erase(
		std::remove_if(entries_.begin(), entries_.end(),
		               [&](const Entry &e) { return e.key == key; }),
		entries_.end());
	return entries_.size() != before;
}

bool PrefsDocument::HasKey(const std::string &key) const
{
	return FindEntry(key) != nullptr;
}

std::string PrefsDocument::GetString(const std::string &key, const std::string &def) const
{
	const Entry *e = FindEntry(key);
	return e ? e->value : def;
}

std::vector<std::string> PrefsDocument::GetStrings(const std::string &key) const
{
	std::vector<std::string> out;
	for (const auto &e : entries_) {
		if (e.key == key) {
			out.push_back(e.value);
		}
	}
	return out;
}

std::vector<PrefsDocument::Entry> PrefsDocument::GetEntriesForKeys(const std::vector<std::string> &keys) const
{
	std::vector<Entry> out;
	for (const auto &e : entries_) {
		if (std::find(keys.begin(), keys.end(), e.key) != keys.end()) {
			out.push_back(e);
		}
	}
	return out;
}

bool PrefsDocument::GetBool(const std::string &key, bool def) const
{
	const Entry *e = FindEntry(key);
	if (!e) {
		return def;
	}
	return (e->value == "true" || e->value == "1" || e->value == "yes" || e->value == "on");
}

int32_t PrefsDocument::GetInt(const std::string &key, int32_t def) const
{
	const Entry *e = FindEntry(key);
	if (!e || e->value.empty()) {
		return def;
	}
	char *end = nullptr;
	long v = std::strtol(e->value.c_str(), &end, 10);
	return (end != e->value.c_str()) ? static_cast<int32_t>(v) : def;
}

void PrefsDocument::SetString(const std::string &key, const std::string &value)
{
	// Update the last matching entry and remove any stale earlier duplicates
	size_t match_count = 0;
	size_t last_idx = 0;
	for (size_t i = 0; i < entries_.size(); ++i) {
		if (entries_[i].key == key) {
			++match_count;
			last_idx = i;
		}
	}
	if (match_count > 0) {
		if (entries_[last_idx].value != value) {
			entries_[last_idx].value = value;
			dirty_ = true;
		}
		if (match_count > 1) {
			size_t seen = 0;
			entries_.erase(
				std::remove_if(entries_.begin(), entries_.end(), [&](const Entry &e) {
					if (e.key != key) {
						return false;
					}
					return ++seen < match_count;
				}),
				entries_.end());
			dirty_ = true;
		}
		return;
	}
	entries_.push_back({key, value});
	dirty_ = true;
}

void PrefsDocument::SetStrings(const std::string &key, const std::vector<std::string> &values)
{
	if (GetStrings(key) == values) {
		return;
	}
	EraseKey(key);
	for (const auto &v : values) {
		entries_.push_back({key, v});
	}
	dirty_ = true;
}

void PrefsDocument::SetEntriesForKeys(const std::vector<std::string> &keys, const std::vector<Entry> &values)
{
	auto cur = GetEntriesForKeys(keys);
	bool same = (cur.size() == values.size());
	for (size_t i = 0; same && i < cur.size(); ++i) {
		if (cur[i].key != values[i].key || cur[i].value != values[i].value) {
			same = false;
		}
	}
	if (same) {
		return;
	}

	auto matches = [&](const Entry &e) {
		return std::find(keys.begin(), keys.end(), e.key) != keys.end();
	};
	size_t insert_pos = entries_.size();
	for (size_t i = 0; i < entries_.size(); ++i) {
		if (matches(entries_[i])) {
			insert_pos = i;
			break;
		}
	}
	entries_.erase(std::remove_if(entries_.begin(), entries_.end(), matches), entries_.end());
	entries_.insert(entries_.begin() + static_cast<std::ptrdiff_t>(insert_pos), values.begin(), values.end());
	dirty_ = true;
}

void PrefsDocument::SetBool(const std::string &key, bool value)
{
	SetString(key, value ? "true" : "false");
}

void PrefsDocument::SetInt(const std::string &key, int32_t value)
{
	SetString(key, std::to_string(value));
}

void PrefsDocument::RemoveKey(const std::string &key)
{
	if (EraseKey(key)) {
		dirty_ = true;
	}
}

// ============================================================================
// UI Helpers & Vector Icons (ImDrawList — razor sharp at any DPI)
// ============================================================================

static void HelpMarker(const char *desc)
{
	ImGui::SameLine();
	ImGui::TextDisabled("(?)");
	if (ImGui::BeginItemTooltip()) {
		ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
		ImGui::TextUnformatted(desc);
		ImGui::PopTextWrapPos();
		ImGui::EndTooltip();
	}
}

static void SectionHeader(const char *title)
{
	if (ImGui::GetCursorPosY() > ImGui::GetStyle().WindowPadding.y + 1.0f) {
		ImGui::Spacing();
	}
	ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "%s", title);
	ImGui::Separator();
}

static bool PrefCheckbox(PrefsDocument &doc, const char *label, const char *key,
                         bool default_val = false, bool invert = false)
{
	bool v = doc.GetBool(key, default_val);
	if (invert) {
		v = !v;
	}
	if (ImGui::Checkbox(label, &v)) {
		doc.SetBool(key, invert ? !v : v);
	}
	return v;
}

static void PrefStringInput(PrefsDocument &doc, const char *label, const char *key,
                            float width, bool remove_if_empty = true)
{
	std::string val = doc.GetString(key);
	ImGui::SetNextItemWidth(width);
	if (ImGui::InputText(label, &val)) {
		if (remove_if_empty && val.empty()) {
			doc.RemoveKey(key);
		} else {
			doc.SetString(key, val);
		}
	}
}

static void PrefIntInput(PrefsDocument &doc, const char *label, const char *key,
                         int default_val, float width,
                         int min_val, int max_val,
                         int step = 1, int step_fast = 100,
                         bool remove_if_zero = false)
{
	int val = doc.GetInt(key, default_val);
	ImGui::SetNextItemWidth(width);
	if (ImGui::InputInt(label, &val, step, step_fast)) {
		val = std::clamp(val, min_val, max_val);
		if (remove_if_zero && val == 0) {
			doc.RemoveKey(key);
		} else {
			doc.SetInt(key, val);
		}
	}
}

struct IntOption {
	const char *label;
	int value;
};

template <size_t N>
static void PrefIntCombo(PrefsDocument &doc, const char *label, const char *key,
                         int default_val, const IntOption (&opts)[N],
                         float width)
{
	const int cur = doc.GetInt(key, default_val);
	int idx = -1;
	for (size_t i = 0; i < N; ++i) {
		if (opts[i].value == cur) {
			idx = static_cast<int>(i);
			break;
		}
	}
	std::string custom_label;
	const char *preview = (idx >= 0)
		? opts[idx].label
		: (custom_label = "Custom (" + std::to_string(cur) + ")").c_str();
	ImGui::SetNextItemWidth(width);
	if (ImGui::BeginCombo(label, preview)) {
		for (size_t i = 0; i < N; ++i) {
			if (ImGui::Selectable(opts[i].label, idx == static_cast<int>(i))) {
				doc.SetInt(key, opts[i].value);
			}
		}
		ImGui::EndCombo();
	}
}

enum class PathPickerKind { OpenFile, SaveFile, OpenFolder };

struct PathRowConfig {
	const char *label;
	const char *key;
	PathPickerKind kind = PathPickerKind::OpenFile;
	std::vector<NativeFileFilter> filters = {};
	const char *help = nullptr;
	bool remove_if_empty = true;
	bool make_relative = true;
	bool single_item_list = false;
};

static std::string PrefPathRow(const std::shared_ptr<PrefsDocument> &doc_ptr,
                               const std::string &bundle_dir,
                               NativeFileDialog &dialogs,
                               void *native_window,
                               const PathRowConfig &cfg,
                               std::function<bool()> can_mutate = {})
{
	PrefsDocument &doc = *doc_ptr;
	std::weak_ptr<PrefsDocument> weak_doc = doc_ptr;

	std::string val;
	if (cfg.single_item_list) {
		auto list = doc.GetStrings(cfg.key);
		if (!list.empty()) {
			val = list[0];
		}
	} else {
		val = doc.GetString(cfg.key);
	}

	ImGui::PushID(cfg.key);
	ImGui::TextUnformatted(cfg.label);
	if (cfg.help) {
		HelpMarker(cfg.help);
	}

	const float ui_s = ImGui::GetFontSize() / 15.0f;
	ImGui::SetNextItemWidth(-104.0f * ui_s);
	if (ImGui::InputText("##path", &val)) {
		if (cfg.single_item_list) {
			auto list = doc.GetStrings(cfg.key);
			if (val.empty()) {
				if (!list.empty()) {
					list.erase(list.begin());
				}
			} else if (list.empty()) {
				list.push_back(val);
			} else {
				list[0] = val;
			}
			if (list.empty()) {
				doc.RemoveKey(cfg.key);
			}
			else {
				doc.SetStrings(cfg.key, list);
			}
		} else if (cfg.remove_if_empty && val.empty()) {
			doc.RemoveKey(cfg.key);
		} else {
			doc.SetString(cfg.key, val);
		}
	}
	ImGui::SameLine();
	if (ImGui::Button("Browse...", ImVec2(-1.0f, 0.0f))) {
		std::string key = cfg.key;
		bool make_rel = cfg.make_relative;
		bool list_mode = cfg.single_item_list;
		auto on_pick = [weak_doc, bundle_dir, key, make_rel, list_mode, can_mutate](const std::string &path) {
			if (can_mutate && !can_mutate()) {
				return;
			}
			if (auto d = weak_doc.lock()) {
				std::string stored = make_rel ? MakeRelativeToBundle(bundle_dir, path) : path;
				if (list_mode) {
					auto list = d->GetStrings(key);
					if (list.empty()) {
						list.push_back(stored);
					}
					else {
						list[0] = stored;
					}
					d->SetStrings(key, list);
				} else {
					d->SetString(key, stored);
				}
			}
		};

		if (cfg.kind == PathPickerKind::OpenFolder) {
			dialogs.OpenFolder(native_window, ResolveAbsoluteDialogPath(bundle_dir, val), std::move(on_pick));
		} else if (cfg.kind == PathPickerKind::SaveFile) {
			dialogs.SaveFile(native_window, ResolveAbsoluteDialogPath(bundle_dir, ""), cfg.filters, std::move(on_pick));
		} else {
			dialogs.OpenFile(native_window, ResolveAbsoluteDialogPath(bundle_dir, ""), cfg.filters, std::move(on_pick));
		}
	}
	ImGui::PopID();
	return val;
}

static void PrefStringListEditor(PrefsDocument &doc, const char *key,
                                 const char *heading, const char *hint,
                                 float list_height, int &selected_idx,
                                 std::string &input_buf)
{
	auto items = doc.GetStrings(key);
	if (selected_idx >= static_cast<int>(items.size())) {
		selected_idx = static_cast<int>(items.size()) - 1;
	}

	ImGui::PushID(key);
	ImGui::TextUnformatted(heading);
	if (ImGui::BeginListBox("##list", ImVec2(-1.0f, list_height))) {
		for (int i = 0; i < static_cast<int>(items.size()); ++i) {
			ImGui::PushID(i);
			if (ImGui::Selectable(items[i].c_str(), selected_idx == i)) {
				selected_idx = i;
			}
			ImGui::PopID();
		}
		ImGui::EndListBox();
	}
	ImGui::SetNextItemWidth(220.0f);
	ImGui::InputTextWithHint("##add_input", hint, &input_buf);
	ImGui::SameLine();
	if (ImGui::Button("Add") && !input_buf.empty()) {
		items.push_back(input_buf);
		doc.SetStrings(key, items);
		input_buf.clear();
	}
	ImGui::SameLine();
	ImGui::BeginDisabled(selected_idx < 0);
	if (ImGui::Button("Remove") && selected_idx >= 0 && selected_idx < static_cast<int>(items.size())) {
		items.erase(items.begin() + selected_idx);
		doc.SetStrings(key, items);
		if (selected_idx >= static_cast<int>(items.size())) {
			selected_idx = static_cast<int>(items.size()) - 1;
		}
	}
	ImGui::EndDisabled();
	ImGui::PopID();
}

static int DrawMbPresetButtons(const int *presets, int count)
{
	int clicked = 0;
	for (int i = 0; i < count; ++i) {
		if (i > 0) {
			ImGui::SameLine();
		}
		char lbl[24];
		std::snprintf(lbl, sizeof(lbl), "%d MB", presets[i]);
		if (ImGui::SmallButton(lbl)) {
			clicked = presets[i];
		}
	}
	return clicked;
}

static void DrawCategoryIcon(ImDrawList *dl, PrefsCategory cat, ImVec2 center, float r, ImU32 col)
{
	const float t = 1.6f;
	switch (cat) {
		case PrefsCategory::Volumes: {
			ImVec2 a(center.x - r, center.y - r * 0.72f);
			ImVec2 b(center.x + r, center.y + r * 0.72f);
			dl->AddRect(a, b, col, 2.5f, 0, t);
			dl->AddLine(ImVec2(a.x, center.y + r * 0.2f), ImVec2(b.x, center.y + r * 0.2f), col, t * 0.85f);
			dl->AddCircleFilled(ImVec2(b.x - r * 0.38f, center.y + r * 0.46f), r * 0.14f, col);
			break;
		}
		case PrefsCategory::GraphicsSound: {
			ImVec2 a(center.x - r, center.y - r * 0.82f);
			ImVec2 b(center.x + r, center.y + r * 0.42f);
			dl->AddRect(a, b, col, 2.0f, 0, t);
			dl->AddLine(ImVec2(center.x, b.y), ImVec2(center.x, center.y + r * 0.82f), col, t);
			dl->AddLine(ImVec2(center.x - r * 0.55f, center.y + r * 0.82f),
			            ImVec2(center.x + r * 0.55f, center.y + r * 0.82f), col, t);
			break;
		}
		case PrefsCategory::KeyboardMouse: {
			ImVec2 a(center.x - r, center.y - r * 0.62f);
			ImVec2 b(center.x + r, center.y + r * 0.62f);
			dl->AddRect(a, b, col, 2.0f, 0, t);
			for (int ix = -1; ix <= 1; ++ix) {
				dl->AddRectFilled(
					ImVec2(center.x + ix * r * 0.48f - 1.2f, center.y - r * 0.25f - 1.0f),
					ImVec2(center.x + ix * r * 0.48f + 1.2f, center.y - r * 0.25f + 1.0f), col);
			}
			dl->AddLine(ImVec2(center.x - r * 0.45f, center.y + r * 0.26f),
			            ImVec2(center.x + r * 0.45f, center.y + r * 0.26f), col, t);
			break;
		}
		case PrefsCategory::MemoryCpuRom: {
			float s = r * 0.62f;
			dl->AddRect(ImVec2(center.x - s, center.y - s), ImVec2(center.x + s, center.y + s), col, 1.5f, 0, t);
			dl->AddRectFilled(ImVec2(center.x - s * 0.42f, center.y - s * 0.42f),
			                  ImVec2(center.x + s * 0.42f, center.y + s * 0.42f), col);
			for (int k = -1; k <= 1; k += 2) {
				float off = k * s * 0.45f;
				dl->AddLine(ImVec2(center.x + off, center.y - r), ImVec2(center.x + off, center.y - s), col, t * 0.85f);
				dl->AddLine(ImVec2(center.x + off, center.y + s), ImVec2(center.x + off, center.y + r), col, t * 0.85f);
				dl->AddLine(ImVec2(center.x - r, center.y + off), ImVec2(center.x - s, center.y + off), col, t * 0.85f);
				dl->AddLine(ImVec2(center.x + s, center.y + off), ImVec2(center.x + r, center.y + off), col, t * 0.85f);
			}
			break;
		}
		case PrefsCategory::NetworkSerial: {
			dl->AddCircle(center, r * 0.88f, col, 20, t);
			dl->AddLine(ImVec2(center.x - r * 0.85f, center.y), ImVec2(center.x + r * 0.85f, center.y), col, t * 0.85f);
			dl->AddEllipse(center, ImVec2(r * 0.42f, r * 0.88f), col, 0.0f, 16, t * 0.85f);
			break;
		}
		case PrefsCategory::JitMisc: {
			for (int i = -1; i <= 1; ++i) {
				float y = center.y + i * r * 0.56f;
				dl->AddLine(ImVec2(center.x - r * 0.9f, y), ImVec2(center.x + r * 0.9f, y), col, t * 0.85f);
				float kx = center.x + (i == 0 ? r * 0.35f : -r * 0.32f);
				dl->AddCircleFilled(ImVec2(kx, y), r * 0.22f, col);
			}
			break;
		}
		default:
			break;
	}
}

static std::string FormatByteSize(uint64_t bytes)
{
	char buf[32];
	if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
		std::snprintf(buf, sizeof(buf), "%.1f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
	} else if (bytes >= 1024ULL * 1024ULL) {
		std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
	} else if (bytes >= 1024ULL) {
		std::snprintf(buf, sizeof(buf), "%.0f KB", static_cast<double>(bytes) / 1024.0);
	} else {
		std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
	}
	return buf;
}

static bool IsPathInsideBundle(const std::string &bundle_dir, const std::string &path)
{
	if (bundle_dir.empty() || path.empty()) {
		return true;
	}
	std::error_code ec;
	fs::path resolved = Utf8ToPath(ResolvePathInBundle(bundle_dir, path));
	fs::path abs = fs::absolute(resolved, ec);
	std::string abs_str = (!ec && !abs.empty()) ? abs.u8string() : resolved.u8string();
	std::string rel = MakeRelativeToBundle(bundle_dir, abs_str);
	return !Utf8ToPath(rel).is_absolute();
}

static constexpr int kScsiMaxTargets = 7;

enum class VolumeType {
	Disk = 0,
	Cdrom,
	Floppy,
	ScsiDisk,
	ScsiCdrom
};

struct VolumeRow {
	VolumeType type = VolumeType::Disk;
	int scsi_id = -1; // -1 = Auto, 0..6 = explicit SCSI ID
	bool read_only = false;
	std::string path;
};

struct ScsiSlotInfo {
	int resolved_id = -1;
	bool duplicate = false;
	bool bus_full = false;
};

static const char *VolumeTypeKey(VolumeType type)
{
	switch (type) {
		case VolumeType::Disk:      return "disk";
		case VolumeType::Cdrom:     return "cdrom";
		case VolumeType::Floppy:    return "floppy";
		case VolumeType::ScsiDisk:  return "scsidisk";
		case VolumeType::ScsiCdrom: return "scsicdrom";
		default:                    return "disk";
	}
}

static const char *VolumeTypeLabel(VolumeType type)
{
	switch (type) {
		case VolumeType::Disk:      return "Disk";
		case VolumeType::Cdrom:     return "CD-ROM";
		case VolumeType::Floppy:    return "Floppy";
		case VolumeType::ScsiDisk:  return "SCSI Disk";
		case VolumeType::ScsiCdrom: return "SCSI CD-ROM";
		default:                    return "Disk";
	}
}

static bool IsScsiVolumeType(VolumeType type)
{
	return type == VolumeType::ScsiDisk || type == VolumeType::ScsiCdrom;
}

static bool IsAlwaysReadOnlyVolumeType(VolumeType type)
{
	return type == VolumeType::Cdrom || type == VolumeType::ScsiCdrom;
}

static bool SupportsSparseBundle(VolumeType type)
{
	return type == VolumeType::Disk || type == VolumeType::ScsiDisk;
}

static ImU32 VolumeTypeDotColor(VolumeType type)
{
	switch (type) {
		case VolumeType::Disk:      return IM_COL32(59, 130, 246, 255);  // Blue
		case VolumeType::Cdrom:     return IM_COL32(20, 184, 166, 255);  // Teal
		case VolumeType::Floppy:    return IM_COL32(245, 158, 11, 255);  // Amber
		case VolumeType::ScsiDisk:  return IM_COL32(168, 85, 247, 255);  // Purple
		case VolumeType::ScsiCdrom: return IM_COL32(192, 132, 252, 255); // Light Purple
		default:                    return IM_COL32(148, 163, 184, 255);
	}
}

static VolumeType VolumeTypeFromKey(const std::string &key)
{
	if (key == "cdrom") {
		return VolumeType::Cdrom;
	}
	if (key == "floppy") {
		return VolumeType::Floppy;
	}
	if (key == "scsidisk") {
		return VolumeType::ScsiDisk;
	}
	if (key == "scsicdrom") {
		return VolumeType::ScsiCdrom;
	}
	return VolumeType::Disk;
}

static VolumeRow ParseVolumeEntry(const PrefsDocument::Entry &e)
{
	VolumeRow row;
	row.type = VolumeTypeFromKey(e.key);
	std::string s = e.value;
	if (IsScsiVolumeType(row.type) && s.size() >= 2 &&
	    s[0] >= '0' && s[0] < '0' + kScsiMaxTargets && s[1] == ':') {
		row.scsi_id = s[0] - '0';
		s.erase(0, 2);
	}
	if (!s.empty() && s[0] == '*') {
		row.read_only = true;
		s.erase(0, 1);
	}
	if (IsAlwaysReadOnlyVolumeType(row.type)) {
		row.read_only = true;
	}
	row.path = std::move(s);
	return row;
}

static PrefsDocument::Entry FormatVolumeEntry(const VolumeRow &r)
{
	std::string val;
	if (IsScsiVolumeType(r.type) && r.scsi_id >= 0 && r.scsi_id < kScsiMaxTargets) {
		val.push_back(static_cast<char>('0' + r.scsi_id));
		val.push_back(':');
	}
	if (!IsAlwaysReadOnlyVolumeType(r.type) && r.read_only) {
		val.push_back('*');
	}
	val += r.path;
	return {VolumeTypeKey(r.type), std::move(val)};
}

// Mirrors ScsiTargetInit() in scsi_target.cpp: explicit IDs reserve first,
// then scsidisk auto-IDs from 0, then scsicdrom auto-IDs from 3.
static std::vector<ScsiSlotInfo> ResolveScsiIds(const std::vector<VolumeRow> &rows)
{
	std::vector<ScsiSlotInfo> info(rows.size());
	bool used[kScsiMaxTargets] = {};
	int explicit_count[kScsiMaxTargets] = {};
	for (const auto &r : rows) {
		if (IsScsiVolumeType(r.type) && r.scsi_id >= 0 && r.scsi_id < kScsiMaxTargets) {
			used[r.scsi_id] = true;
			explicit_count[r.scsi_id]++;
		}
	}

	bool claimed[kScsiMaxTargets] = {};
	for (int pass = 0; pass < 2; ++pass) {
		const VolumeType target_type = (pass == 0) ? VolumeType::ScsiDisk : VolumeType::ScsiCdrom;
		const int start = (pass == 0) ? 0 : 3;
		for (size_t i = 0; i < rows.size(); ++i) {
			if (rows[i].type != target_type) {
				continue;
			}
			int id = rows[i].scsi_id;
			if (id >= 0 && id < kScsiMaxTargets) {
				if (explicit_count[id] > 1) {
					info[i].duplicate = true;
				}
			} else {
				id = -1;
				for (int k = 0; k < kScsiMaxTargets; ++k) {
					int cand = (start + k) % kScsiMaxTargets;
					if (!used[cand]) {
						id = cand;
						used[cand] = true;
						break;
					}
				}
				if (id < 0) {
					info[i].bus_full = true;
					continue;
				}
			}
			if (!claimed[id]) {
				claimed[id] = true;
				info[i].resolved_id = id;
			} else {
				info[i].duplicate = true;
			}
		}
	}
	return info;
}

static VolumeType DetectVolumeTypeFromPath(const std::string &resolved_path)
{
	std::string clean = StripTrailingPathSlashes(resolved_path);
	if (IsSparseBundleImage(clean)) {
		return VolumeType::Disk;
	}
	fs::path p = Utf8ToPath(clean);
	std::string ext = ToLowerAscii(p.extension().u8string());
	if (ext == ".iso" || ext == ".toast" || ext == ".cdr" || ext == ".cue" || ext == ".bin") {
		return VolumeType::Cdrom;
	}
	if (ext == ".flp" || ext == ".image") {
		return VolumeType::Floppy;
	}
	if (ext == ".img") {
		std::error_code ec;
		uint64_t sz = fs::file_size(p, ec);
		if (!ec && (sz == 409600u || sz == 819200u || sz == 1474560u)) {
			return VolumeType::Floppy;
		}
	}
	return VolumeType::Disk;
}

static bool AppendVolumeIfUnique(PrefsDocument &doc, const std::string &bundle_dir,
                                 const std::string &path, VolumeType type)
{
	std::string rel = MakeRelativeToBundle(bundle_dir, StripTrailingPathSlashes(path));
	auto entries = doc.GetEntriesForKeys(VolumePrefKeys());
	for (const auto &e : entries) {
		VolumeRow r = ParseVolumeEntry(e);
		if (r.path == rel) {
			return false;
		}
	}
	VolumeRow added;
	added.type = type;
	added.read_only = IsAlwaysReadOnlyVolumeType(type);
	added.path = rel;
	entries.push_back(FormatVolumeEntry(added));
	doc.SetEntriesForKeys(VolumePrefKeys(), entries);
	return true;
}

static std::string VolumeDisplayName(const std::string &path)
{
	std::string fname = Utf8ToPath(path).filename().u8string();
	return fname.empty() ? path : fname;
}

bool AttachDroppedMediaToPrefs(PrefsDocument &doc,
                               const std::string &bundle_dir,
                               const std::string &path,
                               std::string *status_out)
{
	std::string clean = StripTrailingPathSlashes(path);
	std::error_code ec;
	fs::path p = Utf8ToPath(clean);
	const bool is_sparse = IsSparseBundleImage(clean);
	if (!is_sparse && !fs::is_regular_file(p, ec)) {
		return false;
	}

	std::string ext = ToLowerAscii(p.extension().u8string());
	std::string name_lc = ToLowerAscii(p.filename().u8string());
	std::string rel = MakeRelativeToBundle(bundle_dir, clean);

	const bool is_floppy = !is_sparse && (ext == ".flp" || ext == ".image");
	const bool is_disk = is_sparse || IsRawDiskExtension(ext);
	const bool is_cdrom = !is_sparse && (ext == ".iso" || ext == ".toast" || ext == ".cdr" || ext == ".cue");
	const bool is_rom = !is_sparse && (ext == ".rom" || name_lc == "rom" || name_lc == "mac os rom" ||
	                     name_lc == "macos rom" || name_lc == "newworld86.rom");

	if (is_floppy || is_disk || is_cdrom) {
		VolumeType t = DetectVolumeTypeFromPath(clean);
		if (AppendVolumeIfUnique(doc, bundle_dir, clean, t) && status_out) {
			const char *kind = (t == VolumeType::Floppy) ? "floppy"
			                 : (t == VolumeType::Cdrom)  ? "CD-ROM"
			                                             : "disk";
			*status_out = std::string("Attached ") + kind + ": " + rel;
		}
		return true;
	}
	if (is_rom) {
		doc.SetString("rom", rel);
		if (status_out) {
			*status_out = "Set ROM: " + rel;
		}
		return true;
	}
	return false;
}

static bool CopyFileIntoBundle(const std::string &bundle_dir, const std::string &src_path,
                               std::string &out_rel_name, std::string &out_err)
{
	std::string clean = StripTrailingPathSlashes(src_path);
	std::error_code ec;
	fs::path src = Utf8ToPath(clean);
	const bool is_sparse = IsSparseBundleImage(clean);
	if (!is_sparse && !fs::is_regular_file(src, ec)) {
		out_err = "Source file not found: " + clean;
		return false;
	}
	fs::path dst = Utf8ToPath(bundle_dir) / src.filename();
	if (fs::exists(dst, ec)) {
		out_err = "File already exists in bundle: " + dst.filename().u8string();
		return false;
	}
	if (is_sparse) {
		fs::copy(src, dst, fs::copy_options::recursive, ec);
		if (ec) {
			std::error_code rm_ec;
			fs::remove_all(dst, rm_ec);
		}
	} else {
		fs::copy_file(src, dst, fs::copy_options::none, ec);
	}
	if (ec) {
		out_err = "Copy failed: " + ec.message();
		return false;
	}
	out_rel_name = dst.filename().u8string();
	return true;
}

static bool ParseScreenPref(const std::string &screen, bool &fullscreen, int &w, int &h)
{
	fullscreen = false;
	w = 1024;
	h = 768;
	if (screen.empty()) {
		return false;
	}

	char mode[16] = {};
	int pw = 0, ph = 0;
	if (std::sscanf(screen.c_str(), "%15[^/]/%d/%d", mode, &pw, &ph) == 3) {
		fullscreen = (std::strcmp(mode, "dga") == 0 || std::strcmp(mode, "full") == 0);
		if (pw >= 0) {
			w = pw;
		}
		if (ph >= 0) {
			h = ph;
		}
		return true;
	}
	return false;
}

static std::string FormatScreenPref(bool fullscreen, int w, int h)
{
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%s/%d/%d", fullscreen ? "dga" : "win", w, h);
	return buf;
}

// ============================================================================
// ImGuiPrefsPanel
// ============================================================================

struct ImGuiPrefsPanel::ConvertSession {
	bool open_modal = true;
	std::string orig_key;
	std::string orig_entry;
	std::string dst_path;
	bool delete_original = false;
	uint64_t bytes_done = 0;
	uint64_t bytes_total = 0;
	std::ifstream in;
	std::unique_ptr<disk_generic> dst_disk;
	std::vector<char> buf;
	std::string error;

	~ConvertSession() { ResetIO(dst_disk != nullptr); }

	void ResetIO(bool remove_partial) {
		dst_disk.reset();
		if (in.is_open()) {
			in.close();
		}
		buf.clear();
		buf.shrink_to_fit();
		if (remove_partial && !dst_path.empty()) {
			std::error_code ec;
			fs::remove_all(Utf8ToPath(dst_path), ec);
		}
	}
};

ImGuiPrefsPanel::ImGuiPrefsPanel() = default;
ImGuiPrefsPanel::~ImGuiPrefsPanel() = default;

// Checks the first 1026 bytes of a disk image to warn when switching a flat
// (unpartitioned) volume to SCSI Disk. Returns empty string if valid or blank.
static std::string CheckScsiDiskFormatWarning(const std::string &resolved)
{
	if (resolved.empty()) {
		return {};
	}
	unsigned char buf[1026] = {};
	size_t got = 0;
	if (IsSparseBundleImage(resolved)) {
		std::unique_ptr<disk_generic> probe;
		if (disk_sparsebundle_factory(resolved.c_str(), true, &probe) != disk_generic::DISK_VALID || !probe) {
			return {};
		}
		got = probe->read(buf, 0, sizeof(buf));
	} else {
		std::error_code ec;
		fs::path p = Utf8ToPath(resolved);
		if (!fs::is_regular_file(p, ec)) {
			return {};
		}
		std::ifstream f(p, std::ios::binary);
		if (!f) {
			return {};
		}
		f.read(reinterpret_cast<char *>(buf), sizeof(buf));
		got = static_cast<size_t>(f.gcount());
	}
	if (got < sizeof(buf)) {
		return {};
	}
	// Apple Driver Descriptor Map ("ER") — valid whole-disk partitioned image
	if (buf[0] == 'E' && buf[1] == 'R') {
		return {};
	}
	// All-zero image — blank disk ready to be initialized in Drive Setup
	bool all_zero = true;
	for (unsigned char b : buf) {
		if (b != 0) {
			all_zero = false;
			break;
		}
	}
	if (all_zero) {
		return {};
	}
	const bool is_flat_hfs =
		(buf[1024] == 'B' && buf[1025] == 'D') ||
		(buf[1024] == 'H' && (buf[1025] == '+' || buf[1025] == 'X')) ||
		(buf[1024] == 0xD2 && buf[1025] == 0xD7);
	std::string name = VolumeDisplayName(resolved);
	if (is_flat_hfs) {
		return "Note: " + name + " looks like a flat HFS/HFS+ volume without an Apple Partition Map — Mac OS won't mount it as a SCSI Disk.";
	}
	return "Note: " + name + " has no Apple Partition Map — Mac OS may not mount it as a SCSI Disk.";
}

void ImGuiPrefsPanel::CompactSparseBundle(const std::string &resolved)
{
	loff_t before = 0, after = 0;
	int rc = disk_sparsebundle_compact(resolved.c_str(), &before, &after);
	if (rc == 0) {
		SetFeedback("Compacted " + Utf8ToPath(resolved).filename().u8string() + " (" +
		            FormatByteSize(static_cast<uint64_t>(before)) + " -> " +
		            FormatByteSize(static_cast<uint64_t>(after)) + ").", FeedbackKind::Success, 6.0);
	} else {
		SetFeedback(rc == 1 ? "Cannot compact: sparse bundle is currently in use."
		                    : "Failed to compact sparse bundle.", FeedbackKind::Error, 6.0);
	}
}

void ImGuiPrefsPanel::OpenConvertDiskModal(const std::string &pref_key,
                                           const std::string &disk_entry,
                                           const std::string &resolved,
                                           uint64_t fsize)
{
	convert_ = std::make_unique<ConvertSession>();
	convert_->orig_key = pref_key;
	convert_->orig_entry = disk_entry;
	convert_->bytes_total = fsize;
	fs::path p = Utf8ToPath(resolved);
	convert_->dst_path = UniqueChildPath(p.parent_path(), p.stem().u8string(), ".sparsebundle").u8string();
}

void ImGuiPrefsPanel::SetFeedback(std::string msg, FeedbackKind kind, double duration_secs)
{
	copy_feedback_ = std::move(msg);
	copy_feedback_kind_ = kind;
	copy_feedback_until_ = ImGui::GetTime() + duration_secs;
}

bool ImGuiPrefsPanel::TryCopyIntoBundle(const std::string &bundle_dir,
                                        const std::string &resolved_src,
                                        std::string &out_rel)
{
	std::string err;
	bool ok = CopyFileIntoBundle(bundle_dir, resolved_src, out_rel, err);
	SetFeedback(ok ? ("Copied " + out_rel + " into bundle.") : err,
	            ok ? FeedbackKind::Success : FeedbackKind::Error);
	return ok;
}

void ImGuiPrefsPanel::DrawCopyFeedback() const
{
	if (ImGui::GetTime() < copy_feedback_until_ && !copy_feedback_.empty()) {
		ImVec4 col = (copy_feedback_kind_ == FeedbackKind::Error) ? ColorError()
		           : (copy_feedback_kind_ == FeedbackKind::Warning) ? ColorWarning()
		                                                            : ColorSuccess();
		ImGui::PushStyleColor(ImGuiCol_Text, col);
		ImGui::TextWrapped("%s", copy_feedback_.c_str());
		ImGui::PopStyleColor();
	}
}

void ImGuiPrefsPanel::ResetTransientState()
{
	selected_volume_idx_ = -1;
	selected_redir_idx_ = -1;
	selected_host_domain_idx_ = -1;
	cached_rom_path_.clear();
	cached_rom_info_ = {};
	open_create_disk_modal_ = false;
	new_disk_path_.clear();
	new_disk_overwrite_ = false;
	new_disk_sparse_ = true;
	create_disk_error_.clear();
	convert_.reset();
	copy_feedback_.clear();
	copy_feedback_kind_ = FeedbackKind::Success;
	copy_feedback_until_ = 0.0;
	new_redir_input_.clear();
	new_host_domain_input_.clear();
	custom_resolution_mode_ = false;
	custom_ether_mode_ = false;
	custom_serial_mode_[0] = false;
	custom_serial_mode_[1] = false;
	zap_pram_feedback_until_ = 0.0;
	if (dialog_guard_) {
		++dialog_guard_->generation;
	}
}

void ImGuiPrefsPanel::Draw(const std::shared_ptr<PrefsDocument> &doc,
                           VmArch arch,
                           const std::string &bundle_dir,
                           NativeFileDialog &dialogs,
                           void *native_window,
                           const PrefsPanelCallbacks &callbacks)
{
	if (!doc) {
		return;
	}
	if (dialog_guard_) {
		dialog_guard_->read_only = callbacks.read_only;
	}

	std::weak_ptr<DialogGuard> weak_guard = dialog_guard_;
	uint64_t gen = dialog_guard_->generation;
	auto can_mutate = [weak_guard, gen]() {
		auto g = weak_guard.lock();
		return g && g->generation == gen && !g->read_only;
	};

	DrawContext ctx{doc, arch, bundle_dir, dialogs, native_window, callbacks, std::move(can_mutate)};
	const float ui_s = ImGui::GetFontSize() / 15.0f;
	const float sidebar_w = 192.0f * ui_s;

	// Left category sidebar (stays interactive even when VM is running/read-only)
	ImGui::BeginChild("##PrefsSidebar", ImVec2(sidebar_w, 0.0f), ImGuiChildFlags_Borders,
	                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
	DrawSidebar(ctx);
	ImGui::EndChild();

	ImGui::SameLine();

	// Right active settings content area
	ImGui::BeginChild("##PrefsContent", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders);
	ImGui::BeginDisabled(callbacks.read_only);
	switch (active_category_) {
		case PrefsCategory::Volumes:       DrawVolumesTab(ctx); break;
		case PrefsCategory::GraphicsSound: DrawGraphicsSoundTab(ctx); break;
		case PrefsCategory::KeyboardMouse: DrawKeyboardMouseTab(ctx); break;
		case PrefsCategory::MemoryCpuRom:  DrawMemoryCpuRomTab(ctx); break;
		case PrefsCategory::NetworkSerial: DrawNetworkSerialTab(ctx); break;
		case PrefsCategory::JitMisc:       DrawJitMiscTab(ctx); break;
		default: break;
	}
	ImGui::EndDisabled();
	ImGui::EndChild();

	DrawCreateDiskModal(ctx);
	DrawConvertDiskModal(ctx);
}

void ImGuiPrefsPanel::DrawSidebar(const DrawContext &ctx)
{
	static const struct {
		PrefsCategory cat;
		const char *label;
	} kItems[] = {
		{PrefsCategory::MemoryCpuRom,  "Emulator"},
		{PrefsCategory::Volumes,       "Volumes"},
		{PrefsCategory::GraphicsSound, "Graphics & Sound"},
		{PrefsCategory::KeyboardMouse, "Keyboard & Mouse"},
		{PrefsCategory::NetworkSerial, "Network & Serial"},
		{PrefsCategory::JitMisc,       "Miscellaneous"},
	};

	const float ui_s = ImGui::GetFontSize() / 15.0f;
	ImGui::Spacing();
	{
		const bool is_68k = (ctx.arch == VmArch::M68k);
		const macemu_ui::ArchBadgeColors badge = macemu_ui::GetArchBadgeColors(is_68k, ctx.callbacks.is_dark_theme);

		ImGui::PushStyleColor(ImGuiCol_Button, badge.bg);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, badge.bg);
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, badge.bg);
		ImGui::PushStyleColor(ImGuiCol_Text, badge.fg);
		ImGui::PushStyleColor(ImGuiCol_Border, badge.border);
		ImGui::Button(is_68k ? "68k  |  Basilisk II" : "PPC  |  SheepShaver", ImVec2(-1.0f, 28.0f * ui_s));
		ImGui::PopStyleColor(5);
	}
	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	ImDrawList *dl = ImGui::GetWindowDrawList();
	for (const auto &item : kItems) {
		const bool selected = (active_category_ == item.cat);
		ImGui::PushID(static_cast<int>(item.cat));

		ImVec2 pos = ImGui::GetCursorScreenPos();
		float avail_w = ImGui::GetContentRegionAvail().x;
		float item_h = 34.0f * ui_s;

		if (selected) {
			ImGui::PushStyleColor(ImGuiCol_Header, ImGui::GetStyleColorVec4(ImGuiCol_TabSelected));
			ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImGui::GetStyleColorVec4(ImGuiCol_TabSelected));
		}

		if (ImGui::Selectable("##cat", selected, 0, ImVec2(avail_w, item_h))) {
			active_category_ = item.cat;
		}

		if (selected) {
			ImGui::PopStyleColor(2);
		}

		ImU32 icon_col = selected ? IM_COL32(255, 255, 255, 255) : ImGui::GetColorU32(ImGuiCol_TextDisabled);
		ImU32 text_col = selected ? IM_COL32(255, 255, 255, 255) : ImGui::GetColorU32(ImGuiCol_Text);
		DrawCategoryIcon(dl, item.cat, ImVec2(pos.x + 17.0f * ui_s, pos.y + item_h * 0.5f), 7.5f * ui_s, icon_col);
		float text_y = pos.y + (item_h - ImGui::GetFontSize()) * 0.5f;
		dl->AddText(ImVec2(pos.x + 34.0f * ui_s, text_y), text_col, item.label);

		ImGui::PopID();
	}

	if (ctx.callbacks.on_toggle_theme) {
		const float footer_needed = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y + 4.0f;
		float remaining = ImGui::GetContentRegionAvail().y;
		if (remaining > footer_needed) {
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() + remaining - footer_needed);
		}
		ImGui::Separator();
		ImGui::Spacing();
		if (ImGui::Button(ctx.callbacks.is_dark_theme ? "Switch to Light Theme" : "Switch to Dark Theme",
		                  ImVec2(-1.0f, 0.0f))) {
			ctx.callbacks.on_toggle_theme();
		}
	}
}

static void DrawDragDropInsertBar(ImDrawList *window_dl, const ImVec2 &rmin, const ImVec2 &rmax,
                                  float line_y, float ui_s)
{
	const float dot_r = 3.5f * ui_s;
	const ImVec2 clip_min = window_dl->GetClipRectMin();
	const ImVec2 clip_max = window_dl->GetClipRectMax();
	const float x_min = std::max(rmin.x, clip_min.x);
	const float x_max = std::min(rmax.x, clip_max.x);
	if (clip_min.y + dot_r <= clip_max.y - dot_r) {
		line_y = std::clamp(line_y, clip_min.y + dot_r, clip_max.y - dot_r);
	}
	ImDrawList *fg = ImGui::GetForegroundDrawList();
	fg->PushClipRect(clip_min, clip_max, true);
	const ImU32 col = ImGui::GetColorU32(ImGuiCol_DragDropTarget);
	fg->AddLine(ImVec2(x_min, line_y), ImVec2(x_max, line_y), col, 2.5f * ui_s);
	fg->AddCircleFilled(ImVec2(x_min + dot_r, line_y), dot_r, col);
	fg->PopClipRect();
}

void HandleDragDropReorderTarget(const char *payload_type, int row_idx,
                                 float ui_s, int &drag_src, int &drag_dst,
                                 float override_line_y)
{
	const ImVec2 rmin = ImGui::GetItemRectMin();
	const ImVec2 rmax = ImGui::GetItemRectMax();
	ImDrawList *window_dl = ImGui::GetWindowDrawList();

	if (ImGui::BeginDragDropTarget()) {
		const ImGuiDragDropFlags accept_flags =
			ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect;
		if (const ImGuiPayload *payload = ImGui::AcceptDragDropPayload(payload_type, accept_flags)) {
			if (payload->Data && payload->DataSize == sizeof(int)) {
				int from = *static_cast<const int *>(payload->Data);
				float line_y = (override_line_y >= 0.0f)
					? override_line_y
					: ((from == row_idx)
						? ((ImGui::GetMousePos().y < (rmin.y + rmax.y) * 0.5f) ? rmin.y : rmax.y)
						: ((from > row_idx) ? rmin.y : rmax.y));
				DrawDragDropInsertBar(window_dl, rmin, rmax, line_y, ui_s);
				if (payload->IsDelivery() && from != row_idx) {
					drag_src = from;
					drag_dst = row_idx;
				}
			}
		}
		ImGui::EndDragDropTarget();
		return;
	}

	// BeginDragDropTarget() skips the drag source item itself; still draw the bar when hovering it.
	if (const ImGuiPayload *active = ImGui::GetDragDropPayload()) {
		if (active->IsDataType(payload_type) && active->Data && active->DataSize == sizeof(int)) {
			int from = *static_cast<const int *>(active->Data);
			if (from == row_idx && ImGui::IsMouseHoveringRect(rmin, rmax)) {
				float line_y = (override_line_y >= 0.0f)
					? override_line_y
					: ((ImGui::GetMousePos().y < (rmin.y + rmax.y) * 0.5f) ? rmin.y : rmax.y);
				DrawDragDropInsertBar(window_dl, rmin, rmax, line_y, ui_s);
			}
		}
	}
}

void ImGuiPrefsPanel::DrawVolumesTab(const DrawContext &ctx)
{
	PrefsDocument &doc = *ctx.doc;
	std::weak_ptr<PrefsDocument> weak_doc = ctx.doc;

	SectionHeader("Volumes");
	ImGui::TextDisabled("Drag rows or use Up/Down to reorder. Click Type to switch drivers or set SCSI ID.");

	auto raw_entries = doc.GetEntriesForKeys(VolumePrefKeys());
	std::vector<VolumeRow> rows;
	rows.reserve(raw_entries.size());
	for (const auto &e : raw_entries) {
		rows.push_back(ParseVolumeEntry(e));
	}
	if (selected_volume_idx_ >= static_cast<int>(rows.size())) {
		selected_volume_idx_ = static_cast<int>(rows.size()) - 1;
	}

	std::vector<ScsiSlotInfo> scsi_info = ResolveScsiIds(rows);
	const bool nocdrom = doc.GetBool("nocdrom", false);
	int bootdrive = doc.GetInt("bootdrive", 0);
	int bootdriver = doc.GetInt("bootdriver", 0);
	int bootscsi = doc.GetInt("bootscsi", -1);

	int boot_disk_row = -1;
	if (bootscsi < 0 && bootdriver == 0 && bootdrive >= 1) {
		int disk_ord = 0;
		for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
			if (rows[i].type == VolumeType::Disk) {
				++disk_ord;
				if (disk_ord == bootdrive) {
					boot_disk_row = i;
					break;
				}
			}
		}
	}
	int boot_scsi_row = -1;
	if (bootscsi >= 0 && bootscsi < kScsiMaxTargets) {
		for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
			if (IsScsiVolumeType(rows[i].type) && scsi_info[i].resolved_id == bootscsi) {
				boot_scsi_row = i;
				break;
			}
		}
	}

	auto commit_rows = [&](int new_boot_disk_row, int new_boot_scsi_row) {
		std::vector<PrefsDocument::Entry> out;
		out.reserve(rows.size());
		for (const auto &r : rows) {
			out.push_back(FormatVolumeEntry(r));
		}
		doc.SetEntriesForKeys(VolumePrefKeys(), out);
		scsi_info = ResolveScsiIds(rows);

		if (boot_disk_row >= 0) {
			if (new_boot_disk_row >= 0 && new_boot_disk_row < static_cast<int>(rows.size()) &&
			    rows[new_boot_disk_row].type == VolumeType::Disk) {
				int ord = 0;
				for (int j = 0; j <= new_boot_disk_row; ++j) {
					if (rows[j].type == VolumeType::Disk) {
						++ord;
					}
				}
				bootdrive = ord;
				doc.SetInt("bootdrive", ord);
				boot_disk_row = new_boot_disk_row;
			} else {
				bootdrive = 0;
				doc.SetInt("bootdrive", 0);
				boot_disk_row = -1;
			}
		}
		if (boot_scsi_row >= 0) {
			if (new_boot_scsi_row >= 0 && new_boot_scsi_row < static_cast<int>(rows.size()) &&
			    IsScsiVolumeType(rows[new_boot_scsi_row].type) &&
			    scsi_info[new_boot_scsi_row].resolved_id >= 0) {
				bootscsi = scsi_info[new_boot_scsi_row].resolved_id;
				doc.SetInt("bootscsi", bootscsi);
				boot_scsi_row = new_boot_scsi_row;
			} else {
				bootscsi = -1;
				bootdriver = 0;
				bootdrive = 0;
				doc.SetInt("bootscsi", -1);
				doc.SetInt("bootdriver", 0);
				doc.SetInt("bootdrive", 0);
				boot_scsi_row = -1;
				boot_disk_row = -1;
			}
		}
	};

	const float ui_s = ImGui::GetFontSize() / 15.0f;
	const float table_h = 220.0f * ui_s;
	const float type_col_w = std::max(174.0f * ui_s, ImGui::CalcTextSize("SCSI CD-ROM (Auto 6)").x + 44.0f * ui_s);
	int drag_src = -1;
	int drag_dst = -1;
	if (ImGui::BeginTable("##VolumesTable", 4,
	                      ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
	                      ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
	                      ImVec2(0.0f, table_h))) {
		ImGui::TableSetupScrollFreeze(0, 1);
		ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, type_col_w);
		ImGui::TableSetupColumn("Volume Path", ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 74.0f * ui_s);
		ImGui::TableSetupColumn("Read-Only", ImGuiTableColumnFlags_WidthFixed, 72.0f * ui_s);
		ImGui::TableHeadersRow();

		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f, 3.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.0f, 0.5f));
		const float row_h = ImGui::GetFrameHeight();
		const ImU32 col_hdr = ImGui::GetColorU32(ImGuiCol_Header);
		const ImU32 col_hdr_hov = ImGui::GetColorU32(ImGuiCol_HeaderHovered);
		const ImU32 col_hdr_act = ImGui::GetColorU32(ImGuiCol_HeaderActive);

		for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
			ImGui::TableNextRow(0, row_h);
			ImGui::PushID(i);

			VolumeRow &row = rows[i];
			std::string resolved = StripTrailingPathSlashes(ResolvePathInBundle(ctx.bundle_dir, row.path));
			std::error_code ec;
			fs::path resolved_path = Utf8ToPath(resolved);
			const bool exists = fs::exists(resolved_path, ec);
			const bool is_reg_file = exists && fs::is_regular_file(resolved_path, ec);
			bool is_sparse = false;
			uint64_t fsize = 0;
			if (is_reg_file) {
				ec.clear();
				uint64_t sz = fs::file_size(resolved_path, ec);
				if (!ec) {
					fsize = sz;
				}
			} else if (exists) {
				is_sparse = IsSparseBundleImage(resolved, &fsize);
			}

			// Column 0: Type (with SCSI ID in parens + popup to pick type & SCSI ID)
			ImGui::TableSetColumnIndex(0);
			{
				const ScsiSlotInfo si = scsi_info[i];
				std::string type_text = VolumeTypeLabel(row.type);
				bool warn_type = false;
				bool err_type = false;
				if (IsScsiVolumeType(row.type)) {
					if (si.bus_full) {
						type_text += " (Full)";
						err_type = true;
					} else if (row.scsi_id >= 0) {
						type_text += " (" + std::to_string(row.scsi_id) + (si.duplicate ? "!" : "") + ")";
						warn_type = si.duplicate;
					} else if (si.resolved_id >= 0) {
						type_text += " (Auto " + std::to_string(si.resolved_id) + ")";
					} else {
						type_text += " (Auto)";
					}
				}

				const float btn_w = ImGui::GetContentRegionAvail().x;
				ImVec2 p0 = ImGui::GetCursorScreenPos();
				ImVec2 p1(p0.x + btn_w, p0.y + row_h);
				ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
				ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_FrameBgHovered));
				ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::GetStyleColorVec4(ImGuiCol_FrameBgActive));
				if (ImGui::Button("##type_btn", ImVec2(btn_w, row_h))) {
					selected_volume_idx_ = i;
					if (!ctx.callbacks.read_only) {
						ImGui::OpenPopup("##TypePopup");
					}
				}
				ImGui::PopStyleColor(3);

				if (err_type && ImGui::BeginItemTooltip()) {
					ImGui::TextUnformatted("All 7 SCSI IDs (0-6) are already in use; this device will be ignored.");
					ImGui::EndTooltip();
				} else if (warn_type && ImGui::BeginItemTooltip()) {
					if (si.resolved_id >= 0) {
						ImGui::Text("Duplicate SCSI ID %d; this device will be mounted, others with this ID will be ignored.", row.scsi_id);
					} else {
						ImGui::Text("Duplicate SCSI ID %d; another device already claimed this ID, so this device will be ignored.", row.scsi_id);
					}
					ImGui::EndTooltip();
				}

				// Draw colored dot, type text, and dropdown chevron inside the button
				ImDrawList *dl = ImGui::GetWindowDrawList();
				const float cy = (p0.y + p1.y) * 0.5f;
				const float dot_r = 3.5f * ui_s;
				const float dot_x = p0.x + 8.0f * ui_s + dot_r;
				dl->AddCircleFilled(ImVec2(dot_x, cy), dot_r, VolumeTypeDotColor(row.type));

				ImU32 text_col = err_type ? ImGui::GetColorU32(ColorError())
				               : (warn_type ? ImGui::GetColorU32(ColorWarning())
				                            : ImGui::GetColorU32(ImGuiCol_Text));
				const float text_x = dot_x + dot_r + 6.0f * ui_s;
				const float arrow_area = 16.0f * ui_s;
				ImVec2 text_sz = ImGui::CalcTextSize(type_text.c_str());
				const float text_y = cy - text_sz.y * 0.5f;
				dl->PushClipRect(ImVec2(text_x, p0.y), ImVec2(std::max(text_x, p1.x - arrow_area), p1.y), true);
				dl->AddText(ImVec2(text_x, text_y), text_col, type_text.c_str());
				dl->PopClipRect();

				// Dropdown chevron
				const float ax = p1.x - 10.0f * ui_s;
				const float aw = 3.5f * ui_s;
				const float ah = 2.0f * ui_s;
				ImU32 arrow_col = ImGui::GetColorU32(ImGuiCol_TextDisabled);
				dl->AddTriangleFilled(ImVec2(ax - aw, cy - ah), ImVec2(ax + aw, cy - ah), ImVec2(ax, cy + ah + 1.0f * ui_s), arrow_col);

				if (ImGui::BeginPopup("##TypePopup")) {
					if (ctx.callbacks.read_only) {
						ImGui::CloseCurrentPopup();
					} else {
						selected_volume_idx_ = i;
						auto set_row_type = [&](VolumeType new_type, bool close_popup) {
							if (row.type != new_type) {
								const bool was_always_ro = IsAlwaysReadOnlyVolumeType(row.type);
								const bool was_scsi = IsScsiVolumeType(row.type);
								row.type = new_type;
								if (!IsScsiVolumeType(new_type) || !was_scsi) {
									row.scsi_id = -1;
								}
								if (IsAlwaysReadOnlyVolumeType(new_type)) {
									row.read_only = true;
								} else if (was_always_ro) {
									row.read_only = false;
								}
								commit_rows(boot_disk_row, boot_scsi_row);
								if (new_type == VolumeType::ScsiDisk) {
									std::string warn = CheckScsiDiskFormatWarning(resolved);
									if (!warn.empty()) {
										SetFeedback(std::move(warn), FeedbackKind::Warning, 8.0);
									}
								} else if (copy_feedback_kind_ == FeedbackKind::Warning) {
									copy_feedback_.clear();
									copy_feedback_until_ = 0.0;
								}
							}
							if (close_popup) {
								ImGui::CloseCurrentPopup();
							}
						};

						auto draw_type_option = [&](VolumeType opt, bool close_popup) {
							const bool is_cur = (row.type == opt);
							ImVec2 op_pos = ImGui::GetCursorScreenPos();
							const float opt_h = ImGui::GetTextLineHeight();
							if (ImGui::Selectable((std::string("    ") + VolumeTypeLabel(opt)).c_str(), is_cur,
							                      close_popup ? ImGuiSelectableFlags_None : ImGuiSelectableFlags_NoAutoClosePopups)) {
								set_row_type(opt, close_popup);
							}
							ImGui::GetWindowDrawList()->AddCircleFilled(
								ImVec2(op_pos.x + 6.0f * ui_s, op_pos.y + opt_h * 0.5f),
								3.5f * ui_s, VolumeTypeDotColor(opt));
						};

						draw_type_option(VolumeType::Disk, true);
						draw_type_option(VolumeType::Cdrom, true);
						draw_type_option(VolumeType::Floppy, true);
						ImGui::Separator();
						draw_type_option(VolumeType::ScsiDisk, false);
						draw_type_option(VolumeType::ScsiCdrom, false);

						if (IsScsiVolumeType(row.type)) {
							ImGui::Separator();
							ImGui::TextDisabled("SCSI ID");

							// Determine which IDs are claimed by other SCSI rows (prefer mounted owner; distinguish pinned vs auto)
							int owner_row[kScsiMaxTargets];
							bool owner_pinned[kScsiMaxTargets] = {};
							for (int k = 0; k < kScsiMaxTargets; ++k) {
								owner_row[k] = -1;
							}
							for (int j = 0; j < static_cast<int>(rows.size()); ++j) {
								if (j == i || !IsScsiVolumeType(rows[j].type)) {
									continue;
								}
								if (scsi_info[j].resolved_id >= 0 && scsi_info[j].resolved_id < kScsiMaxTargets) {
									owner_row[scsi_info[j].resolved_id] = j;
									owner_pinned[scsi_info[j].resolved_id] = (rows[j].scsi_id >= 0);
								}
							}
							for (int j = 0; j < static_cast<int>(rows.size()); ++j) {
								if (j == i || !IsScsiVolumeType(rows[j].type)) {
									continue;
								}
								if (rows[j].scsi_id >= 0 && rows[j].scsi_id < kScsiMaxTargets && owner_row[rows[j].scsi_id] < 0) {
									owner_row[rows[j].scsi_id] = j;
									owner_pinned[rows[j].scsi_id] = true;
								}
							}

							std::string auto_label = "Auto";
							if (row.scsi_id < 0 && scsi_info[i].resolved_id >= 0) {
								auto_label += " (" + std::to_string(scsi_info[i].resolved_id) + ")";
							}
							if (ImGui::Selectable(auto_label.c_str(), row.scsi_id < 0)) {
								if (row.scsi_id != -1) {
									row.scsi_id = -1;
									commit_rows(boot_disk_row, boot_scsi_row);
								}
								ImGui::CloseCurrentPopup();
							}

							const float id_btn_w = 26.0f * ui_s;
							for (int id = 0; id < kScsiMaxTargets; ++id) {
								if (id > 0) {
									ImGui::SameLine(0.0f, 4.0f * ui_s);
								}
								const bool is_sel_id = (row.scsi_id == id);
								const bool pinned_other = (owner_row[id] >= 0 && owner_pinned[id]);
								if (is_sel_id) {
									ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
								} else if (pinned_other) {
									ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
								}
								char id_buf[16];
								std::snprintf(id_buf, sizeof(id_buf), "%d##id%d", id, id);
								if (ImGui::Button(id_buf, ImVec2(id_btn_w, 0.0f))) {
									if (row.scsi_id != id) {
										row.scsi_id = id;
										commit_rows(boot_disk_row, boot_scsi_row);
									}
									ImGui::CloseCurrentPopup();
								}
								if (is_sel_id || pinned_other) {
									ImGui::PopStyleColor();
								}
								if (owner_row[id] >= 0 && ImGui::BeginItemTooltip()) {
									std::string dname = VolumeDisplayName(rows[owner_row[id]].path);
									ImGui::Text("%s %s", owner_pinned[id] ? "Pinned by" : "Auto-assigned to", dname.c_str());
									ImGui::EndTooltip();
								}
							}
						}
					}

					ImGui::EndPopup();
				}
			}

			// Column 1: Volume Path (row selection + drag-drop + context menu)
			ImGui::TableSetColumnIndex(1);
			const bool dimmed_cd = (row.type == VolumeType::Cdrom && nocdrom);
			bool is_sel = (selected_volume_idx_ == i);
			ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0, 0, 0, 0));
			ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0, 0, 0, 0));
			ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0, 0, 0, 0));
			if (dimmed_cd) {
				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
			}
			if (ImGui::Selectable(row.path.c_str(), is_sel,
			                      ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap,
			                      ImVec2(0.0f, row_h))) {
				selected_volume_idx_ = i;
				is_sel = true;
			}
			if (dimmed_cd) {
				ImGui::PopStyleColor();
			}
			ImGui::PopStyleColor(3);
			const bool row_hovered = ImGui::IsItemHovered();
			const bool row_held = ImGui::IsItemActive();
			if (dimmed_cd && ImGui::BeginItemTooltip()) {
				ImGui::TextUnformatted("Ignored while 'Disable built-in CD-ROM driver' is checked.");
				ImGui::EndTooltip();
			}
			if (is_sel || row_hovered) {
				ImU32 row_bg = (row_held && row_hovered) ? col_hdr_act
				             : (row_hovered ? col_hdr_hov : col_hdr);
				ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, row_bg);
			}
			if (!ctx.callbacks.read_only) {
				if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_None)) {
					ImGui::SetDragDropPayload("MACEMU_VOL_IDX", &i, sizeof(int));
					ImGui::TextUnformatted(row.path.c_str());
					ImGui::EndDragDropSource();
				}
				HandleDragDropReorderTarget("MACEMU_VOL_IDX", i, ui_s, drag_src, drag_dst);
			}
			if (ImGui::BeginPopupContextItem()) {
				selected_volume_idx_ = i;
				if (ImGui::MenuItem(kRevealInFileManagerLabel, nullptr, false, exists)) {
					RevealInFileManager(resolved);
				}
				if (!ctx.callbacks.read_only && SupportsSparseBundle(row.type) &&
				    (is_sparse || (is_reg_file && fsize > 0))) {
					ImGui::Separator();
					if (is_sparse && ImGui::MenuItem("Compact Sparse Bundle")) {
						CompactSparseBundle(resolved);
					} else if (!is_sparse && ImGui::MenuItem("Convert to Sparse Bundle...")) {
						PrefsDocument::Entry formatted = FormatVolumeEntry(row);
						OpenConvertDiskModal(formatted.key, formatted.value, resolved, fsize);
					}
				}
				ImGui::EndPopup();
			}

			// Column 2: Size
			ImGui::TableSetColumnIndex(2);
			ImGui::AlignTextToFramePadding();
			if (!exists) {
				ImGui::TextColored(ColorError(), "Missing");
			} else if (fsize > 0) {
				ImGui::TextDisabled("%s", FormatByteSize(fsize).c_str());
				if (is_sparse && ImGui::BeginItemTooltip()) {
					ImGui::Text("Sparse Bundle (max %s)", FormatByteSize(fsize).c_str());
					ImGui::EndTooltip();
				}
			} else {
				ImGui::TextDisabled("--");
			}

			// Column 3: Read-Only
			ImGui::TableSetColumnIndex(3);
			{
				const float cb_w = ImGui::GetFrameHeight();
				float col_w = ImGui::GetContentRegionAvail().x;
				if (col_w > cb_w) {
					ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (col_w - cb_w) * 0.5f);
				}
				const bool always_ro = IsAlwaysReadOnlyVolumeType(row.type);
				bool ro_val = always_ro ? true : row.read_only;
				ImGui::BeginDisabled(always_ro);
				if (ImGui::Checkbox("##ro", &ro_val) && !always_ro) {
					row.read_only = ro_val;
					commit_rows(boot_disk_row, boot_scsi_row);
				}
				ImGui::EndDisabled();
			}

			ImGui::PopID();
		}
		ImGui::PopStyleVar(2);
		ImGui::EndTable();
	}

	if (drag_src >= 0 && drag_dst >= 0 &&
	    drag_src < static_cast<int>(rows.size()) &&
	    drag_dst < static_cast<int>(rows.size()) &&
	    drag_src != drag_dst) {
		VolumeRow moved = std::move(rows[drag_src]);
		rows.erase(rows.begin() + drag_src);
		rows.insert(rows.begin() + drag_dst, std::move(moved));
		selected_volume_idx_ = drag_dst;
		auto shift_idx = [&](int idx) {
			if (idx < 0) {
				return -1;
			}
			if (idx == drag_src) {
				return drag_dst;
			}
			if (drag_src < idx && idx <= drag_dst) {
				return idx - 1;
			}
			if (drag_dst <= idx && idx < drag_src) {
				return idx + 1;
			}
			return idx;
		};
		commit_rows(shift_idx(boot_disk_row), shift_idx(boot_scsi_row));
	}

	auto pick_volume = [&](bool folder) {
		std::string bundle_dir = ctx.bundle_dir;
		auto can_mutate = ctx.can_mutate;
		auto on_pick = [this, weak_doc, can_mutate, bundle_dir, folder](const std::string &path) {
			if (!can_mutate()) {
				return;
			}
			if (folder && !IsSparseBundleImage(path)) {
				SetFeedback("Selected folder is not a valid sparse bundle.", FeedbackKind::Error);
				return;
			}
			if (auto d = weak_doc.lock()) {
				VolumeType detected = folder ? VolumeType::Disk : DetectVolumeTypeFromPath(path);
				AppendVolumeIfUnique(*d, bundle_dir, path, detected);
			}
		};
		if (folder) {
			ctx.dialogs.OpenFolder(ctx.native_window, ctx.bundle_dir, std::move(on_pick));
		} else {
			ctx.dialogs.OpenFile(
				ctx.native_window, ctx.bundle_dir,
				{{"Mac Volume Images", "dsk;img;hfv;hda;hdv;raw;toast;iso;dmg;cdr;cue;bin;flp;image;sparsebundle"},
				 {"All Files", "*"}},
				std::move(on_pick));
		}
	};
#ifdef __APPLE__
	if (ImGui::Button("Add...")) {
		pick_volume(false);
	}
#else
	if (ImGui::Button("Add...")) {
		ImGui::OpenPopup("##AddVolumePopup");
	}
	if (ImGui::BeginPopup("##AddVolumePopup")) {
		if (ImGui::MenuItem("Add Volume Image...")) {
			pick_volume(false);
		}
		if (ImGui::MenuItem("Add Sparse Bundle Folder...")) {
			pick_volume(true);
		}
		ImGui::EndPopup();
	}
#endif
	ImGui::SameLine();
	if (ImGui::Button("Create...")) {
		new_disk_size_mb_ = (ctx.arch == VmArch::M68k) ? 128 : 512;
		new_disk_sparse_ = true;
		fs::path base_dir = ctx.bundle_dir.empty() ? fs::path(".") : Utf8ToPath(ctx.bundle_dir);
		fs::path candidate = UniqueChildPath(base_dir, "MacOS", ".sparsebundle");
		new_disk_path_ = ctx.bundle_dir.empty() ? candidate.filename().u8string() : candidate.u8string();
		new_disk_overwrite_ = false;
		create_disk_error_.clear();
		open_create_disk_modal_ = true;
	}
	ImGui::SameLine();
	ImGui::BeginDisabled(selected_volume_idx_ < 0);
	if (ImGui::Button("Remove") && selected_volume_idx_ >= 0 && selected_volume_idx_ < static_cast<int>(rows.size())) {
		const int rem = selected_volume_idx_;
		rows.erase(rows.begin() + rem);
		auto after_remove = [&](int idx) {
			if (idx < 0 || idx == rem) {
				return -1;
			}
			return (idx > rem) ? (idx - 1) : idx;
		};
		commit_rows(after_remove(boot_disk_row), after_remove(boot_scsi_row));
		if (selected_volume_idx_ >= static_cast<int>(rows.size())) {
			selected_volume_idx_ = static_cast<int>(rows.size()) - 1;
		}
	}
	auto swap_rows = [&](int a, int b) {
		std::swap(rows[a], rows[b]);
		selected_volume_idx_ = b;
		auto after_swap = [&](int idx) {
			if (idx == a) { return b; }
			if (idx == b) { return a; }
			return idx;
		};
		commit_rows(after_swap(boot_disk_row), after_swap(boot_scsi_row));
	};
	ImGui::SameLine();
	ImGui::BeginDisabled(selected_volume_idx_ <= 0);
	if (ImGui::Button("Up") && selected_volume_idx_ > 0) {
		swap_rows(selected_volume_idx_, selected_volume_idx_ - 1);
	}
	ImGui::EndDisabled();
	ImGui::SameLine();
	ImGui::BeginDisabled(selected_volume_idx_ < 0 || selected_volume_idx_ >= static_cast<int>(rows.size()) - 1);
	if (ImGui::Button("Down") && selected_volume_idx_ >= 0 && selected_volume_idx_ + 1 < static_cast<int>(rows.size())) {
		swap_rows(selected_volume_idx_, selected_volume_idx_ + 1);
	}
	ImGui::EndDisabled();
	bool can_reveal = false;
	{
		std::string reveal_path;
		if (selected_volume_idx_ >= 0 && selected_volume_idx_ < static_cast<int>(rows.size())) {
			reveal_path = ResolvePathInBundle(ctx.bundle_dir, rows[selected_volume_idx_].path);
			std::error_code ec;
			can_reveal = fs::exists(Utf8ToPath(reveal_path), ec);
		}
		ImGui::SameLine();
		ImGui::BeginDisabled(!can_reveal);
		if (ImGui::Button("Reveal") && can_reveal) {
			RevealInFileManager(reveal_path);
		}
		if (ImGui::BeginItemTooltip()) {
			ImGui::TextUnformatted(kRevealInFileManagerLabel);
			ImGui::EndTooltip();
		}
		ImGui::EndDisabled();
	}
	if (!ctx.bundle_dir.empty() && can_reveal && selected_volume_idx_ >= 0 &&
	    selected_volume_idx_ < static_cast<int>(rows.size()) &&
	    !IsAlwaysReadOnlyVolumeType(rows[selected_volume_idx_].type)) {
		const std::string &raw_path = rows[selected_volume_idx_].path;
		if (!IsPathInsideBundle(ctx.bundle_dir, raw_path)) {
			ImGui::SameLine();
			if (ImGui::Button("Copy to Bundle")) {
				std::string rel_name;
				if (TryCopyIntoBundle(ctx.bundle_dir, ResolvePathInBundle(ctx.bundle_dir, raw_path), rel_name)) {
					rows[selected_volume_idx_].path = rel_name;
					commit_rows(boot_disk_row, boot_scsi_row);
				}
			}
		}
	}
	ImGui::EndDisabled();

	DrawCopyFeedback();

	SectionHeader("Boot & Shared Folder");

	{
		std::string preview;
		if (bootscsi >= 0 && bootscsi < kScsiMaxTargets) {
			if (boot_scsi_row >= 0 && boot_scsi_row < static_cast<int>(rows.size())) {
				preview = "SCSI " + std::to_string(bootscsi) + ": " + VolumeDisplayName(rows[boot_scsi_row].path);
			} else {
				preview = "SCSI ID " + std::to_string(bootscsi);
			}
		} else if (bootdriver == kCdromBootDriver) {
			preview = "CD-ROM";
		} else if (boot_disk_row >= 0 && boot_disk_row < static_cast<int>(rows.size())) {
			preview = "Disk " + std::to_string(bootdrive) + ": " + VolumeDisplayName(rows[boot_disk_row].path);
		} else if (bootdrive > 0) {
			preview = "Drive #" + std::to_string(bootdrive);
		} else {
			preview = "Any (Default)";
		}

		ImGui::SetNextItemWidth(300.0f * ui_s);
		if (ImGui::BeginCombo("Boot From", preview.c_str())) {
			const bool is_any = (bootscsi < 0 && bootdriver == 0 && bootdrive == 0);
			if (ImGui::Selectable("Any (Default)", is_any)) {
				doc.SetInt("bootscsi", -1);
				doc.SetInt("bootdriver", 0);
				doc.SetInt("bootdrive", 0);
			}
			if (!nocdrom || (bootscsi < 0 && bootdriver == kCdromBootDriver)) {
				if (ImGui::Selectable("CD-ROM", bootscsi < 0 && bootdriver == kCdromBootDriver)) {
					doc.SetInt("bootscsi", -1);
					doc.SetInt("bootdriver", kCdromBootDriver);
					doc.SetInt("bootdrive", 0);
					doc.SetBool("nocdrom", false);
				}
			}
			int disk_ord = 0;
			for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
				if (rows[i].type == VolumeType::Disk) {
					++disk_ord;
					std::string label = "Disk " + std::to_string(disk_ord) + ": " + VolumeDisplayName(rows[i].path);
					ImGui::PushID(i);
					if (ImGui::Selectable(label.c_str(), bootscsi < 0 && bootdriver == 0 && bootdrive == disk_ord)) {
						doc.SetInt("bootscsi", -1);
						doc.SetInt("bootdriver", 0);
						doc.SetInt("bootdrive", disk_ord);
					}
					ImGui::PopID();
				} else if (IsScsiVolumeType(rows[i].type) && scsi_info[i].resolved_id >= 0) {
					const int sid = scsi_info[i].resolved_id;
					std::string label = "SCSI " + std::to_string(sid) + ": " + VolumeDisplayName(rows[i].path);
					ImGui::PushID(i);
					if (ImGui::Selectable(label.c_str(), bootscsi == sid)) {
						doc.SetInt("bootscsi", sid);
						doc.SetInt("bootdriver", 0);
						doc.SetInt("bootdrive", 0);
					}
					ImGui::PopID();
				}
			}
			ImGui::EndCombo();
		}
		HelpMarker("Select the startup volume. Choosing a SCSI device sets 'bootscsi' and syncs with Mac OS's Startup Disk control panel.");
	}

	{
		bool prev_nocdrom = doc.GetBool("nocdrom", false);
		bool cur_nocdrom = PrefCheckbox(doc, "Disable built-in CD-ROM driver", "nocdrom");
		HelpMarker("Disables the emulator's built-in .CD driver (CD-ROM entries). Emulated SCSI CD-ROM drives are unaffected.");
		if (cur_nocdrom && !prev_nocdrom && bootdriver == kCdromBootDriver) {
			doc.SetInt("bootdriver", 0);
		}
	}

	{
		static const IntOption kNameEncodingOpts[] = {
			{"MacRoman (Default)", 0},
			{"MacJapanese", 1},
			{"MacChineseTrad", 2},
			{"MacKorean", 3},
			{"MacArabic", 4},
			{"MacHebrew", 5},
			{"MacGreek", 6},
			{"MacCyrillic", 7},
			{"MacChineseSimp", 25},
			{"MacCentralEurRoman", 29},
			{"MacTurkish", 35},
			{"MacIcelandic", 37},
		};
		const float spacing = ImGui::GetStyle().ItemSpacing.x;
		const float browse_w = 88.0f * ui_s;
		const float enc_w = 175.0f * ui_s;
		const float avail_w = ImGui::GetContentRegionAvail().x;
		const float path_w = std::max(120.0f * ui_s, avail_w - browse_w - enc_w - spacing * 2.0f);

		ImGui::PushID("extfs");
		ImGui::TextUnformatted("Unix Root (ExtFS)");
		HelpMarker("Host directory exposed as the 'Unix' shared disk inside Mac OS.");
		ImGui::SameLine(ImGui::GetCursorPosX() + path_w + browse_w + spacing * 2.0f);
		ImGui::TextUnformatted("Encoding");
		HelpMarker("Mac OS text encoding used for filenames in the shared Unix (ExtFS) folder on macOS.");

		std::string extfs_val = doc.GetString("extfs");
		ImGui::SetNextItemWidth(path_w);
		if (ImGui::InputTextWithHint("##path", "Disabled (leave blank for no shared folder)", &extfs_val)) {
			doc.SetString("extfs", extfs_val);
		}
		ImGui::SameLine();
		if (ImGui::Button("Browse...", ImVec2(browse_w, 0.0f))) {
			std::string bundle_dir = ctx.bundle_dir;
			auto can_mutate = ctx.can_mutate;
			ctx.dialogs.OpenFolder(
				ctx.native_window,
				ResolveAbsoluteDialogPath(bundle_dir, extfs_val),
				[weak_doc, can_mutate](const std::string &path) {
					if (can_mutate && !can_mutate()) {
						return;
					}
					if (auto d = weak_doc.lock()) {
						d->SetString("extfs", path);
					}
				});
		}
		ImGui::SameLine();
		PrefIntCombo(doc, "##name_encoding", "name_encoding", 0, kNameEncodingOpts, enc_w);
		ImGui::PopID();
	}

#if defined(__linux__) || defined(__FreeBSD__)
	if (ImGui::CollapsingHeader("Host SCSI Passthrough (Advanced)")) {
		for (int id = 0; id <= 6; ++id) {
			char key[16], label[32];
			std::snprintf(key, sizeof(key), "scsi%d", id);
			std::snprintf(label, sizeof(label), "SCSI ID %d", id);
			PrefStringInput(doc, label, key, 280.0f);
		}
	}
#endif
}

void ImGuiPrefsPanel::DrawGraphicsSoundTab(const DrawContext &ctx)
{
	PrefsDocument &doc = *ctx.doc;
	SectionHeader("Display");

	bool fullscreen = false;
	int width = 1024, height = 768;
	ParseScreenPref(doc.GetString("screen", "win/1024/768"), fullscreen, width, height);

	int mode_idx = fullscreen ? 1 : 0;
	const char *modes[] = {"Windowed", "Fullscreen"};
	ImGui::SetNextItemWidth(200.0f);
	if (ImGui::Combo("Video Mode", &mode_idx, modes, IM_ARRAYSIZE(modes))) {
		fullscreen = (mode_idx == 1);
		doc.SetString("screen", FormatScreenPref(fullscreen, width, height));
	}

	static const struct { const char *label; int w; int h; } kResPresets[] = {
		{"Maximum",     0,    0},
		{"512 x 384",   512,  384},
		{"640 x 480",   640,  480},
		{"800 x 600",   800,  600},
		{"1024 x 768",  1024, 768},
		{"1152 x 870",  1152, 870},
		{"1280 x 800",  1280, 800},
		{"1280 x 1024", 1280, 1024},
		{"1440 x 900",  1440, 900},
		{"1600 x 1200", 1600, 1200},
	};
	int preset_idx = -1;
	for (int i = 0; i < static_cast<int>(IM_ARRAYSIZE(kResPresets)); ++i) {
		if (kResPresets[i].w == width && kResPresets[i].h == height) {
			preset_idx = i;
			break;
		}
	}
	if (preset_idx < 0) {
		custom_resolution_mode_ = true;
	}
	const char *preview = (!custom_resolution_mode_ && preset_idx >= 0) ? kResPresets[preset_idx].label : "Custom...";
	ImGui::SetNextItemWidth(200.0f);
	if (ImGui::BeginCombo("Resolution", preview)) {
		for (int i = 0; i < static_cast<int>(IM_ARRAYSIZE(kResPresets)); ++i) {
			const bool is_selected = (!custom_resolution_mode_ && preset_idx == i);
			if (ImGui::Selectable(kResPresets[i].label, is_selected)) {
				custom_resolution_mode_ = false;
				width = kResPresets[i].w;
				height = kResPresets[i].h;
				doc.SetString("screen", FormatScreenPref(fullscreen, width, height));
			}
			if (is_selected) {
				ImGui::SetItemDefaultFocus();
			}
		}
		const bool is_custom_selected = custom_resolution_mode_;
		if (ImGui::Selectable("Custom...", is_custom_selected)) {
			custom_resolution_mode_ = true;
			if (width <= 0 || height <= 0) {
				width = 1024;
				height = 768;
				doc.SetString("screen", FormatScreenPref(fullscreen, width, height));
			}
		}
		if (is_custom_selected) {
			ImGui::SetItemDefaultFocus();
		}
		ImGui::EndCombo();
	}
	HelpMarker("Choose 'Maximum' to use the native display dimensions, a preset size, or 'Custom...' for arbitrary dimensions.");

	if (custom_resolution_mode_) {
		constexpr float kComboWidth = 200.0f;
		const float sep_w = ImGui::CalcTextSize("x").x;
		const float spacing_x = ImGui::GetStyle().ItemSpacing.x;
		const float half_w = std::floor((kComboWidth - sep_w - spacing_x * 2.0f) * 0.5f);
		const float right_w = kComboWidth - sep_w - spacing_x * 2.0f - half_w;
		ImGui::SetNextItemWidth(half_w);
		bool dim_changed = ImGui::InputInt("##width", &width, 0, 0);
		ImGui::SameLine();
		ImGui::TextUnformatted("x");
		ImGui::SameLine();
		ImGui::SetNextItemWidth(right_w);
		dim_changed |= ImGui::InputInt("Custom Resolution (W x H)", &height, 0, 0);
		if (dim_changed) {
			width = std::clamp(width, 320, 4096);
			height = std::clamp(height, 240, 4096);
			doc.SetString("screen", FormatScreenPref(fullscreen, width, height));
		}
	}

	static const IntOption kRefreshRates[] = {
		{"Dynamic (60 Hz)", 0},
		{"60 Hz (Skip 1)",  1},
		{"30 Hz (Skip 2)",  2},
		{"15 Hz (Skip 4)",  4},
		{"10 Hz (Skip 6)",  6},
		{"7.5 Hz (Skip 8)", 8},
		{"5 Hz (Skip 12)",  12},
	};
	PrefIntCombo(doc, "Refresh Rate", "frameskip", 0, kRefreshRates, 200.0f);

	if (ctx.arch == VmArch::M68k) {
		static const IntOption kDepths[] = {
			{"Auto (Default)", 0},
			{"Black & White (1-bit)", 1},
			{"4 Colors (2-bit)", 2},
			{"16 Colors (4-bit)", 4},
			{"256 Colors (8-bit)", 8},
			{"Thousands (15-bit)", 15},
			{"Millions (32-bit)", 32},
		};
		PrefIntCombo(doc, "Color Depth", "displaycolordepth", 0, kDepths, 200.0f);
	}

	if (ctx.arch == VmArch::PPC) {
		PrefCheckbox(doc, "Enable QuickDraw Acceleration", "gfxaccel", true);
		PrefCheckbox(doc, "Enable RAVE 3D Acceleration", "raveaccel", true);
		PrefCheckbox(doc, "Hardware Mouse Cursor", "hardcursor", false);
	}

	SectionHeader("Scaling & Renderer");

	PrefCheckbox(doc, "Nearest-Neighbor Scaling (Crisp Pixels)", "scale_nearest");
	PrefCheckbox(doc, "Integer Scaling", "scale_integer");

	PrefStringInput(doc, "Magnification Rate", "mag_rate", 160.0f);
	HelpMarker("Optional window scale factor, e.g. 1.5 or 2.0 (leave blank for 1x).");

	const char *gamma_opts[] = {"(Default)", "on", "off", "fullscreen"};
	std::string gamma = doc.GetString("gammaramp");
	int gamma_idx = 0;
	for (int i = 1; i < 4; ++i) {
		if (gamma == gamma_opts[i]) {
			gamma_idx = i;
		}
	}
	ImGui::SetNextItemWidth(160.0f);
	if (ImGui::Combo("Gamma Ramp", &gamma_idx, gamma_opts, IM_ARRAYSIZE(gamma_opts))) {
		if (gamma_idx == 0) {
			doc.RemoveKey("gammaramp");
		} else {
			doc.SetString("gammaramp", gamma_opts[gamma_idx]);
		}
	}

	std::string sdlrender = doc.GetString("sdlrender");
	const char *render_opts[] = {"auto", "software", "metal", "opengl", "direct3d", "direct3d11", "vulkan"};
	ImGui::SetNextItemWidth(160.0f);
	if (ImGui::BeginCombo("SDL Renderer", sdlrender.empty() ? "auto" : sdlrender.c_str())) {
		for (const char *opt : render_opts) {
			bool sel = (sdlrender == opt || (sdlrender.empty() && std::strcmp(opt, "auto") == 0));
			if (ImGui::Selectable(opt, sel)) {
				if (std::strcmp(opt, "auto") == 0) {
					doc.RemoveKey("sdlrender");
				} else {
					doc.SetString("sdlrender", opt);
				}
			}
		}
		ImGui::EndCombo();
	}

	PrefCheckbox(doc, "Vertical Sync (SDL VSync)", "sdl_vsync");

	SectionHeader("Audio");

	bool sound_enabled = PrefCheckbox(doc, "Enable Sound Output", "nosound", false, /*invert=*/true);
	ImGui::BeginDisabled(!sound_enabled);
	static const IntOption kSoundBufferOpts[] = {
		{"Default (4096 samples)", 0},
		{"2048 samples (shift 1)", 1},
		{"1024 samples (shift 2)", 2},
		{"512 samples (shift 3)",  3},
		{"256 samples (shift 4)",  4},
	};
	PrefIntCombo(doc, "Sound Buffer Size", "sound_buffer", 0, kSoundBufferOpts, 220.0f);
	HelpMarker("SDL audio buffer size (4096 >> sound_buffer). Smaller reduces latency.");
	ImGui::EndDisabled();
}

void ImGuiPrefsPanel::DrawKeyboardMouseTab(const DrawContext &ctx)
{
	PrefsDocument &doc = *ctx.doc;
	SectionHeader("Keyboard");

	bool swapped = PrefCheckbox(doc, "Swap Option and Command Keys", "swap_opt_cmd");
	HelpMarker("Useful on Windows/Linux keyboards where Alt is next to Space.");
	ImGui::TextDisabled(swapped
		? "Mapping: Mac Option -> Super/Cmd,  Mac Command -> Alt/Option"
		: "Mapping: Mac Option -> Alt/Option,  Mac Command -> Super/Cmd");

	bool keycodes = PrefCheckbox(doc, "Use Raw Keycodes", "keycodes");
	ImGui::BeginDisabled(!keycodes);
	PrefPathRow(ctx.doc, ctx.bundle_dir, ctx.dialogs, ctx.native_window, {
		"Keycode File", "keycodefile", PathPickerKind::OpenFile, {{"All Files", "*"}}
	}, ctx.can_mutate);
	ImGui::EndDisabled();

	static const IntOption kKeyboardTypes[] = {
		{"Apple Extended ANSI/ISO (5)", 5},
		{"Apple Standard (1)", 1},
		{"Apple ISO (4)", 4},
		{"Apple Extended ISO (13)", 13},
		{"Apple PowerBook (12)", 12},
	};
	PrefIntCombo(doc, "Hardware Keyboard Type", "keyboardtype", 5, kKeyboardTypes, 240.0f);
	HelpMarker("ADB keyboard ID reported to Mac OS (5 = Apple Extended, default).");

	// Only Ctrl (1), Alt/Opt (2), Super/Cmd (4) are supported by SDL video backends.
	// hotkey == 0 defaults to Ctrl (1) at runtime.
	int hotkey = doc.GetInt("hotkey", 0) & 7;
	int eff = (hotkey == 0) ? 1 : hotkey;
	bool hk_ctrl = (eff & 1) != 0;
	bool hk_alt  = (eff & 2) != 0;
	bool hk_cmd  = (eff & 4) != 0;
	ImGui::TextUnformatted("Emulator Hotkey Modifiers:");
	HelpMarker("Modifier keys combined with F5 (grab), Enter (fullscreen), Esc (quit). At least one is required.");
	bool hk_changed = false;
	hk_changed |= ImGui::Checkbox("Ctrl##hk", &hk_ctrl);
	ImGui::SameLine();
	hk_changed |= ImGui::Checkbox("Alt / Option##hk", &hk_alt);
	ImGui::SameLine();
	hk_changed |= ImGui::Checkbox("Super / Cmd##hk", &hk_cmd);
	if (hk_changed) {
		int mask = (hk_ctrl ? 1 : 0) | (hk_alt ? 2 : 0) | (hk_cmd ? 4 : 0);
		if (mask == 0) {
			mask = 1; // prevent clearing all modifiers
		}
		doc.SetInt("hotkey", mask == 1 ? 0 : mask);
	}

	SectionHeader("Mouse");

	int wheel_mode = doc.GetInt("mousewheelmode", 1);
	const char *wheel_opts[] = {"Page Up / Page Down", "Cursor Up / Down"};
	ImGui::SetNextItemWidth(220.0f);
	if (ImGui::Combo("Mouse Wheel Mode", &wheel_mode, wheel_opts, IM_ARRAYSIZE(wheel_opts))) {
		doc.SetInt("mousewheelmode", wheel_mode);
	}

	ImGui::BeginDisabled(wheel_mode != 1);
	PrefIntInput(doc, "Lines per Scroll", "mousewheellines", 3, 120.0f, -20, 20);
	HelpMarker("Lines scrolled per wheel notch (negative values enable reversed/natural scrolling).");
	ImGui::EndDisabled();

	PrefCheckbox(doc, "Grab Mouse Automatically on Startup", "init_grab");
}

void ImGuiPrefsPanel::DrawMemoryCpuRomTab(const DrawContext &ctx)
{
	PrefsDocument &doc = *ctx.doc;
	SectionHeader("Macintosh ROM");

	std::string rom = PrefPathRow(ctx.doc, ctx.bundle_dir, ctx.dialogs, ctx.native_window, {
		"ROM File", "rom", PathPickerKind::OpenFile,
		{{"Mac ROM Files", "rom;ROM;bin"}, {"All Files", "*"}},
		nullptr, /*remove_if_empty=*/true, /*make_relative=*/true, /*single_item_list=*/false
	}, ctx.can_mutate);

	std::string resolved_rom = ResolvePathInBundle(ctx.bundle_dir, rom);
	if (resolved_rom != cached_rom_path_) {
		cached_rom_path_ = resolved_rom;
		cached_rom_info_ = InspectRomFile(resolved_rom);
	}

	if (rom.empty()) {
		ImGui::TextColored(ColorWarning(), "No ROM file selected. A valid Macintosh ROM is required to boot.");
	} else if (!cached_rom_info_.readable) {
		ImGui::TextColored(ColorError(), "ROM file not found or unreadable: %s", resolved_rom.c_str());
	} else {
		bool mismatch = (ctx.arch != VmArch::Unknown &&
		                 cached_rom_info_.detected_arch != VmArch::Unknown &&
		                 cached_rom_info_.detected_arch != ctx.arch);
		if (mismatch) {
			ImGui::TextColored(ColorWarning(), "Warning: %s (expected %s)",
			                   cached_rom_info_.description.c_str(), VmArchDisplayName(ctx.arch));
		} else {
			ImGui::TextColored(ColorSuccess(), "Detected: %s", cached_rom_info_.description.c_str());
		}
		ImGui::SameLine();
		if (ImGui::SmallButton(kRevealInFileManagerLabel)) {
			RevealInFileManager(resolved_rom);
		}
		if (!ctx.bundle_dir.empty() && !IsPathInsideBundle(ctx.bundle_dir, rom)) {
			ImGui::SameLine();
			if (ImGui::SmallButton("Copy ROM to Bundle")) {
				std::string rel_name;
				if (TryCopyIntoBundle(ctx.bundle_dir, resolved_rom, rel_name)) {
					doc.SetString("rom", rel_name);
				}
			}
		}
	}
	DrawCopyFeedback();

	SectionHeader("Memory (RAM)");

	const int max_mb = 1024;
	const int min_mb = (ctx.arch == VmArch::M68k) ? 2 : 16;
	int32_t raw_ram = doc.GetInt("ramsize", (ctx.arch == VmArch::M68k ? 64 : 256) * 1024 * 1024);
	// Legacy prefs may store ramsize directly in MB when <= 1000
	int ram_mb = (raw_ram > 0 && raw_ram <= 1000) ? raw_ram : (raw_ram / (1024 * 1024));
	ram_mb = std::clamp(ram_mb, min_mb, max_mb);

	ImGui::SetNextItemWidth(260.0f);
	if (ImGui::SliderInt("RAM Size (MB)", &ram_mb, min_mb, max_mb, "%d MB")) {
		doc.SetInt("ramsize", ram_mb * 1024 * 1024);
	}

	static const int kPresets68k[] = {8, 16, 32, 64, 128, 256};
	static const int kPresetsPpc[] = {32, 64, 128, 256, 512, 1024};
	if (int mb = DrawMbPresetButtons(ctx.arch == VmArch::M68k ? kPresets68k : kPresetsPpc, 6)) {
		doc.SetInt("ramsize", mb * 1024 * 1024);
	}

	SectionHeader(ctx.arch == VmArch::M68k ? "68k CPU & Model" : "PowerPC CPU");

	if (ctx.arch == VmArch::M68k) {
		static const IntOption kModels[] = {
			{"Mac Classic (System 6 / 24-bit)", 11},
			{"Mac IIci (Mac OS 7.x)", 5},
			{"Quadra 900 (Mac OS 8.x)", 14},
		};
		PrefIntCombo(doc, "Mac Model ID", "modelid", 14, kModels, 240.0f);

		static const IntOption kCpus[] = {
			{"68000", 0},
			{"68020", 2},
			{"68030", 3},
			{"68040", 4},
		};
		PrefIntCombo(doc, "CPU Type", "cpu", 4, kCpus, 240.0f);

		PrefCheckbox(doc, "Enable FPU (68881/68882)", "fpu", true);
		PrefIntInput(doc, "CPU Delay (us / 64k ops)", "delay", 0, 140.0f, 0, 100000, 1, 100, /*remove_if_zero=*/true);
	} else {
		int raw_clock = doc.GetInt("cpuclock", 0);
		int display_clock = (raw_clock <= 0) ? 100 : raw_clock;
		ImGui::SetNextItemWidth(180.0f);
		if (ImGui::InputInt("Reported CPU Clock (MHz)", &display_clock, 50, 100)) {
			display_clock = std::clamp(display_clock, 50, 2000);
			doc.SetInt("cpuclock", display_clock == 100 ? 0 : display_clock);
		}
		HelpMarker("Clock speed reported to Mac OS System Profiler (default: 100 MHz).");
	}

	PrefCheckbox(doc, "Don't Use CPU When Idle", "idlewait", true);
	PrefCheckbox(doc, "Ignore Illegal Memory Accesses", "ignoresegv", true);
	if (ctx.arch == VmArch::PPC) {
		PrefCheckbox(doc, "Ignore Illegal Instructions", "ignoreillegal", true);
	}

	SectionHeader("JIT Compiler");

#if USE_JIT
	const bool jit_supported = true;
#elif USE_PPC_JIT
	const bool jit_supported = (ctx.arch == VmArch::PPC) || ctx.callbacks.is_launcher;
	if (!jit_supported) {
		ImGui::TextDisabled("JIT compiler is not available for 68k in this build.");
	}
#else
	const bool jit_supported = ctx.callbacks.is_launcher;
	if (!jit_supported) {
		ImGui::TextDisabled("JIT compiler is not available in this build.");
	}
#endif
	ImGui::BeginDisabled(!jit_supported);
	bool jit = PrefCheckbox(doc, "Enable JIT Compiler", "jit", true);
	if (ctx.arch == VmArch::M68k) {
		ImGui::BeginDisabled(!jit);
		PrefCheckbox(doc, "Compile FPU Instructions", "jitfpu", true);
		PrefIntInput(doc, "Translation Cache (KB)", "jitcachesize", 8192, 180.0f, 1024, 65536, 1024, 4096);
		PrefCheckbox(doc, "Lazy Cache Invalidation", "jitlazyflush", true);
		PrefCheckbox(doc, "Follow Constant Jumps", "jitinline", true);
		ImGui::EndDisabled();
	}
	ImGui::EndDisabled();

	if (ctx.arch == VmArch::PPC) {
		PrefCheckbox(doc, "Enable Built-in 68k DR Emulator", "jit68k", false);
	}

	if (ctx.arch == VmArch::M68k && ImGui::CollapsingHeader("Advanced JIT Settings")) {
		PrefCheckbox(doc, "Enable JIT Debugger (jitdebug)", "jitdebug");
		PrefStringInput(doc, "JIT Opcode Blacklist", "jitblacklist", 260.0f);
	}
}

void ImGuiPrefsPanel::DrawNetworkSerialTab(const DrawContext &ctx)
{
	PrefsDocument &doc = *ctx.doc;
	SectionHeader("Ethernet Networking");

	bool net_enabled = true;
	if (ctx.arch == VmArch::PPC) {
		net_enabled = PrefCheckbox(doc, "Enable Ethernet", "nonet", false, /*invert=*/true);
	}

	ImGui::BeginDisabled(!net_enabled);
	bool udp_overrides_ether = doc.GetBool("udptunnel", false) &&
	                           !doc.GetBool("udpappletalkonly", false);
	ImGui::BeginDisabled(udp_overrides_ether);
	{
#ifdef _WIN32
		static constexpr const char *kTapValue = "tap";
		static constexpr const char *kTapLabel = "TAP (tap)";
#else
		static constexpr const char *kTapValue = "tap0";
		static constexpr const char *kTapLabel = "TAP (tap0)";
#endif
		std::string ether = doc.GetString("ether");
		const bool is_preset = ether.empty() || ether == "slirp" || ether == kTapValue;
		if (!is_preset) {
			custom_ether_mode_ = true;
		}

		int mode = 0; // 0=None, 1=Slirp, 2=TAP, 3=Custom
		if (custom_ether_mode_) {
			mode = 3;
		} else if (ether == "slirp") {
			mode = 1;
		} else if (ether == kTapValue) {
			mode = 2;
		}

		const char *mode_labels[] = {"None", "Slirp (NAT)", kTapLabel, "Custom..."};
		const float ui_s = ImGui::GetFontSize() / 15.0f;
		ImGui::SetNextItemWidth(220.0f * ui_s);
		if (ImGui::Combo("Ethernet Interface", &mode, mode_labels, IM_ARRAYSIZE(mode_labels))) {
			if (mode == 0) {
				custom_ether_mode_ = false;
				doc.RemoveKey("ether");
			} else if (mode == 1) {
				custom_ether_mode_ = false;
				doc.SetString("ether", "slirp");
			} else if (mode == 2) {
				custom_ether_mode_ = false;
				doc.SetString("ether", kTapValue);
			} else {
				custom_ether_mode_ = true;
			}
		}
		HelpMarker("Use 'Slirp (NAT)' for zero-configuration internet access, TAP for bridged networking, or Custom for tun/vde/etherhelper/host interfaces.");

		if (custom_ether_mode_) {
			PrefStringInput(doc, "Custom Interface", "ether", 260.0f * ui_s);
		}

		const bool etherconfig_applicable = (mode == 2 || mode == 3);
		ImGui::BeginDisabled(!etherconfig_applicable);
		PrefPathRow(ctx.doc, ctx.bundle_dir, ctx.dialogs, ctx.native_window, {
			"Ethernet Config Script", "etherconfig", PathPickerKind::OpenFile, {{"All Files", "*"}},
			"Optional script run when configuring a tun/tap Ethernet interface."
		}, ctx.can_mutate);
		ImGui::EndDisabled();
	}
	ImGui::EndDisabled();

	bool udptunnel = PrefCheckbox(doc, "UDP Tunnel (AppleTalk / LAN)", "udptunnel");
	ImGui::BeginDisabled(!udptunnel);
	PrefIntInput(doc, "UDP Port", "udpport", 6066, 140.0f, 1, 65535);
	PrefCheckbox(doc, "Tunnel AppleTalk Only", "udpappletalkonly");
	ImGui::EndDisabled();

	if (ImGui::CollapsingHeader("Slirp Port Forwarding & Host DNS")) {
		PrefStringListEditor(doc, "redir", "Port Redirection Rules (e.g. tcp:8080:80):",
		                     "tcp:8080:80", 64.0f, selected_redir_idx_, new_redir_input_);
		ImGui::Spacing();
		PrefStringListEditor(doc, "host_domain", "Host-Resolved DNS Domains:",
		                     "example.local", 56.0f, selected_host_domain_idx_, new_host_domain_input_);
	}
	ImGui::EndDisabled();

	SectionHeader("Serial Ports");
	const float serial_ui_s = ImGui::GetFontSize() / 15.0f;
	auto draw_serial_port = [&](int idx, const char *label, const char *key,
	                            const char *port_hint, const char *custom_label) {
		std::string val = doc.GetString(key);
		const bool is_iw = IsImageWriterSerialSpec(val.c_str());
		const bool is_none = val.empty() || val == "/dev/null";
		if (!is_iw && !is_none) {
			custom_serial_mode_[idx] = true;
		}

		int mode = 0; // 0=None, 1=Virtual ImageWriter II, 2=Custom
		if (custom_serial_mode_[idx]) {
			mode = 2;
		} else if (is_iw) {
			mode = 1;
		}

		const char *mode_labels[] = {"None", "Virtual ImageWriter II Printer", "Custom Device..."};
		ImGui::SetNextItemWidth(240.0f * serial_ui_s);
		if (ImGui::Combo(label, &mode, mode_labels, IM_ARRAYSIZE(mode_labels))) {
			if (mode == 0) {
				custom_serial_mode_[idx] = false;
				doc.SetString(key, kSerialDisabledValue);
			} else if (mode == 1) {
				custom_serial_mode_[idx] = false;
				doc.SetString(key, "imagewriter");
			} else {
				custom_serial_mode_[idx] = true;
				if (is_iw) {
					doc.SetString(key, kSerialCustomDefaults[idx]);
				}
			}
		}
		if (idx == 1) {
			HelpMarker("Select 'Virtual ImageWriter II Printer' to print from Classic Mac OS via the host Print dialog, or 'Custom Device...' for a host TTY/COM port.\n\n"
			           "Guest setup:\n"
			           "1. Open the Apple menu -> Chooser.\n"
			           "2. Select ImageWriter (or ImageWriter GX) and choose the matching port.\n"
			           "3. For QuickDraw GX, click Create and set the new Desktop Printer as default.\n\n"
			           "Note: Mac OS 9 does not install the ImageWriter driver by default; copy it from Mac OS 9 CD Extras or System 7/8 Extensions.");
		}
		if (mode == 1) {
			ImGui::Indent();
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
			ImGui::TextWrapped("In Mac OS: open Chooser -> ImageWriter (or ImageWriter GX) -> %s. (On Mac OS 9, install the ImageWriter extension from CD Extras.)", port_hint);
			ImGui::PopStyleColor();
			ImGui::Unindent();
		} else if (custom_serial_mode_[idx]) {
			ImGui::Indent();
			PrefStringInput(doc, custom_label, key, 260.0f * serial_ui_s, /*remove_if_empty=*/false);
			ImGui::Unindent();
		}
	};

	draw_serial_port(0, "Modem Port (Serial A)", "seriala", "Modem Port", "Serial A Device");
	draw_serial_port(1, "Printer Port (Serial B)", "serialb", "Printer Port", "Serial B Device");
}

void ImGuiPrefsPanel::DrawJitMiscTab(const DrawContext &ctx)
{
	PrefsDocument &doc = *ctx.doc;
	SectionHeader("General");

	PrefCheckbox(doc, "Disable Clipboard Text Conversion", "noclipconversion");
	PrefCheckbox(doc, "Boot Directly When Opening VM (nogui)", "nogui");
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
		ImGui::SetTooltip("When opening this VM bundle directly (e.g. double-clicking it\nor passing it on the command line), skip the preferences window and boot immediately.");
	}
#ifdef ENABLE_SANDBOX
	PrefCheckbox(doc, "Enable OS Sandbox (sandbox)", "sandbox", true);
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
		ImGui::SetTooltip("%s", kPlatformSandboxTooltip);
	}
#endif

	SectionHeader("Window & Date / Time");

	PrefStringInput(doc, "Custom Window Title", "title", 260.0f);
	PrefIntInput(doc, "Year Offset", "yearofs", 0, 120.0f, -100, 100, 1, 10, /*remove_if_zero=*/true);
	ImGui::SameLine();
	PrefIntInput(doc, "Day Offset", "dayofs", 0, 120.0f, -365, 365, 1, 10, /*remove_if_zero=*/true);

	PrefPathRow(ctx.doc, ctx.bundle_dir, ctx.dialogs, ctx.native_window, {
		ctx.arch == VmArch::M68k ? "Custom XPRAM Path" : "Custom NVRAM Path",
		"xpram", PathPickerKind::SaveFile, {{"All Files", "*"}}
	}, ctx.can_mutate);

#if defined(_WIN32)
	const ImGuiTreeNodeFlags win_flags = ImGuiTreeNodeFlags_DefaultOpen;
	const bool show_win_opts = true;
#else
	const ImGuiTreeNodeFlags win_flags = 0;
	const bool show_win_opts = ctx.callbacks.is_launcher;
#endif
	if (show_win_opts && ImGui::CollapsingHeader("Windows-Specific Options", win_flags)) {
		bool win_extfs = PrefCheckbox(doc, "Enable Host Drive Sharing (enableextfs)", "enableextfs");
		ImGui::BeginDisabled(!win_extfs);
#ifdef _WIN32
		{
			std::string drives_str = doc.GetString("extdrives");
			DWORD logical = GetLogicalDrives();
			bool any_drive = false;
			int col = 0;
			ImGui::TextUnformatted("Shared Host Drives:");
			for (int d = 0; d < 26; ++d) {
				if ((logical & (1u << d)) == 0) {
					continue;
				}
				any_drive = true;
				char letter = static_cast<char>('A' + d);
				bool checked = (drives_str.find(letter) != std::string::npos ||
				                drives_str.find(static_cast<char>('a' + d)) != std::string::npos);
				if (col > 0 && (col % 8) != 0) {
					ImGui::SameLine();
				}
				char label[8];
				std::snprintf(label, sizeof(label), "%c:##drv", letter);
				if (ImGui::Checkbox(label, &checked)) {
					std::string updated;
					for (char c : drives_str) {
						if (AsciiToUpper(c) != letter) {
							updated.push_back(c);
						}
					}
					if (checked) {
						updated.push_back(letter);
					}
					doc.SetString("extdrives", updated);
					drives_str = updated;
				}
				++col;
			}
			if (!any_drive) {
				PrefStringInput(doc, "Shared Drive Letters (extdrives)", "extdrives", 240.0f, /*remove_if_empty=*/false);
			}
		}
#else
		PrefStringInput(doc, "Shared Drive Letters (extdrives)", "extdrives", 240.0f, /*remove_if_empty=*/false);
#endif
		ImGui::EndDisabled();
		PrefCheckbox(doc, "Poll Removable Media (CD/Floppy)", "pollmedia", true);
		PrefCheckbox(doc, "Block Windows Key from Opening Start Menu", "reservewindowskey");
		PrefStringInput(doc, "Ethernet Adapter GUID (etherguid)", "etherguid", 260.0f);
		bool router = PrefCheckbox(doc, "Enable NAT/Router Module", "routerenabled");
		ImGui::BeginDisabled(!router);
		PrefStringInput(doc, "Router FTP Ports", "ftp_port_list", 200.0f);
		PrefStringInput(doc, "Router TCP Ports", "tcp_port", 200.0f);
		ImGui::EndDisabled();
		PrefStringInput(doc, "Serial A Output File (portfile0)", "portfile0", 260.0f);
		PrefStringInput(doc, "Serial B Output File (portfile1)", "portfile1", 260.0f);
	}

	if (ctx.callbacks.on_zap_pram) {
		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();
		if (ImGui::Button(ctx.arch == VmArch::M68k ? "Zap PRAM (Reset XPRAM)" : "Zap PRAM (Reset NVRAM)")) {
			ctx.callbacks.on_zap_pram();
			zap_pram_feedback_until_ = ImGui::GetTime() + 3.0;
		}
		if (ImGui::GetTime() < zap_pram_feedback_until_) {
			ImGui::SameLine();
			ImGui::TextColored(ColorSuccess(), "PRAM cleared.");
		}
	}
}

static std::string SwapDiskExtension(const std::string &path, bool to_sparse)
{
	std::string clean = StripTrailingPathSlashes(path);
	if (clean.empty()) {
		return clean;
	}
	fs::path p = Utf8ToPath(clean);
	std::string ext = ToLowerAscii(p.extension().u8string());
	if (to_sparse && ext != ".sparsebundle") {
		return IsRawDiskExtension(ext)
			? p.replace_extension(".sparsebundle").u8string()
			: clean + ".sparsebundle";
	}
	if (!to_sparse && ext == ".sparsebundle") {
		return p.replace_extension(".dsk").u8string();
	}
	return clean;
}

static bool BeginPrefsModal(const char *id, bool &open_flag, bool read_only, float width_px)
{
	if (read_only) {
		open_flag = false;
		if (ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
			ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
		}
		return false;
	}
	if (open_flag) {
		ImGui::OpenPopup(id);
		open_flag = false;
	}
	const float ui_s = ImGui::GetFontSize() / 15.0f;
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowSize(ImVec2(width_px * ui_s, 0.0f), ImGuiCond_Appearing);
	return ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_AlwaysAutoResize);
}

static void DrawModalError(const std::string &err)
{
	if (!err.empty()) {
		ImGui::Spacing();
		ImGui::PushStyleColor(ImGuiCol_Text, ColorError());
		ImGui::TextWrapped("%s", err.c_str());
		ImGui::PopStyleColor();
	}
}

void ImGuiPrefsPanel::DrawCreateDiskModal(const DrawContext &ctx)
{
	if (!BeginPrefsModal("Create Disk Image", open_create_disk_modal_, ctx.callbacks.read_only, 480.0f)) {
		return;
	}
	const float ui_s = ImGui::GetFontSize() / 15.0f;

	ImGui::TextUnformatted("Create a blank disk image and attach it to this VM.");
	ImGui::Spacing();
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted("Format:");
	ImGui::SameLine();
	bool prev_sparse = new_disk_sparse_;
	if (ImGui::RadioButton("Sparse Bundle (.sparsebundle)", new_disk_sparse_)) {
		new_disk_sparse_ = true;
	}
	ImGui::SameLine();
	if (ImGui::RadioButton("Fixed Size (.dsk)", !new_disk_sparse_)) {
		new_disk_sparse_ = false;
	}
	if (new_disk_sparse_ != prev_sparse) {
		new_disk_path_ = SwapDiskExtension(new_disk_path_, new_disk_sparse_);
		new_disk_overwrite_ = false;
		create_disk_error_.clear();
	}
	HelpMarker("Sparse bundles grow on demand and only use host disk space for written data.");
	ImGui::Spacing();

	ImGui::TextUnformatted("File Path");
	ImGui::SetNextItemWidth(-104.0f * ui_s);
	if (ImGui::InputText("##new_disk_path", &new_disk_path_)) {
		new_disk_overwrite_ = false;
		create_disk_error_.clear();
	}
	ImGui::SameLine();
	if (ImGui::Button("Choose...", ImVec2(-1.0f, 0.0f))) {
		auto can_mutate = ctx.can_mutate;
		const bool want_sparse = new_disk_sparse_;
		std::vector<NativeFileFilter> filters = want_sparse
			? std::vector<NativeFileFilter>{{"Sparse Bundle", "sparsebundle"}, {"All Files", "*"}}
			: std::vector<NativeFileFilter>{{"Mac Disk Image", "dsk;img;hfv"}, {"All Files", "*"}};
		ctx.dialogs.SaveFile(
			ctx.native_window,
			ResolveAbsoluteDialogPath(ctx.bundle_dir, new_disk_path_),
			filters,
			[this, can_mutate, want_sparse](const std::string &path) {
				if (!can_mutate()) {
					return;
				}
				new_disk_path_ = want_sparse ? SwapDiskExtension(path, true) : path;
				new_disk_overwrite_ = false;
				create_disk_error_.clear();
			});
	}

	ImGui::SetNextItemWidth(160.0f);
	ImGui::InputInt("Size (MB)", &new_disk_size_mb_, 64, 256);
	new_disk_size_mb_ = std::clamp(new_disk_size_mb_, 1, 32768);

	static const int kSizePresets[] = {64, 128, 256, 512, 1024, 2048};
	if (int mb = DrawMbPresetButtons(kSizePresets, 6)) {
		new_disk_size_mb_ = mb;
	}

	std::string resolved_preview = StripTrailingPathSlashes(ResolvePathInBundle(ctx.bundle_dir, new_disk_path_));
	std::error_code ec_preview;
	if (!resolved_preview.empty() && fs::exists(Utf8ToPath(resolved_preview), ec_preview)) {
		ImGui::Spacing();
		ImGui::TextColored(ColorWarning(), "An item already exists at this path.");
		ImGui::Checkbox("Overwrite existing item", &new_disk_overwrite_);
	}

	DrawModalError(create_disk_error_);

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	if (ImGui::Button("Create & Attach", ImVec2(140.0f * ui_s, 0.0f))) {
		std::string resolved = StripTrailingPathSlashes(ResolvePathInBundle(ctx.bundle_dir, new_disk_path_));
		std::error_code ec;
		if (fs::exists(Utf8ToPath(resolved), ec) && !new_disk_overwrite_) {
			create_disk_error_ = "Item already exists. Choose a new name or check 'Overwrite existing item'.";
		} else {
			std::string err;
			if (CreateDiskImage(resolved, static_cast<uint64_t>(new_disk_size_mb_), new_disk_sparse_, &err)) {
				AppendVolumeIfUnique(*ctx.doc, ctx.bundle_dir, resolved, VolumeType::Disk);
				ImGui::CloseCurrentPopup();
			} else {
				create_disk_error_ = err;
			}
		}
	}
	ImGui::SameLine();
	if (ImGui::Button("Cancel", ImVec2(90.0f * ui_s, 0.0f))) {
		ImGui::CloseCurrentPopup();
	}

	ImGui::EndPopup();
}

void ImGuiPrefsPanel::DrawConvertDiskModal(const DrawContext &ctx)
{
	if (!convert_) {
		return;
	}
	if (!BeginPrefsModal("Convert to Sparse Bundle", convert_->open_modal, ctx.callbacks.read_only, 460.0f)) {
		convert_.reset();
		return;
	}
	const float ui_s = ImGui::GetFontSize() / 15.0f;
	VolumeRow orig_row = ParseVolumeEntry({convert_->orig_key, convert_->orig_entry});
	std::string src_path = StripTrailingPathSlashes(ResolvePathInBundle(ctx.bundle_dir, orig_row.path));

	// Frame-sliced conversion: process 4 MB chunks for up to ~25 ms per frame
	if (convert_->dst_disk) {
		constexpr size_t kChunkBytes = 4u * 1024u * 1024u;
		if (convert_->buf.size() != kChunkBytes) {
			convert_->buf.resize(kChunkBytes);
		}
		auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(25);
		while (convert_->bytes_done < convert_->bytes_total) {
			size_t want = static_cast<size_t>(std::min<uint64_t>(kChunkBytes, convert_->bytes_total - convert_->bytes_done));
			convert_->in.read(convert_->buf.data(), static_cast<std::streamsize>(want));
			size_t got = static_cast<size_t>(convert_->in.gcount());
			if (convert_->in.bad() || got != want ||
			    convert_->dst_disk->write(convert_->buf.data(), static_cast<loff_t>(convert_->bytes_done), got) != got) {
				convert_->ResetIO(/*remove_partial=*/true);
				convert_->error = "I/O error while converting disk image.";
				break;
			}
			convert_->bytes_done += got;
			if (std::chrono::steady_clock::now() >= deadline) {
				break;
			}
		}

		if (convert_->dst_disk && convert_->bytes_done >= convert_->bytes_total) {
			convert_->ResetIO(/*remove_partial=*/false);
			auto entries = ctx.doc->GetEntriesForKeys(VolumePrefKeys());
			auto it = std::find_if(entries.begin(), entries.end(), [&](const PrefsDocument::Entry &e) {
				return e.key == convert_->orig_key && e.value == convert_->orig_entry;
			});
			bool replaced = false;
			if (it != entries.end()) {
				orig_row.path = MakeRelativeToBundle(ctx.bundle_dir, convert_->dst_path);
				*it = FormatVolumeEntry(orig_row);
				ctx.doc->SetEntriesForKeys(VolumePrefKeys(), entries);
				replaced = true;
			}
			std::string note;
			if (convert_->delete_original && replaced) {
				std::error_code rm_ec;
				fs::remove(Utf8ToPath(src_path), rm_ec);
				if (rm_ec) {
					note = " (could not delete original: " + rm_ec.message() + ")";
				}
			}
			SetFeedback("Converted to " + Utf8ToPath(convert_->dst_path).filename().u8string() + "." + note,
			            note.empty() ? FeedbackKind::Success : FeedbackKind::Error, 6.0);
			convert_.reset();
			ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
			return;
		}
	}

	const bool running = (convert_->dst_disk != nullptr);
	std::string src_name = Utf8ToPath(src_path).filename().u8string();
	std::string dst_name = Utf8ToPath(convert_->dst_path).filename().u8string();
	ImGui::TextWrapped("Convert %s (%s) to %s?",
	                   src_name.c_str(), FormatByteSize(convert_->bytes_total).c_str(), dst_name.c_str());
	ImGui::Spacing();

	ImGui::BeginDisabled(running);
	ImGui::Checkbox("Delete original image after conversion", &convert_->delete_original);
	ImGui::EndDisabled();

	if (running) {
		ImGui::Spacing();
		float frac = (convert_->bytes_total > 0)
			? static_cast<float>(static_cast<double>(convert_->bytes_done) / static_cast<double>(convert_->bytes_total))
			: 0.0f;
		std::string overlay = FormatByteSize(convert_->bytes_done) + " / " + FormatByteSize(convert_->bytes_total);
		ImGui::ProgressBar(std::clamp(frac, 0.0f, 1.0f), ImVec2(-1.0f, 0.0f), overlay.c_str());
	}

	DrawModalError(convert_->error);

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	if (!running) {
		if (ImGui::Button("Convert", ImVec2(110.0f * ui_s, 0.0f))) {
			auto fail = [&](const char *msg, bool rm_dst) {
				convert_->ResetIO(rm_dst);
				convert_->error = msg;
			};
			convert_->error.clear();
			std::error_code ec_dst;
			if (fs::exists(Utf8ToPath(convert_->dst_path), ec_dst)) {
				fail("Destination already exists.", false);
			} else if (convert_->in.open(Utf8ToPath(src_path), std::ios::binary), !convert_->in) {
				fail("Could not open source disk image.", false);
			} else if (!disk_sparsebundle_create(convert_->dst_path.c_str(), static_cast<loff_t>(convert_->bytes_total))) {
				fail("Could not create destination sparse bundle.", false);
			} else if (disk_sparsebundle_factory(convert_->dst_path.c_str(), false, &convert_->dst_disk) != disk_generic::DISK_VALID ||
			           convert_->dst_disk->is_read_only()) {
				fail("Could not open destination sparse bundle for writing.", true);
			} else {
				convert_->bytes_done = 0;
			}
		}
		ImGui::SameLine();
	}
	if (ImGui::Button("Cancel", ImVec2(90.0f * ui_s, 0.0f))) {
		convert_.reset();
		ImGui::CloseCurrentPopup();
	}

	ImGui::EndPopup();
}
