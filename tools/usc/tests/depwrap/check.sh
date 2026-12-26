#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# check.sh BUILD OUTDIR [RUNS]: a pixel program's dependent reads (two or more) as a program with more reads than the pa
# window makes them past it (SGX_COMPILER_DEBUG2=depwrap: each texel unpacked after its wait, every read in
# the window's first pa) against the program as it is, by value: every sgx2_compiler_test program both
# ways through ../iregs/compare.sh, whose lines and result these are. A texel read from its pa after a
# later read took that pa again disagrees (the NPOT wrap's BAND form with a dependent coordinate, five
# reads, on the tablet 2026-12-21). FILTER and JOBS as there.
A='' B=SGX_COMPILER_DEBUG2=depwrap exec "$(cd "$(dirname "$0")" && pwd)/../iregs/compare.sh" "$@"
