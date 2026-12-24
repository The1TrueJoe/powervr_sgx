#!/bin/sh
# Run dEQP-GLES2 or -GLES3 under deqp-runner on a CE5300 board, on our driver or the DDK, the way
# Mesa's CI runs it: pbuffers on the surfaceless EGL platform, one config, and
# the expectation files in src/gallium/drivers/sgx/ci/ (Mesa's
# *-fails/flakes/skips.txt conventions; the DDK's from mesa/tests/deqp/ddk/).  Run it ON the box, from the directory
# build-deqp.sh's out/ was copied to:
#
#   run-deqp.sh sgx|ddk [gles2|gles3] [deqp-runner args...]
#
# gles2 by default (the DDK has only gles2).  deqp-runner args filter the run:
# --fraction 20 for a quick pass, -t REGEX for some tests.  DEQP_CASELIST
# replaces mustpass/<module>-main.txt, DEQP_JOBS (default 1) sets the jobs.
# GLES3 takes ci/sgx-gles3-{fails,flakes,skips}.txt, empty if absent.
#
# Ours: our x86_64 Mesa in $MESA_LIB (default /tmp/mesa/lib).  The DDK: the
# i386 deqp-gles2 (deqp-gles2-i386) through the DDK's i386 root ($DDK_ROOT,
# default /opt/sgx-i386) and the bus-id shim, as sgx_varyab.sh runs its
# probe.  Results go to results-<who>-<module>/ (results.csv, failures.csv,
# logs of the failing groups).  One job by default: a second render context
# on this GPU has locked it up (sgx_screen.h); the whole run holds
# /tmp/gpu.lock.
set -e
WHO=${1:?sgx or ddk}; shift
M=gles2
case ${1:-} in gles2|gles3) M=$1; shift ;; esac
D=$(cd "$(dirname "$0")" && pwd)
CI=$D/ci
OUT=$D/results-$WHO-$M
X=; [ $M = gles3 ] && X=gles3-
MESA_LIB=${MESA_LIB:-/tmp/mesa/lib}
DDK_ROOT=${DDK_ROOT:-/opt/sgx-i386}

case $WHO in
sgx)
	DEQP=$D/deqp-$M
	export LD_LIBRARY_PATH=$MESA_LIB
	export EGL_PLATFORM=surfaceless
	# a hang is a fail, not a wedged run
	export SGX_DEBUG=hangabort
	BASELINE=$CI/sgx-${X}fails.txt FLAKES=$CI/sgx-${X}flakes.txt SKIPS=$CI/sgx-${X}skips.txt
	;;
ddk)
	[ $M = gles2 ] || { echo "run-deqp.sh: the DDK has gles2 only" >&2; exit 2; }
	# the i386 binary through the DDK's loader and libraries
	DEQP=$D/deqp-gles2-ddk
	cat > "$DEQP" <<EOF
#!/bin/sh
cd "$D"
LD_PRELOAD=$DDK_ROOT/usr/lib/sgx-busidshim.so exec $DDK_ROOT/lib/ld-linux.so.2 \\
	--library-path $DDK_ROOT/usr/lib:$DDK_ROOT/lib "$D/deqp-gles2-i386" "\$@"
EOF
	chmod +x "$DEQP"
	BASELINE=$CI/ddk-fails.txt FLAKES=$CI/ddk-flakes.txt SKIPS=$CI/ddk-skips.txt
	;;
*)
	echo "run-deqp.sh: sgx or ddk" >&2; exit 2 ;;
esac

for f in "$BASELINE" "$FLAKES" "$SKIPS"; do [ -f "$f" ] || : > "$f"; done
rm -rf "$OUT"
exec flock /tmp/gpu.lock "$D/deqp-runner" run \
	--deqp "$DEQP" \
	--caselist "${DEQP_CASELIST:-$D/mustpass/$M-main.txt}" \
	--output "$OUT" \
	--baseline "$BASELINE" --flakes "$FLAKES" --skips "$SKIPS" \
	--jobs "${DEQP_JOBS:-1}" --timeout 60 \
	"$@" \
	-- \
	--deqp-surface-type=pbuffer --deqp-surface-width=256 --deqp-surface-height=256 \
	--deqp-gl-config-name=rgba8888d24s8ms0 --deqp-visibility=hidden
