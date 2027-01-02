#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# Copy the armhf dEQP-GLES2 build to the board: deqp-gles2, its gles2 data
# directory and the case list, into deqp in the login's home directory
# (tablet-run-gles2.sh reads them from there).  Run on the build machine,
# after build-gles2-armhf.sh:
#
#   mesa/tests/deqp/tablet-deploy-gles2.sh HOST     (an ssh destination, user@address)
#
#   DRY_RUN=1  only print the commands, touch nothing
#   RMT        the destination directory on the board (default deqp, in the
#              login's home directory)
#
# rsync when the PC has it, scp otherwise; both go through the same ssh
# options.  No SSH key prompt: StrictHostKeyChecking is off (a board's host
# key changes with every reflash).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../../.." && pwd)
OUT=$REPO/build/deqp-armhf/out
HOST=${1:-${HOST:?usage: tablet-deploy-gles2.sh HOST (or HOST in the environment)}}
RMT=${RMT:-deqp}
DRY_RUN=${DRY_RUN:-}
SSHOPTS="-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=8"

run() {
	if [ -n "$DRY_RUN" ]; then
		echo "+ $*"
	else
		eval "$*"
	fi
}

[ -x "$OUT/deqp-gles2" ] || {
	echo "tablet-deploy-gles2.sh: no $OUT/deqp-gles2 (run build-gles2-armhf.sh)" >&2
	exit 1
}
[ -d "$OUT/gles2" ] || { echo "tablet-deploy-gles2.sh: no $OUT/gles2 data" >&2; exit 1; }
[ -f "$OUT/mustpass/gles2-main.txt" ] || {
	echo "tablet-deploy-gles2.sh: no $OUT/mustpass/gles2-main.txt" >&2
	exit 1
}

run "ssh $SSHOPTS $HOST mkdir -p $RMT"

# rsync needs to be on both ends: a board may have none
if command -v rsync > /dev/null 2>&1 && ssh $SSHOPTS $HOST command -v rsync > /dev/null 2>&1; then
	# -a for the data tree, -c to skip the checksum pass the link wants
	run "rsync -aq -e 'ssh $SSHOPTS' $OUT/deqp-gles2 $HOST:$RMT/"
	run "rsync -aq -e 'ssh $SSHOPTS' $OUT/gles2 $HOST:$RMT/"
	run "rsync -aq -e 'ssh $SSHOPTS' $OUT/mustpass/gles2-main.txt $HOST:$RMT/"
else
	# no rsync on one end: scp, the ssh options spelled out one -o each
	# (eval in run() splits $SSHOPTS into its flags); -r recurses the data
	# tree, -p keeps the modes
	run "scp -rp $SSHOPTS $OUT/deqp-gles2 $HOST:$RMT/"
	run "scp -rp $SSHOPTS $OUT/gles2 $HOST:$RMT/"
	run "scp -p $SSHOPTS $OUT/mustpass/gles2-main.txt $HOST:$RMT/"
fi

echo "tablet-deploy-gles2.sh: $OUT -> $HOST:$RMT${DRY_RUN:+ (dry run)}"
