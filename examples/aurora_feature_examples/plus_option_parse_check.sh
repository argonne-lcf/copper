#!/bin/bash

# Example Aurora login-node check: cu_fuse must not hang while parsing --plus.
# Older builds looped forever on --plus before writing any log. This check
# needs no job, mount or network, and finishes in about a second.
#
# The command line deliberately leaves out -vpath, so a fixed cu_fuse reads
# --plus, then stops right away with "-vpath argument not found".
#
# Run: COPPER_ROOT=/path/to/copper ./plus_option_parse_check.sh
# Exit code: 0 = PASS, 1 = FAIL (hang or unexpected output), 2 = setup error.

set -u
: "${COPPER_ROOT:?set COPPER_ROOT to the copper checkout that contains build/cu_fuse}"
CU_FUSE=${CU_FUSE:-${COPPER_ROOT}/build/cu_fuse}
LIMIT_S=${LIMIT_S:-10}

if [ ! -x "${CU_FUSE}" ]; then
  echo "setup error: ${CU_FUSE} not found or not executable (build copper first)"
  exit 2
fi

out=$(timeout "${LIMIT_S}" "${CU_FUSE}" --plus -tpath /tmp 2>&1)
rc=$?

echo "binary: ${CU_FUSE}"
echo "exit code: ${rc}"
echo "output: ${out}"

if [ "${rc}" -eq 124 ]; then
  echo "FAIL: cu_fuse --plus did not finish argument parsing within ${LIMIT_S}s (parser hang)"
  exit 1
fi
if [[ ${out} != *"-vpath argument not found"* ]]; then
  echo "FAIL: expected '-vpath argument not found' after --plus was parsed"
  exit 1
fi
echo "PASS: --plus parsed and cu_fuse reached the next argument check"
exit 0
