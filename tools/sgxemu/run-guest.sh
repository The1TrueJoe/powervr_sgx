#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# Boots a QEMU guest with an emulated SGX, loads powervr_sgx and runs a test set.
#
#   tools/sgxemu/run-guest.sh [options] [TEST-PATTERN...]
#
#   --arch x86_64|arm   x86_64: q35 under KVM (if /dev/kvm is usable), sgxemu-pci;
#                       arm: virt (TCG), the platform-bus sgxemu.        [x86_64]
#   --profile NAME      the emulator's profile (tools/sgxemu/src/profile.c) [a31-mp2]
#   --qemu DIR          where build-qemu.sh built QEMU                     [required]
#   --kernel FILE       the guest kernel (bzImage or zImage)               [required]
#   --modules DIR       a directory of .ko files: powervr_sgx and the helpers it needs where
#                       they are modules, loaded in DIR/load.txt's order    [required]
#   --firmware FILE     the profile core's microkernel, built from ukernel/ [required]
#   --firmware-also FILE  another image, under its own name (a microkernel built for
#                       another core count, for the driver to pick); may be given more
#                       than once
#   --test FILE         the static powervr_sgx_test for the guest's arch   [required]
#   --module-args ARGS  powervr_sgx's options [sgx544=1 on an SGX544 profile, else none]
#   --timeout SECONDS   for the whole run                                  [300]
#   --trace N           the device's trace flags (SGXEMU_TRACE_*), to QEMU's log
#   --keep DIR          keep the initramfs and the console log in DIR
#   --extra DIR         copied into the guest's root as it is (a dynamic busybox's
#                       loader, say)
#   --display MODE      a scanout for the guest: a virtio-gpu (2D, KMS only) beside the
#                       SGX, shown by QEMU's display MODE (gtk, sdl, vnc=:N, or none to
#                       show nothing and only grab frames); QEMU's monitor then listens on
#                       DIR/monitor.sock (DIR = --keep's, or the run's own), for
#                       "screendump FILE.ppm" (see the README, "Seeing the frames")
#   --host-root         the host's / read-only in the guest (9p), the guest's /proc, /sys,
#                       /dev and a /tmp mounted inside it, so --run's command can be any
#                       program of the host's (a Mesa build, kmscube, dEQP) in a chroot there
#   --run CMD           run CMD (sh -c) after the module loads, in place of the tests (in
#                       the host-root chroot with --host-root); its exit code is the run's
#
# The test patterns are powervr_sgx_test's (fnmatch); default: the NULL-job set. --test is
# needed unless --run is given.
# Exit code: 0 if every test passed, 1 if any failed, 2 if the guest never got
# that far (the module didn't load, or the time ran out).
set -eu

die() { echo "run-guest.sh: $*" >&2; exit 2; }

ARCH=x86_64 PROFILE=a31-mp2 QEMU='' KERNEL='' MODULES='' FW='' FW_ALSO='' TEST='' MODARGS=- TIMEOUT=300 TRACE=0 KEEP='' EXTRA=''
DISPLAY_MODE='' HOST_ROOT=0 RUN=''
while [ $# -gt 0 ]; do
	case $1 in
	--arch) ARCH=$2; shift 2 ;;
	--profile) PROFILE=$2; shift 2 ;;
	--qemu) QEMU=$2; shift 2 ;;
	--kernel) KERNEL=$2; shift 2 ;;
	--modules) MODULES=$2; shift 2 ;;
	--firmware) FW=$2; shift 2 ;;
	--firmware-also) FW_ALSO="$FW_ALSO $2"; shift 2 ;;
	--test) TEST=$2; shift 2 ;;
	--module-args) MODARGS=$2; shift 2 ;;
	--timeout) TIMEOUT=$2; shift 2 ;;
	--trace) TRACE=$2; shift 2 ;;
	--keep) KEEP=$2; shift 2 ;;
	--extra) EXTRA=$2; shift 2 ;;
	--display) DISPLAY_MODE=$2; shift 2 ;;
	--host-root) HOST_ROOT=1; shift ;;
	--run) RUN=$2; shift 2 ;;
	--) shift; break ;;
	-*) die "unknown option $1" ;;
	*) break ;;
	esac
