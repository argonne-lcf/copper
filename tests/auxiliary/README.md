# Auxiliary Tests

Tests that are not part of the CTest suite in `tests/` (moved here from the old
top-level `copper-tests/`): small standalone Mochi/Thallium experiments for
validating pieces of the runtime without the full filesystem stack, the
address-book discovery helper source, and multi-node job scripts.

## Main Areas

- `test1/`
  - one-RPC request/response experiments
  - simple remote shutdown helpers
- `test2/`
  - tree-style forwarding experiment
- `test3-rpc/`
  - minimal client/server RPC latency example
- `test4-rdma/`
  - minimal bulk RDMA example
- `copper-get-addressbook/`
  - `list_cxi_hsn_thallium.cpp`, the helper used by discover address-book mode
    (built by the top-level CMake as `build/list_cxi_hsn_thallium`)
- `test5-node-failure/`
  - PBS jobs for the node-failure feature: healthy-node prefilter, SIGKILL of a
    parent during the job, health-check detection and the expected rebuilt
    tree (`tree_expect.py`, unit-tested in CTest as `tree_expect_oracle`)

## Build

Load the site compiler/MPI/Mochi environment first, then run:

```bash
cd /path/to/copper/tests/auxiliary
./build.sh
```

Optional environment overrides:

```bash
BUILD_TYPE=Debug ./build.sh
BUILD_DIR=/tmp/copper-aux-tests-build ./build.sh
BUILD_JOBS=8 ./build.sh
```

## Important Binaries

After build, these are the main expected artifacts:

- `build/copper_special_single_rpc`
- `build/shutdown`
- `build/shutdown_special`
- `build/copper`
- `build/client_rpc`
- `build/server_rpc`
- `build/client_bulk_rdma`
- `build/server_bulk_rdma`
- `build/list_cxi_hsn_thallium`

For the full Copper runtime tree, the top-level build also stages the shipped
facility address-book files in:

- `../build/olcf_frontier_copper_addressbook.txt`
- `../build/alcf_aurora_copper_addressbook.txt`

The runtime launch wrappers default to those build-staged copies.

## Address-Book Helper Commands

Build just the helper:

```bash
cd /path/to/copper/tests/auxiliary/copper-get-addressbook
./compile_thallium_addressbook.sh
```

Frontier/Slurm example:

```bash
srun -N "${SLURM_NNODES}" --ntasks-per-node=1 ../build/list_cxi_hsn_thallium
```

Aurora/PBS example:

```bash
qsub run_thallium_addressbook.pbs
```
