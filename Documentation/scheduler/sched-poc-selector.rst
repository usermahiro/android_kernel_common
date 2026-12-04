.. SPDX-License-Identifier: GPL-2.0

==========================
Piece-Of-Cake CPU selector
==========================

``CONFIG_SCHED_POC_SELECTOR`` enables a GKI adaptation of firelzrd's POC
Selector 3.0.2. It caches idle CPU state in per-LLC bitmaps and uses affinity
filtering, cache locality, idle-core preference and round-robin selection
before the existing fair scheduler's idle search. BORE's task ordering and
preemption policy are preserved.

Eligibility
===========

The selector requires SMP and 64-bit CPUs. An eligible LLC spans at most
64 CPU IDs; sparse numbering is supported within that range. CPU capacity
must be symmetric. On big.LITTLE systems such as MT6789, POC falls back to
the existing capacity-aware scheduler path. Enabling the configuration or
writing ``1`` to its sysctl does not bypass the capacity check, and does not
imply a performance benefit on such hardware.

POC is suspended while a sched_ext scheduler is active, including partial
mode. Its bitmaps are resynchronized when sched_ext hands control back.
Disabled, asymmetric and ineligible paths retain the existing
``select_idle_sibling()`` implementation. Saturated or stale bitmap results
also retry that search. For an eligible POC search that falls back to a busy
target running an RT/DL task, an allowed previous CPU without an RT/DL task
is preferred, following the upstream last-resort policy.

Storage and KMI
===============

Upstream 3.0.2 adds state to ``task_struct``, ``rq`` and
``sched_domain_shared``. This integration keeps all three definitions
unchanged and adds no exported symbols, OEM/vendor-slot use, or ABI-baseline
updates.

A private ``poc_domain`` allocation starts with the original
``sched_domain_shared`` as its first member. Only the allocation size in
``__sdt_alloc()`` is extended. Existing shared-domain reference counting,
RCU publication, deferred domain destruction and ``kfree(shared)`` own the
entire allocation. The prefix remains at offset zero, checked at compile
time. No state is accessed after the original shared object's lifetime.

Idle entry/exit updates one atomic busy bitmap per LLC, and selection marks
the chosen CPU busy before returning. This uses the upstream atomic-bitmap
approach instead of 3.0.2's lazy runqueue/pending-bit aggregation. Idle caches
are hints: selected CPUs are rechecked for task affinity, active CPU state
and current idleness. Hotplug rebuilds geometry in new private allocations;
it does not overwrite metadata in published domains.

The optional learned ``WF_SYNC`` handoff and its preemption changes are
excluded because they require per-task history. The corresponding
``sched_poc_waker_yield`` knob is not exposed. This port does not change fork,
context-switch or task-free paths. The standard scheduler's disabled-path
function signature and body remain intact.

Bit selection uses a portable bounded implementation. ARM64 CTZ uses the
compiler's scalar RBIT/CLZ implementation with an explicit zero guard.
Affinity extraction bounds both loads when a 64-bit window crosses the
last cpumask word. Packed cluster/LLC search applies only to ranges of at
most 32 CPU IDs.

Configuration and controls
==========================

The arm64 GKI defconfig enables ``CONFIG_SCHED_POC_SELECTOR=y``. Runtime
controls are under ``/proc/sys/kernel/``:

==========================  =======  =========================================
Name                        Default  Meaning
==========================  =======  =========================================
sched_poc_selector          1        Enable on eligible systems
sched_poc_smt_fallback      0        Delegate when no idle physical core exists
sched_poc_rr_improved       1        Use scrambled round-robin selection
sched_poc_target_sticky     0        Prefer an idle target SMT sibling
sched_poc_greedy_search     1        Search despite the SMT SIS_UTIL overload gate
sched_poc_count             0        Collect per-level selection counters
==========================  =======  =========================================

Each knob accepts only 0 or 1. Control changes are serialized outside
scheduler spinlocks and use the CPU hotplug read lock when changing static
keys. Re-enabling the master switch resamples idle state. The SIS_UTIL gate
can decline the POC search; this GKI port still permits the standard search.

Observability
=============

``/sys/kernel/poc_selector/status/`` provides:

* ``active``: enabled, symmetric capacity, and all online LLCs eligible.
* ``symmetric_cpucap``: zero on asymmetric-capacity systems.
* ``all_llc_eligible``: all online CPUs have eligible LLC geometry.
* ``version``: ``3.0.2-gki`` to distinguish this adaptation from upstream.

With heterogeneous LLC sizes, eligible LLCs can still use POC while
``all_llc_eligible`` and ``active`` report zero. On MT6789, a zero ``active``
value is expected because of asymmetric capacity.

``hw_accel/`` describes the CTZ, bit-select and population-count paths.
``count/`` exposes approximate per-level selection counters and fallback
counts. With ``kernel.sched_poc_count=1``, these count decisions, not measured
performance gains. Writing ``1`` to ``count/reset`` clears counters; concurrent
selections can occur during reset. There is no learned-waker ``l0w`` counter.

Validation
==========

``CONFIG_SCHED_POC_SELECTOR_KUNIT_TEST=y`` with ``CONFIG_KUNIT=y`` registers
``sched-poc-selector``. Tests cover zero/high bit selection, bounded affinity
windows against a bitwise oracle, round-robin candidate membership and
packed cluster priority. They use private state and never change live
scheduler configuration.

Check both enabled and disabled configurations with the release toolchain.
Compare ABI layouts and run the official GKI ABI target against the existing
``gki/aarch64/abi.stg`` and symbol lists; targeted compilation and layout
checks do not replace the full ABI check. Do not update the baseline to
conceal a difference.

Runtime validation requires booting the rebuilt image. Exercise CPU
hotplug, cpuset/affinity changes, master-switch toggling, sched_ext enable
and disable, and SMT/cluster paths on appropriate hardware. Inspect lockdep
and scheduler warnings. Benchmark on an eligible symmetric system before
claiming a gain; MT6789 exercises the asymmetric fallback instead.

Source
======

Adapted from `firelzrd/poc-selector
<https://github.com/firelzrd/poc-selector>`_, stable
``0001-6.12.74-poc-selector-v3.0.2.patch`` at commit
``03cfb318daa5d87f6dd9bc6ceb3cb4c9ff241934``. Upstream copyright and algorithm
acknowledgements are retained in ``kernel/sched/poc_selector.c``.
