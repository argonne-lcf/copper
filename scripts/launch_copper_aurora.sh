#!/bin/bash

set -o pipefail

shell_quote() {
  printf '%q' "$1"
}

append_remote_arg() {
  local quoted
  printf -v quoted '%q' "$2"
  printf -v "$1" '%s %s' "${!1}" "${quoted}"
}

serialize_runtime_environment() {
  local name value quoted serialized=""
  while IFS= read -r name; do
    case "${name}" in
      PATH|LD_LIBRARY_PATH|COPPER_ROOT|COPPER_RUN_ID|COPPER_DAEMON_GENERATION|COPPER_DAEMON_IDENTITY_DIR|COPPER_JOB_ID|FI_*|MARGO_*|MERCURY_*|THALLIUM_*|ABT_*|CXI_*|PSM2_*|LIBFABRIC_*)
        value=${!name}
        printf -v quoted '%q' "${value}"
        serialized+=" ${name}=${quoted}"
        ;;
    esac
  done < <(compgen -e)
  printf '%s' "${serialized}"
}

# Defaults; every one can be overridden by an option below.
set_defaults() {
  echo "Launching Copper Gracefully On All Nodes : Start"
  echo "${COPPER_ROOT}"
  CUPATH=${COPPER_ROOT}/build/cu_fuse
  DISCOVERY_HELPER=${COPPER_ROOT}/build/list_cxi_hsn_thallium
  SCALE_CHECK=${COPPER_ROOT}/scripts/copper-scale-check
  [ -x "${SCALE_CHECK}" ] || SCALE_CHECK=$(cd "$(dirname "$0")" && pwd)/copper-scale-check
  CU_FUSE_MNT_VIEWDIR=/tmp/${USER}/copper
  # Aurora clush.conf caps fanout at 64; each clush phase then runs ceil(N/64) serial batches.
  clush_fanout=${COPPER_CLUSH_FANOUT:-256}
  export COPPER_CLUSH_FANOUT=${clush_fanout}
  facility_address_book=${COPPER_ROOT}/build/alcf_aurora_copper_addressbook.txt
  address_book_source="facility"
  log_level=0
  log_dir=~/copper-logs
  log_type="file"
  trees=1
  readiness_timeout=120
  readiness_backoff=2
  probe_path=""
  recovery_hook=""
  recovery_attempts_max=0
  startup_log_level=""
  operation_log_level=""
  engine_startup_timeout_ms=120000
  parent_ready_timeout_ms=120000
  # Empty = cu_fuse default (no limit: every file goes through the tree).
  max_cacheable_byte_size=""
  # Empty = cu_fuse default (4096, the measured RPC/RDMA crossover); 0 = off.
  rdma_threshold_bytes=""
  md_enoent_ttl_ms=2000
  profile_metrics=0
  profile_top_n=0
  profile_paths_full=0
  profile_snapshot_interval_s=0
  sleeptime=10
  healthy_prefilter=1          # Q4: start with whichever allocated nodes are healthy
  health_check_interval_s=120  # Q5: daemon ancestor health checks (0 = off)
  health_probe_timeout_s=30
  min_healthy_nodes=1
  drop_unready=1               # drop daemons not ready at the readiness deadline and proceed (0 = fail the launch)
  hang_timeout_s=120           # -G: a live daemon that has not answered the readiness RPC this long is hung and dropped
  recheck_timeout=${COPPER_RECHECK_TIMEOUT:-300}  # readiness re-check after each drop round (s)
  physcpubind="48,49,50,51" # Aurora service cores for copper 
  net_type="cxi://cxi0"     # Pin the NIC: bare "cxi" lets each daemon bind any of the 8 NICs, so its
                            # address need not match the cxi0 column of the address book
}

usage() {
  echo "Usage: $0 [-T trees|auto] [-s minimum_delay] [-R readiness_timeout] [-B readiness_backoff] [-p exact_probe_path] [-H recovery_hook -K attempts] [-L startup_log_level] [-O operation_log_level] [-X engine_timeout_ms] [-Y parent_timeout_ms] [-U 0|1 healthy-node prefilter, default 1] [-C health_check_interval_s, default 120, 0=off] [-W min_healthy_nodes] [-D 0|1 drop daemons not ready at startup and proceed, default 1] [-G hang_timeout_s, default 120] [-M max_cacheable_byte_size, default no limit] [-Q rdma_threshold_bytes, default 4096, 0=off] [-l 0-5] [-d log_dir] [-v mount]"
}

parse_options() {
  while getopts "hl:t:d:T:M:E:PN:AI:s:b:F:a:n:v:R:B:p:H:K:L:O:X:Y:U:C:W:D:G:Q:" opt; do
    case ${opt} in
      l ) log_level=$OPTARG ;;
      t ) log_type=$OPTARG ;;
      d ) log_dir=$OPTARG ;;
      T ) trees=$OPTARG ;;
      M ) max_cacheable_byte_size=$OPTARG ;;
      E ) md_enoent_ttl_ms=$OPTARG ;;
      Q ) rdma_threshold_bytes=$OPTARG ;;
      P ) profile_metrics=1 ;;
      N ) profile_metrics=1; profile_top_n=$OPTARG ;;
      A ) profile_metrics=1; profile_paths_full=1 ;;
      I ) profile_metrics=1; profile_snapshot_interval_s=$OPTARG ;;
      s ) sleeptime=$OPTARG ;;
      b ) physcpubind=$OPTARG ;;
      F ) facility_address_book=$OPTARG ;;
      a ) address_book_source=$OPTARG ;;
      n ) net_type=$OPTARG ;;
      v ) CU_FUSE_MNT_VIEWDIR=$OPTARG ;;
      R ) readiness_timeout=$OPTARG ;;
      B ) readiness_backoff=$OPTARG ;;
      p ) probe_path=$OPTARG ;;
      H ) recovery_hook=$OPTARG ;;
      K ) recovery_attempts_max=$OPTARG ;;
      L ) startup_log_level=$OPTARG ;;
      O ) operation_log_level=$OPTARG ;;
      X ) engine_startup_timeout_ms=$OPTARG ;;
      Y ) parent_ready_timeout_ms=$OPTARG ;;
      U ) healthy_prefilter=$OPTARG ;;
      C ) health_check_interval_s=$OPTARG ;;
      W ) min_healthy_nodes=$OPTARG ;;
      D ) drop_unready=$OPTARG ;;
      G ) hang_timeout_s=$OPTARG ;;
      h ) usage; exit 0 ;;
      \? ) usage; exit 2 ;;
    esac
  done
}

