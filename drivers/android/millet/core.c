// SPDX-License-Identifier: GPL-2.0
/*
 * Legacy MIUI Millet transport. Wire ABI follows Xiaomi Millet (2020) and
 * the GPL-2.0 bridge by MIO compatibility research / OnePlus15-Port-Script.
 * Integration uses existing APIs only; no KMI exports or OEM storage.
 */
#define pr_fmt(fmt) "millet: " fmt

#include <linux/cgroup.h>
#include <linux/freezer.h>
#include <linux/init.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/sched/jobctl.h>
#include <linux/seq_file.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <net/net_namespace.h>

#include "millet.h"
#include "protocol.h"

static bool enabled = true;
static int millet_freeze_switch;
unsigned int frozen_uid_min = MILLET_UID_MIN;
unsigned long binder_warn_ahead_space = 1UL << 17;
bool millet_binder_switch = true;
module_param(enabled, bool, 0444);
MODULE_PARM_DESC(enabled, "Enable the legacy MIUI Millet protocol on netlink 31");
module_param(frozen_uid_min, uint, 0644);
module_param(binder_warn_ahead_space, ulong, 0644);
module_param(millet_binder_switch, bool, 0644);
module_param(millet_freeze_switch, int, 0660);

static struct sock *millet_socket;
static struct proc_dir_entry *millet_proc;
static bool ready;
static DEFINE_MUTEX(command_lock);
static atomic_t ports[MILLET_TYPE_COUNT];
static atomic64_t sent[MILLET_TYPE_COUNT];
static atomic64_t failed[MILLET_TYPE_COUNT];
static atomic64_t received[MILLET_TYPE_COUNT];
static atomic64_t rejected;

bool millet_task_is_frozen(struct task_struct *task)
{
	struct task_struct *leader;

	if (!task)
		return false;
	if (freezing(task) || frozen(task) || cgroup_task_frozen(task) ||
	    (READ_ONCE(task->jobctl) & JOBCTL_TRAP_FREEZE) ||
	    (READ_ONCE(task->__state) & TASK_FROZEN))
		return true;
	leader = READ_ONCE(task->group_leader);
	return leader && ((READ_ONCE(leader->jobctl) & JOBCTL_TRAP_FREEZE) ||
			  (READ_ONCE(leader->__state) & TASK_FROZEN));
}

int millet_send_event(const struct millet_data *data)
{
	struct millet_data *payload;
	struct timespec64 ts;
	struct nlmsghdr *nlh;
	struct sk_buff *skb;
	u32 port;
	int route, ret;

	/* Acquire the socket and hook state published at the end of init. */
	if (!smp_load_acquire(&ready) || !data || !millet_valid_type(data->owner))
		return -ENOTCONN;
	route = millet_route(data->owner);
	port = (u32)atomic_read(&ports[route]);
	if (!port) {
		ret = -ENOTCONN;
		goto fail;
	}

	skb = nlmsg_new(sizeof(*payload), GFP_ATOMIC);
	if (!skb) {
		ret = -ENOMEM;
		goto fail;
	}
	nlh = nlmsg_put(skb, 0, 0, 0, sizeof(*payload), 0);
	if (!nlh) {
		kfree_skb(skb);
		ret = -EMSGSIZE;
		goto fail;
	}
	payload = nlmsg_data(nlh);
	memcpy(payload, data, sizeof(*payload));
	payload->monitor = route;
	payload->src_port = MILLET_KERNEL_ID;
	payload->dst_port = MILLET_USER_ID;
	ktime_get_ts64(&ts);
	payload->tm.sec = ts.tv_sec;
	payload->tm.nsec = ts.tv_nsec;

	/* All callers may hold Binder, signal or networking spinlocks. */
	ret = nlmsg_unicast(millet_socket, skb, port);
	if (ret < 0) {
		if (ret == -ECONNREFUSED || ret == -ESRCH)
			atomic_cmpxchg(&ports[route], (int)port, 0);
		goto fail;
	}
	atomic64_inc(&sent[data->owner]);
	return 0;
fail:
	atomic64_inc(&failed[data->owner]);
	return ret;
}