done
[ -n "$QEMU" ] && [ -n "$KERNEL" ] && [ -n "$MODULES" ] && [ -n "$FW" ] && { [ -n "$TEST" ] || [ -n "$RUN" ]; } ||
	die "--qemu, --kernel, --modules, --firmware and --test (or --run) are required"
# the firmware's name for the profile's core (pvrsgx_core.c), and the SGX544's switch
case $PROFILE in
a31-mp2 | omap4470 | exynos5410-mp3 | virtual-mp*) FW_NAME=sgx544_ukernel.bin DEF_MODARGS=sgx544=1 ;;
ce5300) FW_NAME=sgx545.usse DEF_MODARGS= ;;
omap3630) FW_NAME=sgx530.usse DEF_MODARGS=allow_unisolated=1 ;;
# the SGX535's switch: sgx535=1, or on the bring-up branch enable_sgx535=1 at gate 6 with
# every clock forced on (a module ignores the options it doesn't have); FW_NAME2 too
ce4100) FW_NAME=sgx535.usse FW_NAME2=sgx535_ukernel.bin
	DEF_MODARGS='sgx535=1 enable_sgx535=1 bringup_gate=6 probe_clkgate=0x00111111' ;;
*) die "no firmware name for profile $PROFILE" ;;
esac
[ "$MODARGS" != - ] || MODARGS=$DEF_MODARGS
[ $# -gt 0 ] || set -- 'dev-query-*' 'submit-null-job*' 'context-create-destroy' 'vm-create-destroy'

BUSYBOX=${BUSYBOX:-$(command -v busybox || true)}
[ -n "$BUSYBOX" ] || die "no busybox: set BUSYBOX to a static one for the guest's arch"

WORK=${KEEP:-$(mktemp -d)}
mkdir -p "$WORK/root/bin" "$WORK/root/lib/modules" "$WORK/root/lib/firmware/powervr_sgx" \
	"$WORK/root/proc" "$WORK/root/sys" "$WORK/root/dev" "$WORK/root/tmp"
cp "$BUSYBOX" "$WORK/root/bin/busybox"
[ -z "$EXTRA" ] || cp -a "$EXTRA/." "$WORK/root/"
[ -z "$TEST" ] || cp "$TEST" "$WORK/root/bin/powervr_sgx_test"
mkdir -p "$WORK/root/host"
printf '%s\n' "$RUN" > "$WORK/root/run.cmd"
cp "$FW" "$WORK/root/lib/firmware/powervr_sgx/$FW_NAME"
[ -z "${FW_NAME2:-}" ] || cp "$FW" "$WORK/root/lib/firmware/powervr_sgx/$FW_NAME2"
for f in $FW_ALSO; do
	cp "$f" "$WORK/root/lib/firmware/powervr_sgx/"
done
# MODULES/load.txt (guest-ci.sh's): the helpers to load, dependencies first; else the usual four
cp "$MODULES"/*.ko "$WORK/root/lib/modules/"
if [ -f "$MODULES/load.txt" ]; then
	cp "$MODULES/load.txt" "$WORK/root/lib/modules/"
else
	printf '%s\n' drm_exec gpu-sched drm_gpuvm drm_shmem_helper > "$WORK/root/lib/modules/load.txt"
fi
[ -f "$WORK/root/lib/modules/powervr_sgx.ko" ] || die "no powervr_sgx.ko in $MODULES"
cat > "$WORK/root/init" <<EOF
#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs dev /dev
# without DEVTMPFS_MOUNT the kernel started init with no console
exec < /dev/console > /dev/console 2>&1
mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null
for m in \$(cat /lib/modules/load.txt); do
	[ -f /lib/modules/\$m.ko ] && insmod /lib/modules/\$m.ko
done
echo "sgxemu-guest: loading powervr_sgx"
if insmod /lib/modules/powervr_sgx.ko $MODARGS; then
	sleep 1
	if [ $HOST_ROOT = 1 ]; then
		mount -t 9p -o trans=virtio,version=9p2000.L,ro hostroot /host &&
		for d in proc sys dev; do mount --bind /\$d /host/\$d; done &&
		mount -t tmpfs tmp /host/tmp && mount -t tmpfs run /host/run ||
			echo "sgxemu-guest: the host root did not mount"
	fi
	if [ -s /run.cmd ] && [ "\$(cat /run.cmd)" != "" ]; then
		echo "sgxemu-guest: running the command"
		if [ $HOST_ROOT = 1 ]; then
			chroot /host /bin/sh -c "\$(cat /run.cmd)"
		else
			sh -c "\$(cat /run.cmd)"
		fi
	else
		echo "sgxemu-guest: running tests"
		/bin/powervr_sgx_test $*
	fi
	echo "sgxemu-guest: tests exit \$?"
else
	echo "sgxemu-guest: insmod failed"
fi
dmesg | grep -i -E 'powervr|sgx' | tail -40
poweroff -f
EOF
chmod +x "$WORK/root/init"
# every path under the root, for cpio
list() {
	for f in "$1"/* ; do
		[ -e "$f" ] || continue
		echo "$f"
		[ -d "$f" ] && [ ! -L "$f" ] && list "$f"
	done
	return 0
}
(cd "$WORK/root" && list . | cpio -o -H newc 2>/dev/null | gzip -1) > "$WORK/initramfs.gz"

case $ARCH in
x86_64)
	ACCEL=tcg
	[ -r /dev/kvm ] && [ -w /dev/kvm ] && ACCEL=kvm
	set -- "$QEMU/qemu-system-x86_64" -machine q35,accel=$ACCEL -cpu max -m 1024 \
		-device sgxemu-pci,profile=$PROFILE,trace=$TRACE -append "console=ttyS0 panic=-1"
	;;
arm)
	set -- "$QEMU/qemu-system-arm" -machine virt,highmem=off -cpu cortex-a15 -m 1024 \
		-device sgxemu,profile=$PROFILE,trace=$TRACE -append "console=ttyAMA0 panic=-1"
	;;
*) die "unknown arch $ARCH" ;;
esac
# QEMU's firmware beside its binary (a build tree, or ci's copy of one)
[ ! -d "$QEMU/pc-bios" ] || set -- "$@" -L "$QEMU/pc-bios"
LOG=$WORK/console.log
[ "$TRACE" = 0 ] || set -- "$@" -d unimp -D "$WORK/qemu.log"
[ $HOST_ROOT = 0 ] || set -- "$@" -virtfs local,path=/,mount_tag=hostroot,security_model=none,readonly=on,multidevs=remap
if [ -n "$DISPLAY_MODE" ]; then
	# the scanout: KMS only (no virgl), so Mesa pairs it with the SGX's render node (kmsro)
	set -- "$@" -vga none -device virtio-gpu-pci -display "$DISPLAY_MODE" \
		-monitor "unix:$WORK/monitor.sock,server,nowait" -serial stdio
	echo "run-guest.sh: QEMU's monitor on $WORK/monitor.sock" >&2
else
	set -- "$@" -nographic
fi
timeout "$TIMEOUT" "$@" -no-reboot -kernel "$KERNEL" -initrd "$WORK/initramfs.gz" \
	> "$LOG" 2>&1 || true
cat "$LOG"
RC=1
grep -q 'sgxemu-guest: tests exit' "$LOG" || RC=2
grep -q 'sgxemu-guest: tests exit 0' "$LOG" && RC=0
[ -n "$KEEP" ] || rm -rf "$WORK"
exit $RC
