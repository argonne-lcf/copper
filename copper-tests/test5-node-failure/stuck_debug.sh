#!/bin/bash
# Debug helpers for Copper daemons that never reach mount_ready during launch.
# Sourced by run_node_failure_aurora_scale.pbs. Needs: clush, RUN, JD, say().
#
#   collect_hosts <tag> <host...>   snapshot cu_fuse state on each host -> $RUN/debug/<tag>/<host>.txt
#   stuck_hosts                     hosts whose *-startup.jsonl has no mount_ready complete
#   stuck_watch <t1> <t2> ...       background: at each offset (s since start) snapshot stuck hosts
#   cxi_census <hostfile> <out>     one line per node: cxi link state / errors before launch

# Remote snapshot. Each step is bounded so a process stuck in the kernel (D state)
# cannot hang the collector: gdb attach is limited to 60 s.
STUCK_REMOTE='
uid=$(id -u); echo "### host=$(hostname) date=$(date -u +%FT%T.%3NZ) uptime=$(cut -d" " -f1 /proc/uptime)"
pids=$(pgrep -u "$uid" -x cu_fuse); echo "cu_fuse pids: ${pids:-none}"
for p in $pids; do
  echo "=== PID $p"; grep -E "^(State|Threads|VmRSS|voluntary|nonvoluntary)" /proc/$p/status
  echo "--- threads: tid comm state wchan syscall"
  for t in /proc/$p/task/*; do echo "$(basename $t) $(cat $t/comm) $(awk "{print \$3}" $t/stat) $(cat $t/wchan 2>/dev/null) $(cut -d" " -f1 $t/syscall 2>/dev/null)"; done
  echo "--- kernel stack"; cat /proc/$p/stack 2>&1 | head -30
  echo "--- open cxi/fuse fds"; ls -l /proc/$p/fd 2>/dev/null | grep -E "cxi|fuse|infiniband" | head -20
  echo "--- gdb"; timeout 60 gdb -p $p -batch -nx -ex "set pagination off" -ex "info threads" -ex "thread apply all bt 30" 2>&1 | grep -v "^\[New LWP" | head -400
  echo "--- after gdb: $(awk "{print \$3}" /proc/$p/stat 2>/dev/null)"
done
echo "=== cxi_stat"; timeout 20 cxi_stat 2>&1 | head -60
echo "=== cxi sysfs"; for f in /sys/class/cxi/cxi*/device/link_* /sys/class/cxi/cxi*/device/properties/*; do [ -r "$f" ] && echo "$f=$(cat $f 2>/dev/null | head -1)"; done 2>/dev/null | head -40
echo "=== fi_info"; timeout 30 fi_info -p cxi 2>&1 | head -12
echo "=== dev"; ls -l /dev/cxi* /dev/fuse 2>&1
echo "=== mounts"; grep -E "fuse|cu_fuse" /proc/self/mounts
echo "=== load/mem"; cat /proc/loadavg; free -g | head -2
echo "=== dmesg"; timeout 10 dmesg -T 2>&1 | grep -iE "cxi|hsn|fuse|hung|oom|error" | tail -30
'

collect_hosts() { # tag host...
  local tag=$1; shift; [ $# -gt 0 ] || return 0
  local d=$RUN/debug/$tag; mkdir -p "$d"
  say "debug[$tag]: snapshot of $# host(s): $*"
  local hl; hl=$(IFS=,; echo "$*")
  clush -f 16 -w "$hl" -t 30 -u 180 "bash -c $(printf %q "$STUCK_REMOTE")" 2>&1 \
    | awk -v d="$d" '{h=$1; sub(/:$/,"",h); sub(/^[^:]*: /,""); print >> (d "/" h ".txt")}'
  for h in "$@"; do
    local f=$d/$h.txt
    [ -s "$f" ] || { echo "no output (clush timeout or host unreachable)" > "$f"; }
    say "debug[$tag] $h: $(grep -m1 '^cu_fuse pids' "$f") | $(grep -m1 '^State' "$f") | $(grep -c '^Thread ' "$f") gdb threads | top wchans: $(awk '/^--- threads/{t=1;next} /^---/{t=0} t{print $4}' "$f" | sort | uniq -c | sort -rn | head -3 | tr -s ' \n' ' ')"
  done
}

stuck_hosts() { # prints hosts whose startup never completed mount_ready
  local nf=$JD/logs/node_file.txt; [ -s "$nf" ] || return 0
  sed 's/\..*//' "$nf" | sort -u | while read -r h; do
    f=$(ls "$JD"/logs/"$h"-*-startup.jsonl 2>/dev/null | head -1)
    if [ -z "$f" ] || ! grep -q '"phase":"mount_ready","state":"complete"' "$f"; then
      echo "$h $( [ -n "$f" ] && tail -1 "$f" | grep -o '"phase":"[a-z_]*","state":"[a-z]*"' || echo no-startup-log)"
    fi
  done
}

stuck_watch() { # offsets in seconds since call
  local t0; t0=$(date +%s)
  for off in "$@"; do
    while [ $(( $(date +%s) - t0 )) -lt "$off" ]; do sleep 5; done
    local s; s=$(stuck_hosts)
    [ -n "$s" ] || { say "debug[t+${off}s]: no stuck hosts"; continue; }
    echo "$s" > "$RUN/debug/stuck-t${off}.txt"
    say "debug[t+${off}s]: $(wc -l <<<"$s") host(s) not mount_ready: $(head -5 <<<"$s" | tr '\n' ';')"
    # snapshot up to 8 stuck hosts plus one healthy control node for comparison
    local ctl; ctl=$(sed 's/\..*//' "$JD/logs/node_file.txt" | sort -u | grep -vxF -f <(cut -d' ' -f1 <<<"$s") | head -1)
    local -a targets; mapfile -t targets < <(cut -d' ' -f1 <<<"$s" | head -8)
    [ -n "$ctl" ] && targets+=("$ctl")
    collect_hosts "t${off}" "${targets[@]}"
  done
}

cxi_census() { # hostfile out
  clush -f 256 --hostfile "$1" -t 30 -u 60 \
    'echo "$(cxi_stat 2>/dev/null | grep -m1 -iE "link state" | tr -s " ") | $(cat /sys/class/cxi/cxi0/device/link_restarts 2>/dev/null) | load=$(cut -d" " -f1 /proc/loadavg)"' \
    2>&1 | sort > "$2"
}
