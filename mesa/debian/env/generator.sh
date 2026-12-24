#!/bin/sh
# mesa-sgx: a systemd user environment generator (after environment.d's, so a
# value set there is kept): the sgx EGL vendor alone where the GPU is.
. /usr/lib/mesa-sgx/egl-vendor.sh
[ -n "${__EGL_VENDOR_LIBRARY_FILENAMES:-}" ] &&
	printf '__EGL_VENDOR_LIBRARY_FILENAMES=%s\n' "$__EGL_VENDOR_LIBRARY_FILENAMES"
exit 0
