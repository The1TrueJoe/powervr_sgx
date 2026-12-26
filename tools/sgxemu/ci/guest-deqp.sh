#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# guest-deqp.sh: dEQP-GLES2 in the emulator's QEMU guest, end to end: the real powervr_sgx
# module and microkernel on the emulated core, our Mesa driver and dEQP from mesa-debian's
# x86_64 kit, run in the host's root over 9p (run-guest.sh --host-root).
#
#   tools/sgxemu/ci/guest-deqp.sh WORK KIT BZIMAGE OUT
#
# WORK is what `GUEST_BUILD_ONLY=1 ci/guest-ci.sh` built for PROFILE (QEMU, the modules,
# the microkernel). KIT is the unpacked kit (lib/ and deqp/). BZIMAGE is the guest kernel
# (ci/guest-kernel.sh). OUT gets results.csv, failures.csv and the console log.
#
# PROFILE (default ce5300) picks the core and its expectations: the board's own files in
# mesa/src/gallium/drivers/sgx/ci/ (sgx-fails, -flakes, -skips) plus this emulator's
# mismatch list, ci/<core>-emu-fails.txt and -skips.txt, where each entry says why the model
# and the board differ. deqp-runner fails the run on a result outside them, and on an
# expected failure that now passes (a stale entry).
# SHARD/SHARDS (default 1/1) runs every SHARDS-th case from the SHARD-th (deqp-runner's
# --fraction); DEQP_INCLUDE (a regex, default every case) narrows the list. GUEST_DEQP_SOFT=1
# passes a shard that has results whatever they are (see ci/sgx545-emu-floor.txt).
# SGXEMU_GUEST_TRACE (default 10: tasks and page faults) sets the device's trace flags;
# OUT gets model-notes.txt (what the model didn't run, its faults) and model-tail.txt.
# Exit code: deqp-runner's (0 as expected), or 2 if the guest never got that far, 3 on
# bad input.
set -eu

die() { echo "guest-deqp.sh: $*" >&2; exit 3; }
[ $# = 4 ] || die "usage: guest-deqp.sh WORK KIT BZIMAGE OUT"
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../.." && pwd)
W=$(cd "$1" && pwd)
KIT=$(cd "$2" && pwd)
BZ=$(cd "$(dirname "$3")" && pwd)/$(basename "$3")
mkdir -p "$4"
OUT=$(cd "$4" && pwd)
PROFILE=${PROFILE:-ce5300}
SHARD=${SHARD:-1}
SHARDS=${SHARDS:-1}
INCLUDE=${DEQP_INCLUDE:-.*}
# the SGX530 has no board run of dEQP to compare with yet
case $PROFILE in
ce5300) CORE=sgx545 ;;
*) die "no guest dEQP expectations for profile $PROFILE" ;;
esac
[ -x "$KIT/deqp/deqp-gles2" ] && [ -x "$KIT/deqp/deqp-runner" ] || die "no deqp-gles2 or deqp-runner in $KIT/deqp"
[ -f "$W/ukernel/$CORE.fw" ] || die "no $W/ukernel/$CORE.fw: run GUEST_BUILD_ONLY=1 PROFILE=$PROFILE ci/guest-ci.sh"

# the expectations: the board's, then the model's own differences
E=$OUT/expect
mkdir -p "$E"
BOARD=$TOP/mesa/src/gallium/drivers/sgx/ci
for k in fails flakes skips; do
	cat "$BOARD/sgx-$k.txt" "$HERE/$CORE-emu-$k.txt" 2>/dev/null | grep -v '^[[:space:]]*\(#\|$\)' > "$E/$k.txt" || :
done

