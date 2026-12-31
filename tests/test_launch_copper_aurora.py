import json
import os
import pathlib
import subprocess
import tempfile
import textwrap
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
LAUNCHER = ROOT / "scripts" / "launch_copper_aurora.sh"


class AuroraLauncherTest(unittest.TestCase):
    def setUp(self):
        self.tempdir = tempfile.TemporaryDirectory()
        self.work = pathlib.Path(self.tempdir.name)
        self.copper_root = self.work / "copper root"
        self.build = self.copper_root / "build"
        self.fakebin = self.work / "fake bin"
        self.build.mkdir(parents=True)
        self.fakebin.mkdir()
        self.mount = self.work / "mount path"
        self.mount_marker = self.work / "mount-active"
        self.runtime_capture = self.work / "runtime-env"
        self.launch_logs = self.work / "logs" / "123" / "logs"
        self.clush_log = self.work / "clush.log"
        self.fail_launch = self.work / "fail-launch"
        self.no_mount = self.work / "no-mount"
        self.malformed_probe = self.work / "malformed-probe"
        self.recovery_ran = self.work / "recovery-ran"
        self.recovery_hosts = self.work / "recovery-hosts"
        self.nodefile = self.work / "nodes"
        self.unhealthy = self.work / "unhealthy-hosts"
        self.dead_daemons = self.work / "dead-daemons"
        self.membership_log = self.work / "membership.log"
        self.membership_book = self.work / "membership-book"
        self.stuck_path = self.work / "stuck-path-hosts"  # RPC ok, mount ok, probe path never resolves
        self.reject_membership = self.work / "reject-membership-hosts"
        self.probe_file = self.work / "probe-file"
        self.probe_file.write_text("x")
        self.nodefile.write_text("node-a\nnode-b\n")
        (self.build / "alcf_aurora_copper_addressbook.txt").write_text("node-a cxi://node-a\nnode-b cxi://node-b\n")
        self._write_executable(
            self.fakebin / "clush",
            f"""#!/bin/bash
set -u
printf '%s\\n' "$*" >> {self._q(self.clush_log)}
remote=${{@: -1}}
if [[ "$remote" == *COPPER_HEALTH_* ]]; then
  while read -r host; do
    grep -qxF "$host" {self._q(self.unhealthy)} 2>/dev/null && continue
    printf '%s: COPPER_HEALTH_OK\\n' "$host"
  done < "$4"
  exit 0
fi
if [[ "$remote" == *COPPER_%s* ]]; then
  if [[ -e {self._q(self.malformed_probe)} ]]; then
    printf 'node-a: COPPER_BROKEN mount=ok\\n'
    exit 0
  fi
  rc=0
  while read -r host; do
    if FAKE_HOST="$host" /bin/bash -c "$remote" >/tmp/copper-probe.$$ 2>&1; then
      printf '%s: %s\\n' "$host" "$(cat /tmp/copper-probe.$$)"
    else
      rc=1; printf '%s: %s\\n' "$host" "$(cat /tmp/copper-probe.$$)"
    fi
  done < "$4"
  rm -f /tmp/copper-probe.$$
  exit "$rc"
fi
if [[ -e {self._q(self.fail_launch)} && "$remote" == *cu_fuse* ]]; then
  exit 42
fi
if [[ "$remote" == *cu_fuse_membership* ]]; then
  while read -r host; do
    printf '%s: %s\\n' "$host" "$(FAKE_HOST="$host" /bin/bash -c "$remote" 2>&1)"
  done < "$4"
  exit 0
fi
exec env -i HOME="$HOME" USER="$USER" /bin/bash -c "$remote"
""",
        )
        self._write_executable(
            self.fakebin / "numactl",
            """#!/bin/bash
set -u
shift
exec "$@"
""",
        )
        self._write_executable(
            self.fakebin / "fusermount3",
            f"""#!/bin/bash
rm -f {self._q(self.mount_marker)}
""",
        )
        self._write_executable(
            self.fakebin / "mountpoint",
            f"""#!/bin/bash
[[ "$1" == "-q" ]] && shift
[[ "$1" == {self._q(self.mount)} && -e {self._q(self.mount_marker)} ]]
""",
        )
        self._write_executable(
            self.build / "cu_fuse_probe",
            f"""#!/bin/bash
grep -qxF "$4" {self._q(self.dead_daemons)} 2>/dev/null && exit 1
exit 0
""",
        )
        self._write_executable(
            self.fakebin / "stat",
            f"""#!/bin/bash
grep -qxF "${{FAKE_HOST:-node-a}}" {self._q(self.stuck_path)} 2>/dev/null && exit 1
exec /usr/bin/stat "$@"
""",
        )
        self._write_executable(
            self.fakebin / "hostname",
            """#!/bin/bash
echo "${FAKE_HOST:-node-a}"
""",
        )
        self._write_executable(
            self.build / "cu_fuse_membership",
            f"""#!/bin/bash
grep -qxF "$4" {self._q(self.reject_membership)} 2>/dev/null && {{ echo "COPPER_MEMBERSHIP_FAIL status=-1 timeout"; exit 1; }}
printf '%s\\n' "$*" >> {self._q(self.membership_log)}
cp "$3" {self._q(self.membership_book)}
echo "COPPER_MEMBERSHIP_OK status=0 members=$(wc -l < "$3") epoch=$5"
""",
        )
        self._write_executable(
            self.build / "cu_fuse",
            f"""#!/bin/bash
printf 'PATH=%s\\nLD_LIBRARY_PATH=%s\\nFI_PROVIDER=%s\\nMARGO_CONFIG=%s\\nCOPPER_ROOT=%s\\n' \\
  "$PATH" "${{LD_LIBRARY_PATH-}}" "${{FI_PROVIDER-}}" "${{MARGO_CONFIG-}}" "${{COPPER_ROOT-}}" \\
  > {self._q(self.runtime_capture)}
[[ "${{LD_LIBRARY_PATH-}}" == {self._q(str(self.work / 'runtime libs'))} ]] || exit 86
[[ ":$PATH:" == *{self._q(':' + str(self.fakebin) + ':')}* ]] || exit 87
if [[ ! -e {self._q(self.no_mount)} ]]; then
  printf 'cu_fuse %s fuse.cu_fuse rw 0 0\\n' {self._q(str(self.mount).replace(' ', chr(92) + '040'))} > {self._q(self.mount_marker)}
fi
mkdir -p {self._q(self.launch_logs)}
printf 'provider registration completed after 100 us\n' > {self._q(self.launch_logs / 'node-a-output.log')}
printf 'provider registration completed after 300 us\n' > {self._q(self.launch_logs / 'node-b-output.log')}
python3 - "$@" <<'RECORDS'
import json, os, pathlib, sys
nf = sys.argv[sys.argv.index('-nf') + 1] if '-nf' in sys.argv else None
hosts = pathlib.Path(nf).read_text().split() if nf else ['node-a', 'node-b']
for host in hosts:
    record = dict(schema_version=1, host=host, job_id=os.environ['COPPER_JOB_ID'],
                  run_id=os.environ['COPPER_RUN_ID'], daemon_generation=os.environ['COPPER_DAEMON_GENERATION'],
                  pid=os.getpid(), uid=os.getuid(), user='tester', starttime=123,
                  boot_id='test-boot', exe='/test/cu_fuse', mount={str(self.mount)!r},
                  mount_identity=dict(mount_id=42, fstype='fuse.cu_fuse', source='cu_fuse'))
    p = pathlib.Path(os.environ['COPPER_DAEMON_IDENTITY_DIR'])/(host+'.json')
    p.write_text(json.dumps(record)); p.chmod(0o600)
RECORDS
""",
        )

    def tearDown(self):
        self.tempdir.cleanup()

    @staticmethod
    def _q(path):
        import shlex

        return shlex.quote(str(path))

    @staticmethod
    def _write_executable(path, content):
        path.write_text(textwrap.dedent(content))
        path.chmod(0o755)

    def run_launcher(self, *extra):
        env = os.environ.copy()
        env.update(
            {
                "COPPER_ROOT": str(self.copper_root),
                "PBS_JOBID": "123.server",
                "PBS_NODEFILE": str(self.nodefile),
                "USER": "tester",
                "PATH": f"{self.fakebin}:{env['PATH']}",
                "LD_LIBRARY_PATH": str(self.work / "runtime libs"),
                "FI_PROVIDER": "cxi;safe value",
                "MARGO_CONFIG": "value with spaces;$(false)",
                "COPPER_RECHECK_TIMEOUT": "2",
                "COPPER_MOUNT_TABLE": str(self.mount_marker),
            }
        )
        return subprocess.run(
            [
                "bash",
                str(LAUNCHER),
                "-s",
                "0",
                "-d",
                str(self.work / "logs"),
                "-v",
                str(self.mount),
                "-R",
                "1",
                "-B",
                "0",
                *extra,
            ],
            env=env,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=20,
        )

    def test_ready_launch_publishes_private_exact_job_manifest(self):
        result = self.run_launcher()
        self.assertEqual(result.returncode, 0, result.stdout)
        manifest = self.work / 'logs' / '123' / 'daemon-identity.json'
        self.assertTrue(manifest.exists(), 'ready launch did not publish daemon identities')
        data = json.loads(manifest.read_text())
        self.assertEqual(data['job_id'], '123.server')
        self.assertEqual(data['expected_hosts'], ['node-a', 'node-b'])
        self.assertEqual(set(data['nodes']), {'node-a', 'node-b'})
        self.assertEqual(manifest.stat().st_mode & 0o777, 0o600)
        summary = json.loads((manifest.parent / 'startup-summary.json').read_text())
        self.assertEqual(summary['run_id'], data['run_id'])
        self.assertEqual(summary['daemon_generation'], data['daemon_generation'])

    def test_launch_directory_is_private(self):
        result = self.run_launcher()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual((self.work / 'logs' / '123').stat().st_mode & 0o777, 0o700)

    def test_missing_daemon_record_fails_closed_after_ready_probe(self):
        daemon = self.build / 'cu_fuse'
        daemon.write_text(daemon.read_text().replace("for host in hosts:", "for host in hosts[:1]:"))
        result = self.run_launcher()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn('daemon identity collection failed', result.stdout)
        self.assertFalse((self.work / 'logs' / '123' / 'daemon-identity.json').exists())

    def test_runtime_environment_is_serialized_for_remote_rank(self):
        result = self.run_launcher()
        self.assertEqual(result.returncode, 0, result.stdout)
        captured = self.runtime_capture.read_text()
        self.assertIn(f"PATH={self.fakebin}:", captured)
        self.assertIn(f"LD_LIBRARY_PATH={self.work / 'runtime libs'}", captured)
        self.assertIn("FI_PROVIDER=cxi;safe value", captured)
        self.assertIn("MARGO_CONFIG=value with spaces;$(false)", captured)
        self.assertIn(f"COPPER_ROOT={self.copper_root}", captured)

    def test_any_rank_startup_failure_fails_launch(self):
        self.fail_launch.touch()
        result = self.run_launcher()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("rank startup failed", result.stdout)

    def test_missing_mount_after_successful_rank_command_fails_launch(self):
        self.no_mount.touch()
        result = self.run_launcher()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("mount verification failed", result.stdout)

    def test_auto_trees_and_atomic_startup_summary(self):
        result = self.run_launcher("-T", "auto", "-p", str(self.mount))
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("preflight: nodes=2 trees=1 segment_size=2 depth=1", result.stdout)
        summary = json.loads((self.work / "logs" / "123" / "startup-summary.json").read_text())
        self.assertEqual(summary["status"], "ready")
        self.assertEqual(summary["trees"], 1)
        self.assertEqual(summary["expected_nodes"], 2)
        self.assertEqual(summary["probe_path"], str(self.mount))
        self.assertEqual(summary["address_book"]["mode"], "facility")
        self.assertEqual(len(summary["address_book"]["sha256"]), 64)
        self.assertEqual(summary["registration_quantiles_us"]["p50"], 100)
        self.assertEqual(summary["registration_quantiles_us"]["max"], 300)
        self.assertEqual(summary["phase_failure_hosts"]["readiness"], [])
        self.assertEqual(summary["counts"]["expected"], 2)
        self.assertEqual(summary["counts"]["launched"], 2)
        self.assertEqual(summary["counts"]["mounted"], 2)
        self.assertEqual(summary["counts"]["registered"], 2)
        self.assertEqual(summary["counts"]["rpc_ready"], 2)
        self.assertEqual(summary["provenance"]["binary"], str(self.build / "cu_fuse"))
        self.assertEqual(len(summary["provenance"]["binary_sha256"]), 64)

    def test_malformed_address_book_fails_before_rank_launch(self):
        (self.build / "alcf_aurora_copper_addressbook.txt").write_text("node-a cxi://node-a\ninvalid-line\n")
        result = self.run_launcher()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("address book validation failed", result.stdout)
        self.assertNotIn("cu_fuse", self.clush_log.read_text())

    def test_malformed_readiness_output_fails_closed(self):
        self.malformed_probe.touch()
        result = self.run_launcher()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("readiness barrier failed", result.stdout)

    def test_bounded_recovery_hook_receives_only_failed_hosts_and_recovers(self):
        self.no_mount.touch()
        hook = self.work / "recover"
        self._write_executable(
            hook,
            f"""#!/bin/bash
set -eu
cp "$1" {self._q(self.recovery_hosts)}
test "$2" = 1
rm -f {self._q(self.no_mount)}
printf 'cu_fuse %s fuse.cu_fuse rw 0 0\\n' {self._q(str(self.mount).replace(' ', chr(92) + '040'))} > {self._q(self.mount_marker)}
touch {self._q(self.recovery_ran)}
""",
        )
        result = self.run_launcher("-H", str(hook), "-K", "1")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertTrue(self.recovery_ran.exists())
        self.assertEqual(self.recovery_hosts.read_text().splitlines(), ["node-a", "node-b"])
        summary = json.loads((self.work / "logs" / "123" / "startup-summary.json").read_text())
        self.assertEqual(summary["recovery_attempts"], 1)
        self.assertEqual(summary["status"], "ready")

    def test_recovery_is_disabled_by_default(self):
        self.no_mount.touch()
        hook = self.work / "recover"
        self._write_executable(hook, f"#!/bin/bash\ntouch {self._q(self.recovery_ran)}\n")
        result = self.run_launcher("-H", str(hook))
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("recovery disabled", result.stdout)
        self.assertFalse(self.recovery_ran.exists())

    def test_every_launcher_clush_call_uses_raised_fanout(self):
        result = self.run_launcher()
        self.assertEqual(result.returncode, 0, result.stdout)
        calls = [c for c in self.clush_log.read_text().splitlines() if "--hostfile" in c]
        self.assertTrue(calls)
        self.assertTrue(all(c.startswith("-f 256 --hostfile") for c in calls), calls)

    def test_category_and_timeout_options_reach_cu_fuse(self):
        result = self.run_launcher("-L", "5", "-O", "1", "-X", "9000", "-Y", "8000")
        self.assertEqual(result.returncode, 0, result.stdout)
        clush = self.clush_log.read_text()
        self.assertIn("-startup_log_level 5", clush)
        self.assertIn("-operation_log_level 1", clush)
        self.assertIn("-engine_startup_timeout_ms 9000", clush)
        self.assertIn("-parent_ready_timeout_ms 8000", clush)

    def test_cache_limit_and_rdma_threshold_default_to_cu_fuse(self):
        result = self.run_launcher()
        self.assertEqual(result.returncode, 0, result.stdout)
        clush = self.clush_log.read_text()
        self.assertNotIn("-max_cacheable_byte_size", clush)
        self.assertNotIn("-rdma_threshold_bytes", clush)

    def test_cache_limit_and_rdma_threshold_reach_cu_fuse(self):
        result = self.run_launcher("-M", "10485760", "-Q", "0")
        self.assertEqual(result.returncode, 0, result.stdout)
        clush = self.clush_log.read_text()
        self.assertIn("-max_cacheable_byte_size 10485760", clush)
        self.assertIn("-rdma_threshold_bytes 0", clush)

    def test_bare_cxi_endpoint_is_pinned_to_cxi0(self):
        for value in (None, "cxi", "cxi0"):
            self.clush_log.unlink(missing_ok=True)
            result = self.run_launcher(*(() if value is None else ("-n", value)))
            self.assertEqual(result.returncode, 0, result.stdout)
            self.assertIn("-net_type cxi://cxi0", self.clush_log.read_text())

    def test_discovery_uses_pals_mpiexec_not_mpirun(self):
        # Executed: discover mode must launch one discovery rank per healthy node
        # through PALS mpiexec (never mpirun) and select the cxi0 column.
        log = self.work / "mpiexec.log"
        self._write_executable(self.fakebin / "mpirun", "#!/bin/bash\nexit 99\n")
        self._write_executable(
            self.fakebin / "mpiexec",
            f"""#!/bin/bash
printf '%s\\n' "$@" > {self._q(log)}
printf 'host | cxi0 | cxi1\\n'
printf 'node-a | cxi://disc-a | x\\n'
printf 'node-b | cxi://disc-b | x\\n'
""",
        )
        self._write_executable(self.build / "list_cxi_hsn_thallium", "#!/bin/bash\nexit 0\n")
        result = self.run_launcher("-a", "discover")
        self.assertEqual(result.returncode, 0, result.stdout)
        args = log.read_text().splitlines()
        self.assertEqual(args[:4], ["-n", "2", "-ppn", "1"])
        self.assertEqual(args[-1], str(self.build / "list_cxi_hsn_thallium"))
        book = (self.launch_logs / "copper_address_book.txt").read_text()
        self.assertEqual(book, "node-a cxi://disc-a\nnode-b cxi://disc-b\n")

    def test_failed_rank_launch_cleans_up_daemons_and_mounts(self):
        self.fail_launch.touch()
        result = self.run_launcher()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("cleaning up failed launch", result.stdout)
        self.assertRegex(self.clush_log.read_text(), r"fusermount3\\+ -u\\+ -z")

    def test_failed_readiness_cleans_up_daemons_and_mounts(self):
        self.no_mount.touch()
        result = self.run_launcher()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("cleaning up failed launch", result.stdout)
        self.assertIn("COPPER_CLEANUP_OK", result.stdout)

    def test_unhealthy_node_is_reported_and_excluded_from_tree(self):
        self.nodefile.write_text("node-a\nnode-b\nnode-c\n")
        (self.build / "alcf_aurora_copper_addressbook.txt").write_text(
            "node-a cxi://node-a\nnode-b cxi://node-b\nnode-c cxi://node-c\n"
        )
        self.unhealthy.write_text("node-b\n")
        result = self.run_launcher()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("NODE_FAILURE at start: 1 of 3 allocated node(s)", result.stdout)
        identity = json.loads((self.work / "logs" / "123" / "daemon-identity.json").read_text())
        self.assertEqual(identity["expected_hosts"], ["node-a", "node-c"])
        self.assertIn("excluded from the tree: node-b", result.stdout)
        self.assertIn("starting Copper on 2 of 3 allocated node(s)", result.stdout)
        logs = self.work / "logs" / "123" / "logs"
        self.assertEqual((logs / "node_file.txt").read_text().split(), ["node-a", "node-c"])
        self.assertEqual((logs / "excluded-unhealthy-hosts.txt").read_text().split(), ["node-b"])
        book = (logs / "copper_address_book.txt").read_text()
        self.assertNotIn("node-b", book)
        self.assertEqual(book.split()[::2], ["node-a", "node-c"])
        launch = [c for c in self.clush_log.read_text().splitlines() if " -tpath / -vpath " in c]
        self.assertTrue(launch, launch)
        self._assert_launch_targets(launch[0], ["node-a", "node-c"])
        self.assertIn("-health_check_interval_s 120", launch[0])

    def _assert_launch_targets(self, line, hosts):
        # Aurora: clush targets the filtered hostfile (contents checked above).
        self.assertIn("--hostfile", line)
        self.assertIn("node_file.txt", line)

    def test_no_healthy_nodes_fails_before_launch(self):
        self.unhealthy.write_text("node-a\nnode-b\n")
        result = self.run_launcher()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("only 0 healthy node(s)", result.stdout)
        self.assertNotIn(" -tpath / -vpath ", self.clush_log.read_text())

    def test_prefilter_can_be_disabled_and_interval_tuned(self):
        self.unhealthy.write_text("node-b\n")
        result = self.run_launcher("-U", "0", "-C", "30")
        self.assertNotIn("NODE_FAILURE at start", result.stdout)
        self.assertNotIn("COPPER_HEALTH_", self.clush_log.read_text())
        self.assertIn("-health_check_interval_s 30", self.clush_log.read_text())

    def _three_nodes_one_dies_at_startup(self):
        # 9214016 shape: node-b passed the prefilter, its daemon then vanished during
        # startup (no process, no RPC answer) while its mount stayed behind.
        self.nodefile.write_text("node-a\nnode-b\nnode-c\n")
        (self.build / "alcf_aurora_copper_addressbook.txt").write_text(
            "node-a cxi://node-a\nnode-b cxi://node-b\nnode-c cxi://node-c\n"
        )
        self.dead_daemons.write_text("node-b\n")

    def test_daemon_dead_at_startup_is_dropped_and_launch_proceeds(self):
        self._three_nodes_one_dies_at_startup()
        result = self.run_launcher("-R", "30")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("daemon gone on node-b", result.stdout)
        self.assertIn(
            "NODE_FAILURE at startup: 1 of 3 daemon(s) never became ready and are dropped from the tree: node-b [daemon_gone: no cu_fuse process",
            result.stdout,
        )
        self.assertIn("membership epoch 1 applied on 2/2 survivor(s)", result.stdout)
        self.assertIn(
            "proceeding with 2 of 3 launched node(s) after dropping 1 at startup (membership epoch 1)", result.stdout
        )
        # the survivors got the startup address book minus node-b, original order, epoch 1
        self.assertEqual(self.membership_book.read_text().split()[::2], ["node-a", "node-c"])
        pushes = self.membership_log.read_text().splitlines()
        self.assertEqual(len(pushes), 2)
        self.assertTrue(all(p.split()[1] == "0" and p.split()[-1] == "1" for p in pushes), pushes)
        self.assertEqual(sorted(p.split()[3] for p in pushes), ["node-a", "node-c"])
        logs = self.work / "logs" / "123" / "logs"
        self.assertEqual((logs / "node_file.txt").read_text().split(), ["node-a", "node-c"])
        self.assertEqual((logs / "node_file-initial.txt").read_text().split(), ["node-a", "node-b", "node-c"])
        self.assertEqual((logs / "dropped-at-startup-hosts.txt").read_text().split(), ["node-b"])
        self.assertIn("COPPER_CLEANUP_OK", (logs / "dropped-host-cleanup.txt").read_text())
        identity = json.loads((self.work / "logs" / "123" / "daemon-identity.json").read_text())
        self.assertEqual(identity["expected_hosts"], ["node-a", "node-c"])
        summary = json.loads((self.work / "logs" / "123" / "startup-summary.json").read_text())
        self.assertEqual(summary["status"], "ready")
        self.assertEqual(summary["dropped_at_startup"], ["node-b"])
        self.assertEqual(summary["membership_epoch"], 1)
        self.assertEqual(summary["counts"]["launched"], 3)
        self.assertEqual(summary["expected_nodes"], 2)
        # did not wait out the readiness timeout
        self.assertNotIn("readiness attempt=5 ", result.stdout)

    def test_drop_can_be_disabled(self):
        self._three_nodes_one_dies_at_startup()
        result = self.run_launcher("-D", "0")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertNotIn("NODE_FAILURE at startup", result.stdout)
        self.assertIn("readiness barrier failed", result.stdout)
        self.assertFalse(self.membership_log.exists())

    def test_drop_respects_minimum_healthy_nodes(self):
        self._three_nodes_one_dies_at_startup()
        result = self.run_launcher("-W", "3")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("only 2 ready node(s) after dropping 1; need at least 3 (-W)", result.stdout)
        self.assertIn("cleaning up failed launch on all nodes", result.stdout)
        self.assertFalse(self.membership_log.exists())

    def test_failed_membership_push_fails_closed(self):
        self._three_nodes_one_dies_at_startup()
        self._write_executable(
            self.build / "cu_fuse_membership",
            "#!/bin/bash\necho 'COPPER_MEMBERSHIP_FAIL status=-1 unreachable'\nexit 1\n",
        )
        result = self.run_launcher()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("membership update did not reach every survivor; launch fails closed", result.stdout)

    def test_missing_membership_tool_fails_closed(self):
        self._three_nodes_one_dies_at_startup()
        (self.build / "cu_fuse_membership").unlink()
        result = self.run_launcher()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("cannot drop not-ready node(s): membership tool missing", result.stdout)

    def _five_nodes(self):
        hosts = ["node-a", "node-b", "node-c", "node-d", "node-e"]
        self.nodefile.write_text("\n".join(hosts) + "\n")
        (self.build / "alcf_aurora_copper_addressbook.txt").write_text("".join(f"{h} cxi://{h}\n" for h in hosts))

    def test_two_unexplained_deaths_are_both_dropped(self):
        # 9225544 shape: the planned victim plus a second daemon that died on its own.
        self._five_nodes()
        self.dead_daemons.write_text("node-b\nnode-d\n")
        result = self.run_launcher("-R", "30")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("NODE_FAILURE at startup: 2 of 5 daemon(s) never became ready", result.stdout)
        self.assertIn("node-b [daemon_gone", result.stdout)
        self.assertIn("node-d [daemon_gone", result.stdout)
        self.assertIn("membership epoch 1 applied on 3/3 survivor(s)", result.stdout)
        self.assertIn(
            "proceeding with 3 of 5 launched node(s) after dropping 2 at startup (membership epoch 1)", result.stdout
        )
        self.assertEqual(self.membership_book.read_text().split()[::2], ["node-a", "node-c", "node-e"])

    def test_host_still_unready_on_rebuilt_tree_is_dropped_next_round(self):
        # node-c answers RPC but never resolves the path: excused once as a possible
        # victim of dead node-b, then dropped on the rebuilt tree (epoch 2).
        self._five_nodes()
        self.dead_daemons.write_text("node-b\n")
        self.stuck_path.write_text("node-c\n")
        result = self.run_launcher("-R", "30", "-p", str(self.probe_file))
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn(
            "NODE_FAILURE at startup: 1 of 5 daemon(s) never became ready and are dropped from the tree: node-b",
            result.stdout,
        )
        self.assertIn(
            "NODE_FAILURE after rebuild (epoch 1): 1 of 4 daemon(s) never became ready and are dropped from the tree: node-c [not ready",
            result.stdout,
        )
        self.assertIn("membership epoch 2 applied on 3/3 survivor(s)", result.stdout)
        self.assertIn(
            "proceeding with 3 of 5 launched node(s) after dropping 2 at startup (membership epoch 2)", result.stdout
        )
        self.assertEqual(self.membership_book.read_text().split()[::2], ["node-a", "node-d", "node-e"])
        logs = self.work / "logs" / "123" / "logs"
        self.assertEqual((logs / "dropped-at-startup-hosts.txt").read_text().split(), ["node-b", "node-c"])
        summary = json.loads((self.work / "logs" / "123" / "startup-summary.json").read_text())
        self.assertEqual((summary["membership_epoch"], summary["expected_nodes"]), (2, 3))

    def test_unexplained_unready_host_without_dead_ancestor_is_dropped(self):
        self._five_nodes()
        self.stuck_path.write_text("node-e\n")
        result = self.run_launcher("-R", "2", "-p", str(self.probe_file))
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn(
            "NODE_FAILURE at startup: 1 of 5 daemon(s) never became ready and are dropped from the tree: node-e [not ready",
            result.stdout,
        )
        self.assertIn(
            "proceeding with 4 of 5 launched node(s) after dropping 1 at startup (membership epoch 1)", result.stdout
        )

    def test_survivor_rejecting_membership_is_dropped_and_epoch_repushed(self):
        self._five_nodes()
        self.dead_daemons.write_text("node-b\n")
        self.reject_membership.write_text("node-d\n")
        result = self.run_launcher("-R", "30")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("membership epoch 1 applied on 3/4 survivor(s)", result.stdout)
        self.assertIn(
            "NODE_FAILURE at membership epoch 1: 1 of 4 daemon(s) never became ready and are dropped from the tree: node-d [membership update not accepted]",
            result.stdout,
        )
        self.assertIn("membership epoch 2 applied on 3/3 survivor(s)", result.stdout)
        self.assertIn(
            "proceeding with 3 of 5 launched node(s) after dropping 2 at startup (membership epoch 2)", result.stdout
        )
        self.assertEqual(self.membership_book.read_text().split()[::2], ["node-a", "node-c", "node-e"])


if __name__ == "__main__":
    unittest.main()