# Job-scoped paths and launch identity.
derive_paths() {
  # Aurora nodes have 8 CXI NICs. A bare "cxi" endpoint lets Mercury/libfabric pick
  # any NIC, so the daemon's address can differ from the address-book column and
  # get_my_tree_segment() aborts. Always pin the NIC that the address book describes.
  case "${net_type}" in
    cxi|cxi0) net_type="cxi://cxi0" ;;
    cxi[1-7]) net_type="cxi://${net_type}" ;;
  esac
  job_id=${PBS_JOBID%%.*}
  log_dir=${log_dir%/}/${job_id}
  logs_dir=${log_dir}/logs
  tables_dir=${log_dir}/tables
  profiling_dir=${log_dir}/profiling
  profiling_final_dir=${profiling_dir}/final
  profiling_cluster_dir=${profiling_dir}/cluster
  node_file_copy=${logs_dir}/node_file.txt
  startup_summary=${log_dir}/startup-summary.json
  export COPPER_JOB_ID="${PBS_JOBID:?PBS_JOBID must be set}"
  export COPPER_RUN_ID="${COPPER_RUN_ID:-${COPPER_JOB_ID}}"
  COPPER_DAEMON_GENERATION="$(python3 -c 'import uuid; print(uuid.uuid4())')" || exit 1
  export COPPER_DAEMON_GENERATION
  scale_manifest=${logs_dir}/scale-readiness.json

  prepared_address_book=${logs_dir}/copper_address_book.txt
  prepared_address_book_full_output=${logs_dir}/copper_address_book_full_output.txt
  prepare_address_book_awk=${logs_dir}/prepare_address_book.awk
  select_discovered_address_book_awk=${logs_dir}/select_discovered_address_book.awk
}

prepare_address_book_from_facility() {
  cp "${facility_address_book}" "${prepared_address_book_full_output}" || return 1

  cat > "${prepare_address_book_awk}" <<'EOF'
function short_host(hostname) {
  sub(/\..*$/, "", hostname)
  return hostname
}

NR==FNR {
  original_order[++n]=$1
  short=short_host($1)
  normalized_order[n]=short
  need[short]=1
  if(!(short in display_name)) {
    display_name[short]=short
  }
  next
}
{
  short=short_host($1)
}
(short in need) {
  addr[short]=$2
  display_name[short]=short
}
END {
  for(i=1;i<=n;i++) {
    short=normalized_order[i]
    if(short in addr) {
      print display_name[short] " " addr[short]
    }
  }
}
EOF

  awk -f "${prepare_address_book_awk}" "${node_file_copy}" "${facility_address_book}" > "${prepared_address_book}"
}

