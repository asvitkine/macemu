// disk_sparsebundle.cpp - Apple sparse bundle implementation
// Copyright (C) Dave Vasilevsky
// SPDX-License-Identifier: GPL-2.0-or-later

#include "sysdeps.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <sys/file.h>
#endif

#include <errno.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#if __cplusplus >= 201703L
#include <cctype>
#include <filesystem>
#include <fstream>
#include <vector>
#endif

#include "disk_generic.h"
#include "third_party/tinyxml2/tinyxml2.h"

namespace {

std::string sb_clean_path(const char *path) {
	if (!path) {
		return {};
	}
	size_t n = strlen(path);
	while (n > 1 && (path[n - 1] == '/' || path[n - 1] == '\\')) {
#ifdef _WIN32
		if (n == 3 && path[1] == ':') {
			break;
		}
#endif
		--n;
	}
	return std::string(path, n);
}

#ifdef _WIN32
std::wstring sb_to_wide(const char *s) {
	if (!s || !*s) {
		return {};
	}
	int src_len = static_cast<int>(strlen(s));
	int len = MultiByteToWideChar(CP_UTF8, 0, s, src_len, nullptr, 0);
	if (len <= 0) {
		return {};
	}
	std::wstring out(static_cast<size_t>(len), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s, src_len, &out[0], len);
	return out;
}

FILE *sb_fopen(const char *path, const char *mode) {
	return _wfopen(sb_to_wide(path).c_str(), sb_to_wide(mode).c_str());
}
loff_t sb_lseek(int fd, loff_t off, int whence) { return _lseeki64(fd, off, whence); }

int sb_open_win(const char *path, int flags, int shflag, bool *locked = nullptr) {
	int fd = -1;
	errno_t err = _wsopen_s(&fd, sb_to_wide(path).c_str(), _O_BINARY | flags, shflag, _S_IREAD | _S_IWRITE);
	if (err == 0) {
		return fd;
	}
	if (locked && err == EACCES &&
	    (_doserrno == ERROR_SHARING_VIOLATION || GetLastError() == ERROR_SHARING_VIOLATION)) {
		*locked = true;
	}
	errno = err;
	return -1;
}
int sb_open_band(const char *path, bool read_only, bool create) {
	return sb_open_win(path, (read_only ? _O_RDONLY : _O_RDWR) | (create ? _O_CREAT : 0), _SH_DENYNO);
}
int sb_open_token(const char *path, bool read_only, bool *locked) {
	return sb_open_win(path, read_only ? _O_RDONLY : _O_RDWR, read_only ? _SH_DENYWR : _SH_DENYRW, locked);
}
#else
FILE *sb_fopen(const char *path, const char *mode) { return fopen(path, mode); }
loff_t sb_lseek(int fd, loff_t off, int whence) { return lseek(fd, off, whence); }

int sb_open_band(const char *path, bool read_only, bool create) {
	int flags = (read_only ? O_RDONLY : O_RDWR) | (create ? O_CREAT : 0);
	return open(path, flags, 0644);
}

int sb_open_token(const char *path, bool read_only, bool *locked) {
	int oflags = read_only ? O_RDONLY : O_RDWR;
#ifdef __APPLE__
	int fd = open(path, oflags | O_NONBLOCK | (read_only ? O_SHLOCK : O_EXLOCK));
	if (fd == -1) {
		if (errno == EOPNOTSUPP) {
			fd = open(path, oflags);
		} else if (errno == EAGAIN && locked) {
			*locked = true;
		}
	}
	return fd;
#else
	int fd = open(path, oflags);
	if (fd != -1 && flock(fd, LOCK_NB | (read_only ? LOCK_SH : LOCK_EX)) != 0) {
		if (errno == EWOULDBLOCK || errno == EAGAIN) {
			if (locked) {
				*locked = true;
			}
			close(fd);
			return -1;
		}
	}
	return fd;
#endif
}
#endif

size_t sb_rw_all(int fd, void *buf, size_t len, bool is_write) {
	char *p = static_cast<char *>(buf);
	size_t done = 0;
	while (done < len) {
#ifdef _WIN32
		unsigned int chunk = static_cast<unsigned int>(std::min<size_t>(len - done, 0x40000000u));
		int n = is_write ? _write(fd, p, chunk) : _read(fd, p, chunk);
#else
		ssize_t n = is_write ? ::write(fd, p, len - done) : ::read(fd, p, len - done);
#endif
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}
		if (n == 0) {
			break;
		}
		p += n;
		done += static_cast<size_t>(n);
	}
	return done;
}

size_t sb_read_all(int fd, void *buf, size_t len) { return sb_rw_all(fd, buf, len, false); }
size_t sb_write_all(int fd, const void *buf, size_t len) { return sb_rw_all(fd, const_cast<void *>(buf), len, true); }

