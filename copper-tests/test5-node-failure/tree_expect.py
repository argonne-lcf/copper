#!/usr/bin/env python3
"""Expected Copper overlay tree for a healthy node list (same rule as
src/copper/tree_view.h: contiguous segments, n%trees leftovers appended one
each to the first segments, k-ary heap inside a segment).

  tree_expect.py plan  NODE_FILE TREES OUT.json   -> layout + chosen victims
  tree_expect.py check PLAN.json LOG_DIR          -> compare daemon 'tree view:' lines
"""

import glob
import json
import os
import re
import sys


def fanout_for(n):
    for lim, k in ((31, 2), (121, 3), (341, 4), (781, 5), (1555, 6)):
        if n <= lim:
            return k
    return 7


def segments(members, trees):
    per = len(members) // trees
    full = per * trees
    out = [members[i * per : (i + 1) * per] for i in range(trees)]
    for i, h in enumerate(members[full:]):
        out[i].append(h)
    return out


def layout(members, trees):
    lay = {}
    for s, seg in enumerate(segments(members, trees)):
        k = fanout_for(len(seg))
        for i, h in enumerate(seg):
            anc, j = [], i
            while j:
                j = (j - 1) // k
                anc.append(seg[j])
            lay[h] = {"segment": s, "index": i, "k": k, "ancestors": anc}
    return lay


def tree_count(trees, n_hosts):
    """-T value -> number of trees (auto = one per 128 nodes), clamped to [1, n_hosts]."""
    t = int(trees) if trees != "auto" else (n_hosts + 127) // 128
    return max(1, min(t, n_hosts))


def children_of(lay, v):
    """Direct children of V in index order."""
    return sorted((h for h, d in lay.items() if d["ancestors"][:1] == [v]), key=lambda h: lay[h]["index"])


def overlaps_root_roles(lay, h, root_v, ridle):
    a = lay[h]["ancestors"]
    return lay[h]["index"] == 0 or h == root_v or a[:1] == [root_v] or bool(ridle and (h == ridle or ridle in a))


def pick_interior_victim(lay, seg0, root_v):
    """First node of segment 0 with >=2 children that does not overlap the root
    victim's roles. With one tree, segment 0 IS the root's tree: the victim must
    not be a child of the root (that child is the root's reader) and must not sit
    in the root's idle child's subtree."""
    rkids = children_of(lay, root_v)
    ridle = rkids[1] if len(rkids) > 1 else None
    for h in seg0:
        if not overlaps_root_roles(lay, h, root_v, ridle) and len(children_of(lay, h)) >= 2:
            return h
    return None


def victim_roles(lay, victims):
    roles = {}
    for v in victims:
        kids = children_of(lay, v)
        roles[v] = {
            "kind": "root" if lay[v]["index"] == 0 else "interior",
            "segment": lay[v]["segment"],
            "reader": kids[0] if kids else None,
            "idle": kids[1] if len(kids) > 1 else None,
            "children": kids,
            "descendants": sorted(h for h, d in lay.items() if v in d["ancestors"]),
        }
    return roles


def plan(node_file, trees, out):
    hosts = hosts_of(node_file)
    trees = tree_count(trees, len(hosts))
    lay = layout(hosts, trees)
    segs = segments(hosts, trees)
    # Root victim: top node of the last tree (or the only tree's root).
    root_v = segs[-1][0]
    int_v = pick_interior_victim(lay, segs[0], root_v)
    roles = victim_roles(lay, [v for v in (int_v, root_v) if v])
    with open(out, "w") as f:
        json.dump({"hosts": hosts, "trees": trees, "layout": lay, "victims": roles}, f, indent=1)
    sizes = [len(seg) for seg in segs]
    print(f"plan: nodes={len(hosts)} trees={trees} seg_sizes={sizes} fanout={[fanout_for(n) for n in sizes]}")
    for v, r in roles.items():
        print(
            f"victim {v}: {r['kind']} seg={r['segment']} children={len(r['children'])}"
            f" descendants={len(r['descendants'])} reader={r['reader']} idle={r['idle']}"
        )


_VIEW = (
    r"epoch=(?P<epoch>\d+) generation=(?P<generation>\d+) members=(?P<members>\d+) local_dead=\[(?P<dead>[^\]]*)\] "
    r"(?P<role>role=root|parent=(\S+) ancestors=\[(?P<anc>[^\]]*)\])"
)
TREE_RE = re.compile(r"tree view: " + _VIEW)
MEMB_RE = re.compile(r"MEMBERSHIP_UPDATE epoch=(\d+) members=(\d+): " + _VIEW)


def short_host(name):
    return re.sub(r"-hsn[0-9]+$", "", name)


def hosts_of(node_file):
    hosts = []
    with open(node_file) as f:
        for line in f:
            h = short_host(line.split()[0].split(".")[0]) if line.strip() else ""
            if h and h not in hosts:
                hosts.append(h)
    return hosts