# runs in the guest's chroot of this machine's root: /tmp is the guest's own tmpfs
cat > "$E/run.sh" <<RUN
cd "$KIT/deqp"
export LD_LIBRARY_PATH="$KIT/lib" EGL_PLATFORM=surfaceless SGX_DEBUG=hangabort
./deqp-runner run --deqp ./deqp-gles2 --caselist mustpass/gles2-main.txt --output /tmp/deqp \\
	--baseline "$E/fails.txt" --flakes "$E/flakes.txt" --skips "$E/skips.txt" \\
	--include-tests "$INCLUDE" --fraction "$SHARDS" --fraction-start "$SHARD" --jobs 1 --timeout 120 \\
	-- --deqp-surface-type=pbuffer --deqp-surface-width=256 --deqp-surface-height=256 \\
	--deqp-gl-config-name=rgba8888d24s8ms0 --deqp-visibility=hidden > /tmp/runner.log 2>&1
rc=\$?
tail -n 30 /tmp/runner.log
for f in results failures; do
	echo "guest-deqp: begin \$f.csv"
	cat /tmp/deqp/\$f.csv 2>/dev/null
	echo "guest-deqp: end \$f.csv"
done
exit \$rc
RUN

# the model renders a 3D job in one go under QEMU's lock while the guest's clock goes on:
# a vertex-texture cube render takes up to ~30 s there, past the driver's 2 s hang timeout (#821)
set +e
sh "$TOP/tools/sgxemu/run-guest.sh" --arch x86_64 --profile "$PROFILE" --qemu "$W/qemu" \
	--kernel "$BZ" --modules "$W/modules" --firmware "$W/ukernel/$CORE.fw" \
	--module-args "job_timeout_ms=${GUEST_JOB_TIMEOUT_MS:-120000}" \
	--host-root --run "sh $E/run.sh" --timeout "${GUEST_TIMEOUT_S:-19800}" \
	--trace "${SGXEMU_GUEST_TRACE:-10}" --keep "$OUT/guest" > "$OUT/console.log" 2>&1
RC=$?
set -e
# the model's own notes (SGXEMU_GUEST_TRACE, default tasks and page faults): what it
# didn't run and where it faulted, first
if [ -f "$OUT/guest/qemu.log" ]; then
	grep -E 'not modeled|stopped|stalled|fault|fail' "$OUT/guest/qemu.log" | head -n 400 > "$OUT/model-notes.txt" || :
	grep 'ring: ' "$OUT/guest/qemu.log" > "$OUT/model-ring.txt" || :
	grep 'faulted' "$OUT/guest/qemu.log" | head -n 200 > "$OUT/model-faults.txt" || :
	tail -n 2000 "$OUT/guest/qemu.log" > "$OUT/model-tail.txt"
	rm -f "$OUT/guest/qemu.log"
	head -n 60 "$OUT/model-notes.txt"
fi
for f in results failures; do
	sed -n "/guest-deqp: begin $f.csv/,/guest-deqp: end $f.csv/p" "$OUT/console.log" |
		sed '1d;$d' | tr -d '\r' > "$OUT/$f.csv"
done
grep -E 'sgxemu-guest|^(Pass|Fail|Skip|Flake|Crash|Timeout|ExpectedFail|UnexpectedPass|Warn)' "$OUT/console.log" | tail -n 40
echo "guest-deqp: $(wc -l < "$OUT/results.csv") results, $(wc -l < "$OUT/failures.csv") outside the expectations"
[ -s "$OUT/failures.csv" ] && sed -n '1,200p' "$OUT/failures.csv"
echo "guest-deqp: run-guest.sh exit $RC, $(grep -c 'resetting' "$OUT/console.log") GPU resets"
# GUEST_DEQP_SOFT=1: case flips don't fail the shard once it has results (the workflow's
# summary job holds the pass-count floor); a run with no results still does
if [ "$RC" != 0 ] && [ "${GUEST_DEQP_SOFT:-0}" = 1 ] && [ -s "$OUT/results.csv" ]; then
	echo "guest-deqp: results outside the expectations, left to the pass-count floor"
	exit 0
fi
exit $RC
