Node Failures and Hung Daemons
==============================

On large allocations a few nodes are often unhealthy: a ``cu_fuse`` daemon
hangs inside CXI endpoint setup, crashes during Mercury initialization, or a
node stops answering ``ssh``. Before this feature one such node failed the
whole launch, and a parent that died during the job left its subtree waiting
on RPCs. Copper now continues on the healthy nodes in three stages. All three
are on by default.

Stage 1: Healthy-Node Prefilter (launch)
----------------------------------------

Before any daemon starts, the launcher health-checks every allocated node with
a bounded ``clush`` probe (``health_probe_timeout_s``, 30 s). Nodes that fail
are reported as ``NODE_FAILURE`` and excluded, and Copper starts on the rest.

- ``-U 1`` (default) enables it, ``-U 0`` launches on every allocated node.
- ``-W <n>`` is the minimum number of healthy nodes; the launch exits 1 below it.
- Excluded hosts: ``logs/excluded-unhealthy-hosts.txt``.

Stage 2: Hang Detection and Startup Drop (Aurora launcher)
----------------------------------------------------------

The readiness barrier (``copper-scale-check``) classifies every host that is
not ready yet. Slow hosts keep being polled until the ``-R`` deadline. A host
leaves the tree when it is:

``startup_failure``
   its startup journal records a failed phase;
``daemon_gone``
   no ``cu_fuse`` process and no RPC answer on two sweeps (the reason names the
   fatal signal if the daemon recorded one);
``hung``
   the process is alive but has not answered the readiness RPC for
   ``-G <seconds>`` (default 120);
``no_answer``
   no result at all on two sweeps (the host or its ``ssh`` is hung).

The launcher then stops anything left on those hosts and lazily detaches their
mounts, pushes the next membership epoch (the startup address book minus the
dropped hosts, original order) to every survivor with ``cu_fuse_membership``
so they all rebuild the same tree, and re-runs readiness on the survivors.
Round 1 drops only hosts with their own fault; a host that answers RPC but
cannot read the probe path is only a victim of a dead ancestor and is
re-checked on the rebuilt tree. From round 2 on every host still not ready is
dropped. At most 4 rounds run, and never below ``-W`` survivors.

- ``-D 1`` (default) enables dropping, ``-D 0`` makes any not-ready daemon fail
  the launch.
- ``-G 0`` never declares a daemon hung (it is then only dropped at the ``-R``
  deadline).
- A probe helper that cannot run (exit 126/127) is reported as
  ``rpc=helper_broken`` and fails closed: no healthy node is ever dropped
  because the checker itself is broken.
- Outputs: ``logs/dropped-at-startup-hosts.txt``,
  ``logs/dropped-host-cleanup.txt``, ``logs/node_file-initial.txt`` (the
  original list) and ``logs/node_file.txt`` rewritten to the survivors. Use the
  rewritten ``node_file.txt`` as the workload hostfile.

Stage 3: Tree Rebuild While Running (daemon)
--------------------------------------------

Every forwarded RPC is timed. If a parent does not answer within
``-forward_stall_probe_ms`` (default 15000) it is probed with
``-health_probe_timeout_ms`` (default 5000); a dead parent is logged as
``NODE_FAILURE node=<host> addr=<addr> detected_by=<...>``, the node rebuilds
its tree view from the remaining healthy nodes and retries the next ancestor.
When no ancestor is left the node reads the backing filesystem directly
(``-failover_direct_storage 1``, default) or replies ``-EIO`` (``0``). A
forward is abandoned after ``-forward_rpc_timeout_ms`` (default 300000).

In the background each daemon probes its ancestors every
``-health_check_interval_s`` seconds (launcher ``-C``, default 120, 0 = off)
and marks one dead after ``-health_fail_threshold`` misses (default 2), so a
failure is usually found before a workload request hits it.

``-tree_rebuild 0`` disables runtime rebuild. Views are versioned by epoch and
every node computes the same tree from the same healthy set; with no failures
the layout is identical to the original ``NodeTree`` (unit-tested for
N = 1..2048, T = 1..16).

Shutdown
--------

``stop_copper_aurora.sh`` records hosts that the daemons reported dead as
``failed_before_stop``; they do not fail the stop of the survivors.

Usage
-----

.. code-block:: bash

   # defaults: prefilter on, hang timeout 120 s, drop and continue
   launch_copper_aurora.sh -d "${LOGDIR}" -v "${MY_COPPER_MOUNT}"

   # need at least 1000 ready nodes, declare a daemon hung after 60 s
   launch_copper_aurora.sh -W 1000 -G 60 -d "${LOGDIR}" -v "${MY_COPPER_MOUNT}"

   # strict: any daemon that is not ready fails the launch
   launch_copper_aurora.sh -D 0 -d "${LOGDIR}" -v "${MY_COPPER_MOUNT}"

   # run the workload only where Copper is mounted
   mpiexec --hostfile "${LOGDIR}/${PBS_JOBID%%.*}/logs/node_file.txt" ...

   # runtime failures
   grep NODE_FAILURE "${LOGDIR}/${PBS_JOBID%%.*}/logs/"*-output.log

The Frontier launcher has the prefilter and health-check options (``-U``,
``-C``, ``-W``); startup drop (``-D``, ``-G``) is Aurora-only.

Validation
----------

- Aurora 16, 512 and 1024 nodes with Copper ``16df0e1``: all readiness and
  workload checks pass (512 nodes: 21 PASS, 0 FAIL).
- Node-failure test ``tests/auxiliary/test5-node-failure/``: prefilter, SIGKILL
  of a parent during the job and health-check detection (Sunspot 4 and 8
  nodes; Aurora scale runs). ``tree_expect.py`` checks that every survivor
  rebuilt the expected tree.
- Unit tests: ``test_tree_view``, ``test_tree_state``, ``test_process_args``,
  ``copper_scale_check`` and ``launch_copper_aurora`` in CTest, each
  mutation-checked.
