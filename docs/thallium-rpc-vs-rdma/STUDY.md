# Thallium RPC vs RDMA for Copper file reads

Study behind `src/copper/rdma_read.h` (feature branch
`feature/thallium-rdma-reads`). Report: `report/thallium_rpc_vs_rdma_report.pdf`
(rebuild with `python report/make_report.py`; needs matplotlib + reportlab;
every number is recomputed from the CSVs here).

## Standalone benchmark (transport cost only, no Copper)

`src/rpc_vs_rdma_bench.cpp`: a server holds a 1 GiB patterned buffer, a
client fetches `n` bytes (1 B to 1 GiB, powers of two) the way Copper does,
child pulls from parent. Every transfer is verified byte for byte.

| mode | what it measures |
|---|---|
| `rpc` | bytes inline in the RPC response (Copper's path on `main`) |
| `rdma_pull` | client exposes nothing; server exposes per request, client pulls |
| `rdma_pull_reg` | as above, server buffer registered once |
| `rdma_push` | client exposes a buffer, server pushes (what Copper now does) |

Tests run:

| dir | where | what | result |
|---|---|---|---|
| `exps/00-login-smoke` | login node, `ofi+tcp` | all modes, all sizes | 92/92 verified |
| `exps/00-login-smoke` | same, `BENCH_CORRUPT=1` | negative control (flip byte n/2) | 88/92 fail as they must; 4 are 1-byte rows (nothing to flip) |
| `exps/01-2n-cxi0` | 2 nodes, `cxi://cxi0`, 8 cores/rank, job 9292818 | 3 reps x all modes x 1 B-1 GiB | 372/372 verified, reps within 19% |
| `exps/01-2n-cxi0/singlecore` | same, 1 core/rank, job 9292790 | pitfall: progress thread and handler share a core | 28 ms small-RPC latency instead of 29 µs; not used |

Result: RPC is faster below ~4 KiB (one round trip vs two); from 4 KiB RDMA
wins, 8.6x at 1 MiB and 25x at 1 GiB (RPC 0.8-2 GB/s, RDMA ~24 GB/s).

## Workload context

`workload/`: the 872 data files `import torch, numpy` reads in 2048-node job
9258125, their sizes (`stat -L`) and per-file miss counts. With the old 10 MB
cache limit, RDMA saves ~30 ms of transfer per node; the large libraries
(`libtorch_cpu.so`, 420 MB) bypassed the tree entirely. Hence the feature
pairs RDMA with no cache limit by default.

## In-Copper A/B

`tests/auxiliary/rdma-reads-aurora/rdma_ab.pbs`: same nodes, same job,
Copper launched with `-Q 0` (inline) and with the default (RDMA >= 4096 B),
each arm twice in order inline, rdma, rdma, inline. Checks md5 of all 872
files through the view on every node, cold/warm `import torch, numpy`, and
the per-daemon RDMA counters.

Job 9293181 (`exps/02-copper-ab/`, one 32-node allocation run at 2/8/16/32):

| nodes | cold p50 inline (2 runs) | cold p50 RDMA (2 runs) | speedup (means) | warm p50 |
|---|---|---|---|---|
| 2 | 21.71* / 6.23 s | 6.64 / 5.81 s | n/a (*cold Lustre) | 3.8 s both |
| 8 | 8.30 / 8.27 s | 7.55 / 7.62 s | 1.09x | 3.9 s both |
| 16 | 11.42 / 11.49 s | 10.96 / 11.16 s | 1.04x | 3.9 s both |
| 32 | 17.83 / 17.84 s | 16.93 / 16.84 s | 1.06x | 3.9 s both |

md5 matched on every node in all 16 runs; every RDMA run used RDMA on every
daemon with zero inline fallbacks (38.7 GB pushed at 32 nodes). 94/96 checks
pass: at 32 nodes one rank of two runs (one inline, one RDMA) failed to start
(`PALS: No reply from shepherd after 108s` on node x4019c6s0b0n0, both arms).
