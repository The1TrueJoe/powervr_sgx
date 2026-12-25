#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# Run the armhf dEQP-GLES2 build on the board in chunks, and turn every
# chunk's .qpa into results-<case>,<Status> lines.  The musl loader and the
# GL libraries (mesa/build.sh armhf's install) live in LIBDIR
# (tablet-deploy-gles2.sh put deqp-gles2, its gles2 data and the case list in
# ~/deqp):
#
#   $LIBDIR/ld-musl-armhf.so.1 --library-path $LIBDIR deqp-gles2 ...
#
# Run it ON the board, from anywhere:
#
#   LIBDIR=/path/to/the/armhf/lib tablet-run-gles2.sh
#
# Environment (all optional):
#   DEQP_DIR    the deployed directory (default ~/deqp)
#   LIBDIR      where the musl loader and the GL libraries live (needed unless LOADER=)
#   LOADER      the musl loader (default $LIBDIR/ld-musl-armhf.so.1); LOADER= runs
#               deqp-gles2 directly, with the libraries the system finds
#   CHUNK       cases per chunk (default 200)
#   TIMEOUT     seconds per deqp-gles2 invocation (default 300)
#   MAX_CRASHES stop after this many consecutive Crash/Timeout cases (default 3)
#   PRE_CHUNK   command run before every deqp-gles2 invocation (default none),
#               e.g. a module reload after a crash
#   FILTER      grep -E pattern; only matching cases are run
#   CASELIST    the case list to run (default $DEQP_DIR/gles2-main.txt);
#               point it at a rerun-list-gles2.sh output to rerun a pick
#   RESULTS     where the results go (default $DEQP_DIR/results)
#
# Each chunk is a list of CHUNK cases; its results accumulate in
# $RESULTS/chunk-N.csv ("case,Status" lines, Status from Pass Fail
# NotSupported QualityWarning CompatibilityWarning Crash Timeout, plus any
# other StatusCode dEQP writes).  A case that started but never ended, because
# the process crashed (rc >= 128) or the timeout killed it (rc 124), is marked
# Crash or Timeout; the chunk then restarts from the case after the bad one, so
# one bad case loses only itself.  The run is resumable: a chunk whose csv
# already holds a line for every case of the chunk is skipped.  results.csv is
# kept up to date after every attempt (all chunk csvs, in order), so a partial
# run can be summarized with summarize-gles2.sh.
#
# Exit: 0 every chunk ran, 1 MAX_CRASHES stopped the run, 2 deqp-gles2 failed
# to run at all (bad setup — not ground through the case list).
set -e

# ---- settings
DEQP_DIR=${DEQP_DIR:-$HOME/deqp}
LIBDIR=${LIBDIR:-}
LOADER_GIVEN=${LOADER+set}
LOADER=${LOADER-${LIBDIR:+$LIBDIR/ld-musl-armhf.so.1}}
DEQP=$DEQP_DIR/deqp-gles2
CASELIST=${CASELIST:-$DEQP_DIR/gles2-main.txt}
CHUNK_SIZE=${CHUNK:-200}
TIMEOUT=${TIMEOUT:-300}
MAX_CRASHES=${MAX_CRASHES:-3}
PRE_CHUNK=${PRE_CHUNK:-}
FILTER=${FILTER:-}
RESULTS=${RESULTS:-$DEQP_DIR/results}

# the dEQP invocation every test runs with (option names checked against
# deqp-gles2 --help): pbuffers on the surfaceless EGL platform, one config,
# no images in the log, the watchdog on
SURFACE_TYPE=pbuffer
GL_CONFIG=rgba8888d24s8ms0
SURFACE_W=256
SURFACE_H=256
EGL_PLATFORM=surfaceless
export EGL_PLATFORM

# qpa markers and the statuses that stop the run (framework/qphelper/
# qpTestLog.c writes these; StatusCode comes from s_qpTestResultMap)
QPA_BEGIN="#beginTestCaseResult "
QPA_END="#endTestCaseResult"
QPA_TERM="#terminateTestCaseResult "
BAD_STATUS_1=Crash
BAD_STATUS_2=Timeout

# how deqp is launched: through the musl loader, or directly (LOADER=)
if [ -n "$LOADER" ]; then
	DEQPCMD="$LOADER --library-path $LIBDIR $DEQP"
