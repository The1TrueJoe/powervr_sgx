#!/bin/sh
# Copyright © 2026 Joseph Telaak
# SPDX-License-Identifier: MIT
#
# On the CE5300 board (powervr_sgx loaded, simpledrm on card0): Xorg with modesetting +
# glamor in the Debian root ROOT (mkroot.py), on our Mesa in ROOT/opt/sgx
# (SGX_PREFIX: another prefix in the root, laid out the same).
#
#   x11-up.sh ROOT start|stop|run CMD...
#
# run: CMD inside the root against display :0, on our libGL/libEGL (glvnd
# vendor "sgx", the mesa-sgx package's, or "mesa", an x86_64-x11 build's: by
# the libGLX_* the prefix has; the wrong name gets Debian's Mesa, llvmpipe).
set -eu
R=$1; shift
M=${SGX_PREFIX:-/opt/sgx}
v=mesa
[ -e "$R$M/lib/libGLX_sgx.so.0" ] && v=sgx
env_mesa="LD_LIBRARY_PATH=$M/lib GBM_BACKENDS_PATH=$M/lib/gbm \
__EGL_VENDOR_LIBRARY_DIRS=$M/share/glvnd/egl_vendor.d __GLX_VENDOR_LIBRARY_NAME=$v \
LIBGL_DRIVERS_PATH=$M/lib/dri"
# The root's dev, proc, sys and tmp are the box's own, bound in: while they are
# mounted, removing the root removes the box's /dev and /tmp. stop (and a start
# that fails) unmounts them.
mounts() {
	for d in dev proc sys tmp; do
		mountpoint -q "$R/$d" || { mkdir -p "$R/$d"; mount --bind "/$d" "$R/$d"; }
	done
}
unmounts() {
	for d in tmp sys proc dev; do
		mountpoint -q "$R/$d" && umount "$R/$d"
	done
	! grep -q " $R/" /proc/mounts
}
case $1 in
start)
	mounts
	mkdir -p "$R/etc/X11" "$R/var/log"
	cp "$(dirname "$0")/xorg.conf" "$R/etc/X11/xorg.conf"
	chroot "$R" /usr/bin/env $env_mesa /usr/lib/xorg/Xorg :0 -nolisten tcp -noreset \
		-config /etc/X11/xorg.conf -logfile /var/log/Xorg.0.log > "$R/var/log/xorg.out" 2>&1 &
	for i in $(seq 1 30); do [ -S /tmp/.X11-unix/X0 ] && break; sleep 1; done
	[ -S /tmp/.X11-unix/X0 ] || {
		echo "Xorg did not start"
		tail -30 "$R/var/log/Xorg.0.log" "$R/var/log/xorg.out" 2>/dev/null
		unmounts
		exit 1
	}
	# glamor on another renderer (llvmpipe: our Mesa not found) fails here
	# (the socket comes before the screen, so its line may still be coming)
	for i in $(seq 1 20); do grep -q 'glamor X acceleration enabled on' "$R/var/log/Xorg.0.log" && break; sleep 1; done
	grep -q 'glamor X acceleration enabled on .*SGX' "$R/var/log/Xorg.0.log" || {
		echo "Xorg's glamor is not on the SGX: $(grep -m1 -i 'glamor' "$R/var/log/Xorg.0.log")"
		for p in $(ps | grep '/usr/lib/xorg/Xorg' | grep -v grep | awk '{print $1}'); do kill $p; done
		sleep 2
		unmounts
		exit 1
	}
	echo "Xorg :0 up"
	;;
stop)
	for p in $(ps | grep '/usr/lib/xorg/Xorg' | grep -v grep | awk '{print $1}'); do kill $p; done
	sleep 2
	unmounts
	;;
run)
	shift
	chroot "$R" /usr/bin/env $env_mesa DISPLAY=:0 "$@"
	;;
esac
