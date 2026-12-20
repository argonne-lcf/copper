# Aurora Feature Examples

Each script here shows one Copper feature on Aurora. They follow the
same layout as [`../aurora_examples/`](../aurora_examples) and use its
`launch_copper_aurora.sh` and `stop_copper_aurora.sh` wrappers. Every job
script:

1. starts Copper on every node,
2. imports `torch` from all ranks through the Copper mount,
3. stops Copper,
4. prints where the output for that feature was written.

The scripts differ only in the options passed to the launch wrapper and in
what step 4 prints.

## Scripts

### `import_torch_with_copper.sh`
- **Launch options:** none
- **What it shows:** Baseline Copper run. Start here.
- **Where to look:** `logs/`

### `profiling_aggregate_summary.sh`
- **Launch options:** `-P`
- **What it shows:** Profiling turned on. Each node counts file operations, cache hits and misses, and latency. `aggregate_profiling.py` then combines the per-node files into one cluster summary.
- **Where to look:** `profiling/final/`, `profiling/cluster/`

### `profiling_top_paths.sh`
- **Launch options:** `-P -N 20`
- **What it shows:** Profiling plus the 20 most used file paths on each node.
- **Where to look:** `profiling/*/*-profiling_top_paths.csv` (manifest `"mode": "bounded-admitted-set"`)

### `profiling_full_paths.sh`
- **Launch options:** `-P -N 20 -A`
- **What it shows:** Keeps every path seen, not only the top 20. The files can get large at scale, so use it for debugging.
- **Where to look:** `profiling/*/*-profiling_top_paths.csv` (manifest `"mode": "full-path"`)

### `address_book_discovery.sh`
- **Launch options:** `-a discover -n cxi://cxi1`
- **What it shows:** Copper asks each node for its own network address instead of reading the staged facility address book. `-n` picks the network interface. Use this when nodes are missing from the facility file or their addresses have changed.
- **Where to look:** `logs/copper_address_book.txt`, `logs/copper_address_book_full_output.txt`

### `plus_option_parse_check.sh`
- **Launch options:** none (login node)
- **What it shows:** Checks that `cu_fuse` does not hang while parsing `--plus`. Older builds looped forever on that option before writing any log. Needs no job, mount or network.
- **Where to look:** exit code and output on the terminal

All job output goes under `${LOGDIR}/<PBS job number>/`. Profiling writes
two sets of files on each node: `profiling/pre-destroy/` (taken just before
shutdown) and `profiling/final/` (the ones the aggregator reads). Each set
has a `*-manifest.json` that records the profiling mode: `aggregate-only`
for `-P`, `bounded-admitted-set` for `-N`, or `full-path` for `-A`.

## Running the job scripts

Submit from this directory so the scripts can find `../aurora_examples/`:

```bash
cd examples/aurora_feature_examples
qsub import_torch_with_copper.sh
```

Before submitting, edit the `#PBS` lines (`-A` project, `-q` queue,
`select`, `walltime`) for your allocation. These variables can be set with
`qsub -v` or edited in the script:

- **`APP_BASE`**
  - Default: `/lus/flare/projects/datascience/${USER}/exp1`
  - Lustre directory holding the Python packages to import through Copper (`${APP_BASE}/lus_custom_pip_env`).
- **`LOGDIR`**
  - Default: `${APP_BASE}/copper-logs-dir`
  - Where Copper writes logs, tables and profiling output.
- **`MY_COPPER_MOUNT`**
  - Default: `/tmp/${USER}/copper_mount`
  - Node-local Copper mount point.
- **`COPPER_LAUNCH`, `COPPER_STOP`**
  - Default: `../aurora_examples/*_copper_aurora.sh`
  - Launch and stop wrappers. Point them at `${COPPER_ROOT}/build/` to use the wrappers from your own build.
- **`AGGREGATE`**
  - Default: `${COPPER_ROOT}/build/aggregate_profiling.py`
  - Profiling aggregator (profiling scripts only).

`module load copper` sets `COPPER_ROOT` to the system Copper install. To
test your own build instead, set `COPPER_ROOT` after that line.

The profiling scripts run `module load python` before
`aggregate_profiling.py`, because the system `python3` on Aurora is 3.6 and
the aggregator needs a newer version.

Run one script per job. When we ran several of these scripts back to back
inside one allocation, only the first launch produced profiling files.

## Running the login-node check

```bash
COPPER_ROOT=/path/to/copper ./plus_option_parse_check.sh
```

Exit codes:
- `0`: `cu_fuse` finished parsing `--plus`.
- `1`: `cu_fuse` was still running after `LIMIT_S` seconds (default 10), or printed something unexpected.
- `2`: `cu_fuse` was not found under `COPPER_ROOT`.

The unit test `tests/test_process_args.cpp` (ctest `process_args`) covers
the same bug.

## More launch options

Run `launch_copper_aurora.sh` with an unknown option to print the full
list, or read the `getopts` block at the top of the script. The options
used above are:

- `-P`: turn on profiling.
- `-N <n>`: keep the top `n` paths per node. Also turns on profiling.
- `-A`: also record every path. Also turns on profiling.
- `-I <s>`: write a profiling snapshot every `s` seconds.
- `-a facility|discover`: where the address book comes from.
- `-n <net>`: network interface, for example `cxi://cxi1`. The default is
  `cxi://cxi0`; a bare `cxi` or `cxiN` is pinned to `cxi://cxi0` / `cxi://cxiN`
  so every daemon's address is in the address book. Without the pin, Mercury
  could pick a different NIC per daemon and the mount failed with
  `Transport endpoint is not connected`.
