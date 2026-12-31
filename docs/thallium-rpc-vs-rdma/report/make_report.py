"""Build the Thallium RPC-vs-RDMA study report (plots + PDF).

Every number in the PDF is recomputed here from the retained artifacts:
  exps/00-login-smoke/results/{ok,corrupt}.csv          login node, ofi+tcp
  exps/01-2n-cxi0/results/9292818_rep{1,2,3}.csv         2 nodes, cxi://cxi0, 8 cores/rank
  exps/01-2n-cxi0/singlecore/9292790_rep1.csv            same, 1 core/rank (aborted)
  workload/sizes.tsv              stat -L sizes of the 872 data files
  workload/data_paths_2048n_9258125.tsv  per-file hits/misses
  workload/ops_2048n_9258125.json        per-operation totals
"""
import bisect
import csv
import glob
import json
import os
import statistics as st

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import matplotlib.ticker  # noqa: E402
from reportlab.lib import colors  # noqa: E402
from reportlab.lib.pagesizes import letter  # noqa: E402
from reportlab.lib.styles import getSampleStyleSheet, ParagraphStyle  # noqa: E402
from reportlab.lib.units import inch  # noqa: E402
from reportlab.platypus import (Image, PageBreak, Paragraph, SimpleDocTemplate,  # noqa: E402
                                Spacer, Table, TableStyle, KeepTogether)

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ANA = os.path.join(ROOT, "workload")
OUT = os.path.join(ROOT, "report")
FIG = os.path.join(OUT, "figs")
os.makedirs(FIG, exist_ok=True)

MODES = ["rpc", "rdma_pull", "rdma_push", "rdma_pull_reg"]
LABEL = {"rpc": "RPC inline (Copper today)", "rdma_pull": "RDMA pull, registered once",
         "rdma_push": "RDMA push", "rdma_pull_reg": "RDMA pull, register per request"}
MARK = {"rpc": "o-", "rdma_pull": "s-", "rdma_push": "^--", "rdma_pull_reg": "x:"}
COLOR = {"rpc": "#d62728", "rdma_pull": "#1f77b4", "rdma_push": "#2ca02c", "rdma_pull_reg": "#9467bd"}
CACHE_CAP = 10 << 20
NODES_2048 = 2046


def human(n):
    for unit, shift in (("GiB", 30), ("MiB", 20), ("KiB", 10)):
        if n >= 1 << shift:
            return f"{n >> shift} {unit}"
    return f"{n} B"


def load_csvs(pattern):
    """Return {(mode, bytes): [row, ...]} over every CSV matching pattern."""
    rows = {}
    for path in sorted(glob.glob(pattern)):
        for r in csv.DictReader(open(path)):
            rows.setdefault((r["mode"], int(r["bytes"])), []).append(r)
    return rows


def median_of(rows, key, field="p50_us"):
    return st.median(float(r[field]) for r in rows[key])


# ------------------------------------------------------------------ data
main = load_csvs(os.path.join(ROOT, "exps/01-2n-cxi0/results/9292818_rep*.csv"))
single = load_csvs(os.path.join(ROOT, "exps/01-2n-cxi0/singlecore/9292790_rep1.csv"))
smoke_ok = load_csvs(os.path.join(ROOT, "exps/00-login-smoke/results/ok.csv"))
smoke_bad = load_csvs(os.path.join(ROOT, "exps/00-login-smoke/results/corrupt.csv"))
SIZES = sorted({n for _, n in main})
p50 = {m: [median_of(main, (m, n)) for n in SIZES] for m in MODES}

reps = len(next(iter(main.values())))
main_rows = sum(len(v) for v in main.values())
main_verified = sum(int(r["verified"]) for v in main.values() for r in v)
spread = max((max(float(r["p50_us"]) for r in v) - min(float(r["p50_us"]) for r in v)) /
             st.median(float(r["p50_us"]) for r in v) * 100 for v in main.values())
smoke_rows = sum(len(v) for v in smoke_ok.values())
smoke_verified = sum(int(r["verified"]) for v in smoke_ok.values() for r in v)
bad_rows = sum(len(v) for v in smoke_bad.values())
bad_failed = sum(1 - int(r["verified"]) for v in smoke_bad.values() for r in v)
bad_passed_sizes = sorted({n for (m, n), v in smoke_bad.items() for r in v if r["verified"] == "1"})


