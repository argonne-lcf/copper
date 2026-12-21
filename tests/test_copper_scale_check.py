import json
import os
import pathlib
import subprocess
import tempfile
import textwrap
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
TOOL = ROOT / "scripts" / "copper-scale-check"


class CopperScaleCheckTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.work = pathlib.Path(self.tmp.name)
        self.fakebin = self.work / "bin"
        self.fakebin.mkdir()
        self.hostfile = self.work / "nodes"
        self.hostfile.write_text("node-a\nnode-b\n")
        self.state = self.work / "state"
        self.manifest = self.work / "manifest.json"
        self._write_executable(
            self.fakebin / "clush",
            f"""#!/bin/bash
count=0
[[ -e {self.state!s} ]] && count=$(cat {self.state!s})
count=$((count + 1)); printf '%s' "$count" > {self.state!s}
if (( count == 1 )); then
  printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok\\n'
  printf 'node-b: COPPER_NOT_READY mount=missing rpc=missing path=skip profile=skip\\n'
  exit 1
fi
printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok\\n'
printf 'node-b: COPPER_READY mount=ok rpc=ok path=ok profile=ok\\n'
""",
        )

    def tearDown(self):
        self.tmp.cleanup()

    @staticmethod
    def _write_executable(path, content):
        path.write_text(textwrap.dedent(content))
        path.chmod(0o755)

    def run_tool(self, *extra):
        env = os.environ.copy()
        env["PATH"] = f"{self.fakebin}:{env['PATH']}"
        self.rpc_probe = self.fakebin / "cu_fuse_probe"
        self._write_executable(self.rpc_probe, "#!/bin/bash\nexit 0\n")
        return subprocess.run(
            [
                str(TOOL),
                "--hostfile",
                str(self.hostfile),
                "--mount",
                "/mnt/copper",
                "--rpc-probe-helper",
                str(self.rpc_probe),
                "--network-type",
                "cxi://cxi7:1",
                "--provider-id",
                "0",
                "--address-book",
                "/logs/address-book.txt",
                "--timeout",
                "1",
                "--backoff",
                "0",
                "--manifest",
                str(self.manifest),
                *extra,
            ],
            env=env,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=10,
        )

    def test_probe_sweep_uses_requested_fanout_and_records_timing(self):
        args_log = self.work / "clush-args"
        self._write_executable(
            self.fakebin / "clush",
            f"""#!/bin/bash
printf '%s\\n' "$*" > {args_log!s}
printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok\\n'
printf 'node-b: COPPER_READY mount=ok rpc=ok path=ok profile=ok\\n'
""",
        )
        result = self.run_tool("--fanout", "512")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertTrue(args_log.read_text().startswith("-f 512 --hostfile"), args_log.read_text())
        manifest = json.loads(self.manifest.read_text())
        self.assertEqual(manifest["fanout"], 512)
        self.assertIn("probe_sweep_s", manifest["attempt_timings"][0])

    def test_registration_index_keeps_hyphenated_hostnames_distinct(self):
        self.hostfile.write_text("x1-a\nx1-ab\n")
        logs = self.work / "logs"
        logs.mkdir()
        (logs / "x1-a-11-output.log").write_text("provider registration completed after 100 us\n")
        (logs / "x1-ab-12-output.log").write_text("provider registration completed after 300 us\n")
        self._write_executable(
            self.fakebin / "clush",
            """#!/bin/bash
printf 'x1-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok\\n'
printf 'x1-ab: COPPER_READY mount=ok rpc=ok path=ok profile=ok\\n'
""",
        )
        result = self.run_tool("--registration-dir", str(logs))
        self.assertEqual(result.returncode, 0, result.stdout)
        nodes = json.loads(self.manifest.read_text())["nodes"]
        self.assertEqual((nodes["x1-a"]["registration_us"], nodes["x1-ab"]["registration_us"]), (100, 300))

    def test_daemon_reported_startup_failure_stops_waiting(self):
        self._write_executable(
            self.fakebin / "clush",
            """#!/bin/bash
printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok\\n'
printf 'node-b: COPPER_NOT_READY mount=missing rpc=missing path=skip profile=skip\\n'
exit 1
""",
        )
        logs = self.work / "logs"
        logs.mkdir()
        (logs / "node-b-7-startup.jsonl").write_text(
            json.dumps(
                {
                    "host": "node-b",
                    "phase": "address_parse_tree",
                    "state": "failed",
                    "detail": "engine address not in address book",
                }
            )
            + "\n"
        )
        import time

        started = time.monotonic()
        env = os.environ.copy()
        env["PATH"] = f"{self.fakebin}:{env['PATH']}"
        probe = self.fakebin / "cu_fuse_probe"
        self._write_executable(probe, "#!/bin/bash\nexit 0\n")
        result = subprocess.run(
            [
                str(TOOL),
                "--hostfile",
                str(self.hostfile),
                "--mount",
                "/mnt/copper",
                "--rpc-probe-helper",
                str(probe),
                "--network-type",
                "cxi://cxi0",
                "--provider-id",
                "0",
                "--address-book",
                "/logs/a.txt",
                "--timeout",
                "30",
                "--backoff",
                "1",
                "--manifest",
                str(self.manifest),
                "--registration-dir",
                str(logs),
            ],
            env=env,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=20,
        )
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertLess(time.monotonic() - started, 10)
        self.assertIn("daemon startup failed on node-b: address_parse_tree", result.stdout)
        manifest = json.loads(self.manifest.read_text())
        self.assertIn("startup_failure", manifest["nodes"]["node-b"])

    def test_delayed_rpc_readiness_retries_and_writes_exact_manifest(self):
        result = self.run_tool("--probe-path", "/mnt/copper/pkg/module.py")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("ready=1/2 missing=node-b", result.stdout)
        self.assertIn("ready=2/2 missing=-", result.stdout)
        data = json.loads(self.manifest.read_text())
        self.assertEqual(data["status"], "ready")
        self.assertEqual(data["expected_hosts"], ["node-a", "node-b"])
        self.assertEqual(sorted(data["nodes"]), ["node-a", "node-b"])
        self.assertTrue(all(v["ready"] for v in data["nodes"].values()))
        self.assertEqual(data["probe_path"], "/mnt/copper/pkg/module.py")

    def test_never_ready_times_out_and_records_failed_node(self):
        self._write_executable(
            self.fakebin / "clush",
            """#!/bin/bash
printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok\n'
printf 'node-b: COPPER_NOT_READY mount=missing rpc=missing path=skip profile=skip\n'
exit 1
""",
        )
        result = self.run_tool()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        data = json.loads(self.manifest.read_text())
        self.assertEqual(data["status"], "failed")
        self.assertFalse(data["nodes"]["node-b"]["ready"])

    def test_manifest_reports_phase_counts(self):
        result = self.run_tool()
        self.assertEqual(result.returncode, 0, result.stdout)
        data = json.loads(self.manifest.read_text())
        self.assertEqual(
            data["counts"],
            {
                "expected": 2,
                "mounted": 2,
                "path_ready": 2,
                "profile_ready": 2,
                "registered": 0,
                "rpc_ready": 2,
            },
        )

    def test_partial_profiles_fail_closed(self):
        self._write_executable(
            self.fakebin / "clush",
            """#!/bin/bash
printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok\n'
printf 'node-b: COPPER_NOT_READY mount=ok rpc=ok path=ok profile=missing\n'
exit 1
""",
        )
        result = self.run_tool("--profile-glob", "/logs/*-profile.csv")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertEqual(json.loads(self.manifest.read_text())["nodes"]["node-b"]["profile"], "missing")

    def test_dead_daemon_fails_even_when_mount_exists(self):
        self._write_executable(
            self.fakebin / "clush",
            """#!/bin/bash
printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok\n'
printf 'node-b: COPPER_NOT_READY mount=ok rpc=missing path=ok profile=ok\n'
exit 1
""",
        )
        result = self.run_tool()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        data = json.loads(self.manifest.read_text())
        self.assertEqual(data["counts"]["mounted"], 2)
        self.assertEqual(data["counts"]["rpc_ready"], 1)
        self.assertEqual(data["nodes"]["node-b"]["rpc"], "missing")

    def _run_slow(self, timeout="30", backoff="1", *extra):
        import time

        env = os.environ.copy()
        env["PATH"] = f"{self.fakebin}:{env['PATH']}"
        probe = self.fakebin / "cu_fuse_probe"
        self._write_executable(probe, "#!/bin/bash\nexit 0\n")
        started = time.monotonic()
        result = subprocess.run(
            [
                str(TOOL),
                "--hostfile",
                str(self.hostfile),
                "--mount",
                "/mnt/copper",
                "--rpc-probe-helper",
                str(probe),
                "--network-type",
                "cxi://cxi0",
                "--provider-id",
                "0",
                "--address-book",
                "/logs/a.txt",
                "--timeout",
                timeout,
                "--backoff",
                backoff,
                "--manifest",
                str(self.manifest),
                *extra,
            ],
            env=env,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=40,
        )
        return result, time.monotonic() - started

    def test_vanished_daemon_stops_waiting_after_two_sweeps(self):
        # 9214016: mount still present, but no cu_fuse process and no RPC answer.
        self._write_executable(
            self.fakebin / "clush",
            """#!/bin/bash
printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok proc=ok\\n'
printf 'node-b: COPPER_NOT_READY mount=ok rpc=missing path=missing profile=ok proc=missing\\n'
exit 1
""",
        )
        result, elapsed = self._run_slow()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("daemon gone on node-b", result.stdout)
        self.assertLess(elapsed, 10, "must not wait out the 30 s timeout")
        self.assertEqual(result.stdout.count("readiness attempt="), 2)
        node = json.loads(self.manifest.read_text())["nodes"]["node-b"]
        self.assertIn("daemon_gone", node)
        self.assertEqual(node["proc"], "missing")

    def test_live_but_slow_daemon_is_not_declared_gone(self):
        # process alive, RPC not answering yet: slow, keep polling to the deadline
        self._write_executable(
            self.fakebin / "clush",
            """#!/bin/bash
printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok proc=ok\\n'
printf 'node-b: COPPER_NOT_READY mount=ok rpc=missing path=missing profile=ok proc=ok\\n'
exit 1
""",
        )
        result, elapsed = self._run_slow(timeout="3", backoff="0.5")
        self.assertNotIn("daemon gone", result.stdout)
        self.assertGreaterEqual(elapsed, 3)
        self.assertNotIn("daemon_gone", json.loads(self.manifest.read_text())["nodes"]["node-b"])

    def test_child_of_dead_node_does_not_hold_the_wait(self):
        # node-c answers RPC but its probe path hangs behind node-b's dead daemon:
        # stop waiting once node-b is dead; the launcher re-checks node-c later.
        self.hostfile.write_text("node-a\nnode-b\nnode-c\n")
        self._write_executable(
            self.fakebin / "clush",
            """#!/bin/bash
printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok proc=ok\\n'
printf 'node-b: COPPER_NOT_READY mount=ok rpc=missing path=missing profile=ok proc=missing\\n'
printf 'node-c: COPPER_NOT_READY mount=ok rpc=ok path=missing profile=ok proc=ok\\n'
exit 1
""",
        )
        result, elapsed = self._run_slow()
        self.assertLess(elapsed, 10)
        nodes = json.loads(self.manifest.read_text())["nodes"]
        self.assertIn("daemon_gone", nodes["node-b"])
        self.assertNotIn("daemon_gone", nodes["node-c"])

    def test_live_daemon_silent_past_hang_timeout_is_declared_hung(self):
        self._write_executable(
            self.fakebin / "clush",
            """#!/bin/bash
printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok proc=ok\\n'
printf 'node-b: COPPER_NOT_READY mount=ok rpc=missing path=missing profile=ok proc=ok\\n'
exit 1
""",
        )
        result, elapsed = self._run_slow("30", "0.5", "--hang-timeout", "2")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("daemon hung on node-b", result.stdout)
        self.assertLess(elapsed, 10, "must stop at the hang timeout, not the 30 s readiness timeout")
        self.assertIn("hung", json.loads(self.manifest.read_text())["nodes"]["node-b"])

    def test_host_with_no_result_line_is_declared_no_answer(self):
        # node-b's ssh/shell hangs: clush -u cuts it off and it prints nothing
        args_log = self.work / "clush-args"
        self._write_executable(
            self.fakebin / "clush",
            f"""#!/bin/bash
printf '%s\\n' "$*" > {args_log!s}
printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok proc=ok\\n'
exit 1
""",
        )
        result, elapsed = self._run_slow("30", "0.5")
        self.assertIn("host not answering node-b", result.stdout)
        self.assertLess(elapsed, 10)
        self.assertIn("no_answer", json.loads(self.manifest.read_text())["nodes"]["node-b"])
        self.assertRegex(args_log.read_text(), r" -t 30 -u [0-9]+ ")

    def test_vanished_daemon_reports_fatal_signal_record(self):
        self._write_executable(
            self.fakebin / "clush",
            """#!/bin/bash
printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok proc=ok\\n'
printf 'node-b: COPPER_NOT_READY mount=ok rpc=missing path=missing profile=ok proc=missing\\n'
exit 1
""",
        )
        logs = self.work / "logs"
        logs.mkdir()
        (logs / "node-b-77-fatal.log").write_text("COPPER_FATAL_SIGNAL signal=11 (SIGSEGV) pid=77 phase=mercury_init\n")
        result, _ = self._run_slow("30", "0.5", "--registration-dir", str(logs))
        self.assertIn("daemon gone on node-b: no cu_fuse process", result.stdout)
        self.assertIn("COPPER_FATAL_SIGNAL signal=11 (SIGSEGV)", result.stdout)

    def test_rpc_probe_helper_is_time_bounded(self):
        import importlib.machinery
        import importlib.util
        import time

        loader = importlib.machinery.SourceFileLoader("csc2", str(TOOL))
        spec = importlib.util.spec_from_loader("csc2", loader)
        csc = importlib.util.module_from_spec(spec)
        loader.exec_module(csc)
        hang = self.fakebin / "hang_probe"
        self._write_executable(hang, "#!/bin/bash\nsleep 60\n")
        cmd = csc.remote_probe("/nonexistent-mnt", str(hang), "cxi://cxi0", 0, "/dev/null", "", "", 1, 1)
        t = time.monotonic()
        out = subprocess.run(cmd, shell=True, text=True, capture_output=True, timeout=20).stdout
        self.assertLess(time.monotonic() - t, 6, out)
        self.assertIn("rpc=missing", out)

    def test_unrunnable_rpc_helper_is_reported_not_classified_as_hung(self):
        # 9236419/20/21: cu_fuse_probe could not load libabt.so.1 on the compute
        # nodes (exit 127). Every daemon was healthy but showed rpc=missing proc=ok,
        # so all were declared hung and dropped. A helper that cannot run must
        # surface as its own failure, never as a node fault.
        import importlib.machinery
        import importlib.util

        loader = importlib.machinery.SourceFileLoader("csc_broken", str(TOOL))
        spec = importlib.util.spec_from_loader("csc_broken", loader)
        csc = importlib.util.module_from_spec(spec)
        loader.exec_module(csc)
        broken = self.fakebin / "broken_probe"
        self._write_executable(
            broken, "#!/bin/bash\necho 'libabt.so.1: cannot open shared object file' >&2\nexit 127\n"
        )
        cmd = csc.remote_probe("/nonexistent-mnt", str(broken), "cxi://cxi0", 0, "/dev/null", "", "", 1, 1)
        out = subprocess.run(cmd, shell=True, text=True, capture_output=True, timeout=20).stdout
        self.assertIn("rpc=helper_broken", out)
        failing = self.fakebin / "failing_probe"
        self._write_executable(failing, "#!/bin/bash\nexit 1\n")
        cmd = csc.remote_probe("/nonexistent-mnt", str(failing), "cxi://cxi0", 0, "/dev/null", "", "", 1, 1)
        out = subprocess.run(cmd, shell=True, text=True, capture_output=True, timeout=20).stdout
        self.assertIn("rpc=missing", out, "an RPC that runs and fails is still an ordinary not-ready answer")

    @staticmethod
    def _load_tool(name):
        import importlib.machinery
        import importlib.util

        loader = importlib.machinery.SourceFileLoader(name, str(TOOL))
        spec = importlib.util.spec_from_loader(name, loader)
        module = importlib.util.module_from_spec(spec)
        loader.exec_module(module)
        return module

    def _classifier(self, csc, hang_timeout):
        import types

        args = types.SimpleNamespace(
            hang_timeout=hang_timeout,
            registration_dir=None,
            registration_since_epoch=None,
            fanout=64,
            rpc_timeout=10,
            path_timeout=10,
            sweep_timeout=None,
            timeout=600,
        )
        return csc.DeadHostClassifier(args)

    def test_probe_clock_excludes_registration_scan_time(self):
        csc = self._load_tool("csc_clock")
        wall = [100.0]
        clock = csc.ProbeClock(now=lambda: wall[0])
        t0 = clock.now()
        wall[0] += 2.0  # sweep
        wall[0] += 587.0  # registration-log scan (job 9241507)
        clock.exclude(587.0)
        self.assertAlmostEqual(clock.now() - t0, 2.0)
        clock.exclude(-5)  # never moves the clock forward
        self.assertAlmostEqual(clock.now() - t0, 2.0)

    def test_slow_registration_scan_does_not_make_live_daemons_hung(self):
        # 9241507: attempt 1's log scan took 587 s; 50 daemons that were silent
        # only on that first sweep were declared hung (602 s > 120 s) and dropped.
        csc = self._load_tool("csc_scan")
        wall = [0.0]
        clock = csc.ProbeClock(now=lambda: wall[0])
        c = self._classifier(csc, 120)
        silent = {"node-b": {"proc": "ok", "rpc": "missing", "path": "missing"}}
        c.observe(["node-b"], silent, clock.now())
        wall[0] += 15  # probe sweep
        c.classify(["node-b"], clock.now())
        wall[0] += 587  # slow scan, excluded
        clock.exclude(587)
        # still starting on sweep 2: two silent sweeps, but only 30 s of probing
        c.observe(["node-b"], silent, clock.now())
        wall[0] += 15
        c.classify(["node-b"], clock.now())
        self.assertEqual(c.dead, {}, "a 587 s log scan is not 587 s of daemon silence")
        # the daemon answers on the next sweep: it was only slow, never hung
        c.observe(["node-b"], {"node-b": {"proc": "ok", "rpc": "ok", "path": "missing"}}, clock.now())
        wall[0] += 15
        c.classify(["node-b"], clock.now())
        self.assertEqual(c.dead, {})

    def test_hang_needs_two_silent_sweeps_even_past_the_timeout(self):
        csc = self._load_tool("csc_two")
        c = self._classifier(csc, 1)
        silent = {"node-b": {"proc": "ok", "rpc": "missing"}}
        c.observe(["node-b"], silent, 0.0)
        c.classify(["node-b"], 1000.0)
        self.assertEqual(c.dead, {}, "one silent sweep is never a hang")
        c.observe(["node-b"], silent, 1000.0)
        c.classify(["node-b"], 1000.0)
        self.assertEqual(c.dead["node-b"][0], "hung")
        self.assertIn("over 2 sweeps", c.dead["node-b"][1])

    def test_genuinely_silent_daemon_is_still_declared_hung_on_probe_time(self):
        csc = self._load_tool("csc_real")
        wall = [0.0]
        clock = csc.ProbeClock(now=lambda: wall[0])
        c = self._classifier(csc, 120)
        silent = {"node-b": {"proc": "ok", "rpc": "missing"}}
        for _ in range(9):
            c.observe(["node-b"], silent, clock.now())
            wall[0] += 15
            c.classify(["node-b"], clock.now())
            wall[0] += 1  # fast scan
            clock.exclude(1)
        self.assertEqual(c.dead["node-b"][0], "hung")

    def test_ready_sweep_clears_silence_history(self):
        # review 20261221T162220Z-7e4560 #1: b silent at t=0, READY at t=60,
        # silent at t=130 must not be "hung for 140 s over 2 sweeps".
        csc = self._load_tool("csc_reset")
        c = self._classifier(csc, 120)
        silent = {"node-b": {"proc": "ok", "rpc": "missing"}}
        ready = {"node-b": {"ready": True, "proc": "ok", "rpc": "ok"}}
        c.observe(["node-b"], silent, 0.0)
        c.classify(["node-b"], 10.0)
        c.observe([], ready, 60.0)  # b READY; another host keeps the loop running
        c.observe(["node-b"], silent, 130.0)
        c.classify(["node-b"], 140.0)
        self.assertEqual(c.dead, {})
        self.assertEqual(c.rpc_silent_sweeps["node-b"], 1)
        self.assertEqual(c.rpc_silent_since["node-b"], 130.0)

    def test_ready_sweep_clears_gone_and_no_answer_streaks(self):
        csc = self._load_tool("csc_reset2")
        c = self._classifier(csc, 0)
        gone = {"node-b": {"proc": "missing", "rpc": "missing"}}
        ready = {"node-b": {"ready": True}, "node-c": {"ready": True}}
        c.observe(["node-b", "node-c"], gone, 0.0)  # node-c: no result line
        c.classify(["node-b", "node-c"], 0.0)
        c.observe([], ready, 1.0)
        c.observe(["node-b", "node-c"], gone, 2.0)
        c.classify(["node-b", "node-c"], 2.0)
        self.assertEqual(c.dead, {}, "streaks must be consecutive sweeps")
        c.observe(["node-b", "node-c"], gone, 3.0)
        c.classify(["node-b", "node-c"], 3.0)
        self.assertEqual(c.dead["node-b"][0], "daemon_gone")
        self.assertEqual(c.dead["node-c"][0], "no_answer")

    def test_slow_classification_scan_end_to_end_is_not_probe_time(self):
        # review 20261221T162220Z-7e4560 #2: the startup-journal / fatal-log
        # scans inside classify() were charged to the next sweep. A 3 s journal
        # read (FIFO) with --hang-timeout 1 and two short silent sweeps must
        # not be a hang; node-b then answers.
        import threading
        import time

        regdir = self.work / "reg"
        regdir.mkdir()
        fifo = regdir / "node-b-1-startup.jsonl"
        os.mkfifo(fifo)
        stop = threading.Event()

        def writer():
            time.sleep(3)
            while not stop.is_set():
                try:
                    os.close(os.open(fifo, os.O_WRONLY | os.O_NONBLOCK))
                except OSError:
                    pass
                time.sleep(0.01)

        thread = threading.Thread(target=writer, daemon=True)
        thread.start()
        self.addCleanup(thread.join, 5)
        self.addCleanup(stop.set)
        self._write_executable(
            self.fakebin / "clush",
            f"""#!/bin/bash
count=0
[[ -e {self.state!s} ]] && count=$(cat {self.state!s})
count=$((count + 1)); printf '%s' "$count" > {self.state!s}
printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok proc=ok\\n'
if (( count <= 2 )); then
  printf 'node-b: COPPER_NOT_READY mount=ok rpc=missing path=missing profile=ok proc=ok\\n'
  exit 1
fi
printf 'node-b: COPPER_READY mount=ok rpc=ok path=ok profile=ok proc=ok\\n'
""",
        )
        started = time.monotonic()
        result, _ = self._run_slow("30", "0.2", "--hang-timeout", "1", "--registration-dir", str(regdir))
        self.assertGreater(time.monotonic() - started, 3, "the journal scan must actually be slow")
        self.assertNotIn("daemon hung", result.stdout)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(result.stdout.count("readiness attempt="), 3, result.stdout)

    def test_slow_registration_scan_end_to_end_keeps_slow_daemon(self):
        # Real tool, real sweeps: node-b is silent on the first two sweeps and the
        # first registration scan (between them) is slow (a FIFO in the registration dir that a
        # helper opens late). With --hang-timeout 1 the old wall clock declared
        # node-b hung; the probe clock does not.
        import threading
        import time

        regdir = self.work / "reg"
        regdir.mkdir()
        fifo = regdir / "node-b-1-output.log"
        os.mkfifo(fifo)

        stop = threading.Event()

        def writer():
            # First reader waits 3 s; later readers are released at once. The
            # non-blocking open never leaves this thread stuck after the test.
            time.sleep(3)
            while not stop.is_set():
                try:
                    os.close(os.open(fifo, os.O_WRONLY | os.O_NONBLOCK))
                except OSError:
                    pass
                time.sleep(0.01)

        thread = threading.Thread(target=writer, daemon=True)
        thread.start()
        self.addCleanup(thread.join, 5)
        self.addCleanup(stop.set)
        self._write_executable(
            self.fakebin / "clush",
            f"""#!/bin/bash
count=0
[[ -e {self.state!s} ]] && count=$(cat {self.state!s})
count=$((count + 1)); printf '%s' "$count" > {self.state!s}
printf 'node-a: COPPER_READY mount=ok rpc=ok path=ok profile=ok proc=ok\\n'
if (( count <= 2 )); then
  printf 'node-b: COPPER_NOT_READY mount=ok rpc=missing path=missing profile=ok proc=ok\\n'
  exit 1
fi
printf 'node-b: COPPER_READY mount=ok rpc=ok path=ok profile=ok proc=ok\\n'
""",
        )
        result, _ = self._run_slow("30", "0.2", "--hang-timeout", "1", "--registration-dir", str(regdir))
        self.assertEqual(result.stdout.count("readiness attempt="), 3, result.stdout)
        self.assertNotIn("daemon hung", result.stdout)
        self.assertEqual(result.returncode, 0, result.stdout)
        scan = [float(x.split("registration_telemetry_s=")[1]) for x in result.stdout.splitlines() if "registration_telemetry_s=" in x]
        self.assertGreater(scan[0], 2, "the test must actually produce a slow first scan: " + result.stdout)

    def test_helper_broken_fails_closed_without_dropping_any_node(self):
        self._write_executable(
            self.fakebin / "clush",
            """#!/bin/bash
printf 'node-a: COPPER_NOT_READY mount=ok rpc=helper_broken path=ok profile=ok proc=ok\\\\n'
printf 'node-b: COPPER_NOT_READY mount=ok rpc=helper_broken path=ok profile=ok proc=ok\\\\n'
exit 1
""",
        )
        result = self.run_tool("--hang-timeout", "0.01")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("readiness RPC helper could not run", result.stdout)
        self.assertNotIn("daemon hung", result.stdout)
        self.assertEqual(result.stdout.count("readiness attempt="), 1, "must stop at once, not wait out timeouts")
        manifest = json.loads(self.manifest.read_text())
        self.assertTrue(manifest["malformed"])
        for node in manifest["nodes"].values():
            self.assertFalse(any(k in node for k in ("hung", "daemon_gone", "no_answer")), node)

    def test_mount_check_never_stats_the_mount(self):
        # Below a dead startup parent a stat of the FUSE root blocks. The probe must
        # read the mount table only, so a hanging mountpoint/findmnt/stat cannot stop
        # it from printing a result line (jobs 9232966/68/69 dropped whole subtrees).
        import time
        import importlib.machinery
        import importlib.util

        loader = importlib.machinery.SourceFileLoader("csc3", str(TOOL))
        spec = importlib.util.spec_from_loader("csc3", loader)
        csc = importlib.util.module_from_spec(spec)
        loader.exec_module(csc)
        for tool in ("mountpoint", "findmnt", "stat"):
            self._write_executable(self.fakebin / tool, "#!/bin/bash\nsleep 30\n")
        probe = self.fakebin / "cu_fuse_probe"
        self._write_executable(probe, "#!/bin/bash\nexit 0\n")
        env = os.environ.copy()
        env["PATH"] = f"{self.fakebin}:{env['PATH']}"
        with open("/proc/self/mounts") as mounts:
            mounted = next(m.split()[1] for m in mounts if m.split()[1] != "/")
        for mnt, want in ((mounted, "mount=ok"), ("/nonexistent-copper-mnt", "mount=missing")):
            cmd = csc.remote_probe(mnt, str(probe), "cxi://cxi0", 0, "/dev/null", "", "", 1, 1)
            t = time.monotonic()
            out = subprocess.run(cmd, shell=True, env=env, text=True, capture_output=True, timeout=20).stdout
            self.assertLess(time.monotonic() - t, 5, out)
            self.assertIn(want, out)

    def test_path_probe_is_bounded_and_not_duplicated(self):
        # Real remote script against a path that blocks: the sweep returns within
        # --path-timeout and a second sweep does not start a second probe.
        import time
        import importlib.machinery
        import importlib.util

        loader = importlib.machinery.SourceFileLoader("csc", str(TOOL))
        spec = importlib.util.spec_from_loader("csc", loader)
        csc = importlib.util.module_from_spec(spec)
        loader.exec_module(csc)
        fifo_dir = self.work / "mnt"
        fifo_dir.mkdir()
        fifo = fifo_dir / "probe"
        os.mkfifo(fifo)  # stat on a FIFO does not block, so emulate a hung lookup with a stat shim
        shim = self.fakebin / "stat"
        # stays a bash process with argv "... stat -- <probe>", like a real stat blocked in a FUSE lookup
        self._write_executable(shim, "#!/bin/bash\nfor i in $(seq 300); do sleep 0.1; done\n")
        probe = self.fakebin / "cu_fuse_probe"
        self._write_executable(probe, "#!/bin/bash\nexit 0\n")
        cmd = csc.remote_probe(str(fifo_dir), str(probe), "cxi://cxi0", 0, "/dev/null", str(fifo), "", 1)
        env = os.environ.copy()
        env["PATH"] = f"{self.fakebin}:{env['PATH']}"
        pat = f"{shim} -- {fifo}"
        try:
            for _ in range(2):
                t = time.monotonic()
                out = subprocess.run(cmd, shell=True, env=env, text=True, capture_output=True, timeout=10).stdout
                self.assertLess(time.monotonic() - t, 4, out)
                self.assertIn("path=missing", out)
            n = subprocess.run(
                ["pgrep", "-u", str(os.getuid()), "-f", pat], capture_output=True, text=True
            ).stdout.split()
            self.assertEqual(len(n), 1, n)
        finally:
            subprocess.run(["pkill", "-u", str(os.getuid()), "-f", pat])

    def test_stale_registration_log_is_telemetry_not_readiness_evidence(self):
        logs = self.work / "logs"
        logs.mkdir()
        stale = logs / "node-a-output.log"
        stale.write_text("provider registration completed after 100 us\n")
        os.utime(stale, (1, 1))
        result = self.run_tool("--registration-dir", str(logs), "--registration-since-epoch", "2")
        self.assertEqual(result.returncode, 0, result.stdout)
        data = json.loads(self.manifest.read_text())
        self.assertEqual(data["counts"]["registered"], 0)
        self.assertIsNone(data["nodes"]["node-a"]["registration_us"])


if __name__ == "__main__":
    unittest.main()
