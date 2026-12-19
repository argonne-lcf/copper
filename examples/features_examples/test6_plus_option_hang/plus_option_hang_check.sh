#!/bin/bash
# Regression check: cu_fuse argument parsing must not hang on --plus.
#
# Before the table-driven process_args rewrite, the parser loop never advanced
# past --plus, so cu_fuse spun forever at startup (before any logging) whenever
# --plus was passed. A fixed build parses --plus and then reaches the next
# argument check right away.
#
# Runs on a login node; no job, mount or network is needed. The deliberately
# incomplete command line (no -vpath) makes a fixed cu_fuse exit immediately
# with "-vpath argument not found" instead of starting a daemon.
#
# usage: COPPER_ROOT=/path/to/copper ./plus_option_hang_check.sh
#   exit 0 = PASS (parser finished), 1 = FAIL (hang or unexpected output), 2 = setup error
set -u
: "${COPPER_ROOT:?set COPPER_ROOT to the copper checkout that contains build/cu_fuse}"
CU_FUSE=${CU_FUSE:-$COPPER_ROOT/build/cu_fuse}
LIMIT_S=${LIMIT_S:-10}

if [ ! -x "$CU_FUSE" ]; then
    echo "setup error: $CU_FUSE not found or not executable (build copper first)"
    exit 2
fi

out=$(timeout "$LIMIT_S" "$CU_FUSE" --plus -tpath /tmp 2>&1)
rc=$?

echo "binary: $CU_FUSE"
echo "exit code: $rc"
echo "output: $out"

if [ "$rc" -eq 124 ]; then
    echo "FAIL: cu_fuse --plus did not finish argument parsing within ${LIMIT_S}s (parser hang)"
    exit 1
fi
if [[ $out != *"-vpath argument not found"* ]]; then
    echo "FAIL: expected '-vpath argument not found' after --plus was parsed"
    exit 1
fi
echo "PASS: --plus parsed and cu_fuse reached the next argument check"
exit 0