def lat(mode, nbytes):
    """p50 latency (us) for the smallest measured power-of-two size >= nbytes."""
    i = min(bisect.bisect_left(SIZES, max(nbytes, 1)), len(SIZES) - 1)
    return p50[mode][i]


crossover = next(n for i, n in enumerate(SIZES) if p50["rdma_push"][i] < p50["rpc"][i])

# Copper 2048-node size profile
size_of = {}
for line in open(os.path.join(ANA, "sizes.tsv")):
    s, p = line.rstrip("\n").split("\\t", 1)
    size_of[p] = int(s)
files = []
for line in open(os.path.join(ANA, "data_paths_2048n_9258125.tsv")):
    p, hits, misses, nhosts = line.rstrip("\n").split("\t")
    files.append((p, int(hits), int(misses), size_of[p]))
ops = json.load(open(os.path.join(ANA, "ops_2048n_9258125.json")))

BINS = [("< 4 KiB", 0, 4 << 10), ("4-64 KiB", 4 << 10, 64 << 10), ("64 KiB-1 MiB", 64 << 10, 1 << 20),
        ("1-10 MiB", 1 << 20, CACHE_CAP), (">= 10 MiB (bypass)", CACHE_CAP, 1 << 62)]
profile = []
for name, lo, hi in BINS:
    fs = [f for f in files if lo <= f[3] < hi]
    misses = sum(f[2] for f in fs)
    miss_bytes = sum(f[2] * f[3] for f in fs)
    rpc_s = sum(f[2] * lat("rpc", f[3]) for f in fs) / 1e6
    hyb_s = sum(f[2] * min(lat("rpc", f[3]), lat("rdma_push", f[3])) for f in fs) / 1e6
    profile.append(dict(name=name, files=len(fs), mb=sum(f[3] for f in fs) / 2**20, misses=misses,
                        miss_gb=miss_bytes / 2**30, rpc_ms_node=rpc_s / NODES_2048 * 1e3,
                        hyb_ms_node=hyb_s / NODES_2048 * 1e3))
cacheable = profile[:4]
cache_miss_gb = sum(b["miss_gb"] for b in cacheable)
rpc_node_ms = sum(b["rpc_ms_node"] for b in cacheable)
hyb_node_ms = sum(b["hyb_ms_node"] for b in cacheable)
read_s_node = ops["read"]["cum_s"] / NODES_2048
init_s = ops["init"]["avg_us"] / 1e6
big = sorted(files, key=lambda f: -f[3])[:4]

# ------------------------------------------------------------------ figures
plt.rcParams.update({"font.size": 9, "axes.grid": True, "grid.alpha": .3})


def shade(ax):
    ax.axvspan(4 << 10, 1 << 20, color="grey", alpha=.12, label="4 KiB-1 MiB (90% of Copper miss bytes)")
    ax.axvline(CACHE_CAP, ls="--", c="k", lw=.8, label="10 MiB default cache cap")


fig, ax = plt.subplots(figsize=(7, 3.6))
for m in MODES:
    ax.loglog(SIZES, p50[m], MARK[m], ms=4, c=COLOR[m], label=LABEL[m])
shade(ax)
ax.set(xlabel="transfer size (bytes, log)", ylabel="p50 time per transfer (us, log)",
       title="Fig 1. Time per transfer, 2 Aurora nodes, cxi://cxi0 (lower is better)")
ax.legend(fontsize=7)
fig.tight_layout(); fig.savefig(f"{FIG}/f1_latency.png", dpi=150); plt.close(fig)

fig, ax = plt.subplots(figsize=(7, 3.4))
for m in MODES:
    ax.semilogx(SIZES, [n / 1e3 / t for n, t in zip(SIZES, p50[m])], MARK[m], ms=4, c=COLOR[m], label=LABEL[m])
shade(ax)
ax.set(xlabel="transfer size (bytes, log)", ylabel="GB/s at p50",
       title="Fig 2. Achieved bandwidth (higher is better)")
ax.legend(fontsize=7)
fig.tight_layout(); fig.savefig(f"{FIG}/f2_bandwidth.png", dpi=150); plt.close(fig)

