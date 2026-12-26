// launcher_disk_broker.cpp - Hot disk-image FD broker for Chameleon VMs
// SPDX-License-Identifier: GPL-2.0-or-later

#include "sysdeps.h"

#include <cctype>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "launcher_disk_broker.h"

namespace {

// Max floppy image size (1.44 MB + 84-byte DiskCopy 4.2 header).
constexpr off_t kMaxFloppyImageBytes = 1474560 + 84;

bool HasExtensionCI(const std::string &path, const char *ext)
{
	const size_t ext_len = std::strlen(ext);
	if (path.size() < ext_len) {
		return false;
	}
	const size_t offset = path.size() - ext_len;
	for (size_t i = 0; i < ext_len; ++i) {
		if (std::tolower(static_cast<unsigned char>(path[offset + i])) !=
		    std::tolower(static_cast<unsigned char>(ext[i]))) {
			return false;
		}
	}
	return true;
}

bool ShouldOpenReadOnly(const std::string &path)
{
	for (const char *ext : {".iso", ".cdr", ".toast", ".dmg"}) {
		if (HasExtensionCI(path, ext)) {
			return true;
		}
	}
	struct stat st;
	return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > kMaxFloppyImageBytes;
}

bool HasControlChars(const char *p, size_t len)
{
	for (size_t i = 0; i < len; ++i) {
		const unsigned char c = static_cast<unsigned char>(p[i]);
		if (c < 0x20 || c == 0x7f) {
			return true;
		}
	}
	return false;
}

} // namespace

LauncherDiskBroker::~LauncherDiskBroker()
{
	Close();
}

LauncherDiskBroker::LauncherDiskBroker(LauncherDiskBroker &&other) noexcept
	: parent_fd_(other.parent_fd_), child_fd_(other.child_fd_)
{
	other.parent_fd_ = -1;
	other.child_fd_ = -1;
}

LauncherDiskBroker &LauncherDiskBroker::operator=(LauncherDiskBroker &&other) noexcept
{
	if (this != &other) {
		Close();
		parent_fd_ = other.parent_fd_;
		child_fd_ = other.child_fd_;
		other.parent_fd_ = -1;
		other.child_fd_ = -1;
	}
	return *this;
}

void LauncherDiskBroker::PrepareForLaunch(VmSandboxConfig &sandbox_cfg)
{
	Close();
	int sv[2] = {-1, -1};
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) {
		return;
	}
	// Keep FD_CLOEXEC on both ends in the parent so concurrent helper forks never
	// inherit them; PosixSandboxSpawnSession::ExecInChild() clears it on sv[1] after fork().
	fcntl(sv[0], F_SETFD, FD_CLOEXEC);
	fcntl(sv[1], F_SETFD, FD_CLOEXEC);
	int pflags = fcntl(sv[0], F_GETFL, 0);
	if (pflags >= 0) {
		fcntl(sv[0], F_SETFL, pflags | O_NONBLOCK);
	}
#ifdef SO_NOSIGPIPE
	int one = 1;
	setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
	setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
	parent_fd_ = sv[0];
	child_fd_ = sv[1];
	sandbox_cfg.insert_disk_fd = child_fd_;
}

void LauncherDiskBroker::CloseChildFd()
{
	if (child_fd_ >= 0) {
		::close(child_fd_);
		child_fd_ = -1;
	}
}

bool LauncherDiskBroker::IsActive() const
{
	return parent_fd_ >= 0;
}

bool LauncherDiskBroker::PollRequest(Request &out)
{
	out = Request{};
	if (parent_fd_ < 0) {
		return false;
	}
	char buf[4097];
	for (;;) {
		ssize_t n = recv(parent_fd_, buf, sizeof(buf) - 1, MSG_DONTWAIT);
		if (n > 0) {
			if (n == 1 && buf[0] == 'P') {
				out.type = Request::Type::PickDialog;
				out.path.clear();
			} else if (n > 1 && buf[0] == 'D' && buf[1] == '/') {
				const char *p = buf + 1;
				const size_t len = static_cast<size_t>(n - 1);
				if (!HasControlChars(p, len)) {
					out.type = Request::Type::DropPath;
					out.path.assign(p, len);
				}
			}
			continue;
		}
		if (n < 0 && errno == EINTR) {
			continue;
		}
		break;
	}
	return out.type != Request::Type::None;
}

bool LauncherDiskBroker::SendDiskImage(const std::string &path, std::string *error_out, bool no_follow)
{
	auto fail = [&](std::string msg) {
		if (error_out) {
			*error_out = std::move(msg);
		}
		return false;
	};
	if (parent_fd_ < 0) {
		return fail("VM disk-insert channel is not connected.");
	}
	if (HasExtensionCI(path, ".cue")) {
		return fail("BIN/CUE sheets (.cue) cannot be hot-inserted via the launcher; use .iso/.cdr/.toast or configure in CD-ROM prefs.");
	}

	bool read_only = ShouldOpenReadOnly(path);
	int extra_flags = O_NONBLOCK | (no_follow ? O_NOFOLLOW : 0);
#ifdef O_CLOEXEC
	extra_flags |= O_CLOEXEC;
#endif
	int fd = ::open(path.c_str(), (read_only ? O_RDONLY : O_RDWR) | extra_flags);
	if (!read_only && fd < 0 && (errno == EACCES || errno == EROFS || errno == EPERM)) {
		read_only = true;
		fd = ::open(path.c_str(), O_RDONLY | extra_flags);
	}
	if (fd < 0) {
		return fail(std::string("Cannot open image: ") + std::strerror(errno));
	}

	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		::close(fd);
		return fail("Selected path is not a regular disk image file.");
	}
	int fd_flags = fcntl(fd, F_GETFL, 0);
	if (fd_flags >= 0) {
		fcntl(fd, F_SETFL, fd_flags & ~O_NONBLOCK);
	}

	unsigned char flag = read_only ? 1 : 0;
	struct iovec iov;
	iov.iov_base = &flag;
	iov.iov_len = 1;

	union {
		char buf[CMSG_SPACE(sizeof(int))];
		struct cmsghdr align;
	} ctrl;
	std::memset(&ctrl, 0, sizeof(ctrl));

	struct msghdr msg;
	std::memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = ctrl.buf;
	msg.msg_controllen = sizeof(ctrl.buf);

	struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN(sizeof(int));
	std::memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));

	int send_flags = 0;
#ifdef MSG_NOSIGNAL
	send_flags |= MSG_NOSIGNAL;
#endif
	ssize_t sent = -1;
	do {
		sent = sendmsg(parent_fd_, &msg, send_flags);
	} while (sent < 0 && errno == EINTR);

	int saved_errno = errno;
	::close(fd);

	if (sent != 1) {
		if (saved_errno == EPIPE || saved_errno == ECONNRESET) {
			Close();
		}
		return fail(std::string("Failed to pass disk image to VM: ") + std::strerror(saved_errno));
	}
	return true;
}

void LauncherDiskBroker::Close()
{
	CloseChildFd();
	if (parent_fd_ >= 0) {
		::close(parent_fd_);
		parent_fd_ = -1;
	}
}
