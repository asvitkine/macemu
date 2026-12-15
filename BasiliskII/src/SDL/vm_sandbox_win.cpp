// vm_sandbox_win.cpp - Windows Job Object sandboxing backend
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <cwchar>
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "sysdeps.h"
#include "prefs.h"
#include "vm_sandbox_internal.h"

using namespace vm_sandbox_internal;

void *VmSandboxCreateWindowsJob()
{
#ifdef JOB_OBJECT_LIMIT_ACTIVE_PROCESS
	HANDLE hJob = CreateJobObjectW(nullptr, nullptr);
	if (!hJob) {
		return nullptr;
	}

	// Restrict to a single active process (blocks spawning cmd.exe/powershell.exe).
	// Intentionally omit JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE so closing the launcher
	// detaches without hard-killing running VMs; kernel keeps job limits until exit.
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION ext = {};
	ext.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
	ext.BasicLimitInformation.ActiveProcessLimit = 1;
	if (!SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &ext, sizeof(ext))) {
		CloseHandle(hJob);
		return nullptr;
	}

#if defined(JOB_OBJECT_UILIMIT_EXITWINDOWS) && defined(JOB_OBJECT_UILIMIT_DESKTOP)
	// Keep SDL fullscreen, clipboard, keyboard grab, and OLE/IME working
	JOBOBJECT_BASIC_UI_RESTRICTIONS ui = {};
	ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_EXITWINDOWS | JOB_OBJECT_UILIMIT_DESKTOP;
	SetInformationJobObject(hJob, JobObjectBasicUIRestrictions, &ui, sizeof(ui));
#endif
	return hJob;
#else
	return nullptr;
#endif
}

bool VmSandboxAssignWindowsJob(void *hJob, void *hProcess, std::string *note_out)
{
	if (!hJob) {
		if (note_out) {
#ifdef JOB_OBJECT_LIMIT_ACTIVE_PROCESS
			*note_out = "unavailable (CreateJobObject failed)";
#else
			*note_out = "unavailable (Job Objects unsupported by SDK)";
#endif
		}
		return false;
	}
	if (AssignProcessToJobObject(static_cast<HANDLE>(hJob), static_cast<HANDLE>(hProcess))) {
		if (note_out) {
			*note_out = "Win32 Job Object (no child processes, UI restrictions)";
		}
		return true;
	}
	if (note_out) {
		*note_out = "unavailable (AssignProcessToJobObject failed)";
	}
	return false;
}

bool VmSandboxBuildWin32EnvBlockIfNeeded(bool set_sandboxed, std::vector<wchar_t> &out_block)
{
	if (!set_sandboxed && std::getenv(kSandboxEnvVar) == nullptr) {
		return false;
	}
	const std::wstring prefix_w = std::wstring(kSandboxEnvVar, kSandboxEnvVar + sizeof(kSandboxEnvVar) - 1) + L"=";
	std::vector<std::wstring> entries;
	LPWCH env = GetEnvironmentStringsW();
	if (env) {
		for (const wchar_t *p = env; *p != L'\0'; ) {
			size_t len = wcslen(p);
			if (_wcsnicmp(p, prefix_w.c_str(), prefix_w.size()) != 0) {
				entries.emplace_back(p, len);
			}
			p += len + 1;
		}
		FreeEnvironmentStringsW(env);
	}
	if (set_sandboxed) {
		entries.emplace_back(prefix_w + L"1");
	}
	std::sort(entries.begin(), entries.end(), [](const std::wstring &a, const std::wstring &b) {
		return _wcsicmp(a.c_str(), b.c_str()) < 0;
	});
	out_block.clear();
	for (const auto &e : entries) {
		out_block.insert(out_block.end(), e.begin(), e.end());
		out_block.push_back(L'\0');
	}
	if (out_block.empty()) {
		out_block.push_back(L'\0');
	}
	out_block.push_back(L'\0');
	return true;
}

bool PlatformIsSandboxSupported()
{
#ifdef JOB_OBJECT_LIMIT_ACTIVE_PROCESS
	return true;
#else
	return false;
#endif
}

void PlatformApplySelfSandbox([[maybe_unused]] const PlatformLaunchContext &ctx,
                              [[maybe_unused]] const char *vmdir,
                              [[maybe_unused]] const char *config_path,
                              [[maybe_unused]] bool is_ppc,
                              [[maybe_unused]] bool prefs_editor_ran)
{
	if (IsProcessSandboxed() || !PrefsFindBool("sandbox")) {
		return;
	}
#ifdef JOB_OBJECT_LIMIT_ACTIVE_PROCESS
	static HANDLE s_self_job = nullptr;
	if (!s_self_job) {
		HANDLE hJob = static_cast<HANDLE>(VmSandboxCreateWindowsJob());
		if (hJob) {
			if (AssignProcessToJobObject(hJob, GetCurrentProcess())) {
				s_self_job = hJob;
				SetSelfSandboxActive();
			} else {
				CloseHandle(hJob);
			}
		}
	}
#endif
}