prepare_address_book_from_discovery() {
  local selected_column
  case "${net_type}" in
    cxi://cxi[0-7])
      selected_column="${net_type#cxi://}"
      ;;
    *)
      echo "unsupported Aurora net_type for discovery: ${net_type}; expected cxi, cxi0, or cxi1-cxi7"
      return 1
      ;;
  esac

  if [ ! -x "${DISCOVERY_HELPER}" ]; then
    echo "discover mode requested but helper is missing or not executable: ${DISCOVERY_HELPER}"
    return 1
  fi

  local nnodes
  nnodes=$(wc -l < "${node_file_copy}")
  # Aurora ships only the PALS mpiexec launcher. A purged module environment
  # drops cray-pals from PATH, so fall back to the PALS install directly.
  local launcher
  launcher=$(command -v mpiexec 2>/dev/null) || launcher=$(printf '%s\n' /opt/cray/pals/*/bin/mpiexec | sort -V | tail -n 1)
  if [ -z "${launcher}" ] || [ ! -x "${launcher}" ]; then
    echo "PALS mpiexec not found (load cray-pals); cannot run address-book discovery" >&2
    return 127
  fi
  # PALS accepts the PBS_NODEFILE FQDNs (and bare xname) but rejects the
  # short "-hsn0" form in node_file_copy, so pass the original lines of the
  # healthy hosts (measured on Sunspot, job 12486903).
  local discovery_hostfile=${logs_dir}/discovery_hostfile.txt
  awk 'NR==FNR {ok[$1]=1; next} {h=$1; sub(/\..*$/, "", h); if ((h in ok) && !seen[h]++) print $1}' \
    "${node_file_copy}" "${PBS_NODEFILE}" > "${discovery_hostfile}" || return 1
  [ "$(wc -l < "${discovery_hostfile}")" -eq "${nnodes}" ] || { echo "discovery hostfile does not match healthy node list"; return 1; }
  "${launcher}" -n "${nnodes}" -ppn 1 --hostfile "${discovery_hostfile}" "${DISCOVERY_HELPER}" > "${prepared_address_book_full_output}" || return $?

  cat > "${select_discovered_address_book_awk}" <<'EOF'
BEGIN {
  FS=" \\| "
}
NR==1 {
  for(i=1;i<=NF;i++) {
    header[$i]=i
  }
  if(!(target_col in header)) {
    print "missing target column: " target_col > "/dev/stderr"
    exit 2
  }
  col_idx=header[target_col]
  next
}
{
  if($1 != "" && col_idx > 0 && $col_idx != "" && $col_idx != "NA") {
    print $1 " " $col_idx
  }
}
EOF

  awk -v target_col="${selected_column}" -f "${select_discovered_address_book_awk}" \
    "${prepared_address_book_full_output}" > "${prepared_address_book}"
}

print_config() {
  echo "log_level                  : ${log_level}"
  echo "log_type                   : ${log_type}"
  echo "trees                      : ${trees}"
  echo "max_cacheable_byte_size    : ${max_cacheable_byte_size:-cu_fuse default (no limit)}"
  echo "rdma_threshold_bytes       : ${rdma_threshold_bytes:-cu_fuse default (4096)}"
  echo "md_enoent_ttl_ms           : ${md_enoent_ttl_ms}"
  echo "profile_metrics            : ${profile_metrics}"
  echo "profile_top_n              : ${profile_top_n}"
  echo "profile_paths_full         : ${profile_paths_full}"
  echo "profile_snapshot_interval_s: ${profile_snapshot_interval_s}"
  echo "sleeptime                  : ${sleeptime}"
  echo "CU_FUSE_MNT_VIEWDIR        : ${CU_FUSE_MNT_VIEWDIR}"
  echo "LOGDIR                     : ${log_dir}"
  echo "logs_dir                   : ${logs_dir}"
  echo "tables_dir                 : ${tables_dir}"
  echo "profiling_final_dir        : ${profiling_final_dir}"
  echo "profiling_cluster_dir      : ${profiling_cluster_dir}"
  echo "PBS_NODEFILE               : ${PBS_NODEFILE}"
  echo "physcpubind                : ${physcpubind}"
  echo "facility_address_book      : ${facility_address_book}"
  echo "address_book_source        : ${address_book_source}"
  echo "prepared_address_book      : ${prepared_address_book}"
  echo "prepared_address_book_full : ${prepared_address_book_full_output}"
  echo "discovery_helper           : ${DISCOVERY_HELPER}"
  echo "net_type                   : ${net_type}"
}

# Private job directory, node lists; a new launch revokes the previous identity.
prepare_job_dir() {
  JOB_DIR="${log_dir}" python3 - <<'PRIVATE' || exit 1
import os, pathlib, stat
p = pathlib.Path(os.environ["JOB_DIR"])
p.mkdir(parents=True, exist_ok=True)
info = p.lstat()
if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid():
    raise ValueError("job directory must be caller-owned and not a symlink")
os.chmod(p, 0o700)
# A new launch must never leave the previous launch authorized as current.
identity = p / "daemon-identity.json"
if identity.exists() or identity.is_symlink():
    identity.unlink()
PRIVATE
  mkdir -p "${logs_dir}" "${tables_dir}/final" "${profiling_final_dir}" "${profiling_cluster_dir}" || exit 1
  cp "${PBS_NODEFILE}" "${node_file_copy}" || exit 1
  allocated_node_file=${logs_dir}/allocated_node_file.txt
  excluded_node_file=${logs_dir}/excluded-unhealthy-hosts.txt
  awk 'NF {h=$1; sub(/\..*$/, "", h); if (!seen[h]++) print h}' "${node_file_copy}" > "${allocated_node_file}" || exit 1
  : > "${excluded_node_file}"
  allocated_nodes=$(wc -l < "${allocated_node_file}")
}

validate_options() {
  if ! [[ "${healthy_prefilter}" =~ ^[01]$ ]]; then echo "invalid -U value: ${healthy_prefilter}"; exit 2; fi
  if ! [[ "${health_check_interval_s}" =~ ^[0-9]+$ ]]; then echo "invalid -C value: ${health_check_interval_s}"; exit 2; fi
  if ! [[ "${min_healthy_nodes}" =~ ^[1-9][0-9]*$ ]]; then echo "invalid -W value: ${min_healthy_nodes}"; exit 2; fi
  if ! [[ "${drop_unready}" =~ ^[01]$ ]]; then echo "invalid -D value: ${drop_unready}"; exit 2; fi
  if ! [[ "${hang_timeout_s}" =~ ^[0-9]+$ ]]; then echo "invalid -G value: ${hang_timeout_s}"; exit 2; fi
  if ! [[ "${recheck_timeout}" =~ ^[1-9][0-9]*$ ]]; then echo "invalid COPPER_RECHECK_TIMEOUT: ${recheck_timeout}"; exit 2; fi
  MEMBERSHIP_TOOL=${COPPER_ROOT}/build/cu_fuse_membership
}

prefilter_healthy_nodes() {
  if [ "${healthy_prefilter}" -eq 1 ]; then
    # A node is healthy when it answers within the timeout, has /dev/fuse and can
    # create the mount's parent directory. Unreachable or broken nodes are left
    # out of the tree before the address book is built (they never get an
    # address-book row, so no daemon routes through them).
    health_cmd="mkdir -p $(shell_quote "$(dirname "${CU_FUSE_MNT_VIEWDIR}")") && test -c /dev/fuse && printf 'COPPER_HEALTH_%s\\n' OK"
    health_out=${logs_dir}/node-health-prefilter.txt
    clush -f "${clush_fanout}" --hostfile "${allocated_node_file}" -t "${health_probe_timeout_s}" -u "${health_probe_timeout_s}" "${health_cmd}" > "${health_out}" 2>&1 || true
    : > "${node_file_copy}"
    awk -F': ' 'NR==FNR { if ($2 ~ /^COPPER_HEALTH_OK[[:space:]]*$/) { h=$1; sub(/\..*$/, "", h); ok[h]=1 }; next }
                { if ($1 in ok) print $1 > healthy; else print $1 > excluded }' \
        healthy="${node_file_copy}" excluded="${excluded_node_file}" "${health_out}" "${allocated_node_file}"
    healthy_nodes=$(wc -l < "${node_file_copy}")
    if [ -s "${excluded_node_file}" ]; then
      echo "NODE_FAILURE at start: $(wc -l < "${excluded_node_file}") of ${allocated_nodes} allocated node(s) failed the health check and are excluded from the tree: $(paste -sd, "${excluded_node_file}")"
    fi
    echo "healthy-node prefilter: starting Copper on ${healthy_nodes} of ${allocated_nodes} allocated node(s)"
    if [ "${healthy_nodes}" -lt "${min_healthy_nodes}" ]; then
      echo "only ${healthy_nodes} healthy node(s); need at least ${min_healthy_nodes} (-W)"
      exit 1
    fi
  fi
}

# Identity directory, tree count/depth and preflight checks.
plan_trees() {
  export COPPER_DAEMON_IDENTITY_DIR
  COPPER_DAEMON_IDENTITY_DIR=$(mktemp -d "${log_dir}/daemon-records.XXXXXXXX") || exit 1
  chmod 700 "${COPPER_DAEMON_IDENTITY_DIR}" || exit 1
  expected_nodes=$(awk 'NF {h=$1; sub(/\..*$/, "", h); if (!seen[h]++) n++} END {print n+0}' "${node_file_copy}")
  if [ "${trees}" = auto ]; then trees=$(( (expected_nodes + 127) / 128 )); fi
  if ! [[ "${trees}" =~ ^[1-9][0-9]*$ ]]; then echo "invalid trees value: ${trees}"; exit 2; fi
  if [ ! -x "${SCALE_CHECK}" ]; then echo "missing executable readiness tool: ${SCALE_CHECK}"; exit 2; fi
  if [ ! -x "${COPPER_ROOT}/build/cu_fuse_probe" ]; then echo "missing executable RPC readiness probe: ${COPPER_ROOT}/build/cu_fuse_probe"; exit 2; fi
  if ! [[ "${recovery_attempts_max}" =~ ^[0-9]+$ ]]; then echo "invalid recovery attempts: ${recovery_attempts_max}"; exit 2; fi
  segment_size=$(( (expected_nodes + trees - 1) / trees ))
  tree_depth=0
  tree_capacity=1
  while [ "${tree_capacity}" -lt "${segment_size}" ]; do tree_capacity=$((tree_capacity * 2)); tree_depth=$((tree_depth + 1)); done
  echo "preflight: nodes=${expected_nodes} trees=${trees} segment_size=${segment_size} depth=${tree_depth} timeout=${readiness_timeout}s backoff=${readiness_backoff}s minimum_delay=${sleeptime}s"
  if [ "${trees}" -gt "${expected_nodes}" ]; then echo "warning: trees (${trees}) exceeds allocation nodes (${expected_nodes})"; fi
  if [ "${segment_size}" -gt 128 ]; then echo "warning: overlay segment size ${segment_size} exceeds recommended maximum 128; use more trees"; fi
}

prepare_remote_mounts() {
  quoted_mount=$(shell_quote "${CU_FUSE_MNT_VIEWDIR}")
  runtime_environment=$(serialize_runtime_environment)
  remote_env="env${runtime_environment}"
  # An absent pre-existing mount is normal, but directory reset failures are not.
  clush -f "${clush_fanout}" --hostfile "${node_file_copy}" "${remote_env} fusermount3 -u ${quoted_mount}" >/dev/null 2>&1 || true
  if ! clush -f "${clush_fanout}" --hostfile "${node_file_copy}" "${remote_env} rm -rf ${quoted_mount} && ${remote_env} mkdir -p ${quoted_mount}" >/dev/null 2>&1; then
    echo "remote mount directory preparation failed: ${CU_FUSE_MNT_VIEWDIR}"
    exit 1
  fi
}

# Prepare the job-local address book once and validate it.
build_address_book() {
  rm -f "${prepared_address_book}" "${prepared_address_book_full_output}" "${prepare_address_book_awk}" "${select_discovered_address_book_awk}"

  echo "Preparing job-local address book once before full cu_fuse launch"
  prepare_address_book_start_epoch=$(date +%s)
  prepare_address_book_rc=0
  case "${address_book_source}" in
    facility)
      prepare_address_book_from_facility || prepare_address_book_rc=$?
      ;;
    discover)
      prepare_address_book_from_discovery || prepare_address_book_rc=$?
      ;;
    *)
      echo "invalid address_book_source: ${address_book_source}; expected facility or discover"
      prepare_address_book_rc=1
      ;;
  esac
  prepare_address_book_end_epoch=$(date +%s)
  echo "prepared address book generation took $((prepare_address_book_end_epoch - prepare_address_book_start_epoch)) s"

  if [ ${prepare_address_book_rc} -ne 0 ] || [ ! -s "${prepared_address_book}" ]; then
    echo "prepared address book generation failed (rc=${prepare_address_book_rc}): ${prepared_address_book}"
    exit 1
  fi
  if ! awk 'NF != 2 || $1 !~ /^[[:alnum:]_.-]+$/ || $2 !~ /^[[:alnum:]+._:/%-]+$/ {exit 1} END {if (NR == 0) exit 1}' "${prepared_address_book}" ||
     [ "$(awk 'NF {h=$1; sub(/\..*$/, "", h); if (!seen[h]++) n++} END {print n+0}' "${prepared_address_book}")" -ne "${expected_nodes}" ]; then
    echo "address book validation failed: expected exactly ${expected_nodes} well-formed host/address rows"
    exit 1
  fi
}

# Assemble the remote cu_fuse command line (CMD).
build_launch_command() {
  profile_options=()
  if [ "${profile_metrics}" -eq 1 ]; then
    profile_options+=("-profile_metrics")
  fi
  if [ "${profile_top_n}" -gt 0 ]; then
    profile_options+=("-profile_top_n" "${profile_top_n}")
  fi
  if [ "${profile_paths_full}" -eq 1 ]; then
    profile_options+=("-profile_paths_full")
  fi
  if [ "${profile_snapshot_interval_s}" -gt 0 ]; then
    profile_options+=("-profile_snapshot_interval_s" "${profile_snapshot_interval_s}")
  fi

  cache_options=()
  if [ -n "${max_cacheable_byte_size}" ]; then
    cache_options+=("-max_cacheable_byte_size" "${max_cacheable_byte_size}")
  fi
  if [ -n "${rdma_threshold_bytes}" ]; then
    cache_options+=("-rdma_threshold_bytes" "${rdma_threshold_bytes}")
  fi

  options=(
    -tpath / -vpath "${CU_FUSE_MNT_VIEWDIR}"
    -log_level "${log_level}" -log_type "${log_type}" -log_output_dir "${log_dir}"
    -net_type "${net_type}" -trees "${trees}" -nf "${node_file_copy}"
    "${cache_options[@]}"
    -md_enoent_ttl_ms "${md_enoent_ttl_ms}"
    "${profile_options[@]}"
    -facility_address_book "${prepared_address_book}" -prefiltered_address_book 1
    -s "${CU_FUSE_MNT_VIEWDIR}"
  )
  [ -n "${startup_log_level}" ] && options+=("-startup_log_level" "${startup_log_level}")
  [ -n "${operation_log_level}" ] && options+=("-operation_log_level" "${operation_log_level}")
  options+=("-engine_startup_timeout_ms" "${engine_startup_timeout_ms}")
  options+=("-parent_ready_timeout_ms" "${parent_ready_timeout_ms}")
  options+=("-health_check_interval_s" "${health_check_interval_s}")

  CMD="ulimit -c unlimited && ${remote_env}"
  append_remote_arg CMD "numactl"
  append_remote_arg CMD "--physcpubind=${physcpubind}"
  append_remote_arg CMD "${CUPATH}"
  for option in "${options[@]}"; do
    append_remote_arg CMD "${option}"
  done
}

# Readiness-gate cleanup: a failed launch must not leave live daemons or dead
# FUSE mounts behind (no daemon-identity manifest exists yet, so the stop script
# cannot act). Only cu_fuse processes of this user whose argv carries this exact
# mount are signalled; the mount is then lazily detached.
# shellcheck disable=SC2016  # cleanup_script runs remotely; its $vars expand there
cleanup_failed_launch() {
  local cleanup_script cleanup_cmd hostfile=${1:-${node_file_copy}} out=${2:-${logs_dir}/failed-launch-cleanup.txt}
  cleanup_script='mnt=$1; uid=$(id -u); match() { for p in $(pgrep -u "$uid" -x cu_fuse); do tr "\0" "\n" < /proc/$p/cmdline 2>/dev/null | grep -qxF -- "$mnt" && echo $p; done; }; '
  cleanup_script+='p=$(match); [ -n "$p" ] && kill -TERM $p 2>/dev/null; for i in 1 2 3 4 5; do [ -z "$(match)" ] && break; sleep 1; done; '
  cleanup_script+='p=$(match); [ -n "$p" ] && kill -KILL $p 2>/dev/null; '
  # An exiting daemon can sit in a Lustre flush (osc_extent_wait / D state) that
  # SIGKILL cannot interrupt; wait up to 120 s for it before reporting.
  cleanup_script+='for i in $(seq 1 120); do [ -z "$(match)" ] && break; sleep 1; done; '
  cleanup_script+='grep -qsF " $mnt " /proc/self/mounts && fusermount3 -u -z "$mnt"; '
  cleanup_script+='if grep -qsF " $mnt " /proc/self/mounts || [ -n "$(match)" ]; then echo COPPER_CLEANUP_INCOMPLETE; else echo COPPER_CLEANUP_OK; fi'
  printf -v cleanup_cmd '%s bash -c %q bash %q' "${remote_env}" "${cleanup_script}" "${CU_FUSE_MNT_VIEWDIR}"
  if [ -n "${1:-}" ]; then
    echo "cleaning up $(wc -l < "${hostfile}") dropped node(s) (stop daemons, detach ${CU_FUSE_MNT_VIEWDIR})"
  else
    echo "cleaning up failed launch on all nodes (stop daemons, detach ${CU_FUSE_MNT_VIEWDIR})"
  fi
  # bounded: a hung or unreachable dropped host must not stall the survivors
  clush -f "${clush_fanout}" --hostfile "${hostfile}" -t 30 -u 200 "${cleanup_cmd}" 2>&1 | tee "${out}" || true
}

launch_daemons() {
  launched_nodes=${expected_nodes}
  launch_epoch=$(date +%s)
  if ! clush -f "${clush_fanout}" --hostfile "${node_file_copy}" "${CMD}"; then
    echo "Copper rank startup failed"
    cleanup_failed_launch
    exit 1
  fi

  echo "sleeping for ${sleeptime} s (minimum backward-compatible delay)"
  sleep "${sleeptime}"s
}

# First readiness check over every launched daemon.
check_readiness() {
  scale_args=(--hostfile "${node_file_copy}" --mount "${CU_FUSE_MNT_VIEWDIR}" --rpc-probe-helper "${COPPER_ROOT}/build/cu_fuse_probe" --network-type "${net_type}" --provider-id 0 --address-book "${prepared_address_book}" --timeout "${readiness_timeout}" --backoff "${readiness_backoff}" --manifest "${scale_manifest}" --registration-dir "${logs_dir}" --registration-since-epoch "${launch_epoch}" --hang-timeout "${hang_timeout_s}")
  [ -n "${probe_path}" ] && scale_args+=(--probe-path "${probe_path}")
  readiness_rc=0
  "${SCALE_CHECK}" "${scale_args[@]}" || readiness_rc=$?
}

run_recovery_hooks() {
  recovery_attempts=0
  while [ "${readiness_rc}" -ne 0 ] && [ "${recovery_attempts}" -lt "${recovery_attempts_max}" ]; do
    if [ -z "${recovery_hook}" ] || [ ! -x "${recovery_hook}" ]; then
      echo "recovery enabled but hook is absent or not executable"
      break
    fi
    failed_hostfile=${logs_dir}/recovery-failed-hosts-$((recovery_attempts + 1)).txt
    SCALE_MANIFEST="${scale_manifest}" FAILED_HOSTFILE="${failed_hostfile}" python3 - <<'PY'
import json, os
d=json.load(open(os.environ["SCALE_MANIFEST"]))
failed=sorted(h for h,v in d.get("nodes",{}).items() if not v.get("ready"))
with open(os.environ["FAILED_HOSTFILE"],"w") as f:
    for host in failed: f.write(host+"\n")
PY
    [ -s "${failed_hostfile}" ] || break
    recovery_attempts=$((recovery_attempts + 1))
    echo "running bounded recovery attempt ${recovery_attempts}/${recovery_attempts_max} for $(wc -l < "${failed_hostfile}") failed host(s)"
    "${recovery_hook}" "${failed_hostfile}" "${recovery_attempts}" || break
    readiness_rc=0
    "${SCALE_CHECK}" "${scale_args[@]}" || readiness_rc=$?
  done
}

# Startup node drop: every daemon that is not ready when the readiness check
# gives up is a failed node, and Copper proceeds on the survivors:
#  1. stop anything left on the failed hosts and detach their mounts;
#  2. push the next membership epoch (startup address book minus every dropped
#     host, original order) to every survivor, so all of them rebuild the same
#     tree now instead of each child finding its dead startup parent on first use;
#  3. re-run the readiness check on the survivors only.
# Round 1 drops hosts whose OWN daemon is broken (startup failure, process gone,
# hung, no answer, no RPC answer); a host that answers RPC but cannot resolve the
# probe path is only a victim of a dead ancestor and is re-checked on the rebuilt
# tree. From round 2 on, no excuse is left: every host still not ready on the
# rebuilt tree, and every survivor that did not accept the membership update, is
# dropped as well (hung / unexplained hosts never stay in the tree). Bounded by
# drop_rounds_max rounds and by -W. Off with -D 0 (any not-ready daemon fails the launch).
init_drop_state() {
  dropped_node_file=${logs_dir}/dropped-at-startup-hosts.txt
  : > "${dropped_node_file}"
  : > "${logs_dir}/dropped-host-cleanup.txt"
  membership_epoch=0
  drop_round=0
  drop_rounds_max=4
  launched_count=${expected_nodes}
  initial_node_file=${logs_dir}/node_file-initial.txt
}

drop_reasons() {  # manifest dropfile -> "host [reason]; ..."
  SCALE_MANIFEST="$1" DROPPED="$2" python3 -c '
import json, os
n = json.load(open(os.environ["SCALE_MANIFEST"])).get("nodes", {})
out = []
for h in open(os.environ["DROPPED"]).read().split():
    v = n.get(h)
    if v is None:
        why = "membership update not accepted"
    else:
        kind = next((k for k in ("startup_failure", "daemon_gone", "hung", "no_answer") if v.get(k)), None)
        why = (kind + ": " + v[kind]) if kind else ("not ready (" + " ".join(k + "=" + str(v.get(k)) for k in ("mount", "rpc", "path", "proc") if k in v) + ")")
        if kind == "daemon_gone": why = "daemon_gone: " + v[kind]
    out.append(h + " [" + why + "]")
print("; ".join(out))'
}
drop_hosts() {  # round_dropfile reason_text label: clean up, shrink node file, push next epoch
  local round_file=$1 reasons=$2 label=$3 cnt
  cnt=$(wc -l < "${round_file}")
  echo "NODE_FAILURE ${label}: ${cnt} of ${expected_nodes} daemon(s) never became ready and are dropped from the tree: ${reasons}"
  cleanup_failed_launch "${round_file}" "${logs_dir}/dropped-host-cleanup-round${drop_round}.txt"
  cat "${logs_dir}/dropped-host-cleanup-round${drop_round}.txt" >> "${logs_dir}/dropped-host-cleanup.txt"
  cat "${round_file}" >> "${dropped_node_file}"
  [ -s "${initial_node_file}" ] || cp "${node_file_copy}" "${initial_node_file}"
  awk 'NR==FNR {drop[$1]=1; next} {h=$1; sub(/\..*$/, "", h)} !(h in drop)' "${dropped_node_file}" "${initial_node_file}" > "${node_file_copy}"
  expected_nodes=$(wc -l < "${node_file_copy}")
}
# Write the hosts to drop this round to $1 (empty when the manifest is not
# complete evidence). Round 1 drops only hosts with their own fault.
pick_drop_round() {
  SCALE_MANIFEST="${scale_manifest}" NODE_FILE="${node_file_copy}" DROPPED="$1" STRICT=$(( drop_round > 1 ? 1 : 0 )) python3 - <<'PY' || true
import json, os
d = json.load(open(os.environ["SCALE_MANIFEST"]))
nodes = d.get("nodes", {})
# Only a manifest that covers every expected host is evidence; malformed or
# partial readiness output keeps failing closed.
hosts = [h.split(".", 1)[0] for h in open(os.environ["NODE_FILE"]).read().split()]
strict = os.environ["STRICT"] == "1"
if d.get("expected_hosts") == hosts and set(nodes) == set(hosts) and not d.get("malformed"):
    def own_fault(v):
        return (any(v.get(k) for k in ("startup_failure", "daemon_gone", "hung", "no_answer"))
                or v.get("rpc") != "ok" or v.get("mount") != "ok")
    unready = [h for h in hosts if not nodes[h].get("ready")]
    own = [h for h in unready if own_fault(nodes[h])]
    # Only a host whose daemon answers RPC with its mount up, but whose probe
    # path cannot resolve, may be a victim of a dead ancestor; it gets one
    # re-check on the rebuilt tree. With no broken ancestor to blame (or on the
    # rebuilt tree) it is an unexplained host and is dropped too.
    picked = unready if (strict or not own) else own
    with open(os.environ["DROPPED"], "w") as f:
        f.writelines(h + "\n" for h in picked)
PY
}

# Push the next membership epoch to every survivor; survivors that do not
# accept it are dropped and the push repeats. Returns 1 when it cannot
# reach every survivor within the round and -W bounds.
push_membership_epoch() {
  local pushed member_book failed_push membership_cmd
  while :; do
    membership_epoch=$((membership_epoch + 1))
    member_book=${logs_dir}/copper_address_book-epoch${membership_epoch}.txt
    awk 'NR==FNR {drop[$1]=1; next} {h=$1; sub(/\..*$/, "", h)} !(h in drop)' "${dropped_node_file}" "${prepared_address_book}" > "${member_book}"
    echo "membership epoch ${membership_epoch}: ${expected_nodes} member(s); pushing to every survivor"
    membership_cmd="${remote_env} timeout -k 5 60 $(shell_quote "${MEMBERSHIP_TOOL}") $(shell_quote "${net_type}") 0 $(shell_quote "${member_book}") \$(hostname -s) ${membership_epoch}"
    clush -f "${clush_fanout}" --hostfile "${node_file_copy}" -t 30 -u 90 "${membership_cmd}" > "${logs_dir}/membership-epoch${membership_epoch}.txt" 2>&1 || true
    pushed=$(grep -c ': COPPER_MEMBERSHIP_OK ' "${logs_dir}/membership-epoch${membership_epoch}.txt")
    echo "membership epoch ${membership_epoch} applied on ${pushed}/${expected_nodes} survivor(s)"
    [ "${pushed}" -eq "${expected_nodes}" ] && break
    grep -v ': COPPER_MEMBERSHIP_OK ' "${logs_dir}/membership-epoch${membership_epoch}.txt" | head -n 5
    failed_push=${logs_dir}/membership-epoch${membership_epoch}-failed.txt
    awk -F': ' 'NR==FNR { if ($2 ~ /^COPPER_MEMBERSHIP_OK /) { h=$1; sub(/\..*$/, "", h); ok[h]=1 }; next }
                { h=$1; sub(/\..*$/, "", h); if (!(h in ok)) print h }' \
        "${logs_dir}/membership-epoch${membership_epoch}.txt" "${node_file_copy}" > "${failed_push}"
    push_round=$((push_round + 1))
    survivors=$(( expected_nodes - $(wc -l < "${failed_push}") ))
    if [ "${push_round}" -ge "${drop_rounds_max}" ] || [ "${survivors}" -lt "${min_healthy_nodes}" ] || [ "${survivors}" -lt 1 ]; then
      echo "membership update did not reach every survivor; launch fails closed"
      return 1
    fi
    drop_hosts "${failed_push}" "$(sed 's/$/ [membership update not accepted]/' "${failed_push}" | paste -sd';' | sed 's/;/; /g')" "at membership epoch ${membership_epoch}"
  done
}

readiness_drop_loop() {
  local round_file survivors reasons
  push_round=0
  while [ "${readiness_rc}" -ne 0 ] && [ "${drop_round}" -lt "${drop_rounds_max}" ] && [ -s "${scale_manifest}" ]; do
    drop_round=$((drop_round + 1))
    round_file=${logs_dir}/dropped-round${drop_round}.txt
    : > "${round_file}"
    pick_drop_round "${round_file}"
    [ -s "${round_file}" ] || break
    if [ ! -x "${MEMBERSHIP_TOOL}" ]; then
      echo "cannot drop not-ready node(s): membership tool missing or not executable: ${MEMBERSHIP_TOOL}"
      return
    fi
    survivors=$(( expected_nodes - $(wc -l < "${round_file}") ))
    if [ "${survivors}" -lt "${min_healthy_nodes}" ] || [ "${survivors}" -lt 1 ]; then
      echo "only ${survivors} ready node(s) after dropping $(wc -l < "${round_file}"); need at least ${min_healthy_nodes} (-W)"
      return
    fi
    reasons=$(drop_reasons "${scale_manifest}" "${round_file}")
    cp "${scale_manifest}" "${logs_dir}/scale-readiness-round${drop_round}.json"
    [ "${drop_round}" -eq 1 ] && cp "${scale_manifest}" "${logs_dir}/scale-readiness-initial.json"
    if [ "${drop_round}" -eq 1 ]; then
      drop_hosts "${round_file}" "${reasons}" "at startup"
    else
      drop_hosts "${round_file}" "${reasons}" "after rebuild (epoch ${membership_epoch})"
    fi
    # push the next epoch; survivors that do not accept it are dropped too
    push_membership_epoch || return
    # survivors were ready (or one parent away from it) before the drop: a short
    # re-check; whatever is still not ready after it is dropped in the next round
    readiness_rc=0
    "${SCALE_CHECK}" "${scale_args[@]}" --timeout "${recheck_timeout}" || readiness_rc=$?
  done
  if [ "${readiness_rc}" -eq 0 ] && [ -s "${dropped_node_file}" ]; then
    echo "proceeding with ${expected_nodes} of ${launched_count} launched node(s) after dropping $(wc -l < "${dropped_node_file}") at startup (membership epoch ${membership_epoch})"
  fi
}

# Collect only the daemon's post-init records from this launch's private directory.
collect_daemon_identity() {
  if [ "${readiness_rc}" -eq 0 ]; then
    if ! NODE_FILE="${node_file_copy}" JOB_DIR="${log_dir}" EXPECTED_MOUNT="${CU_FUSE_MNT_VIEWDIR}" python3 - <<'IDENTITY'
import json, os, pathlib, re, stat, tempfile
root = pathlib.Path(os.environ['COPPER_DAEMON_IDENTITY_DIR'])
# Daemon records are keyed by gethostname(); Sunspot's PBS_NODEFILE names the
# hsn0 interface (x...n0-hsn0.hsn...), so drop the -hsnN suffix.
hosts = list(dict.fromkeys(re.sub(r'-hsn[0-9]+$', '', h.split('.', 1)[0]) for h in pathlib.Path(os.environ['NODE_FILE']).read_text().split()))
if not hosts or any(not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]*', h) for h in hosts):
    raise ValueError('invalid exact expected hosts')
nodes = {}
for host in hosts:
    fd = os.open(root / (host+'.json'), os.O_RDONLY | os.O_NOFOLLOW)
    with os.fdopen(fd) as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
            raise ValueError('daemon record is not private and caller-owned')
        record = json.load(stream)
    if (record['schema_version'] != 1 or record['host'] != host or
        record['job_id'] != os.environ['COPPER_JOB_ID'] or
        record['run_id'] != os.environ['COPPER_RUN_ID'] or
        record['daemon_generation'] != os.environ['COPPER_DAEMON_GENERATION'] or
        record['mount'] != os.environ['EXPECTED_MOUNT']):
        raise ValueError('daemon record launch identity mismatch')
    for field in ('pid','uid','starttime'):
        if type(record[field]) is not int or record[field] < (2 if field == 'pid' else 0):
            raise ValueError('invalid process identity integer')
    if record['uid'] != os.getuid() or any(not isinstance(record[k], str) or not record[k] for k in ('user','boot_id','exe')):
        raise ValueError('invalid process identity')
    mount = record['mount_identity']
    if (not isinstance(mount, dict) or type(mount.get('mount_id')) is not int or
        not mount.get('fstype','').startswith('fuse') or not mount.get('source')):
        raise ValueError('missing exact FUSE mount identity')
    nodes[host] = record
payload = {'schema_version':1, 'job_id':os.environ['COPPER_JOB_ID'],
           'run_id':os.environ['COPPER_RUN_ID'], 'daemon_generation':os.environ['COPPER_DAEMON_GENERATION'],
           'expected_hosts':hosts, 'nodes':nodes}
p = pathlib.Path(os.environ['JOB_DIR'])/'daemon-identity.json'
fd, tmp = tempfile.mkstemp(prefix='.daemon-identity.', dir=p.parent)
try:
    os.fchmod(fd, 0o600)
    with os.fdopen(fd, 'w') as stream:
        json.dump(payload, stream, sort_keys=True); stream.write('\n'); stream.flush(); os.fsync(stream.fileno())
    os.replace(tmp, p)
    dirfd = os.open(p.parent, os.O_RDONLY | os.O_DIRECTORY)
    try: os.fsync(dirfd)
    finally: os.close(dirfd)
finally:
    if os.path.exists(tmp): os.unlink(tmp)
IDENTITY
    then
      echo "daemon identity collection failed; launch is not authorized for shutdown"
      readiness_rc=1
    fi
  fi
}

write_startup_summary() {
  address_sha256=$(sha256sum "${prepared_address_book}" | cut -d' ' -f1)
  binary_sha256=$(sha256sum "${CUPATH}" 2>/dev/null | cut -d' ' -f1 || true)
  source_revision=$(git -C "${COPPER_ROOT}" rev-parse HEAD 2>/dev/null || true)
  export STARTUP_SUMMARY="${startup_summary}" SCALE_MANIFEST="${scale_manifest}" ADDRESS_SHA256="${address_sha256}" ADDRESS_MODE="${address_book_source}" SOURCE_REVISION="${source_revision}" COPPER_BINARY="${CUPATH}" BINARY_SHA256="${binary_sha256}" TREES="${trees}" EXPECTED_NODES="${expected_nodes}" LAUNCHED_NODES="${launched_nodes}" DROPPED_FILE="${dropped_node_file}" PROBE_PATH="${probe_path}" READINESS_RC="${readiness_rc}" RECOVERY_ATTEMPTS="${recovery_attempts}" MEMBERSHIP_EPOCH="${membership_epoch}"
  python3 - <<'PY'
import json, os, pathlib, tempfile
p = pathlib.Path(os.environ["STARTUP_SUMMARY"])
try: readiness = json.loads(pathlib.Path(os.environ["SCALE_MANIFEST"]).read_text())
except Exception as exc: readiness = {"status": "failed", "error": str(exc), "nodes": {}}
failed = sorted(h for h, v in readiness.get("nodes", {}).items() if not v.get("ready"))
counts = dict(readiness.get("counts") or {})
counts["launched"] = int(os.environ["LAUNCHED_NODES"])
dropped = [h for h in pathlib.Path(os.environ["DROPPED_FILE"]).read_text().split()]
payload = {"status": "ready" if os.environ["READINESS_RC"] == "0" else "failed",
 "run_id": os.environ["COPPER_RUN_ID"], "daemon_generation": os.environ["COPPER_DAEMON_GENERATION"],
 "job_id": os.environ["COPPER_JOB_ID"],
 "trees": int(os.environ["TREES"]), "expected_nodes": int(os.environ["EXPECTED_NODES"]),
 "dropped_at_startup": dropped,
 "membership_epoch": int(os.environ["MEMBERSHIP_EPOCH"]) if dropped and os.environ["READINESS_RC"] == "0" else 0,
 "probe_path": os.environ["PROBE_PATH"] or None,
 "address_book": {"mode": os.environ["ADDRESS_MODE"], "sha256": os.environ["ADDRESS_SHA256"]},
 "provenance": {"source_revision": os.environ["SOURCE_REVISION"] or None, "binary": os.environ["COPPER_BINARY"], "binary_sha256": os.environ["BINARY_SHA256"] or None},
 "phase_failure_hosts": {"readiness": failed}, "counts": counts,
 "recovery_attempts": int(os.environ["RECOVERY_ATTEMPTS"]),
 "registration_quantiles_us": readiness.get("registration_quantiles_us"),
 "readiness": readiness}
fd, tmp = tempfile.mkstemp(prefix=p.name+".", dir=p.parent)
with os.fdopen(fd, "w") as f: json.dump(payload, f, indent=2, sort_keys=True); f.write("\n"); f.flush(); os.fsync(f.fileno())
os.replace(tmp, p)
PY
}

main() {
  set_defaults
  parse_options "$@"
  derive_paths
  print_config
  prepare_job_dir
  validate_options
  prefilter_healthy_nodes
  plan_trees
  prepare_remote_mounts
  build_address_book
  build_launch_command
  launch_daemons
  check_readiness
  run_recovery_hooks
  init_drop_state
  if [ "${readiness_rc}" -ne 0 ] && [ "${drop_unready}" -eq 1 ]; then
    readiness_drop_loop
  fi
  if [ "${readiness_rc}" -ne 0 ]; then
    [ -n "${recovery_hook}" ] && [ "${recovery_attempts_max}" -eq 0 ] && echo "recovery disabled (set -K to a positive bounded attempt count)"
    echo "Copper readiness barrier failed (mount verification failed or provider/path readiness incomplete)"
  fi
  collect_daemon_identity
  write_startup_summary
  if [ "${readiness_rc}" -ne 0 ]; then
    # Surface the daemons' own failure reason instead of only "not ready".
    grep -h '"state":"failed"' "${logs_dir}"/*-startup.jsonl 2>/dev/null | head -n 5
    cleanup_failed_launch
    exit "${readiness_rc}"
  fi

  echo "Launching Copper Gracefully On All Nodes : End"
}

main "$@"
