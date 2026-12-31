#!/usr/bin/env python3
"""One rank per node: snapshot node-level counters, time `import torch, numpy`, snapshot again.
Emits one RESULT line (TSV) and one JSON line per rank. Same script for both arms (Copper / Lustre-direct).
Counters: Lustre client mdc md_stats summed over all grand MDTs (this node's metadata RPCs to the MDS),
cu_fuse CPU time + RSS on this node (Copper arm only), process rusage of the import."""
import os, sys, time, json, socket, subprocess, resource

ARM, PHASE, ROOT = sys.argv[1], sys.argv[2], sys.argv[3]   # ROOT = prefix torch.__file__ must start with
host = socket.gethostname().split(".")[0]

# Deterministic ~1/512 node sample (same hosts in both arms): re-exec with -X importtime, stderr to a file.
IT_DIR = os.environ.get("IMPORTTIME_DIR")
if IT_DIR and not sys.flags.dev_mode and "-X" not in sys.orig_argv[1:2] and __import__("zlib").crc32(host.encode()) % 512 == 0:
    fd = os.open(f"{IT_DIR}/{ARM}-{PHASE}-{host}.txt", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
    os.dup2(fd, 2)
    os.execv(sys.executable, [sys.executable, "-X", "importtime"] + sys.argv)


def md_stats():
    try:
        out = subprocess.run(["/usr/sbin/lctl", "get_param", "-n", "mdc.grand-MDT*.md_stats"],
                             capture_output=True, text=True, timeout=20).stdout
    except Exception:
        return None
    tot = {}
    for l in out.splitlines():
        p = l.split()
        if len(p) >= 2 and p[1].isdigit() and p[0] not in ("snapshot_time", "start_time", "elapsed_time"):
            tot[p[0]] = tot.get(p[0], 0) + int(p[1])
    return tot


def cufuse():
    try:
        pids = subprocess.run(["pgrep", "-u", str(os.getuid()), "-x", "cu_fuse"], capture_output=True,
                              text=True, timeout=10).stdout.split()
    except Exception:
        return None
    if not pids:
        return None
    tck = os.sysconf("SC_CLK_TCK"); cpu = 0.0; rss = 0; thr = 0
    for p in pids:
        try:
            f = open(f"/proc/{p}/stat").read().rsplit(")", 1)[1].split()
            cpu += (int(f[11]) + int(f[12])) / tck; thr += int(f[17])
            rss += int(open(f"/proc/{p}/statm").read().split()[1]) * os.sysconf("SC_PAGE_SIZE")
        except Exception:
            pass
    return {"cpu_s": round(cpu, 3), "rss_mb": round(rss / 2**20, 1), "threads": thr}


m0, c0, r0 = md_stats(), cufuse(), resource.getrusage(resource.RUSAGE_SELF)
t0 = time.monotonic_ns()
import torch                      # noqa: E402
t1 = time.monotonic_ns()
import numpy                      # noqa: E402
t2 = time.monotonic_ns()
assert torch.arange(6).sum().item() == 15
assert torch.__file__.startswith(ROOT + "/"), torch.__file__
r1, c1, m1 = resource.getrusage(resource.RUSAGE_SELF), cufuse(), md_stats()
tot = (t2 - t0) / 1e9
d = {"host": host, "arm": ARM, "phase": PHASE, "import_s": round(tot, 4),
     "torch_s": round((t1 - t0) / 1e9, 4), "numpy_s": round((t2 - t1) / 1e9, 4),
     "utime_s": round(r1.ru_utime - r0.ru_utime, 3), "stime_s": round(r1.ru_stime - r0.ru_stime, 3),
     "majflt": r1.ru_majflt - r0.ru_majflt, "minflt": r1.ru_minflt - r0.ru_minflt,
     "inblock": r1.ru_inblock - r0.ru_inblock, "nvcsw": r1.ru_nvcsw - r0.ru_nvcsw,
     "nivcsw": r1.ru_nivcsw - r0.ru_nivcsw, "n_modules": len(sys.modules),
     "t_end_epoch": round(time.time(), 3), "importtime": "-X" in sys.orig_argv[1:2]}
if m0 is not None and m1 is not None:
    dm = {k: m1.get(k, 0) - m0.get(k, 0) for k in set(m0) | set(m1)}
    d["mdc"] = {k: v for k, v in sorted(dm.items()) if v}
    d["mdc_total"] = sum(dm.values())
if c0 and c1:
    d["cufuse_cpu_s"] = round(c1["cpu_s"] - c0["cpu_s"], 3)
    d["cufuse_rss_mb"] = c1["rss_mb"]; d["cufuse_threads"] = c1["threads"]
print("RESULT\t%s\t%.3f" % (host, tot), flush=True)
print("JSON\t" + json.dumps(d, separators=(",", ":")), flush=True)
