# Scale fixes for launch, readiness and stop

## Problem

At 512 and 1024 Aurora nodes, three script-level costs grew with node count:

- **Stop** dispatched one `clush -w host` (or one-host `srun`) per host
  sequentially, about 1.9 s per host. A 512-node stop took 21 min and a
  1024-node stop took 38 min, pushing the 1024-node job past its walltime.
- **Every launcher `clush` phase** used the site fanout. Aurora's
  `clush.conf` caps it at 64, so each phase ran `ceil(N/64)` serial batches.
- **Readiness telemetry** globbed each host's log files on every attempt,
  which is O(N^2) directory work on Lustre.

## Change

- `scripts/auxiliary_shutdown.py`: distributed stop runs per-host dispatch in a
  thread pool (`COPPER_STOP_PARALLELISM`, default 256). Per-host receipt
  validation, identity checks and failure semantics are unchanged.
- `scripts/launch_copper_aurora.sh`, `scripts/launch_copper_frontier.sh` and the
  example launchers: every `clush` call passes `-f ${COPPER_CLUSH_FANOUT:-256}`.
- `scripts/copper-scale-check`: `--fanout` (default `COPPER_CLUSH_FANOUT` or
  256) for the probe sweep; one directory listing per attempt with an index
  that keeps hyphenated hostnames distinct; registration times cached across
  attempts; per-attempt timings recorded in the readiness manifest
  (`fanout`, `attempt_timings`).

`cu_fuse` and the other binaries are unchanged.

## Evidence (Aurora, Copper main 1c22a96 binaries)

| | old 512n (9151614) | new 512n (9174991) |
|---|---|---|
| daemons started | 30.9 s | 11.1 s |
| all nodes ready | 76.5 s | 42.2 s |
| stop | 1285 s | 6.6 s |
| job walltime | 45m42s | 8m41s |
| checks | 5 PASS, 1 FAIL | 6 PASS, 0 FAIL |

At 1024 nodes (9174992) daemon start fell from 64.5 s to 30.4 s and the first
readiness check from 187.0 s to 84.5 s. 1023/1024 nodes became ready; one node
hung in CXI endpoint setup before registering, so stop was not exercised at
1024 in that run.

## Known trade-off

With fanout 256 more nodes register at once, so the median registration
queue wait rose (512n: 5.9 s to 12.2 s; 1024n: 5.5 s to 24.1 s) while overall
readiness still improved. Frontier stop/launch paths share the code but have
not been re-run at scale.
