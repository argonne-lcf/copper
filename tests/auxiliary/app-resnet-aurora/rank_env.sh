#!/bin/bash
# Per-rank env for XCCL under PALS: RANK from PALS, never touch PMI_* (MPICH bootstrap uses them).
export TMPDIR=/tmp   # PBS TMPDIR path is too long for the DataLoader AF_UNIX fd-sharing socket
export RANK=$PALS_RANKID LOCAL_RANK=${PALS_LOCAL_RANKID:-0}
exec "$@"
