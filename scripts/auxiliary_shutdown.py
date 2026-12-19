#!/usr/bin/env python3
"""Fail-closed job-scoped Copper shutdown."""

import argparse
import json
import re
import sys
from pathlib import Path


def _unescape_mountinfo(value):
    """Decode the octal escapes (\\040 etc.) used in /proc/self/mountinfo."""
    return re.sub(r'\\([0-7]{3})', lambda m: chr(int(m[1], 8)), value)


def exact_mount(path, text=None):
    """Read the exact mountpoint, never a containing filesystem."""
    text = Path('/proc/self/mountinfo').read_text() if text is None else text
    found = []
    for line in text.splitlines():
        left, right = line.split(' - ', 1)
        fields, tail = left.split(), right.split()
        if _unescape_mountinfo(fields[4]) == path:
            found.append({'mount_id': int(fields[0]), 'fstype': tail[0], 'source': _unescape_mountinfo(tail[1])})
    if len(found) > 1:
        raise ValueError('stacked mounts are ambiguous')
    return found[0] if found else None


def load_manifest(path, job_id):
    import os
    import stat

    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW)
    with os.fdopen(fd) as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o022:
            raise ValueError('manifest must be a regular file owned by caller, not group/world writable')
        data = json.load(stream)
    hosts = data['expected_hosts']
    if data['schema_version'] != 1 or data['job_id'] != job_id or not job_id:
        raise ValueError('manifest schema or job mismatch')
    if not hosts or len(set(hosts)) != len(hosts) or set(hosts) != set(data['nodes']):
        raise ValueError('manifest host coverage mismatch')
    return data


ESRCH = 3


def _check_process_owner(record, base):
    """pid, user, boot and starttime must name exactly the recorded process."""
    import os
    import pwd

    pid = record['pid']
    if type(pid) is not int or pid <= 1 or pid == os.getpid():
        raise ValueError('unsafe pid')
    if record['uid'] != os.getuid() or record['user'] != pwd.getpwuid(os.getuid()).pw_name:
        raise ValueError('user identity mismatch')
    if record['boot_id'] != Path('/proc/sys/kernel/random/boot_id').read_text().strip():
        raise ValueError('boot identity mismatch')
    if base.stat().st_uid != record['uid']:
        raise ValueError('process owner mismatch')
    fields = (base / 'stat').read_text().rsplit(')', 1)[1].split()
    if int(fields[19]) != record['starttime']:
        raise ValueError('process starttime mismatch')


def _check_process_image(record, base, mount):
    """exe and the -vpath argument must match; an exiting process (no mm) is marked."""
    import os

    try:
        exe = os.readlink(base / 'exe')
    except FileNotFoundError:
        exe = None
    argv = (base / 'cmdline').read_bytes().split(b'\0')
    if exe is None and argv == [b'']:
        record['_exiting'] = True
        return
    if exe != record['exe']:
        raise ValueError('executable mismatch')
    expected = [b'-vpath', os.fsencode(mount)]
    if not any(argv[i : i + 2] == expected for i in range(len(argv) - 1)):
        raise ValueError('process mount argument mismatch')


def _check_mount(record):
    import os

    mount = record['mount']
    if not os.path.isabs(mount) or os.path.normpath(mount) != mount or mount == '/':
        raise ValueError('mount must be an absolute normalized non-root path')
    return mount


def verify_identity(record):
    """Return the exact FUSE mount (or None). Raises on any identity mismatch.

    A process that is already exiting has dropped its mm: /proc/<pid>/exe and
    cmdline are unreadable/empty although the pid is still ours. pid + boot +
    uid + starttime still identify it exactly, so it is reported as exiting
    (record['_exiting'] = True) instead of failing the stop.
    """
    base = Path('/proc') / str(record['pid'])
    _check_process_owner(record, base)
    mount = _check_mount(record)
    _check_process_image(record, base, mount)
    mounted = exact_mount(mount)
    if mounted is not None and mounted != record['mount_identity']:
        raise ValueError('mount identity mismatch')
    if mounted is not None and not mounted['fstype'].startswith('fuse'):
        raise ValueError('refusing non-FUSE mount')
    return mounted


