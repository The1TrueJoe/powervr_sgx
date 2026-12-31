#!/bin/sh
# powervr-sgx-dkms installed with apt in a Debian or Ubuntu container (as root), as a
# user does, so DKMS runs from the package's postinst:
#
#   dkms-test.sh DEBS backports FLAVOR   trixie-backports' linux-headers-FLAVOR
#   dkms-test.sh DEBS stock FLAVOR       the distribution's own linux-headers-FLAVOR:
#                                        Debian 13's 6.12, Ubuntu 24.04's 6.8 (generic)
#   dkms-test.sh DEBS headers DEB        a kernel headers .deb whose kernel carries
#                                        powervr_sgx (linux-headers-*-sgx): DKMS
#                                        leaves it alone; with that line dropped from
#                                        its auto.conf, as a kernel without the driver,
#                                        DKMS builds it
#
# On a kernel from 6.8 on (docs/data/kernels.json), DKMS must build and install the
# module, which claims the CE5300 (and, on armmp, the SGX530's device tree node), and
# removing the package must take it away again. On an older kernel the install must
# succeed and build nothing.
#
# CEDARVIEW=1 tests powervr-sgx-cedarview-dkms instead: both modules, gma500_gfx
# and powervr_sgx, must come from the one DKMS unit, and a gma500 that doesn't
# build must leave neither installed, so the stock gma500 keeps the display.
#
# DEBS holds powervr-sgx-dkms_*_all.deb (powervr-sgx-cedarview-dkms_*_all.deb).
set -eu
D=$(cd "$1" && pwd) K=$2 F=$3
PK=powervr-sgx-dkms
[ -z "${CEDARVIEW:-}" ] || PK=powervr-sgx-cedarview-dkms
export DEBIAN_FRONTEND=noninteractive
[ "$K" != backports ] ||
	echo 'deb http://deb.debian.org/debian trixie-backports main' > /etc/apt/sources.list.d/trixie-backports.list
apt-get update -qq
case $K in
backports) apt-get install -y --no-install-recommends -t trixie-backports "linux-headers-$F" ;;
stock) apt-get install -y --no-install-recommends "linux-headers-$F" ;;
# bindeb-pkg headers, unlike Debian's, do not pull in the compiler
headers) apt-get install -y --no-install-recommends gcc libelf-dev bc "$(cd "$(dirname "$F")" && pwd)/$(basename "$F")" ;;
*) echo "dkms-test.sh: $K?" >&2; exit 2 ;;
esac
kver=$(ls /lib/modules | sort -V | tail -1)
echo "kernel headers: $kver"
apt-get install -y --no-install-recommends "$D"/${PK}_*_all.deb ||
	{ cat /var/lib/dkms/powervr_sgx/*/build/make.log 2>/dev/null || true; exit 1; }
dkms status
mod() { find "/lib/modules/$kver/updates" -name 'powervr_sgx.ko*' 2>/dev/null | head -1; }
m=$(mod)
too_old() { [ "$(printf '%s\n6.8\n' "${kver%%-*}" | sort -V | head -1)" != 6.8 ]; }
case $K in
backports | stock)
	if too_old; then
		[ -z "$m" ]
		dpkg-query -W -f '${Status}\n' $PK | grep -qx 'install ok installed'
		echo "dkms-test: $kver is older than 6.8 and was left alone"
		echo "dkms-test: $K passed"
		exit 0
	fi
	[ -n "$m" ] || { cat /var/lib/dkms/powervr_sgx/*/build/make.log 2>/dev/null || true; exit 1; }
	modinfo "$m" | tee modinfo.txt | grep -E '^(vermagic|alias|firmware):'
	if [ -z "${CEDARVIEW:-}" ]; then
		grep -qF 'pci:v00008086d0000089B' modinfo.txt
	else
		grep -qF 'auxiliary:gma500_gfx.sgx' modinfo.txt
		g=$(find "/lib/modules/$kver/updates" -name 'gma500_gfx.ko*' | head -1)
		[ -n "$g" ]
		modinfo "$g" | grep -E '^(vermagic|name|alias):'
		# a gma500 that doesn't build: neither module is installed
		v=$(dkms status | sed -n 's|^powervr_sgx[/,] *\([^,:]*\).*|\1|p' | head -1)
		dkms remove "powervr_sgx/$v" --all
		[ -z "$(mod)" ]
		echo '#error broken on purpose' >> "/usr/src/powervr_sgx-$v/gma500/psb_drv.c"
		dkms add "powervr_sgx/$v"
		! dkms install "powervr_sgx/$v" -k "$kver"
		[ -z "$(mod)" ]
		[ -z "$(find "/lib/modules/$kver/updates" -name 'gma500_gfx.ko*' | head -1)" ]
		echo "dkms-test: a gma500 that fails to build installs nothing"
	fi
	[ "$F" != armmp ] || grep -qF 'of:N*T*Cimg,powervr-sgx530' modinfo.txt
	rm modinfo.txt
	apt-get remove -y $PK
	[ -z "$(mod)" ]
	;;
*)
	[ -z "$m" ]
	dpkg-query -W -f '${Status}\n' $PK | grep -qx 'install ok installed'
	if [ "$K" = headers ]; then
		# DKMS reads auto.conf first; a bindeb-pkg headers package has no .config
		for c in include/config/auto.conf .config; do
			[ ! -e "/lib/modules/$kver/build/$c" ] ||
				sed -i '/^CONFIG_DRM_POWERVR_SGX=/d' "/lib/modules/$kver/build/$c"
		done
		if grep -q '^CONFIG_DRM_POWERVR_SGX=' "/lib/modules/$kver/build/include/config/auto.conf"; then exit 1; fi
		dkms autoinstall -k "$kver" || { cat /var/lib/dkms/powervr_sgx/*/build/make.log 2>/dev/null || true; exit 1; }
		[ -n "$(mod)" ]
		modinfo "$(mod)" | grep -E '^(vermagic|alias):'
	fi
	;;
esac
echo "dkms-test: $K passed"