size_t sb_trimmed_len(const char *buf, size_t len) {
	while (len >= 8) {
		uint64_t w = 0;
		memcpy(&w, buf + len - 8, 8);
		if (w != 0) {
			break;
		}
		len -= 8;
	}
	while (len > 0 && buf[len - 1] == 0) {
		--len;
	}
	return len;
}

// Simplistic plist parser
struct plist {
	plist() : doc(true, tinyxml2::COLLAPSE_WHITESPACE) {}

	bool open(const char *path) {
		FILE *f = sb_fopen(path, "rb");
		if (!f) {
			return false;
		}
		tinyxml2::XMLError err = doc.LoadFile(f);
		fclose(f);
		if (err != tinyxml2::XML_NO_ERROR) {
			return false;
		}
		tinyxml2::XMLHandle hnd(&doc);
		dict = hnd.FirstChildElement("plist").FirstChildElement("dict").ToElement();
		return dict != nullptr;
	}

	const char *str_val(const char *key) {
		return value(key, "string");
	}

	bool int_val(const char *key, loff_t *i) {
		const char *v = value(key, "integer");
		if (!v || !*v) {
			return false;
		}

		char *endp = nullptr;
		long long ll = strtoll(v, &endp, 10);
		if (*endp) {
			return false;
		}
		*i = static_cast<loff_t>(ll);
		return true;
	}

protected:
	tinyxml2::XMLDocument doc;
	tinyxml2::XMLElement *dict = nullptr;

	const char *value(const char *key, const char *type) {
		// Assume it's a flat plist
		tinyxml2::XMLElement *cur = dict->FirstChildElement();
		bool found_key = false;
		while (cur) {
			if (found_key) {
				if (strcmp(cur->Name(), type) != 0) {
					return nullptr;
				}
				return cur->GetText();
			}
			const char *text = cur->GetText();
			found_key = strcmp(cur->Name(), "key") == 0 && text && strcmp(text, key) == 0;
			cur = cur->NextSiblingElement();
		}
		return nullptr;
	}
};

struct ScopedFd {
	int fd = -1;
	explicit ScopedFd(int f = -1) : fd(f) {}
	~ScopedFd() { reset(); }
	ScopedFd(const ScopedFd &) = delete;
	ScopedFd &operator=(const ScopedFd &) = delete;
	ScopedFd(ScopedFd &&o) noexcept : fd(o.fd) { o.fd = -1; }
	ScopedFd &operator=(ScopedFd &&o) noexcept {
		if (this != &o) {
			reset(o.fd);
			o.fd = -1;
		}
		return *this;
	}
	void reset(int new_fd = -1) {
		if (fd != -1) {
#ifdef _WIN32
			_close(fd);
#else
			close(fd);
#endif
		}
		fd = new_fd;
	}
};

} // namespace

struct disk_sparsebundle : disk_generic {
	disk_sparsebundle(const char *bands, ScopedFd fd, bool read_only,
		loff_t band_size, loff_t total_size)
	: token_fd(std::move(fd)), read_only(read_only), band_size(band_size),
		total_size(total_size), band_dir(bands) {
	}
	
	bool is_read_only() override { return read_only; }
	loff_t size() override { return total_size; }
	
	size_t read(void *buf, loff_t offset, size_t length) override {
		return band_do(&disk_sparsebundle::band_read, buf, offset, length);
	}
	
	size_t write(void *buf, loff_t offset, size_t length) override {
		if (read_only) {
			return 0;
		}
		return band_do(&disk_sparsebundle::band_write, buf, offset, length);
	}
	
protected:
	ScopedFd token_fd;			// lockfile (declared before band_fd so it closes last)
	bool read_only = false;
	loff_t band_size = 0;
	loff_t total_size = 0;
	std::string band_dir;		// directory containing band files
	
	// Currently open band
	loff_t band_cur = -1;		// index of the band
	ScopedFd band_fd;			// -1 if not open
	loff_t band_alloc = -1;		// how much space is already used?
	
	typedef size_t (disk_sparsebundle::*band_func)(char *buf, loff_t band,
		loff_t offset, size_t len);
	
	// Split an (offset, length) operation into bands.
	size_t band_do(band_func func, void *buf, loff_t offset, size_t length) {
		char *b = static_cast<char *>(buf);
		loff_t band = offset / band_size;
		size_t done = 0;
		while (length && offset < total_size) {
			loff_t start = offset % band_size;
			size_t avail = static_cast<size_t>(std::min(band_size - start, total_size - offset));
			size_t segment = std::min(avail, length);
			
			size_t n = (this->*func)(b, band, start, segment);
			done += n;
			if (n < segment) {
				break;
			}
			
			b += segment;
			offset += static_cast<loff_t>(segment);
			length -= segment;
			++band;
		}
		return done;
	}
		