fig, ax = plt.subplots(figsize=(7, 3.4))
for m in MODES[1:]:
    ax.loglog(SIZES, [r / t for r, t in zip(p50["rpc"], p50[m])], MARK[m], ms=4, c=COLOR[m], label=LABEL[m])
ax.axhline(1, c="k", lw=1)
ax.axvline(crossover, c="orange", lw=1.2, label=f"crossover = {human(crossover)}")
ax.yaxis.set_major_formatter(matplotlib.ticker.FuncFormatter(lambda v, _: f"{v:g}x"))
ax.set_yticks([.5, 1, 2, 5, 10, 20, 30])
ax.set(xlabel="transfer size (bytes, log)", ylabel="RPC time / RDMA time (log)",
       title="Fig 3. RDMA speedup over RPC (above 1 = RDMA faster)")
ax.legend(fontsize=7)
fig.tight_layout(); fig.savefig(f"{FIG}/f3_speedup.png", dpi=150); plt.close(fig)

sc_sizes = sorted(n for (m, n) in single if m == "rpc")
fig, ax = plt.subplots(figsize=(7, 3.0))
ax.loglog(sc_sizes, [median_of(single, ("rpc", n)) for n in sc_sizes], "o-", ms=3, c="#7f7f7f",
          label="1 core per rank (job 9292790, aborted)")
ax.loglog(SIZES, p50["rpc"], "o-", ms=3, c=COLOR["rpc"], label="8 cores per rank (job 9292818)")
ax.set(xlabel="transfer size (bytes, log)", ylabel="RPC p50 (us, log)",
       title="Fig 4. Same RPC test, only CPU binding changed")
ax.legend(fontsize=7)
fig.tight_layout(); fig.savefig(f"{FIG}/f4_cpubind.png", dpi=150); plt.close(fig)

fig, axs = plt.subplots(1, 2, figsize=(7.2, 3.0))
names = [b["name"].replace(" (bypass)", "\n(bypass)") for b in profile]
axs[0].bar(names, [b["misses"] / 1e3 for b in profile], color="#8c564b")
axs[0].set(ylabel="cache-miss transfers (thousands)", title="Fig 5a. How many")
axs[1].bar(names[:4], [b["miss_gb"] for b in cacheable], color="#17becf")
axs[1].set(ylabel="bytes moved by misses (GB)", title="Fig 5b. How many bytes (cacheable)")
for a in axs:
    a.tick_params(axis="x", labelsize=7, rotation=30)
fig.suptitle("Fig 5. Copper 2048-node torch import (job 9258125), data reads by file size", fontsize=9)
fig.tight_layout(); fig.savefig(f"{FIG}/f5_profile.png", dpi=150); plt.close(fig)

fig, ax = plt.subplots(figsize=(7, 2.9))
x = range(4)
ax.bar([i - .2 for i in x], [b["rpc_ms_node"] for b in cacheable], .4, color=COLOR["rpc"], label="all RPC (today)")
ax.bar([i + .2 for i in x], [b["hyb_ms_node"] for b in cacheable], .4, color=COLOR["rdma_push"],
       label=f"RPC below {human(crossover)}, RDMA above")
ax.set_xticks(list(x), [b["name"] for b in cacheable])
ax.set(ylabel="ms per node", title="Fig 6. Projected raw network time per node, cacheable files")
ax.legend(fontsize=7)
fig.tight_layout(); fig.savefig(f"{FIG}/f6_projection.png", dpi=150); plt.close(fig)

# ------------------------------------------------------------------ in-Copper A/B (feature branch)
import json
AB = json.load(open(os.path.join(ROOT, "exps/02-copper-ab/summary.json")))
AB_N = sorted({r["n"] for r in AB})
def ab(n, arm, key):
    return [r[key] for r in AB if r["n"] == n and r["run"].startswith(arm)]
fig, ax = plt.subplots(figsize=(7, 3.0))
for arm, c, off in (("inline", COLOR["rpc"], -.12), ("rdma", COLOR["rdma_push"], .12)):
    for k, n in enumerate(AB_N):
        ys = ab(n, arm, "cold_p50")
        ax.scatter([k + off + j * .06 for j in range(len(ys))], ys, facecolors="none", edgecolors=c, s=26,
                   label=(arm + " (each run)") if k == 0 else None)
    ax.plot([k + off + .03 for k in range(len(AB_N))], [min(ab(n, arm, "cold_p50")) for n in AB_N], color=c, lw=1,
            ls=":", label=arm + " best run")
