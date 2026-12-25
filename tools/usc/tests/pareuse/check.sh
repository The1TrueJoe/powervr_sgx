#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# check.sh BUILD OUTDIR [RUNS]: values put in the varyings' dead pa registers (s2_pa_reuse_scan) against
# programs without (SGX_COMPILER_DEBUG2=nopareuse), by value: every sgx2_compiler_test program both
# ways through ../iregs/compare.sh, whose lines and result these are. FILTER and JOBS as there.
A='' B=SGX_COMPILER_DEBUG2=nopareuse exec "$(cd "$(dirname "$0")" && pwd)/../iregs/compare.sh" "$@"
