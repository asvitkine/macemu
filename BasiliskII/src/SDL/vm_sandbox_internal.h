// vm_sandbox_internal.h - Internal shared helpers for vm_sandbox OS backends
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef VM_SANDBOX_INTERNAL_H
#define VM_SANDBOX_INTERNAL_H

#include <memory>
#include <string>
#include <vector>
#if defined(__APPLE__) || defined(__linux__)
#include <unordered_set>
#endif

#include "vm_sandbox.h"

namespace vm_sandbox_internal {

inline constexpr char kSandboxEnvVar[] = "MACEMU_SANDBOXED";
inline constexpr char kSkippedRootWarning[] = "skipped rw path '/' — set extfs to a subfolder";

bool IsProcessSandboxed();
void SetSelfSandboxActive();

#ifndef _WIN32
std::vector<char *> BuildArgv(const std::vector<std::string> &args);
#endif

#if defined(__APPLE__) || defined(__linux__)
std::string StripTrailingSlash(std::string p);
std::string ResolveExecutableOnPath(const std::string &exe);
bool IsRootPath(const std::string &raw);
void AddPathVariants(const std::string &raw,
                     std::vector<std::string> &out,
                     std::unordered_set<std::string> &seen);
std::string GetRunnerSiblingDir(const std::string &runner_exe, const std::string &home);
void BuildPosixEnvWithSandbox(bool set_sandboxed,
                              std::vector<std::string> &storage,
                              std::vector<char *> &envp);
VmSandboxConfig BuildSelfSandboxConfig(const std::string &orig_cwd,
                                       const char *vmdir,
                                       const char *config_path,
                                       bool is_ppc);
#endif

#ifdef __APPLE__
bool PrepareMacSandboxSpawn(const std::vector<std::string> &args,
                            const VmSandboxConfig &cfg,
                            std::vector<std::string> &out_exec_args,
                            std::string *note_out);
#elif defined(__linux__)
struct LinuxLandlockPlan;
struct LinuxLandlockPlanDeleter {
	void operator()(LinuxLandlockPlan *p) const;
};
using LinuxLandlockPlanPtr = std::unique_ptr<LinuxLandlockPlan, LinuxLandlockPlanDeleter>;

LinuxLandlockPlanPtr PrepareLinuxSandboxSpawn(const std::string &runner_exe,
                                              const VmSandboxConfig &cfg,
                                              bool *out_active,
                                              std::string *note_out);
bool ApplyLinuxSandboxInChild(const LinuxLandlockPlan &plan);
#endif

} // namespace vm_sandbox_internal

#endif // VM_SANDBOX_INTERNAL_H
