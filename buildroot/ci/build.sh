#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# Build a minimal image with the external tree, as the buildroot workflow does:
# ci/<target>.config with fragments/<target>.config added, then check that the
# image has the driver, the firmware and Mesa's sgx driver.
#
#   buildroot/ci/build.sh <target> <buildroot dir> <output dir>
#
# Needs a whole Buildroot build's time and disk: run it on CI, not a laptop.
set -eu
T=$1
BR=$(cd "$2" && pwd)
mkdir -p "$3"
O=$(cd "$3" && pwd)
EXT=$(cd "$(dirname "$0")/.." && pwd)
FRAG=$EXT/fragments/$T.config

cat "$EXT/ci/$T.config" "$FRAG" > "$O/ci_defconfig"
make -C "$BR" O="$O" BR2_EXTERNAL="$EXT" BR2_DEFCONFIG="$O/ci_defconfig" defconfig

# Kconfig drops what it can't satisfy without a word: every fragment line must stay.
grep -E '^BR2_[A-Z0-9_]+=' "$FRAG" | while IFS= read -r l; do
	grep -qxF "$l" "$O/.config" || { echo "build.sh: $l did not survive defconfig" >&2; exit 1; }
done || exit 1

make -C "$O"

TGT=$O/target
cores=$(sed -n 's/^BR2_PACKAGE_POWERVR_SGX_\(SGX5[0-9]*\)=y$/\1/p' "$O/.config" | tr '[:upper:]' '[:lower:]')
for c in $cores; do
	case $c in
	sgx535) continue ;;
	sgx544) f=sgx544_ukernel.bin ;;
	*) f=$c.usse ;;
	esac
	test -s "$TGT/lib/firmware/powervr_sgx/$f" || { echo "build.sh: no firmware $f" >&2; exit 1; }
done
ko=$(find "$TGT/lib/modules" -name 'powervr_sgx.ko*' | head -1)
test -n "$ko" || { echo "build.sh: no powervr_sgx module" >&2; exit 1; }
# the pipe-loader's name for the DRM driver: the sgx driver is in the gallium library
gallium=$(find "$TGT/usr/lib" -name 'libgallium*.so' | head -1)
test -n "$gallium" && grep -q powervr_sgx "$gallium" ||
	{ echo "build.sh: no sgx driver in Mesa's gallium library" >&2; exit 1; }
test -x "$TGT/usr/bin/kmscube"
echo "build.sh: $T: $ko, firmware for $cores, $gallium"