else
	DEQPCMD=$DEQP
fi

# ---- checks
if [ -z "$LIBDIR" ] && { [ "$LOADER_GIVEN" != set ] || [ -n "$LOADER" ]; }; then
	echo "tablet-run-gles2.sh: LIBDIR names the armhf libraries (or LOADER= to run deqp-gles2 directly)" >&2
	exit 2
fi
[ -x "$DEQP" ] || { echo "tablet-run-gles2.sh: no $DEQP (run tablet-deploy-gles2.sh)" >&2; exit 2; }
[ -f "$CASELIST" ] || { echo "tablet-run-gles2.sh: no $CASELIST" >&2; exit 2; }
mkdir -p "$RESULTS"

# keep results.csv current from the chunk csvs, in chunk order
merge_results() {
	cat "$RESULTS"/chunk-[0-9][0-9][0-9].csv > "$RESULTS/results.csv" 2> /dev/null || : > "$RESULTS/results.csv"
}

# the number of consecutive Crash/Timeout cases at the end of results.csv
bad_streak() {
	awk -F, -v b1="$BAD_STATUS_1" -v b2="$BAD_STATUS_2" '
		{ s[NR] = $2 }
		END { c = 0; for (i = NR; i >= 1; i--) { if (s[i] == b1 || s[i] == b2) c++; else break } print c }' \
		"$RESULTS/results.csv"
}

# ---- the case list: FILTER, then chunk into CHUNK cases
LIST=$RESULTS/cases.lst
if [ -n "$FILTER" ]; then
	grep -E "$FILTER" "$CASELIST" > "$LIST" || true
else
	cp "$CASELIST" "$LIST"
fi
[ -s "$LIST" ] || { echo "tablet-run-gles2.sh: no cases after FILTER" >&2; exit 0; }
# the FILTER decides which chunks exist, so it may not change under a resumed
# run in the same RESULTS directory (a skipped chunk would be the wrong one)
if [ -f "$RESULTS/filter.txt" ] && [ "$(cat "$RESULTS/filter.txt")" != "$FILTER" ]; then
	echo "tablet-run-gles2.sh: $RESULTS holds a run with FILTER='$(cat "$RESULTS/filter.txt")', not '$FILTER'" >&2
	echo "tablet-run-gles2.sh: use another RESULTS directory (or remove $RESULTS)" >&2
	exit 2
fi
echo "$FILTER" > "$RESULTS/filter.txt"
rm -f "$RESULTS"/chunk-*.txt
awk -v c="$CHUNK_SIZE" -v d="$RESULTS" '
	{ f = sprintf("%s/chunk-%03d.txt", d, int((NR - 1) / c)); print > f }' "$LIST"
CHUNKS=$(awk -v c="$CHUNK_SIZE" 'END { print int((NR - 1) / c) + 1 }' "$LIST")
echo "tablet-run-gles2.sh: $(wc -l < "$LIST") cases, $CHUNKS chunks of up to $CHUNK_SIZE"

