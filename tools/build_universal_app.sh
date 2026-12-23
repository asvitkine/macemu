#!/bin/sh
# build_universal_app.sh - Build a macOS Universal Binary (.app) for
# BasiliskII, SheepShaver, or Chameleon from <App>/src/Unix.
# SPDX-License-Identifier: GPL-2.0-or-later

set -eu

if [ $# -lt 1 ] || [ $# -gt 2 ]; then
	echo "Usage: $0 <AppName> [entitlements.plist]" >&2
	exit 1
fi

APP="$1"
ENTITLEMENTS="${2:-}"

if [ "$(uname -s)" != "Darwin" ]; then
	echo "Error: universal_app is only supported on macOS." >&2
	exit 1
fi

if [ ! -x ./configure ]; then
	echo "Error: ./configure not found in $(pwd). Run ./autogen.sh first." >&2
	exit 1
fi

HOST_ARCH="$(uname -m)"
if [ "$HOST_ARCH" = "arm64" ]; then
	if ! arch -x86_64 /usr/bin/true 2>/dev/null; then
		echo "Error: Rosetta 2 is required to build the x86_64 slice on Apple Silicon." >&2
		exit 1
	fi
fi

JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}"
EXTRA_FLAGS="${UNIVERSAL_CONFIGURE_FLAGS:-}"
STAGE_DIR="$(mktemp -d "${TMPDIR:-/tmp}/${APP}-universal.XXXXXX")"
trap 'rm -rf "$STAGE_DIR"' EXIT

# Build a single slice and stage the stripped binary.
build_slice() {
	ARCH="$1"
	HOST_TRIPLE="$2"
	EXTRA_CPPFLAGS="$3"
	EXTRA_LDFLAGS="$4"

	echo "==> Building ${APP} (${ARCH})..."
	if [ -f Makefile ]; then
		make clean >/dev/null
	fi

	# Run under `arch -<ARCH>` when executable on this host so autoconf runtime
	# probes (e.g. NATMEM_OFFSET) execute natively / under Rosetta 2.
	RUN_PREFIX=""
	if arch "-${ARCH}" /usr/bin/true 2>/dev/null; then
		RUN_PREFIX="arch -${ARCH}"
	fi

	# shellcheck disable=SC2086
	$RUN_PREFIX ./configure \
		--host="${HOST_TRIPLE}" \
		CPPFLAGS="${EXTRA_CPPFLAGS}" \
		CFLAGS="-arch ${ARCH} -g -O2" \
		CXXFLAGS="-arch ${ARCH} -g -O2" \
		LDFLAGS="-arch ${ARCH} ${EXTRA_LDFLAGS}" \
		$EXTRA_FLAGS

	$RUN_PREFIX make -j"$JOBS"
	cp "${APP}" "${STAGE_DIR}/${APP}-${ARCH}"
	strip -x "${STAGE_DIR}/${APP}-${ARCH}"
}

ARM_CPPFLAGS=""
ARM_LDFLAGS=""
if [ -d /opt/homebrew/include ]; then
	ARM_CPPFLAGS="-I/opt/homebrew/include"
	ARM_LDFLAGS="-L/opt/homebrew/lib"
fi

# Build the non-native slice first so the working tree finishes configured for
# the host architecture.
if [ "$HOST_ARCH" = "arm64" ]; then
	build_slice x86_64 x86_64-apple-darwin "" ""
	build_slice arm64 aarch64-apple-darwin "$ARM_CPPFLAGS" "$ARM_LDFLAGS"
else
	build_slice arm64 aarch64-apple-darwin "$ARM_CPPFLAGS" "$ARM_LDFLAGS"
	build_slice x86_64 x86_64-apple-darwin "" ""
fi

echo "==> Packaging ${APP}.app (universal)..."
make "${APP}_app"
lipo -create \
	"${STAGE_DIR}/${APP}-arm64" \
	"${STAGE_DIR}/${APP}-x86_64" \
	-output "${APP}.app/Contents/MacOS/${APP}"

if [ -n "$ENTITLEMENTS" ] && [ -f "$ENTITLEMENTS" ]; then
	codesign --force --sign - --entitlements "$ENTITLEMENTS" "${APP}.app"
else
	codesign --force --sign - "${APP}.app"
fi

lipo -info "${APP}.app/Contents/MacOS/${APP}"
