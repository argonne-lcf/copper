import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
HELPER = ROOT / 'scripts/auxiliary_shutdown.py'


class ShutdownTests(unittest.TestCase):
    def test_missing_identity_fails_closed_in_real_entrypoints(self):
        for site in ('aurora', 'frontier'):
            p = subprocess.run(
                [
                    'bash',
                    str(ROOT / f'scripts/stop_copper_{site}.sh'),
                    '--manifest',
                    '/definitely/missing',
                    '--job-id',
                    'test',
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(p.returncode, 0)
            self.assertIn('manifest', p.stderr.lower())
            self.assertNotIn('Stopping Copper Gracefully', p.stdout)

    def test_legacy_options_resolve_manifest_without_discovery(self):
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            env = dict(os.environ, PBS_JOBID='123.server')
            p = subprocess.run(
                ['bash', str(ROOT / 'scripts/stop_copper_aurora.sh'), '-d', td, '-v', '/tmp/expected'],
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(p.returncode, 0)
            self.assertIn(str(Path(td) / '123' / 'daemon-identity.json'), p.stderr)
            self.assertNotIn('unrecognized arguments', p.stderr)

    def test_exact_mount_parser_does_not_confuse_parent_or_escaped_mount(self):
        self.assertTrue(HELPER.exists())
        spec = importlib.util.spec_from_file_location('shutdown', HELPER)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        self.assertTrue(hasattr(mod, 'exact_mount'), 'missing exact mount parser')
        data = '1 0 0:1 / / rw - ext4 /dev/root rw\n2 1 0:2 / /tmp/a\\040b rw - fuse.copper copper rw\n'
        self.assertIsNone(mod.exact_mount('/tmp/a', data))
        self.assertEqual(mod.exact_mount('/tmp/a b', data)['mount_id'], 2)
        self.assertIsNone(mod.exact_mount('/tmp/a b/child', data))

    def test_local_shutdown_targets_only_manifest_identity(self):
        import tempfile
        import socket
        import pwd

        with tempfile.TemporaryDirectory() as td:
            child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)', '-vpath', td])
            other = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])
            try:
                start = int(Path(f'/proc/{child.pid}/stat').read_text().rsplit(')', 1)[1].split()[19])
                record = {
                    'pid': child.pid,
                    'starttime': start,
                    'uid': os.getuid(),
                    'user': pwd.getpwuid(os.getuid()).pw_name,
                    'mount': td,
                    'mount_identity': None,
                    'exe': os.readlink(f'/proc/{child.pid}/exe'),
                    'boot_id': Path('/proc/sys/kernel/random/boot_id').read_text().strip(),
                }
                host = socket.gethostname()
                manifest = {'schema_version': 1, 'job_id': 'test', 'expected_hosts': [host], 'nodes': {host: record}}
                path = Path(td) / 'identity.json'
                path.write_text(json.dumps(manifest))
                path.chmod(0o600)
                command = [
                    sys.executable,
                    str(HELPER),
                    '--manifest',
                    str(path),
                    '--job-id',
                    'test',
                    '--local',
                    '--timeout',
                    '0.2',
                ]
                for bad in (
                    dict(record, starttime=start + 1),
                    dict(record, uid=os.getuid() + 1),
                    dict(record, user='not-the-caller'),
                    dict(record, mount='/different/mount'),
                    dict(record, boot_id='different-boot'),
                    dict(record, exe='/different/exe'),
                ):
                    manifest['nodes'][host] = bad
                    path.write_text(json.dumps(manifest))
                    p = subprocess.run(command, capture_output=True, text=True)
                    self.assertNotEqual(p.returncode, 0)
                    self.assertIsNone(child.poll())
                # Non-root process user and every identity field must agree before any signal.
                manifest['nodes'][host] = record
                path.write_text(json.dumps(manifest))
                p = subprocess.run(command, capture_output=True, text=True)
                self.assertEqual(p.returncode, 0, p.stderr + p.stdout)
                receipt = json.loads(p.stdout)
                self.assertTrue(receipt['ok'])
                self.assertFalse(receipt['mount_active'])
                self.assertTrue(receipt['process_exited'])
                child.wait(timeout=3)
                self.assertIsNone(other.poll())
            finally:
                for process in (child, other):
                    if process.poll() is None:
                        process.kill()
                    process.wait()

    def test_exiting_process_with_unreadable_exe_is_stopped_not_failed(self):
        # 9214013/9214014: daemons in the middle of exiting have no /proc/<pid>/exe;
        # the old per-signal re-verification failed with ENOENT.
        import tempfile
        import pwd
        import importlib.util

        spec = importlib.util.spec_from_file_location('aux', HELPER)
        aux = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(aux)
        with tempfile.TemporaryDirectory() as td:
            child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)', '-vpath', td])
            try:
                start = int(Path(f'/proc/{child.pid}/stat').read_text().rsplit(')', 1)[1].split()[19])
                record = {
                    'pid': child.pid,
                    'starttime': start,
                    'uid': os.getuid(),
                    'user': pwd.getpwuid(os.getuid()).pw_name,
                    'mount': td,
                    'mount_identity': None,
                    'exe': os.readlink(f'/proc/{child.pid}/exe'),
                    'boot_id': Path('/proc/sys/kernel/random/boot_id').read_text().strip(),
                }
                real_readlink, real_read_bytes = os.readlink, Path.read_bytes
                calls = {'n': 0}

                def readlink(p, *a, **k):
                    if str(p) == f'/proc/{child.pid}/exe':
                        calls['n'] += 1
                        if calls['n'] > 1:  # first check sees a live process, later ones an exiting one
                            raise FileNotFoundError(2, 'No such file or directory', str(p))
                    return real_readlink(p, *a, **k)

                def read_bytes(self):
                    if str(self) == f'/proc/{child.pid}/cmdline' and calls['n'] > 1:
                        return b''
                    return real_read_bytes(self)

                os.readlink = readlink
                Path.read_bytes = read_bytes
                try:
                    receipt = aux.stop_local(dict(record), 0.5, kill_wait=2)
                finally:
                    os.readlink = real_readlink
                    Path.read_bytes = real_read_bytes
                self.assertTrue(receipt['ok'], receipt)
                self.assertTrue(receipt['was_exiting'])
                self.assertEqual(receipt['signals'], ['SIGTERM'])
                child.wait(timeout=3)
            finally:
                if child.poll() is None:
                    child.kill()
                child.wait()

    def test_slow_exit_after_sigkill_is_waited_for(self):
        # A daemon blocked in a Lustre flush exits long after SIGKILL; stop must
        # wait kill_wait (not the TERM grace) before reporting process_exited=False.
        # Executed against a fake pidfd: the poll timeouts are recorded.
        import importlib.util
        import types

        spec = importlib.util.spec_from_file_location('aux', HELPER)
        aux = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(aux)
        waits = []

        class FakePoll:
            def register(self, fd, mask):
                pass

            def poll(self, ms):
                waits.append(ms)
                return []

        libc = types.SimpleNamespace(pidfd_send_signal=lambda fd, sig, info, flags: 0)
        import select

        orig = select.poll
        select.poll = FakePoll
        try:
            signals, exit_wait = aux._terminate(libc, 99, 0.5, 7.0)
        finally:
            select.poll = orig
        self.assertEqual(signals, ['SIGTERM', 'SIGKILL'])
        self.assertIsNone(exit_wait)
        self.assertIn(500, waits)  # TERM grace = timeout
        self.assertIn(7000, waits)  # KILL wait = max(timeout, kill_wait)
        args = aux.parse_args(['--job-id', 'j1', '--local', '--manifest', '/x', '--kill-wait', '3'])
        self.assertEqual(args.kill_wait, 3.0)
        self.assertIsNone(args.bounds_error)
        self.assertIsNotNone(aux.parse_args(['--job-id', 'j1', '--manifest', '/x', '--timeout', '0']).bounds_error)

    def test_already_dead_process_is_reported_not_crashed(self):
        import tempfile
        import pwd
        import importlib.util

        spec = importlib.util.spec_from_file_location('aux', HELPER)
        aux = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(aux)
        with tempfile.TemporaryDirectory() as td:
            child = subprocess.Popen([sys.executable, '-c', 'pass'])
            child.wait()
            record = {
                'pid': child.pid,
                'starttime': 1,
                'uid': os.getuid(),
                'user': pwd.getpwuid(os.getuid()).pw_name,
                'mount': td,
                'mount_identity': None,
                'exe': sys.executable,
                'boot_id': Path('/proc/sys/kernel/random/boot_id').read_text().strip(),
            }
            receipt = aux.stop_local(record, 0.2)
            self.assertFalse(receipt['ok'])
            self.assertTrue(receipt['already_exited'])
            self.assertEqual(receipt['signals'], [])

    def test_distributed_transport_failure_has_one_failed_receipt_per_host(self):
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            manifest = Path(td) / 'manifest.json'
            manifest.write_text(
                json.dumps(
                    {
                        'schema_version': 1,
                        'job_id': 'j',
                        'expected_hosts': ['host-a', 'host-b'],
                        'nodes': {'host-a': {}, 'host-b': {}},
                    }
                )
            )
            manifest.chmod(0o600)
            env = dict(os.environ, PATH='/nonexistent')
            for scheduler in ('aurora', 'frontier'):
                p = subprocess.run(
                    [
                        sys.executable,
                        str(HELPER),
                        '--scheduler',
                        scheduler,
                        '--manifest',
                        str(manifest),
                        '--job-id',
                        'j',
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                )
                self.assertNotEqual(p.returncode, 0)
                self.assertTrue(p.stdout, 'must print aggregate receipts')
                result = json.loads(p.stdout)
                self.assertEqual(set(result['nodes']), {'host-a', 'host-b'})
                self.assertTrue(all(not r['ok'] for r in result['nodes'].values()))

    def test_distributed_stop_runs_hosts_concurrently(self):
        import tempfile
        import time

        with tempfile.TemporaryDirectory() as td:
            hosts = [f'host-{i}' for i in range(8)]
            manifest = Path(td) / 'manifest.json'
            manifest.write_text(
                json.dumps(
                    {'schema_version': 1, 'job_id': 'j', 'expected_hosts': hosts, 'nodes': {h: {} for h in hosts}}
                )
            )
            manifest.chmod(0o600)
            fakebin = Path(td) / 'bin'
            fakebin.mkdir()
            clush = fakebin / 'clush'
            clush.write_text('#!/bin/bash\nsleep 1\nprintf \'{"host":"%s","job_id":"j","ok":true}\\n\' "$2"\n')
            clush.chmod(0o755)
            env = dict(os.environ, PATH=f"{fakebin}:{os.environ['PATH']}")
            t = time.monotonic()
            p = subprocess.run(
                [sys.executable, str(HELPER), '--scheduler', 'aurora', '--manifest', str(manifest), '--job-id', 'j'],
                env=env,
                capture_output=True,
                text=True,
            )
            elapsed = time.monotonic() - t
            self.assertEqual(p.returncode, 0, p.stderr + p.stdout)
            result = json.loads(p.stdout)
            self.assertEqual(set(result['nodes']), set(hosts))
            self.assertTrue(all(r['ok'] and r['host'] == h for h, r in result['nodes'].items()))
            self.assertLess(elapsed, 4, 'eight 1 s host stops must overlap, not run serially')

    def test_reported_dead_host_is_failed_before_stop_not_shutdown_failure(self):
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            hosts = ['host-a', 'host-b', 'host-c']
            manifest = Path(td) / 'daemon-identity.json'
            manifest.write_text(
                json.dumps(
                    {'schema_version': 1, 'job_id': 'j', 'expected_hosts': hosts, 'nodes': {h: {} for h in hosts}}
                )
            )
            manifest.chmod(0o600)
            reports = Path(td) / 'logs' / 'membership' / 'reports'
            reports.mkdir(parents=True)
            line = {
                'reporter': 'host-c',
                'failed_host': 'host-b',
                'failed_addr': 'x',
                'detected_by': 'forward',
                'reason': 'timed out',
                'generation': 1,
                'new_parent': 'host-a',
                'written_at': 100,
            }
            (reports / 'host-c-1.jsonl').write_text(json.dumps(line) + '\n')
            fakebin = Path(td) / 'bin'
            fakebin.mkdir()
            clush = fakebin / 'clush'
            clush.write_text(
                '#!/bin/bash\n[ "$2" = host-b ] && { echo unreachable >&2; exit 1; }\n'
                'printf \'{"host":"%s","job_id":"j","ok":true}\\n\' "$2"\n'
            )
            clush.chmod(0o755)
            env = dict(os.environ, PATH=f"{fakebin}:{os.environ['PATH']}")

            def run():
                return subprocess.run(
                    [
                        sys.executable,
                        str(HELPER),
                        '--scheduler',
                        'aurora',
                        '--manifest',
                        str(manifest),
                        '--job-id',
                        'j',
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                )

            p = run()
            self.assertEqual(p.returncode, 0, p.stderr + p.stdout)
            result = json.loads(p.stdout)
            self.assertEqual(result['failed_before_stop'], ['host-b'])
            self.assertEqual(result['nodes']['host-b']['failed_before_stop']['reporters'], ['host-c'])
            self.assertTrue(result['nodes']['host-a']['ok'] and result['nodes']['host-c']['ok'])
            # An unreported unreachable host still fails the shutdown.
            (reports / 'host-c-1.jsonl').unlink()
            p = run()
            self.assertNotEqual(p.returncode, 0)
            self.assertNotIn('failed_before_stop', json.loads(p.stdout))


if __name__ == '__main__':
    unittest.main()
