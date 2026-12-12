/*
 *  gfx_log.h - Portable logging for gfxaccel (routes through debug.h bug())
 */

#ifndef GFX_LOG_H
#define GFX_LOG_H
#include "sysdeps.h"
#include "debug.h"

#ifdef __cplusplus

#include <stdarg.h>
#include <stdio.h>

#ifndef ACCEL_LOGGING_ENABLED
#define ACCEL_LOGGING_ENABLED 0
#endif
#if ACCEL_LOGGING_ENABLED

#include <stdlib.h>
#include <string.h>


// True if GFXACCEL_LOG is unset, "all", or a comma list containing `name`.
// Unset => all-on, preserving the legacy "compile flag on => logs on".
// Each subsystem calls this to initialise its gate bool at definition,
// which is order-independent (no static-init ordering hazards).
inline bool accel_log_subsystem_on(const char *name)
{
	const char *env = getenv("GFXACCEL_LOG");
	if (!env || !*env) {
		return true;
	}
	// Comma-wrap the value and the name and substring-search, using C
	// strings only so this header never drags <string> into every TU.
	char hay[256];
	snprintf(hay, sizeof(hay), ",%s,", env);
	if (strstr(hay, ",all,")) {
		return true;
	}
	char needle[40];
	snprintf(needle, sizeof(needle), ",%s,", name);
	return strstr(hay, needle) != NULL;
}

// True if GFXACCEL_LOG_VERBOSE is set to a truthy value (1/t/y).
inline bool accel_log_verbose_env()
{
	const char *e = getenv("GFXACCEL_LOG_VERBOSE");
	if (!e || !*e) {
		return false;
	}
	return e[0] == '1' || e[0] == 't' || e[0] == 'T' || e[0] == 'y' || e[0] == 'Y';
}

// Shared verbose flag, read once from the environment on first use. The
// function-local static is a single instance across all TUs, so no
// per-subsystem wiring is needed. It is initialised on the first call, which
// happens on the emul thread before any other thread logs.
inline bool accel_log_verbose()
{
	static bool v = accel_log_verbose_env();
	return v;
}

#define ACCEL_LOG_VERBOSE (accel_log_verbose())
#define GFX_DEBUG_EMIT(prefix, ...) gfx_log_emit((prefix), __VA_ARGS__)
#else  /* !ACCEL_LOGGING_ENABLED */
#define ACCEL_LOG_VERBOSE false
#define GFX_DEBUG_EMIT(prefix, ...) do { } while (0)
#endif

static inline void gfx_log_emit(const char *prefix, const char *format, ...)
{
	char body[2048];
	va_list args;
	va_start(args, format);
	vsnprintf(body, sizeof(body), format, args);
	va_end(args);
	body[sizeof(body) - 1] = '\0';

	bug("%s%s\n", prefix ? prefix : "", body);
}

#endif /* __cplusplus */

#endif /* GFX_LOG_H */