# ---- one chunk: run it, restart after every bad case, write chunk-N.csv
# $1 = the chunk's case list; its csv, qpa and log carry the same name
run_chunk() {
	tag=$(basename "$1" .txt)
	csv=$RESULTS/$tag.csv
	qpa=$RESULTS/$tag.qpa
	log=$RESULTS/$tag.log
	rem=$RESULTS/$tag.rem
	dang=$RESULTS/$tag.dang
	# resume: skip when the csv already holds a line per case
	if [ -f "$csv" ]; then
		havecsv=$(wc -l < "$csv")
	else
		havecsv=0
	fi
	total=$(wc -l < "$1")
	if [ "$havecsv" -ge "$total" ]; then
		echo "skip $tag: results already there"
		return 0
	fi
	: > "$csv"
	cp "$1" "$rem"
	attempt=0
	while [ -s "$rem" ]; do
		attempt=$((attempt + 1))
		have=$(wc -l < "$csv")
		rem_n=$(wc -l < "$rem")
		echo "== $tag attempt $attempt ($rem_n cases left)"
		if [ -n "$PRE_CHUNK" ]; then
			echo "PRE_CHUNK: $PRE_CHUNK"
			eval "$PRE_CHUNK"
		fi
		set +e
		timeout "$TIMEOUT" $DEQPCMD \
			--deqp-caselist-file="$rem" \
			--deqp-log-filename="$qpa" \
			--deqp-surface-type=$SURFACE_TYPE \
			--deqp-gl-config-name=$GL_CONFIG \
			--deqp-surface-width=$SURFACE_W \
			--deqp-surface-height=$SURFACE_H \
			--deqp-log-images=disable \
			--deqp-watchdog=enable \
			> "$log" 2>&1
		rc=$?
		set -e
		# parse the qpa into the csv; a case left open (started, never
		# ended) goes to dang (dEQP flushes the qpa after every marker,
		# qpTestLog.c, so a dead process leaves its open case there)
		: > "$dang"
		awk -v csv="$csv" -v dang="$dang" -v begin="$QPA_BEGIN" -v endm="$QPA_END" -v term="$QPA_TERM" '
			index($0, begin) == 1 { name = substr($0, length(begin) + 1); open = 1; st = ""; next }
			open && match($0, /StatusCode="[^"]*"/) { st = substr($0, RSTART + 12, RLENGTH - 13) }
			$0 == endm { if (open) print name "," (st == "" ? "Fail" : st) >> csv; open = 0; next }
			index($0, term) == 1 { if (open) print name "," $2 >> csv; open = 0; next }
			END { if (open) print name > dang }
		' "$qpa" 2> /dev/null || true
		merge_results
		got=$(( $(wc -l < "$csv") - have ))
		if [ -s "$dang" ]; then
			# started but never ended: the timeout's exit is 124 (GNU) or
			# 143 (busybox, the process died of its TERM), anything else
			# (139 SIGSEGV, 137 KILL, ...) is a crash
			case $rc in
			124 | 143) bad=Timeout ;;
			*) bad=Crash ;;
			esac
			d=$(cat "$dang")
			echo "$d,$bad" >> "$csv"
			echo "bad case $d -> $bad (rc $rc)"
			merge_results
			# restart from the case after the bad one; fail out rather
			# than loop if the qpa names a case outside this chunk
			awk -v bad="$d" '$0 == bad { found = 1 } END { exit !found }' "$rem" || {
				echo "tablet-run-gles2.sh: $tag qpa names $d, not in the chunk" >&2
				exit 2
			}
			awk -v bad="$d" '$0 == bad { seen = 1; next } seen' "$rem" > "$rem.new"
			mv "$rem.new" "$rem"
			# stop the run after MAX_CRASHES consecutive bad cases
			n=$(bad_streak)
			if [ "$n" -ge "$MAX_CRASHES" ]; then
				echo "tablet-run-gles2.sh: $n consecutive $BAD_STATUS_1/$BAD_STATUS_2 cases, MAX_CRASHES=$MAX_CRASHES, stopping"
				echo "tablet-run-gles2.sh: last log: $RESULTS/$tag.log"
				exit 1
			fi
		elif [ "$got" -ge "$rem_n" ]; then
			# every case of the remainder ran: done with this chunk
			break
		elif [ "$got" -gt 0 ]; then
			# deqp stopped between cases (no open one to blame): carry on
			# from the case after the last one it logged
			last=$(tail -n "$got" "$csv" | tail -1 | cut -d, -f1)
			awk -v bad="$last" '$0 == bad { seen = 1; next } seen' "$rem" > "$rem.new"
			mv "$rem.new" "$rem"
			echo "resuming $tag after $last (rc $rc)"
		elif [ "$rc" -ne 0 ]; then
			# nothing ran and it failed: a bad setup, not a case to retry
			echo "tablet-run-gles2.sh: deqp-gles2 made no progress and exited $rc, log tail:" >&2
			tail -5 "$log" >&2 || true
			exit 2
		else
			echo "tablet-run-gles2.sh: $tag attempt $attempt ran nothing and exited 0; skipping the rest" >&2
			break
		fi
	done
	merge_results
	echo "$tag: $(wc -l < "$csv") results"
}

for f in "$RESULTS"/chunk-[0-9][0-9][0-9].txt; do
	[ -e "$f" ] || continue
	run_chunk "$f"
done

# ---- the summary
echo "tablet-run-gles2.sh: results in $RESULTS"
awk -F, '{ c[$2]++ } END { for (s in c) printf "%8d %s\n", c[s], s }' "$RESULTS/results.csv" | sort -rn