	// Open a band by index. It's ok if the band is already open.
	enum open_ret {
		OPEN_FAILED = 0,
		OPEN_NOENT,		// Band doesn't exist yet
		OPEN_OK,
	};
	open_ret open_band(loff_t band, bool create) {
		if (band_cur == band) {
			return OPEN_OK;
		}
		
		char name[32];
		snprintf(name, sizeof(name), "/%llx", static_cast<unsigned long long>(band));
		std::string path = band_dir + name;
		
		band_fd.reset();
		band_alloc = -1;
		band_cur = -1;
		
		band_fd.reset(sb_open_band(path.c_str(), read_only, create));
		if (band_fd.fd == -1) {
			return (!create && errno == ENOENT) ? OPEN_NOENT : OPEN_FAILED;
		}
		
		// Get the allocated size
		band_alloc = sb_lseek(band_fd.fd, 0, SEEK_END);
		if (band_alloc == -1) {
			band_alloc = band_size;
		}
		band_cur = band;
		return OPEN_OK;
	}
	
	size_t band_read(char *buf, loff_t band, loff_t off, size_t len) {
		open_ret st = open_band(band, false);
		if (st == OPEN_FAILED) {
			return 0;
		}
		
		// Unallocated bytes 
		size_t want = (st == OPEN_NOENT || off >= band_alloc) ? 0
			: std::min(len, static_cast<size_t>(band_alloc - off));
		if (want) {
			if (sb_lseek(band_fd.fd, off, SEEK_SET) == -1) {
				return 0;
			}
			size_t got = sb_read_all(band_fd.fd, buf, want);
			if (got < want) {
				return got;
			}
		}
		memset(buf + want, 0, len - want);
		return len;
	}

	size_t band_write(char *buf, loff_t band, loff_t off, size_t len) {
		// If space is unused, don't needlessly fill it with zeros
		size_t nz = sb_trimmed_len(buf, len);
		
		open_ret st = open_band(band, nz > 0);
		if (st != OPEN_OK) {
			return st == OPEN_NOENT ? len : 0;
		}

		size_t space = (off >= band_alloc) ? 0 : static_cast<size_t>(band_alloc - off);
		size_t want = std::max(nz, std::min(space, len));
		if (want == 0) {
			return len;
		}
		if (sb_lseek(band_fd.fd, off, SEEK_SET) == -1) {
			return 0;
		}
		size_t wrote = sb_write_all(band_fd.fd, buf, want);
		if (wrote > 0) {
			band_alloc = std::max(band_alloc, off + static_cast<loff_t>(wrote));
		}
		return wrote < want ? wrote : len;
	}
};

bool disk_sparsebundle_inspect(const char *path, loff_t *band_size_out, loff_t *total_size_out) {
	std::string clean = sb_clean_path(path);
	if (clean.empty()) {
		return false;
	}
	plist pl;
	if (!pl.open((clean + "/Info.plist").c_str())) {
		return false;
	}

	const char *type = pl.str_val("diskimage-bundle-type");
	loff_t ver = 0, bs = 0, sz = 0;
	if (!type || strcmp(type, "com.apple.diskimage.sparsebundle") != 0 ||
	    !pl.int_val("bundle-backingstore-version", &ver) || ver != 1 ||
	    !pl.int_val("band-size", &bs) || bs <= 0 ||
	    !pl.int_val("size", &sz) || sz < 0) {
		return false;
	}
	if (band_size_out) {
		*band_size_out = bs;
	}
	if (total_size_out) {
		*total_size_out = sz;
	}
	return true;
}

#if __cplusplus >= 201703L
static bool sb_is_hex_name(const std::string &s) {
	return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isxdigit(c); });
}

