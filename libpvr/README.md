# libpvr

A small native client of the older PVR services kernel interface, used by the bring-up tools
`tools/gen`, `tools/replay`, `tools/iso` and `tools/tex`. It is built against the GPL headers
in `kernel/src/`, and `abi/` is generated from them (`ids.c` and the layout dumps), so libpvr
is **GPL-2.0-only** like those headers. The kernel driver is `drm/powervr_sgx`; Mesa does not
use libpvr.