def startup_victim(node_file, trees):
    """An interior node (has children) to kill during startup; not segment 0
    (interior kill victim) and not a segment root (root kill victim)."""
    hosts = hosts_of(node_file)
    t = tree_count(trees, len(hosts))
    lay, segs = layout(hosts, t), segments(hosts, t)
    seg = segs[1] if t >= 3 else segs[0]
    for h in seg[1:]:
        if any(d["ancestors"][:1] == [h] for d in lay.values()):
            kids = sum(1 for d in lay.values() if h in d["ancestors"])
            print(h, kids)
            return 0
    return 1


def _addr_map(log_dir):
    a2h = {}
    book = os.path.join(log_dir, "copper_address_book.txt")
    if os.path.exists(book):
        with open(book) as f:
            for line in f:
                parts = line.split()
                if len(parts) == 2:
                    a2h[parts[1]] = short_host(parts[0].split(".")[0])
    return a2h


def first_matching_line(path, wanted):
    with open(path, errors="replace") as fh:
        return next((ln for ln in fh if wanted in ln), None)


def scan_logs(log_dir, wanted, pattern, header_ok, hosts=None):
    """Parse the first line containing WANTED in each daemon log.
    Returns (host -> logged ancestors, problems); logs of hosts outside HOSTS
    (when given) are ignored."""
    a2h = _addr_map(log_dir)  # describe() prints host names once peers are known; map raw addresses too
    seen, bad = {}, []
    for f in glob.glob(os.path.join(log_dir, "*-output.log")):
        host = short_host(os.path.basename(f).rsplit("-", 2)[0])
        if hosts is not None and host not in hosts:
            continue
        line = first_matching_line(f, wanted)
        if line is None:
            continue
        m = pattern.search(line)
        if not m:
            bad.append((host, "unparsed", line.strip()[:200]))
            continue
        anc = m.group("anc")
        seen[host] = [] if m.group("role") == "role=root" else [a2h.get(a, a) for a in anc.split(",") if a]
        if not header_ok(m):
            bad.append((host, "header", m.group(0)[:200]))
    return seen, bad


def compare(lay, seen, skip=frozenset()):
    """Problems for hosts whose logged ancestors are missing or differ from the plan."""
    bad = []
    for h, d in lay.items():
        if h in skip:
            continue
        if h not in seen:
            bad.append((h, "missing", ""))
        elif seen[h] != d["ancestors"]:
            bad.append((h, "mismatch", f"logged={seen[h]} expected={d['ancestors']}"))
    exact = sum(1 for h, d in lay.items() if seen.get(h) == d["ancestors"])
    return bad, exact


def report(summary, bad):
    print(summary)
    for b in bad[:10]:
        print("  ", *b)
    return 0 if not bad else 1


def load_plan(plan_file):
    with open(plan_file) as f:
        p = json.load(f)
    return p["layout"], len(p["hosts"])


def check_epoch(plan_file, log_dir, epoch):
    """Every member's MEMBERSHIP_UPDATE line for EPOCH must show the ancestors of
    the plan's layout (the plan is built from the survivors' node file)."""
    lay, n = load_plan(plan_file)
    epoch = int(epoch)

    def header_ok(m):
        return int(m.group("epoch")) == epoch and int(m.group("members")) == n

    seen, bad = scan_logs(log_dir, "MEMBERSHIP_UPDATE epoch=%d " % epoch, MEMB_RE, header_ok, hosts=lay)
    missing, exact = compare(lay, seen)
    bad += missing
    return report(f"epoch{epoch}_identity: logged={len(seen)}/{n} exact={exact}/{n} problems={len(bad)}", bad)


def check(plan_file, log_dir, skip_file=None):
    lay, n = load_plan(plan_file)
    skip = set()
    if skip_file:
        with open(skip_file) as f:
            skip = set(f.read().split())

    def header_ok(m):
        return int(m.group("generation")) == 1 and int(m.group("members")) == n and not m.group("dead")

    seen, bad = scan_logs(log_dir, "tree view:", TREE_RE, header_ok)
    missing, exact = compare(lay, seen, skip)
    bad += missing
    skipped = len(skip.intersection(lay))
    summary = f"tree_identity: logged={len(seen)}/{n} exact={exact}/{n - skipped} skipped={skipped} problems={len(bad)}"
    return report(summary, bad)


if __name__ == "__main__":
    if sys.argv[1] == "plan":
        plan(*sys.argv[2:5])
    elif sys.argv[1] == "startup-victim":
        sys.exit(startup_victim(*sys.argv[2:4]))
    elif sys.argv[1] == "check-epoch":
        sys.exit(check_epoch(*sys.argv[2:5]))
    else:
        sys.exit(check(*sys.argv[2:5]))