bool disk_sparsebundle_create(const char *path, loff_t total_size) {
	namespace fs = std::filesystem;
	const loff_t kDefaultBandSize = 8LL * 1024 * 1024;
	std::string clean = sb_clean_path(path);
	if (clean.empty() || total_size <= 0) {
		return false;
	}
	std::error_code ec;
	fs::path root = fs::u8path(clean);
	if (!fs::create_directory(root, ec)) {
		return false;
	}

	auto write_file = [&](const char *name, const char *data, std::streamsize n) {
		std::ofstream f(root / name, std::ios::binary);
		if (n > 0) {
			f.write(data, n);
		}
		f.close();
		return !f.fail();
	};

	char plist[1024];
	int len = snprintf(
		plist, sizeof(plist),
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
		"\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		"<plist version=\"1.0\">\n"
		"<dict>\n"
		"\t<key>CFBundleInfoDictionaryVersion</key>\n"
		"\t<string>6.0</string>\n"
		"\t<key>band-size</key>\n"
		"\t<integer>%lld</integer>\n"
		"\t<key>bundle-backingstore-version</key>\n"
		"\t<integer>1</integer>\n"
		"\t<key>diskimage-bundle-type</key>\n"
		"\t<string>com.apple.diskimage.sparsebundle</string>\n"
		"\t<key>size</key>\n"
		"\t<integer>%lld</integer>\n"
		"</dict>\n"
		"</plist>\n",
		static_cast<long long>(kDefaultBandSize),
		static_cast<long long>(total_size));
	if (!fs::create_directory(root / "bands", ec) ||
	    len <= 0 || static_cast<size_t>(len) >= sizeof(plist) ||
	    !write_file("token", "", 0) ||
	    !write_file("Info.plist", plist, len) ||
	    !write_file("Info.bckup", plist, len)) {
		fs::remove_all(root, ec);
		return false;
	}
	return true;
}

int disk_sparsebundle_compact(const char *path, loff_t *before_bytes, loff_t *after_bytes) {
	namespace fs = std::filesystem;
	std::string clean = sb_clean_path(path);
	if (!disk_sparsebundle_inspect(clean.c_str(), nullptr, nullptr)) {
		return -1;
	}

	bool locked = false;
	ScopedFd token{sb_open_token((clean + "/token").c_str(), false, &locked)};
	if (token.fd == -1) {
		return locked ? 1 : -1;
	}

	// Collect band paths first so fs::remove() does not mutate during iteration.
	std::error_code ec;
	std::vector<fs::path> bands;
	fs::directory_iterator it(fs::u8path(clean) / "bands", ec);
	if (ec) {
		return -1;
	}
	for (fs::directory_iterator end; it != end; it.increment(ec)) {
		if (ec) {
			return -1;
		}
		if (!it->is_symlink(ec) && !ec && it->is_regular_file(ec) && !ec &&
		    sb_is_hex_name(it->path().filename().u8string())) {
			bands.push_back(it->path());
		}
		ec.clear();
	}

	loff_t before = 0, after = 0;
	std::vector<char> buf;
	for (const fs::path &bp : bands) {
		uint64_t fsz = fs::file_size(bp, ec);
		if (ec || fsz > 256ULL * 1024 * 1024) {
			return -1;
		}
		before += static_cast<loff_t>(fsz);
		size_t nz = 0;
		if (fsz > 0) {
			buf.resize(static_cast<size_t>(fsz));
			ScopedFd bf{sb_open_band(bp.u8string().c_str(), true, false)};
			if (bf.fd == -1 || sb_read_all(bf.fd, buf.data(), buf.size()) != buf.size()) {
				return -1;
			}
			nz = sb_trimmed_len(buf.data(), buf.size());
		} // bf closes here before remove/resize_file (required on Windows)
		if (nz == 0) {
			fs::remove(bp, ec);
		} else if (nz < fsz) {
			fs::resize_file(bp, nz, ec);
		}
		if (ec) {
			return -1;
		}
		after += static_cast<loff_t>(nz);
	}

	if (before_bytes) {
		*before_bytes = before;
	}
	if (after_bytes) {
		*after_bytes = after;
	}
	return 0;
}
#endif

disk_generic::status disk_sparsebundle_factory(const char *path,
		bool read_only, std::unique_ptr<disk_generic> *disk) {
	std::string clean = sb_clean_path(path);
	loff_t band_size = 0, total_size = 0;
	if (!disk_sparsebundle_inspect(clean.c_str(), &band_size, &total_size)) {
		return disk_generic::DISK_UNKNOWN;
	}

	bool locked = false;
	std::string token_path = clean + "/token";
	ScopedFd token{sb_open_token(token_path.c_str(), read_only, &locked)};
	if (token.fd == -1 && !read_only && !locked) {
		token.reset(sb_open_token(token_path.c_str(), true, &locked));
		if (token.fd != -1) {
			fprintf(stderr, "sparsebundle: Can only mount read-only\n");
		}
		read_only = true;
	}
	if (token.fd == -1) {
		if (locked) {
			fprintf(stderr, "sparsebundle: Refusing to double-mount\n");
		} else {
			perror("sparsebundle: open failed:");
		}
		return disk_generic::DISK_INVALID;
	}

	std::string bands_path = clean + "/bands";
	disk->reset(new disk_sparsebundle(bands_path.c_str(), std::move(token), read_only, band_size, total_size));
	return disk_generic::DISK_VALID;
}
