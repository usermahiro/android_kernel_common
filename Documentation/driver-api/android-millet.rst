.. SPDX-License-Identifier: GPL-2.0

========================
MIUI Millet compatibility
========================

``CONFIG_ANDROID_MILLET`` provides the legacy arm64 Millet transport used by
MIUI/HyperOS Greeze. It is built into the kernel and uses existing C Binder
and signal vendor hooks, plus incoming TCP netfilter hooks. It does not
implement the Rust Binder hooks, memory-pressure notifications, or cgroup
creation/freezing policy. Userspace remains responsible for cgroup thawing.

Wire protocol
=============

The fixed wire definitions live in ``drivers/android/millet/wire.h``. Netlink
protocol 31 is deliberately used: protocol 30 is used by the fingerprint
stack on the target device. Do not change the protocol property to 30.

Each request contains an 80-byte ``millet_userconf`` after the netlink
header. Responses contain a 144-byte ``millet_data`` with its private union
at offset 104. Reserved task-address fields remain zero. Sender/receiver
magic values are 0xabcddcba and 0x12341234, respectively, in requests; the
values are reversed in responses. Requests must have exactly the expected
payload size. Truncated frames, invalid types and bad magic are rejected.

Only messages carrying kernel-authenticated root or system (UID 1000)
credentials are accepted. Loopback requests register the authenticated
netlink port ID, which need not equal the sender's PID. The driver never
uses the caller-controlled ``nlmsg_pid`` as a destination. There is one
registered destination per owner, matching the legacy single-daemon ABI.
The sender must be in the initial network namespace.

Owners 1 through 6 are signal, Binder, Binder status, memory, packet and
handshake. Message types 1, 2 and 3 are loopback, event and kernel command.
Binder status replies use the registered Binder socket (owner 2);
handshake replies use the signal socket (owner 1). Memory registration is
accepted for compatibility but produces no events.

Packet commands
===============

Commands arrive under owner 5 with message type 3. The private payload
contains signed 32-bit command and UID/PID values.

====  ================================================================
Code  Operation
====  ================================================================
0     No operation
1     Arm one TCP notification for an application UID (64 slots)
2     Remove a monitored UID
3     Clear all lists and disable extended Binder filtering
100   Add a core UID (74 slots); value 111 enables extended filtering
101   Remove a core UID; value 111 disables extended filtering
102   Add a blocked caller PID (10 slots)
103   Remove a blocked caller PID
104   Add a blocked caller app ID (10 slots)
105   Remove a blocked caller app ID
====  ================================================================

Value 111 with command 100 receives the legacy packet acknowledgement
``reportNet(111)``. Commands requiring a value reject nonpositive values.
Full lists reject new entries instead of overwriting existing entries.

Incoming IPv4 and IPv6 TCP packets for a monitored socket UID generate an
advisory event. Every packet is accepted. Only a successful netlink enqueue
consumes the watch; failed enqueue permits a retry on a later packet.
A generation counter prevents an old completion from erasing a concurrent
rearm or restoring a deleted entry. Delivery does not imply that userspace
has already processed the event.

Binder integration
==================

The implementation includes this tree's ``binder_internal.h`` and registers
existing transaction, reply, wait, allocation and registry vendor hooks.
Registry traversal holds Binder's registry mutex and per-process inner
lock. Transaction inspection follows the inner-lock/transaction-lock order.
Callbacks use atomic allocations and nonblocking netlink delivery.

Legacy Binder status queries aggregate synchronous pending work by UID.
The default Binder switch ignores asynchronous work for the busy decision.
As in the legacy implementation, transaction wakeups select application
UIDs above ``frozen_uid_min``, while reply/wait wakeups select system UIDs
at or below it. An allowed synchronous transaction can clear Binder's own
``is_frozen`` bit when the extended policy is enabled; userspace must thaw
the corresponding cgroup. This does not alter Binder access checks.

KMI and configuration
=====================

No existing kernel structure, function signature, exported symbol, symbol
list or OEM/vendor storage slot is changed. All driver symbols are private
to the built-in implementation and none are exported to modules. The GKI
configuration adds only ``CONFIG_ANDROID_MILLET=y``. KMI reserve options,
module versioning and the other existing GKI settings must be preserved.

This source-level design does not replace the official ABI check. Before
shipping an image, build with the matching Android 16/6.12 GKI toolchain and
run the repository's ``kernel_aarch64_abi`` target against the maintained
``gki/aarch64/abi.stg`` and symbol lists. Do not regenerate the ABI baseline
to hide an incompatibility. Rebuild after any change to Binder or config.

Observability and validation
============================

``/proc/millet/version`` reports ``1``. ``/proc/millet/millet_stat`` reports
registered ports, routes, command rejection and send success/failure counts,
list usage, and whether a Binder open has exposed the registry. Both files
are read-only. Malformed traffic is counted without per-message logging.

Parameters are under ``/sys/module/millet_core/parameters``:
``enabled`` (boot-only, default true), ``frozen_uid_min`` (10000),
``binder_warn_ahead_space`` (131072), ``millet_binder_switch`` (true), and
``millet_freeze_switch`` (0). The last parameter preserves the legacy
userspace setting; it does not independently freeze or thaw tasks.
``millet_core.enabled=0`` on the kernel command line disables initialization.

``CONFIG_ANDROID_MILLET_KUNIT_TEST=y`` with ``CONFIG_KUNIT=y`` enables the
``android-millet`` suite. It checks frame validation, credential rejection,
ABI sizes/routing, failed packet delivery, rearming and deletion races.
Tests use private state and do not register live daemon endpoints.

Runtime validation requires booting the rebuilt kernel. Confirm protocol
31 opens, monitor registration and handshake succeed, and the monitor
survives multiple previous restart intervals. Then exercise frozen-app
Binder IPC/status, TCP wakeup, signal wakeup and repeated freeze/thaw.
Check send-failure counters and kernel warnings/lockdep output, and verify
fingerprint operation on protocol 30. Check the ROM's actual freezer paths
before changing cgroup mounts or enabling cgroup-related properties.

References
==========

The legacy wire ABI and event behavior follow Xiaomi Millet (2020).
The hook integration was adapted from the GPL-2.0 Millet bridge by MIO
compatibility research in `OnePlus15-Port-Script
<https://github.com/yangFenTuoZi/OnePlus15-Port-Script/tree/main/features/oplus_millet_core_bridge>`_.
The original Xiaomi implementation is available in `the MT6785 Millet tree
<https://github.com/Nova-Kernels/kernel_xiaomi_mt6785/tree/a808b0f2de1d432a957b8e1159c935201c7fe0be/drivers/mihw/millet>`_.