def _unmount(mount, timeout, lazy=False):
    """Run fusermount3; return an error string or None."""
    import subprocess

    try:
        result = subprocess.run(
            ['fusermount3', '-u', *(['-z'] if lazy else []), mount],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            universal_newlines=True,
            timeout=timeout,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        return str(exc)
    return (result.stderr.strip() or 'fusermount3 failed') if result.returncode else None


def _terminate(libc, fd, timeout, kill_wait):
    """SIGTERM, then SIGKILL, through the pidfd. Returns (signals sent, exit wait s or None)."""
    import ctypes
    import select
    import signal
    import time

    signals = []
    poller = select.poll()
    poller.register(fd, select.POLLIN)
    t0 = time.monotonic()
    for sig in (signal.SIGTERM, signal.SIGKILL):
        if poller.poll(0):
            break
        if libc.pidfd_send_signal(fd, int(sig), None, 0) < 0:
            err = ctypes.get_errno()
            if err == ESRCH:  # exited between poll and signal
                break
            raise OSError(err, 'pidfd_send_signal failed')
        signals.append(sig.name)
        # SIGKILL cannot interrupt an uninterruptible kernel wait: daemons
        # that are flushing their logs to Lustre at exit sit in
        # osc_extent_wait (seen in 9214016 cleanup snapshots, one in D
        # state) and finish only when the write completes. Give them
        # kill_wait seconds after SIGKILL instead of the TERM grace.
        wait = timeout if sig == signal.SIGTERM else max(timeout, kill_wait)
        if poller.poll(int(wait * 1000)):
            break
    exited = bool(poller.poll(0))
    return signals, (round(time.monotonic() - t0, 3) if exited else None)


def stop_local(record, timeout, kill_wait=120.0):
    import ctypes
    import os

    try:
        verify_identity(record)
    except FileNotFoundError:
        # The recorded process is already gone (it exited or crashed before
        # stop). Nothing to signal; only the exact recorded mount may remain.
        return finish_without_process(record, timeout)
    # Bind before the final verification; signals cannot hit a recycled PID.
    libc = ctypes.CDLL(None, use_errno=True)
    fd = libc.pidfd_open(record['pid'], 0)
    if fd < 0:
        if ctypes.get_errno() == ESRCH:  # exited after the identity check
            return finish_without_process(record, timeout)
        raise OSError(ctypes.get_errno(), 'pidfd_open failed')
    try:
        # Identity is verified once more AFTER binding the pidfd. From here on
        # the pidfd pins this exact process, so later signals need no
        # re-verification. Re-reading /proc/<pid>/exe there is wrong: an
        # exiting process has already dropped its mm and readlink fails with
        # ENOENT (512-node jobs 9214013/9214014: "No such file or directory:
        # '/proc/<pid>/exe'" on daemons that were in the middle of exiting).
        verify_identity(record)
        exiting = bool(record.pop('_exiting', False))
        signals, exit_wait_s = _terminate(libc, fd, timeout, kill_wait)
        exited = exit_wait_s is not None
        mounted = exact_mount(record['mount'])
        unmount_error = None
        if exited and mounted is not None:
            if mounted != record['mount_identity']:
                raise ValueError('mount changed before unmount')
            unmount_error = _unmount(record['mount'], timeout)
        active = exact_mount(record['mount']) is not None
        return {
            'ok': exited and not active and unmount_error is None,
            'process_exited': exited,
            'mount_active': active,
            'signals': signals,
            'unmount_error': unmount_error,
            'exit_wait_s': exit_wait_s,
            'was_exiting': exiting,
            'directory_removed': False,
        }
    finally:
        os.close(fd)


def finish_without_process(record, timeout):
    mounted = exact_mount(record['mount'])
    unmount_error = None
    if mounted is not None:
        if mounted != record['mount_identity'] or not mounted['fstype'].startswith('fuse'):
            raise ValueError('mount identity mismatch')
        unmount_error = _unmount(record['mount'], timeout, lazy=True)
    active = exact_mount(record['mount']) is not None
    # Still a failure for this host: the daemon died before stop. stop_cluster
    # turns it into failed_before_stop only when daemons reported it dead.
    return {
        'ok': False,
        'error': 'daemon process exited before stop',
        'process_exited': True,
        'already_exited': True,
        'mount_active': active,
        'signals': [],
        'unmount_error': unmount_error,
        'directory_removed': False,
    }


def stop_cluster(data, args):
    """Stop every manifest host concurrently; one validated receipt per host."""
    import os
    from concurrent.futures import ThreadPoolExecutor

    hosts = data['expected_hosts']
    try:
        workers = int(os.environ.get('COPPER_STOP_PARALLELISM', '256'))
    except ValueError:
        workers = 256
    workers = max(1, min(workers, len(hosts)))
    with ThreadPoolExecutor(max_workers=workers) as pool:
        receipts = list(pool.map(lambda host: stop_host(host, args), hosts))
    nodes = dict(zip(hosts, receipts))
    failed = load_failure_reports(Path(args.manifest).absolute().parent)
    # A host that daemons reported dead during the run is expected to be
    # unreachable at stop time: record it as failed_before_stop and do not let
    # it fail the shutdown of the surviving hosts.
    for host, receipt in nodes.items():
        if host in failed and not receipt['ok']:
            receipt['failed_before_stop'] = failed[host]
    ok = all(r['ok'] or 'failed_before_stop' in r for r in nodes.values())
    result = {'job_id': args.job_id, 'ok': ok, 'nodes': nodes}
    if failed:
        result['failed_before_stop'] = sorted(h for h in failed if h in nodes and not nodes[h]['ok'])
        result['reported_node_failures'] = failed
    return result


def load_failure_reports(job_dir):
    """failed host -> first report, from <job>/logs/membership/reports/*.jsonl."""
    failed = {}
    for path in sorted((Path(job_dir) / 'logs' / 'membership' / 'reports').glob('*.jsonl')):
        try:
            lines = path.read_text().splitlines()
        except OSError:
            continue
        for line in lines:
            try:
                r = json.loads(line)
            except ValueError:
                continue
            host = r.get('failed_host')
            if isinstance(host, str) and host:
                prev = failed.get(host)
                if prev is None or r.get('written_at', 0) < prev.get('written_at', 0):
                    failed[host] = {k: r.get(k) for k in ('reporter', 'detected_by', 'reason', 'written_at')}
                failed[host]['reporters'] = sorted(set(failed[host].get('reporters', []) + [r.get('reporter')]))
    return failed


def stop_host(host, args):
    import re
    import subprocess
    import shlex

    receipt = {'host': host, 'job_id': args.job_id, 'ok': False}
    try:
        if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]*', host):
            raise ValueError('invalid host')
        remote = [
            'python3',
            str(Path(__file__).resolve()),
            '--manifest',
            str(Path(args.manifest).absolute()),
            '--job-id',
            args.job_id,
            '--local',
            '--timeout',
            str(args.timeout),
            '--kill-wait',
            str(args.kill_wait),
        ]
        if args.scheduler == 'aurora':
            remote_command = ' '.join(shlex.quote(part) for part in remote)
            command = ['clush', '-w', host, '-N', remote_command]
        elif args.scheduler == 'frontier':
            command = [
                'srun',
                '--overlap',
                '--kill-on-bad-exit=0',
                '-N',
                '1',
                '-n',
                '1',
                '--ntasks-per-node=1',
                '--cpu-bind=none',
                '--nodelist',
                host,
                *remote,
            ]
        else:
            raise ValueError('--scheduler is required for distributed shutdown')
        result = subprocess.run(
            command,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            universal_newlines=True,
            timeout=2 * args.timeout + max(args.timeout, args.kill_wait) + 30,
        )
        received = json.loads(result.stdout)
        if received.get('host') != host or received.get('job_id') != args.job_id:
            raise ValueError('receipt identity mismatch')
        receipt.update(received)
        if result.returncode or received.get('ok') is not True:
            receipt['ok'] = False
            receipt['transport_error'] = result.stderr.strip() or 'remote failure'
    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
        receipt['error'] = str(exc)
    return receipt


