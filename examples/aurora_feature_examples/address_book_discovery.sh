#!/bin/bash -x
#PBS -l select=2
#PBS -l walltime=01:00:00
#PBS -A datascience
#PBS -q prod
#PBS -k doe
#PBS -l filesystems=flare

# Example Aurora PBS workflow: Copper builds its address book by asking each
# node for its own network address (-a discover) instead of reading the
# staged facility file. -n cxi://cxi1 picks which network interface to use.
# Use this when nodes are missing from the facility file or their addresses
# have changed.
#
# Submit from this directory: qsub address_book_discovery.sh

cd "${PBS_O_WORKDIR}"
echo "Job ID: ${PBS_JOBID}"
echo "Nodes:"
cat "${PBS_NODEFILE}"

NNODES=$(wc -l < "${PBS_NODEFILE}")
RANKS_PER_NODE=12
NRANKS=$((NNODES * RANKS_PER_NODE))

module load copper
# PBS runs a copy of this script, so locate the wrappers from the submit
# directory rather than from BASH_SOURCE.
SCRIPT_DIR=${SCRIPT_DIR:-${PBS_O_WORKDIR}}
COPPER_LAUNCH=${COPPER_LAUNCH:-${SCRIPT_DIR}/../aurora_examples/launch_copper_aurora.sh}
COPPER_STOP=${COPPER_STOP:-${SCRIPT_DIR}/../aurora_examples/stop_copper_aurora.sh}

APP_BASE=${APP_BASE:-/lus/flare/projects/datascience/${USER}/exp1}
MY_COPPER_MOUNT=${MY_COPPER_MOUNT:-/tmp/${USER}/copper_mount}
LOGDIR=${LOGDIR:-${APP_BASE}/copper-logs-dir}

if ! bash "${COPPER_LAUNCH}" -d "${LOGDIR}" -v "${MY_COPPER_MOUNT}" -a discover -n cxi://cxi1; then
  echo "Copper launch failed"
  exit 1
fi

# For Python package directories, prepending only the relevant PYTHONPATH entry
# is usually sufficient.
time mpiexec -n "${NRANKS}" -ppn "${RANKS_PER_NODE}" \
  --cpu-bind=list:4:56:9:61:14:66:19:71:20:74:25:79 --genvall \
  --genv=PYTHONPATH="${MY_COPPER_MOUNT}${APP_BASE}/lus_custom_pip_env:${PYTHONPATH}" \
  python3 -c "import torch; print(torch.__file__)"

bash "${COPPER_STOP}" -d "${LOGDIR}" -v "${MY_COPPER_MOUNT}"

# Copper writes its output under ${LOGDIR}/<job number>/.
JOB_OUT_DIR=${LOGDIR}/${PBS_JOBID%%.*}
echo "Copper output: ${JOB_OUT_DIR}"
# The address book Copper used, plus the raw discovery output it came from.
echo "Address book (first 20 lines):"
head -n 20 "${JOB_OUT_DIR}/logs/copper_address_book.txt"
echo "Raw discovery output (first 20 lines):"
head -n 20 "${JOB_OUT_DIR}/logs/copper_address_book_full_output.txt"