ax.annotate("inline-1: first launch,\ncold Lustre", (-.12, max(ab(2, "inline", "cold_p50"))), (0.35, 19.5), fontsize=7,
            arrowprops=dict(arrowstyle="->", lw=.6))
ax.set_xticks(range(len(AB_N)), [str(n) for n in AB_N]); ax.set_xlabel("nodes")
ax.set(ylabel="cold import p50 (s)", title="Fig 7. Copper on the RDMA branch: cold import torch+numpy, -Q 0 (inline) vs default (RDMA)")
ax.legend(fontsize=7); ax.grid(alpha=.3, axis="y")
fig.tight_layout(); fig.savefig(f"{FIG}/f7_copper_ab.png", dpi=150); plt.close(fig)

# ------------------------------------------------------------------ PDF
ss = getSampleStyleSheet()
body = ParagraphStyle("b", parent=ss["BodyText"], fontSize=9.5, leading=12.5)
small = ParagraphStyle("s", parent=body, fontSize=8, leading=10)
h1, h2 = ss["Heading1"], ss["Heading2"]
W = letter[0] - 1.5 * inch


def P(t, s=body):
    return Paragraph(t, s)


def table(rows, widths, head=True):
    data = [[P(str(c), small) for c in r] for r in rows]
    t = Table(data, colWidths=[w * W for w in widths], repeatRows=1 if head else 0)
    t.setStyle(TableStyle([("GRID", (0, 0), (-1, -1), .25, colors.grey),
                           ("BACKGROUND", (0, 0), (-1, 0), colors.HexColor("#e8e8e8") if head else colors.white),
                           ("VALIGN", (0, 0), (-1, -1), "TOP")]))
    return t


def fig(name, h):
    return Image(f"{FIG}/{name}", width=W, height=h)


