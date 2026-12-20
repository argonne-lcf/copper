# Copper Release Notes

Copper is a read-only cooperative caching layer for scalable metadata and data
reuse on large HPC systems. Releases are listed newest first. Each section
lists what that release added or changed; features carry forward unless a
later release says otherwise.

| Release | Date | Main theme |
|---|---|---|
| [1.1 (unreleased, `main`)](#copper-11-unreleased-main) | 2026-12 | Node-failure tolerance, hang detection, 1024-node scale |
| [1.0 hardening updates](#copper-10-hardening-updates) | 2026-09 to 2026-11 | Profiler, read-only semantics, bounded readiness |
| [1.0](#copper-10) | 2026-03 | Production tree, prepared address books, profiling |
| [0.0.2](#copper-002) | 2025-11 | Facility address book, max cacheable size, Aurora module |
| [0.0.1](#copper-001) | 2024-09 | First Aurora release |

---

## Copper 1.1 (unreleased, `main`)

### Node failure and hang tolerance
- **Healthy-node launch prefilter** (`-U 1`, default): the launcher health-checks
  every allocated node and starts Copper only on healthy ones. Unhealthy nodes
  are reported as `NODE_FAILURE` before launch. `-W <n>` sets the minimum number
  of healthy nodes needed to proceed.
- **Startup hang detection and node drop** (Aurora launcher; `-D 1`, default; `-G <seconds>`,
  default 120): a daemon that is alive but has not answered the readiness RPC
  for `-G` seconds is declared hung. Hung, crashed, failed and unreachable
  daemons are stopped, their mounts detached, and the survivors are sent a new
  membership epoch so every node rebuilds the same tree without them. Readiness
  is then re-checked on the survivors (at most 4 rounds). Dropped hosts are
  listed in `logs/dropped-at-startup-hosts.txt`. `-D 0` restores fail-the-launch
  behaviour.
- **Tree rebuild while running**: forwarded RPCs are timed
  (`-forward_rpc_timeout_ms`, `-forward_stall_probe_ms`). A parent that stops
  answering is probed; if it is dead the node logs `NODE_FAILURE`, rebuilds its
  tree view from the remaining healthy nodes and retries the next ancestor.
  `-failover_direct_storage 1` (default) reads from storage directly when no
  ancestor is left. `-tree_rebuild 0` turns this off.
- **Daemon health checks**: each daemon probes its ancestors every
  `-health_check_interval_s` seconds (launcher `-C`, default 120, 0 = off) and
  marks one dead after `-health_fail_threshold` misses (default 2).
- **Shutdown with dead nodes**: hosts reported dead by the daemons are recorded
  as `failed_before_stop` and do not fail the stop of the survivors.

### Scale
- Validated at 16, 512 and 1024 Aurora nodes.
- Parallel distributed stop (`COPPER_STOP_PARALLELISM`, default 256): a
  512-node stop went from 1285 s to 6.6 s.
- Every launcher `clush` phase uses fanout `COPPER_CLUSH_FANOUT` (default 256)
  instead of the Aurora site default of 64.
- Readiness telemetry is O(N) per attempt instead of O(N^2).
- Binaries embed the Mochi library RPATH, so `cu_fuse_probe` runs on compute
  nodes without the build modules. A probe helper that cannot run is reported as
  `rpc=helper_broken` and never causes healthy nodes to be dropped.

### Fixes
- `cu_fuse --plus` no longer loops forever in argument parsing.
- Aurora launchers pin the NIC: bare `cxi`/`cxi0` becomes `cxi://cxi0` and
  `cxiN` becomes `cxi://cxiN`, so a daemon's address always matches the
  address-book column. With bare `cxi`, Mercury may bind any of the node's 8
  NICs and the daemon aborts with `unable to find addr in tree segments`.
- Frontier: `cu_fuse` stays in a backgrounded foreground `srun` step so Slurm
  does not reap it.
- Aurora discovery mode finds PALS `mpiexec` when `cray-pals` is not loaded.
- PBS discovery hostfiles use `PBS_NODEFILE` names (Sunspot).

### Repository layout
- Standalone Mochi/Thallium experiments, the address-book helper and the
  node-failure test moved from `copper-tests/` to `tests/auxiliary/`.
- `examples/aurora_feature_examples/`: one Aurora PBS script per feature
  (baseline, aggregate / top-path / full-path profiling, address-book
  discovery, `--plus` check), in the `aurora_examples` style.
- `ruff.toml` at the repository root covers every Python file.

---

## Copper 1.0 hardening updates

These updates landed on top of 1.0 between 2026-09 and 2026-11. Per-change
notes are in [`docs/changes/`](./docs/changes/).

### Runtime
- Read-only FUSE semantics are enforced: mutating calls return `EROFS`, and
  access checks follow the backing file permissions.
- Cache access is ownership-safe; `PathStatusCache` waits are Argobots-aware so
  a single handler stream (`-es 1`) cannot deadlock.
- RPC handlers no longer block the Argobots execution stream: parent readiness
  is a deadline-bounded gate (`-parent_ready_timeout_ms`), and root-node
  storage calls run on an offload pool (`-storage_call_timeout_ms`,
  `-storage_offload_threads`).
- Startup watchdog (`-engine_startup_timeout_ms`), leased parent endpoints,
  async logging, separate startup and per-operation log levels
  (`-startup_log_level`, `-operation_log_level`).
- No-copy cache reads and bulk byte-vector serialization (64 MB reply
  1844 ms to 32 ms).
- Failures are returned as negative errno statuses; seek is overflow-safe.

### Launch and readiness
- Fail-closed Aurora launcher: readiness is a bounded barrier (`-R` timeout,
  `-B` backoff) requiring every node's mount and a live `rpc_is_ready` answer,
  optionally an exact probe path (`-p`). `-s` is only a minimum delay.
- `-T auto` sizes trees to at most 128 nodes per segment.
- `startup-summary.json` records provenance, address-book SHA-256, failed hosts
  and registration quantiles. `copper-scale-check` runs the same check
  standalone and writes a per-node manifest.
- Bounded selective recovery hook (`-H <hook> -K <attempts>`).
- Failed launches clean up their daemons and mounts.

### Profiling
- Coherent bounded profiler (schema 3) with atomic, manifest-committed report
  bundles and a `final` bundle last per host.
- Bounded latency distributions with exact min/max and reservoir quantiles.
- Exact bounded admitted-set path accounting for `-N`; complete FUSE callback
  metrics including destroy and direct-read bypasses.
- `scripts/aggregate_profiling.py` validates bundles before aggregating;
  `scripts/copper_report.py` and `scripts/path_usage_analysis.py` give offline
  reports.

### Tooling and tests
- Modern CMake with a dependency-light CTest suite (unit, single-stream
  Argobots, fault-injection and launcher tests).
- Hardened auxiliary tools (`auxiliary_shutdown.py`, ioctl and cache tools).

---

## Copper 1.0

Released 2026-03. The first production-oriented consolidation of the
read-mostly caching, profiling, startup-scaling and documentation work.

### Runtime
- Read-only cooperative caching for metadata and data. `getattr`, `read` and
  `readdir` are the distributed paths; `open`, `release` and `opendir` are
  compatibility stubs.
- User-facing log levels `0-5` (0 = no normal logging, 5 = most).
- Exact-path metadata `ENOENT` TTL: `-md_enoent_ttl_ms` (launcher `-E`).
- Parent-readiness check before the first forwarded RPC, cached after the
  first success.
- Standard startup timing lines: `provider registration completed after <us>`
  and `first successful parent rpc_... completed after <us>`.

### Address books
- Job-local address book prepared before the full `cu_fuse` launch, kept in
  `logs/copper_address_book.txt` with provenance in
  `logs/copper_address_book_full_output.txt`.
- `facility` mode filters a site address book to the allocation; `discover`
  mode collects live endpoints with `list_cxi_hsn_thallium` (built and shipped
  as a normal artifact).
- `-prefiltered_address_book` lets ranks read the small prepared file instead
  of each parsing the full facility book.

### Profiling
- Independent of log level. Aggregate (`-profile_metrics`, `-P`), top paths
  (`-profile_top_n`, `-N`), full paths (`-profile_paths_full`, `-A`) and
  periodic snapshots (`-profile_snapshot_interval_s`, `-I`).
- Per-rank outputs in `profiling/final/` and tagged snapshots such as
  `profiling/pre-destroy/`; cluster aggregation with
  `scripts/aggregate_profiling.py`.
- Metadata TTL stores, serves, expires and clears are recorded.
- Cache-usage summaries for the data, tree and metadata tables under
  `scripts/get_copper_stats_ioctl/`.

### Platforms and documentation
- Aurora (PBS) and Frontier (Slurm) launch/stop wrappers.
- Documentation consolidated under `docs/source/` in reStructuredText.
- Validated with the `after-reg-scale-fix-runs` scaling series and the
  `version4-profiling` profiling series (see the evaluation reports index).

---

## Copper 0.0.2

Tagged 2025-11-14.

- `facility_address_book` option and job node-file initialization: daemons
  take their addresses from a facility address book instead of exchanging them
  at startup.
- `max_cacheable_byte_size`: files larger than this go straight to Lustre
  instead of through Copper.
- `launch_copper.sh` / `stop_copper.sh` for Aurora with default sleep times by
  node count; Copper RPC tests; package-directory stat tools.
- Changes for the Aurora April 2025 upgrade; `module load copper` on Aurora.

---

## Copper 0.0.1

Tagged 2024-09-20.

- First Aurora release: FUSE `init`, `open`, `read`, `readdir`, `readlink`,
  `getattr`, `ioctl`, `destroy` with an overlay RPC tree over Mochi/Thallium
  (`-trees`, `-net_type cxi`).
- Large-file reads use `ssize_t`; POSIX `read` for file reads.
- Spack install targets and example Aurora job scripts with and without
  Copper.
