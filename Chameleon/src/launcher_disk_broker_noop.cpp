// launcher_disk_broker_noop.cpp - No-op hot disk-image FD broker stub
// SPDX-License-Identifier: GPL-2.0-or-later

#include "sysdeps.h"

#include "launcher_disk_broker.h"

LauncherDiskBroker::~LauncherDiskBroker() = default;
LauncherDiskBroker::LauncherDiskBroker(LauncherDiskBroker &&) noexcept = default;
LauncherDiskBroker &LauncherDiskBroker::operator=(LauncherDiskBroker &&) noexcept = default;
void LauncherDiskBroker::PrepareForLaunch(VmSandboxConfig &) {}
void LauncherDiskBroker::CloseChildFd() {}
bool LauncherDiskBroker::IsActive() const { return false; }

bool LauncherDiskBroker::PollRequest(Request &out)
{
	out = Request{};
	return false;
}

bool LauncherDiskBroker::SendDiskImage(const std::string &, std::string *error_out, bool)
{
	if (error_out) {
		*error_out = "Hot disk-image brokering is not supported on this platform.";
	}
	return false;
}

void LauncherDiskBroker::Close() {}