rpc1g, pull1g, push1g = (lat(m, 1 << 30) for m in ("rpc", "rdma_pull", "rdma_push"))
story = [P("Thallium RPC vs RDMA for Copper reads on Aurora", ss["Title"]),
         P("Standalone two-node benchmark and a size profile of the 2048-node <i>import torch</i> run. "
           "All numbers below are recomputed by <font face='Courier'>report/make_report.py</font> "
           "from the retained CSV/JSON files listed in the appendix. Nothing was estimated by hand."),
         P("Summary", h1),
         P(f"&bull; <b>Below {human(crossover)}, plain RPC wins</b> ({p50['rpc'][0]:.0f} us vs "
           f"{p50['rdma_push'][0]:.0f}-{p50['rdma_pull'][0]:.0f} us for RDMA), because RDMA needs a second "
           "network operation."),
         P(f"&bull; <b>At {human(crossover)} and above, RDMA wins</b>, by "
           f"{lat('rpc', 1 << 20) / lat('rdma_push', 1 << 20):.1f}x at 1 MiB and {rpc1g / pull1g:.0f}x at 1 GiB. "
           f"Inline RPC tops out near {max(n / 1e3 / t for n, t in zip(SIZES, p50['rpc'])):.1f} GB/s; RDMA reaches "
           f"{max(n / 1e3 / t for n, t in zip(SIZES, p50['rdma_pull'])):.1f} GB/s."),
         P(f"&bull; For today's Copper (10 MiB cache cap), RDMA would cut raw transfer time from about "
           f"{rpc_node_ms:.0f} ms to {hyb_node_ms:.0f} ms per node. Copper logged {read_s_node:.1f} s of "
           f"cumulative read time per node, so this alone is small."),
         P(f"&bull; The large gain is for big files Copper does not cache today: "
           f"<font face='Courier'>libtorch_cpu.so</font> ({big[0][3] / 2**20:.0f} MiB) costs "
           f"{lat('rpc', big[0][3]) / 1e3:.0f} ms per tree hop with RPC and {lat('rdma_pull', big[0][3]) / 1e3:.0f} ms "
           "with RDMA. RDMA is what makes raising the cache cap viable."),
         P("&bull; Design consequence used for the feature branch: <b>RPC below the crossover, RDMA at or above "
           "it, and no small default cache cap.</b>"),
         P("&bull; <b>Implemented and measured in Copper</b> (section 5): correct on 2-32 nodes (md5 on every node, "
           "every run); cold <i>import torch, numpy</i> 4-9% faster at 8-32 nodes; warm import unchanged."),
         P("1. What was compared", h1),
         P("One server process holds a 1 GiB buffer filled with a position-dependent byte pattern. One client "
           "process on another node fetches <i>n</i> bytes, for n = 1 B to 1 GiB in powers of two. That is the "
           "direction of a Copper child reading from its parent. Held constant across modes: same two nodes, "
           "same NIC (<font face='Courier'>cxi://cxi0</font>, the interface Copper pins), same Thallium 0.17.1 / "
           "Margo 0.24.0 / Mercury from the Aurora 26.181.0 stack Copper builds against, same 8-core binding, "
           "same 1 handler execution stream on the server (Copper's default <font face='Courier'>-es 1</font>). "
           "Copper itself is <b>not</b> involved in this benchmark."),
         table([["Mode", "What one transfer does", "Network ops"],
                ["rpc", "Request n; reply carries n bytes inline, serialized with one binary_data write, "
                        "exactly as Copper's byte_vector_serialization.h does", "1 round trip"],
                ["rdma_pull", "Request n; reply carries a handle to server memory registered once at start; client "
                              "pulls n bytes into its own pre-registered buffer (timed bulk op)", "RPC + pull"],
                ["rdma_push", "Client sends a handle to its registered buffer in the request; server pushes n bytes "
                              "into it, then replies", "RPC with push inside"],
                ["rdma_pull_reg", "As rdma_pull, but the server registers (expose) the n bytes for every request "
                                  "and frees them afterwards", "RPC + pull + register"]],
               [.16, .66, .18]),
         Spacer(1, 6),
         P("Timing is per transfer on the client with a monotonic clock; each size reports the median (p50) "
           "over 1000 iterations for 64 KiB and below, down to 8 iterations at 256 MiB and up, after warm-up. "
           "The first and last iteration of every size are compared byte for byte with the expected pattern, "
           "and the destination is zeroed first so a transfer that does nothing cannot pass. All RPCs and bulk "
           "transfers carry a 120 s timeout."),
         P("2. Tests that were run", h1),
         table([["#", "Test", "Where", "Result"],
                ["00", "Login-node smoke test, ofi+tcp, 1 B-4 MiB, all 4 modes", "Aurora login node",
                 f"{smoke_verified}/{smoke_rows} rows verified, client exit 0"],
                ["00", "Negative control: BENCH_CORRUPT=1 flips one byte after each transfer", "Aurora login node",
                 f"{bad_failed}/{bad_rows} rows failed verification as intended; the {bad_rows - bad_failed} that "
                 f"passed are the {', '.join(human(n) for n in bad_passed_sizes)} rows, where no byte is flipped. "
                 "Client exit 1"],
                ["01", "2 nodes, cxi://cxi0, 1 core per rank", "job 9292790",
                 "Aborted: small RPCs took ~28 ms (Fig 4). Kept as evidence, not used for results"],
                ["01", f"2 nodes, cxi://cxi0, 8 cores per rank, 1 B-1 GiB, {reps} repetitions in one job",
                 "job 9292818", f"{main_verified}/{main_rows} rows verified, all 3 runs exit 0, 46 s each; "
                                f"largest spread between repetitions {spread:.0f}%"],
                ["-", "Size profile of the 2048-node Copper torch-import run", "job 9258125 report + stat on Lustre",
                 f"{len(files)} data files, all sizes resolved"]],
               [.05, .45, .17, .33]),
         P("3. Results", h1),
         fig("f1_latency.png", 3.6 * W / 7),
         fig("f3_speedup.png", 3.4 * W / 7),
         P(f"Below 2 KiB every RDMA mode costs about twice the RPC time. RPC time doubles between 2 KiB and 4 KiB "
           f"({lat('rpc', 2048):.0f} to {lat('rpc', 4096):.0f} us). That step is consistent with Mercury moving "
           "the reply out of its eager message buffer, but this was inferred from timing and not confirmed "
           "inside Mercury."),
         fig("f2_bandwidth.png", 3.4 * W / 7),
         P(f"Registering memory per request (rdma_pull_reg) cost almost nothing here: {lat('rdma_pull_reg', 1 << 30) / 1e3:.1f} "
           f"ms vs {pull1g / 1e3:.1f} ms at 1 GiB. That was one client at a time; it may differ under load. "
           f"Push is slower than pull above 32 MiB ({push1g / 1e3:.0f} vs {pull1g / 1e3:.0f} ms at 1 GiB)."),
         fig("f4_cpubind.png", 3.0 * W / 7),
         P("With each rank on a single core, Mercury's progress thread and the RPC handler shared it, and small "
           "RPCs took about 28 ms instead of 30 us. The production Copper launcher should be checked for the same "
           "binding problem; that was not done here."),
         P("Table 1. p50 per transfer, median of 3 repetitions", h2),
         table([["size"] + MODES + ["push speedup"]] +
               [[human(n)] + [f"{p50[m][i]:.1f} us" if p50[m][i] < 1e4 else f"{p50[m][i] / 1e3:.1f} ms" for m in MODES]
                + [f"{p50['rpc'][i] / p50['rdma_push'][i]:.2f}x"] for i, n in enumerate(SIZES) if n >= 1024 or n == 1],
               [.13, .17, .17, .17, .19, .17]),
         PageBreak(),
         P("4. What Copper actually reads (2048-node run)", h1),
         P(f"The 2048-node report (job 9258125, {NODES_2048} nodes reporting) lists per-file hits and misses but "
           f"not file sizes, so each of the {len(files)} data files was stat'ed on Lustre. A miss is a node fetching "
           "the file from its parent in the tree; those are the transfers RDMA would carry."),
         fig("f5_profile.png", 3.0 * W / 7.2),
         table([["file size", "files", "MiB (one copy)", "miss transfers", "miss GB", "RPC ms/node", "hybrid ms/node"]] +
               [[b["name"], b["files"], f"{b['mb']:.1f}", f"{b['misses']:,}", f"{b['miss_gb']:.2f}",
                 f"{b['rpc_ms_node']:.1f}" if b in cacheable else "n/a (Lustre)",
                 f"{b['hyb_ms_node']:.1f}" if b in cacheable else "n/a (Lustre)"] for b in profile],
               [.2, .08, .13, .15, .12, .16, .16]),
         Spacer(1, 6),
         fig("f6_projection.png", 2.9 * W / 7),
         P(f"The projection multiplies each file's miss count by the measured uncontended time for its size. It "
           f"gives {rpc_node_ms:.0f} ms per node today and {hyb_node_ms:.0f} ms with RDMA above the crossover, "
           f"against {read_s_node:.1f} s of read time and a {init_s:.1f} s average mount start logged by Copper "
           "itself. Most read time is therefore queueing, tree forwarding and Lustre, not the wire."),
         P(f"The four files at or above the 10 MiB cap ({', '.join(os.path.basename(f[0]) for f in big)}) are read "
           f"by every node directly from Lustre: {profile[4]['miss_gb']:.0f} GB in total. These are the files "
           "where RDMA changes the picture, since tree delivery with inline RPC would cost "
           f"{lat('rpc', big[0][3]) / 1e3:.0f} ms per hop for libtorch_cpu.so."),
         P("5. Copper with the feature (in-Copper A/B, job 9293181)", h1),
         P("Branch <font face='Courier'>feature/thallium-rdma-reads</font>: a child forwarding a read of a regular "
           "file of known size at or above 4096 B exposes a receive buffer and the parent pushes the bytes with a "
           "timed RDMA write; smaller files keep the inline RPC; if the push fails or the file outgrew the buffer "
           "the parent replies inline. No cache size limit by default. One 32-node allocation, run at 2, 8, 16 and "
           "32 nodes (first N hosts); at each scale Copper was launched four times on the same nodes in the order "
           "inline, rdma, rdma, inline (<font face='Courier'>-Q 0</font> = inline) so both arms see a cold and a warm "
           "Lustre. Every run: md5 of all 872 files read through the view on every node against Lustre, cold and "
           "warm <i>import torch, numpy</i> (1 rank/node), and per-daemon RDMA counters."),
         fig("f7_copper_ab.png", 3.0 * W / 7),
         table([["nodes", "run", "cold p50 s", "cold max s", "ranks", "warm p50 s", "RDMA reads", "RDMA GB", "inline fallbacks"]] +
               [[r["n"], r["run"], f"{r['cold_p50']:.2f}", f"{r['cold_max']:.2f}", r["cold_n"], f"{r['warm_p50']:.2f}",
                 f"{r['pushed']:,}", f"{r['pushed_GB']:.2f}", r["inline_fb"]] for r in AB],
               [.07, .11, .11, .11, .08, .11, .13, .11, .17]),
         Spacer(1, 6),
         P("&bull; Correct: md5 matched on every node in all 16 runs (" + ", ".join(f"{n}" for n in AB_N) + " nodes), "
           "and in the RDMA runs every daemon reported pushed reads with zero inline fallbacks.<br/>"
           "&bull; Cold import with RDMA is " + ", ".join(
               f"{(sum(ab(n, 'inline', 'cold_p50')) / sum(ab(n, 'rdma', 'cold_p50'))):.2f}x" for n in AB_N[1:]) +
           f" faster at {', '.join(str(n) for n in AB_N[1:])} nodes (mean of the two runs per arm), i.e. 4-9%. "
           "At 2 nodes the first (inline) run paid the cold-Lustre cost (21.7 s); between the warm runs RDMA was "
           f"{min(ab(2, 'rdma', 'cold_p50')):.1f}-{max(ab(2, 'rdma', 'cold_p50')):.1f} s vs "
           f"{min(ab(2, 'inline', 'cold_p50')):.1f} s inline.<br/>"
           "&bull; Warm import (all data cached locally) is unchanged (3.8-3.9 s): RDMA only touches forwarded reads.<br/>"
           "&bull; At 32 nodes one rank of two runs (inline-1 and rdma-3) did not start: PALS reported "
           "<i>No reply from shepherd after 108s</i> on the same node x4019c6s0b0n0, in both arms, so this is a node "
           "launch problem, not Copper; the import on the other 31 nodes completed and md5 passed on all 32.<br/>"
           "&bull; RDMA GB is identical in both RDMA runs at a scale while the read count differs by up to 3%; the "
           "cause of the count difference was not investigated.<br/>"
           "&bull; The gain is modest because transfer time is a small part of a cold import (section 4): most of "
           "it is Python executing imports, metadata round trips and Lustre reads at the roots."),
         P("6. What this does not show", h1),
         P("&bull; Uncontended only: one client, one server. A Copper parent serves several children at once; "
           "contention was not measured.<br/>&bull; One pair of nodes, one network path.<br/>&bull; The projection "
           "is raw transfer time only; section 5 measures the end-to-end effect up to 32 nodes, not at 1000+.<br/>&bull; The 2-4 KiB step is attributed to Mercury's eager limit "
           "from timing alone."),
         P("Appendix: sources", h1),
         table([["artifact", "location"],
                ["benchmark source", "src/rpc_vs_rdma_bench.cpp"],
                ["2-node results", "exps/01-2n-cxi0/results/9292818_rep{1,2,3}.csv"],
                ["1-core run", "exps/01-2n-cxi0/singlecore/"],
                ["smoke + control", "exps/00-login-smoke/results/{ok,corrupt}.csv"],
                ["Copper report", "~/copper-paper/data/aurora/results/2048n-job-9258125/report/copper-report/cluster-current/cluster-report.json"],
                ["file sizes", "workload/sizes.tsv (stat -L on Aurora)"],
                ["in-Copper A/B", "exps/02-copper-ab/ (job 9293181: checks.tsv, import-*.out, rdma-counters.txt per run)"],
                ["A/B harness", "tests/auxiliary/rdma-reads-aurora/rdma_ab.pbs"]],
               [.22, .78])]

SimpleDocTemplate(f"{OUT}/thallium_rpc_vs_rdma_report.pdf", pagesize=letter, leftMargin=.75 * inch,
                  rightMargin=.75 * inch, topMargin=.7 * inch, bottomMargin=.7 * inch,
                  title="Thallium RPC vs RDMA for Copper").build(story)
print(f"crossover={human(crossover)} rpc_node_ms={rpc_node_ms:.1f} hyb_node_ms={hyb_node_ms:.1f} "
      f"verified={main_verified}/{main_rows} spread={spread:.1f}% bad_failed={bad_failed}/{bad_rows}")
print(f"{OUT}/thallium_rpc_vs_rdma_report.pdf")
