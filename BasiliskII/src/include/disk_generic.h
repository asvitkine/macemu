// disk_generic.h - Generic disk image interface and SparseBundle helpers
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef DISK_GENERIC_H
#define DISK_GENERIC_H

#include "sysdeps.h"

#include <memory>

struct disk_generic {
	enum status {
		DISK_UNKNOWN,
		DISK_INVALID,
		DISK_VALID,
	};

	disk_generic() {}
	virtual ~disk_generic() {}

	virtual bool is_read_only() = 0;
	virtual size_t read(void *buf, loff_t offset, size_t length) = 0;
	virtual size_t write(void *buf, loff_t offset, size_t length) = 0;
	virtual loff_t size() = 0;
};

typedef disk_generic::status (disk_factory)(const char *path, bool read_only,
	std::unique_ptr<disk_generic> *disk);

extern disk_factory disk_sparsebundle_factory;

extern bool disk_sparsebundle_inspect(const char *path, loff_t *band_size, loff_t *total_size);
#if __cplusplus >= 201703L
extern bool disk_sparsebundle_create(const char *path, loff_t total_size);
// Returns 0 on success, 1 if locked/in use, -1 on error.
extern int disk_sparsebundle_compact(const char *path, loff_t *before_bytes, loff_t *after_bytes);
#endif

#endif // DISK_GENERIC_H