def parse_args(argv=None):
    import math
    import os

    parser = argparse.ArgumentParser()
    parser.add_argument('--scheduler', choices=['aurora', 'frontier'])
    parser.add_argument('--manifest')
    parser.add_argument('--job-id')
    parser.add_argument('-d', '--log-dir')
    parser.add_argument('-v', '--mount')
    parser.add_argument('--local', action='store_true')
    parser.add_argument('--timeout', type=float, default=10)
    parser.add_argument(
        '--kill-wait',
        type=float,
        default=120,
        help='seconds to wait for exit after SIGKILL (exit can block on a Lustre flush)',
    )
    args = parser.parse_args(argv)
    args.job_id = args.job_id or os.environ.get('PBS_JOBID' if args.scheduler == 'aurora' else 'SLURM_JOB_ID')
    if not args.job_id:
        parser.error('explicit --job-id or scheduler job identity is required')
    if not args.manifest:
        component = args.job_id.split('.', 1)[0] if args.scheduler == 'aurora' else args.job_id
        if Path(component).name != component or component in ('.', '..'):
            parser.error('unsafe job directory component')
        args.manifest = str(Path(args.log_dir or '~/copper-logs').expanduser() / component / 'daemon-identity.json')
    # Validated after parsing so a bad value yields a JSON receipt, not a usage error.
    args.bounds_error = None
    if not math.isfinite(args.timeout) or args.timeout <= 0 or not math.isfinite(args.kill_wait) or args.kill_wait < 0:
        args.bounds_error = 'timeout must be finite and positive, kill-wait finite and non-negative'
    return args


def main(argv=None):
    import socket

    args = parse_args(argv)
    receipt = {'host': socket.gethostname(), 'job_id': args.job_id, 'ok': False}
    try:
        if args.bounds_error:
            raise ValueError(args.bounds_error)
        data = load_manifest(args.manifest, args.job_id)
        if args.mount and any(record.get('mount') != args.mount for record in data['nodes'].values()):
            raise ValueError('requested mount differs from daemon manifest')
        if not args.local:
            receipt = stop_cluster(data, args)
            print(json.dumps(receipt))
            return 0 if receipt['ok'] else 1
        receipt.update(stop_local(data['nodes'][socket.gethostname()], args.timeout, args.kill_wait))
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as exc:
        receipt['error'] = 'manifest/identity: ' + str(exc)
    print(json.dumps(receipt), file=sys.stdout if args.local else sys.stderr)
    return 0 if receipt['ok'] else 1


if __name__ == '__main__':
    sys.exit(main())
