# Thallium RPC vs RDMA, a standalone 2-node benchmark that does not use Copper

`src/rpc_vs_rdma_bench.cpp`: one server process holds a 1 GiB patterned buffer, and one client fetches `n` bytes from it, for n = 1 B up to 1 GiB in powers of 2.
That direction matches a Copper child reading from its parent.

| mode | what happens per transfer |
|---|---|
| `rpc` | RPC(n). The reply carries the n bytes serialized inline, using the same single `binary_data` write as Copper's `byte_vector_serialization.h`. This is Copper's current read path. |
| `rdma_pull` | RPC(n). The reply carries a bulk handle to the server buffer, which was registered **once** at startup. The client then does a timed pull into its own buffer, also registered once. This is the "reply carries a handle" design. |
| `rdma_push` | The client sends a handle to its registered buffer. The server pushes the n bytes into it, then responds. One RPC round trip. |
| `rdma_pull_reg` | Like `rdma_pull`, but the server registers (`expose`) the n bytes per request. This shows the cost of per-request registration. |

Every transfer is timed on the client with `steady_clock`. Results are reported as p10, p50 and p90, plus GB/s at p50.
The first and last iteration of each size are checked byte for byte against the pattern. Before each checked transfer the destination is zeroed, so a no-op transfer cannot pass.
Setting `BENCH_CORRUPT=1` flips one byte after each transfer. This is the negative control, and verification must fail when it is set.
All RPCs and bulk transfers are timed: `BENCH_TIMEOUT_MS` defaults to 120000.

Build on Aurora: `source ../copper_tests/copper-rebuild-20261208/env.sh; cmake -S . -B build; cmake --build build`

The experiments are numbered smallest first:
- `exps/00-login-smoke`: login node, ofi+tcp, up to 4 MiB, plus the corrupt control.
- `exps/01-2n-cxi0`: 2 compute nodes, `cxi://cxi0`, 1 B to 1 GiB, with 3 repetitions in one job.
