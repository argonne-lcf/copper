"""Behavioural tests for tests/auxiliary/test5-node-failure/tree_expect.py, the
expected-tree oracle used by the Aurora node-failure scale run."""

import importlib.util
import io
import json
import pathlib
import tempfile
import unittest
from contextlib import redirect_stdout

ROOT = pathlib.Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("tree_expect", ROOT / "tests/auxiliary/test5-node-failure/tree_expect.py")
assert spec is not None and spec.loader is not None
te = importlib.util.module_from_spec(spec)
spec.loader.exec_module(te)


def quiet(fn, *args):
    with redirect_stdout(io.StringIO()) as out:
        rc = fn(*args)
    return rc, out.getvalue()


class TreeExpectTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = pathlib.Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def make_plan(self, n, trees):
        nodes = self.dir / f"nodes{n}"
        # FQDNs, an -hsn suffix, a duplicate and a blank line must all normalise away.
        lines = [f"h{i:04d}.hsn.cm.aurora\n" for i in range(n)] + ["h0000-hsn0\n", "\n"]
        nodes.write_text("".join(lines))
        out = self.dir / f"plan{n}.json"
        quiet(te.plan, str(nodes), trees, str(out))
        return json.loads(out.read_text()), out

    def write_logs(self, plan, epoch=None, edit=None):
        logs = pathlib.Path(tempfile.mkdtemp(dir=self.dir))
        hosts, lay = plan["hosts"], plan["layout"]
        (logs / "copper_address_book.txt").write_text("".join(f"{h}.hsn.x addr-{h}\n" for h in hosts))
        for h in hosts:
            anc = lay[h]["ancestors"]
            role = "role=root" if not anc else f"parent=addr-{anc[0]} ancestors=[{','.join('addr-' + a for a in anc)}]"
            view = f"epoch={epoch or 0} generation=1 members={len(hosts)} local_dead=[] {role}"
            line = (
                f"tree view: {view}"
                if epoch is None
                else f"MEMBERSHIP_UPDATE epoch={epoch} members={len(hosts)}: {view}"
            )
            line = edit(h, line) if edit else line
            if line is not None:
                (logs / f"{h}-1-output.log").write_text("startup noise\n" + line + "\n")
        return logs

    def test_layout_is_contiguous_kary_heap_with_leftovers_on_first_segments(self):
        plan, _ = self.make_plan(10, "3")
        self.assertEqual(plan["trees"], 3)
        self.assertEqual(len(plan["hosts"]), 10)
        segs = te.segments(plan["hosts"], 3)
        self.assertEqual([len(s) for s in segs], [4, 3, 3])
        self.assertEqual(segs[0][-1], "h0009")  # the n % trees leftover joins segment 0
        lay = plan["layout"]
        self.assertEqual(lay["h0000"]["ancestors"], [])
        self.assertEqual(lay["h0002"]["ancestors"], ["h0000"])  # binary heap: index 2 -> parent 0
        self.assertEqual(lay["h0009"]["ancestors"], ["h0001", "h0000"])  # index 3 -> 1 -> 0

    def test_auto_tree_count_and_fanout_bounds(self):
        self.assertEqual(te.tree_count("auto", 128), 1)
        self.assertEqual(te.tree_count("auto", 129), 2)
        self.assertEqual(te.tree_count("9", 4), 4)
        self.assertEqual([te.fanout_for(n) for n in (31, 32, 1555, 1556)], [2, 3, 6, 7])

    def test_victims_do_not_overlap_roles(self):
        plan, _ = self.make_plan(40, "1")
        victims = plan["victims"]
        root = next(v for v, r in victims.items() if r["kind"] == "root")
        interior = next(v for v, r in victims.items() if r["kind"] == "interior")
        root_reader, root_idle = victims[root]["reader"], victims[root]["idle"]
        self.assertNotEqual(interior, root_reader)
        self.assertNotEqual(interior, root_idle)
        self.assertNotIn(root_idle, plan["layout"][interior]["ancestors"])  # not in the root's idle subtree
        self.assertNotIn(root, plan["layout"][interior]["ancestors"][:1])  # not a direct child of the root
        self.assertGreaterEqual(len(victims[interior]["children"]), 2)

    def test_check_accepts_exact_tree_and_rejects_each_fault(self):
        plan, path = self.make_plan(12, "1")
        first, last = plan["hosts"][0], plan["hosts"][-1]
        self.assertEqual(quiet(te.check, str(path), str(self.write_logs(plan)))[0], 0)
        faults = {
            "mismatch": lambda h, ln: (
                ln.replace("role=root", "parent=addr-zz ancestors=[addr-zz]") if h == first else ln
            ),
            "missing": lambda h, ln: None if h == last else ln,
            "unparsed": lambda h, ln: ln.replace("local_dead=[]", "local_dead") if h == first else ln,
            "header": lambda h, ln: ln.replace("generation=1", "generation=2") if h == first else ln,
        }
        for kind, edit in faults.items():
            with self.subTest(kind=kind):
                rc, out = quiet(te.check, str(path), str(self.write_logs(plan, edit=edit)))
                self.assertEqual(rc, 1, out)
                self.assertIn(f" {kind}", out)
        skip = self.dir / "skip"
        skip.write_text(last + "\n")
        rc, out = quiet(te.check, str(path), str(self.write_logs(plan, edit=faults["missing"])), str(skip))
        self.assertEqual(rc, 0, out)
        self.assertIn("skipped=1", out)

    def test_check_compares_whole_ancestor_chain_not_just_parent(self):
        plan, path = self.make_plan(12, "1")
        deep = next(h for h in plan["hosts"] if len(plan["layout"][h]["ancestors"]) >= 2)

        def wrong_grandparent(h, line):
            return line[: line.rindex(",")] + ",addr-zz]" if h == deep else line

        rc, out = quiet(te.check, str(path), str(self.write_logs(plan, edit=wrong_grandparent)))
        self.assertEqual(rc, 1, out)
        self.assertIn(f"{deep} mismatch", out)

    def test_check_epoch_requires_that_epoch_on_every_member(self):
        plan, path = self.make_plan(12, "1")
        logs = self.write_logs(plan, epoch=3)
        self.assertEqual(quiet(te.check_epoch, str(path), str(logs), "3")[0], 0)
        rc, out = quiet(te.check_epoch, str(path), str(logs), "4")
        self.assertEqual(rc, 1)
        self.assertIn("logged=0/12", out)

    def test_check_epoch_ignores_logs_of_hosts_outside_the_survivor_plan(self):
        plan, path = self.make_plan(12, "1")
        logs = self.write_logs(plan, epoch=3)
        # A killed node's log may still hold an unparseable or stale epoch line.
        (logs / "dead0001-1-output.log").write_text("MEMBERSHIP_UPDATE epoch=3 garbage\n")
        rc, out = quiet(te.check_epoch, str(path), str(logs), "3")
        self.assertEqual(rc, 0, out)

    def test_startup_victim_is_interior_and_not_a_segment_root(self):
        nodes = self.dir / "n"
        nodes.write_text("".join(f"h{i:04d}\n" for i in range(400)))
        rc, out = quiet(te.startup_victim, str(nodes), "auto")
        self.assertEqual(rc, 0)
        victim, kids = out.split()
        lay = te.layout(te.hosts_of(str(nodes)), 4)
        self.assertNotEqual(lay[victim]["index"], 0)
        self.assertEqual(lay[victim]["segment"], 1)
        self.assertEqual(int(kids), sum(1 for d in lay.values() if victim in d["ancestors"]))


if __name__ == "__main__":
    unittest.main()