static void millet_receive(struct sk_buff *skb)
{
	const struct millet_userconf *msg;
	struct nlmsghdr *nlh;
	int len, ret;

	/* Pair with init before accepting commands against global state. */
	if (!smp_load_acquire(&ready))
		return;

	len = skb->len;
	mutex_lock(&command_lock);
	for (nlh = nlmsg_hdr(skb); nlmsg_ok(nlh, len);
	     nlh = nlmsg_next(nlh, &len)) {
		struct millet_data ack = { };

		ret = millet_parse_request(nlh, len, NETLINK_CB(skb).creds.uid, &msg);
		if (ret) {
			atomic64_inc(&rejected);
			continue;
		}
		atomic64_inc(&received[msg->owner]);
		if (msg->msg_type == MILLET_MSG_LOOPBACK) {
			/* Never trust the caller-controlled nlmsg_pid field. */
			atomic_set(&ports[msg->owner], NETLINK_CB(skb).portid);
			ack.owner = msg->owner;
			ack.msg_type = MILLET_MSG_LOOPBACK;
			millet_send_event(&ack);
		} else {
			switch (msg->owner) {
			case MILLET_TYPE_PKG:
				if (millet_policy_command(msg))
					atomic64_inc(&rejected);
				break;
			case MILLET_TYPE_BINDER_ST:
				if (msg->priv.binder_st.uid < 0)
					atomic64_inc(&rejected);
				else
					millet_note_binder_command(msg);
				break;
			case MILLET_TYPE_HANDSHAKE:
				ack.owner = MILLET_TYPE_HANDSHAKE;
				ack.msg_type = MILLET_MSG_TO_USER;
				millet_send_event(&ack);
				break;
			default:
				atomic64_inc(&rejected);
				break;
			}
		}
	}
	if (len)
		atomic64_inc(&rejected);
	mutex_unlock(&command_lock);
}

static int millet_stats_show(struct seq_file *seq, void *unused)
{
	unsigned int monitored, core, black_pid, black_uid;
	int i;

	millet_policy_counts(&monitored, &core, &black_pid, &black_uid);
	seq_printf(seq, "protocol=%d abi=80/144 rejected=%lld\n",
		   MILLET_NETLINK_PROTO, atomic64_read(&rejected));
	seq_printf(seq, "binder_registry=%d freeze=%d binder_switch=%d\n",
		   millet_binder_registry_ready(), READ_ONCE(millet_freeze_switch),
		   READ_ONCE(millet_binder_switch));
	seq_printf(seq, "monitored=%u core=%u black_pid=%u black_uid=%u\n",
		   monitored, core, black_pid, black_uid);
	for (i = 1; i < MILLET_TYPE_COUNT; i++)
		seq_printf(seq, "type=%d port=%u route=%d received=%lld sent=%lld failed=%lld\n",
			   i, (u32)atomic_read(&ports[i]), millet_route(i),
			   atomic64_read(&received[i]), atomic64_read(&sent[i]),
			   atomic64_read(&failed[i]));
	return 0;
}
DEFINE_PROC_SHOW_ATTRIBUTE(millet_stats);

static int millet_version_show(struct seq_file *seq, void *unused)
{
	seq_puts(seq, "1\n");
	return 0;
}
DEFINE_PROC_SHOW_ATTRIBUTE(millet_version);

static int __init millet_init(void)
{
	struct netlink_kernel_cfg cfg = { .input = millet_receive };
	int ret;

	static_assert(sizeof(struct millet_userconf) == 80);
	static_assert(sizeof(struct millet_data) == 144);
	static_assert(offsetof(struct millet_data, priv) == 104);

	if (!enabled)
		return 0;

	millet_policy_reset();
	millet_socket = netlink_kernel_create(&init_net, MILLET_NETLINK_PROTO, &cfg);
	if (!millet_socket)
		return -EADDRINUSE;
	millet_proc = proc_mkdir("millet", NULL);
	if (!millet_proc ||
	    !proc_create("millet_stat", 0444, millet_proc, &millet_stats_proc_ops) ||
	    !proc_create("version", 0444, millet_proc, &millet_version_proc_ops)) {
		ret = -ENOMEM;
		goto err_proc;
	}
	ret = millet_binder_register();
	if (ret)
		goto err_binder;
	ret = millet_signal_register();
	if (ret)
		goto err_signal;
	ret = millet_pkg_register();
	if (ret)
		goto err_pkg;

	/* Publish the fully initialized socket, policy and hook state. */
	smp_store_release(&ready, true);
	pr_info("ready on netlink %d (Binder, signal, IPv4/IPv6 TCP)\n",
		MILLET_NETLINK_PROTO);
	return 0;

err_pkg:
	millet_signal_unregister();
err_signal:
	millet_binder_unregister();
err_binder:
	/* Removed tracepoint callbacks must finish before their state is torn down. */
	tracepoint_synchronize_unregister();
err_proc:
	if (millet_proc)
		remove_proc_subtree("millet", NULL);
	netlink_kernel_release(millet_socket);
	millet_socket = NULL;
	pr_err("initialization failed: %d\n", ret);
	return ret;
}

/* Register before userspace opens Binder, after networking has initialized. */
late_initcall(millet_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Legacy MIUI Millet compatibility without KMI layout changes");
