// SPDX-License-Identifier: GPL-2.0
/*
 * Legacy Xiaomi packet policy, adapted from the GPL-2.0 bridge by
 * MIO compatibility research / yangFenTuoZi/OnePlus15-Port-Script.
 * Packet notification is advisory: all packets are accepted.
 */
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/spinlock.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/net_namespace.h>
#include <net/sock.h>

#include "millet.h"
#include "packet_state.h"

#define MILLET_UID_SLOTS 64
#define MILLET_CORE_SLOTS 74
#define MILLET_BLACK_SLOTS 10
#define MILLET_FREEZEBINDER_TOKEN 111

static DEFINE_SPINLOCK(policy_lock);
static struct millet_watch watches[MILLET_UID_SLOTS];
static int core_uids[MILLET_CORE_SLOTS];
static int black_pids[MILLET_BLACK_SLOTS];
static int black_uids[MILLET_BLACK_SLOTS];
static bool freezebinder;
static bool pkg_registered;

static bool array_has(const int *array, unsigned int nr, int value)
{
	unsigned int i;

	for (i = 0; i < nr; i++)
		if (array[i] == value)
			return true;
	return false;
}

static int array_add(int *array, unsigned int nr, int value)
{
	unsigned int i;

	if (array_has(array, nr, value))
		return 0;
	for (i = 0; i < nr; i++) {
		if (!array[i]) {
			array[i] = value;
			return 0;
		}
	}
	return -ENOSPC;
}

static void array_del(int *array, unsigned int nr, int value)
{
	unsigned int i;

	for (i = 0; i < nr; i++)
		if (array[i] == value)
			array[i] = 0;
}

static unsigned int array_count(const int *array, unsigned int nr)
{
	unsigned int i, count = 0;

	for (i = 0; i < nr; i++)
		count += !!array[i];
	return count;
}

static void policy_clear_locked(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(watches); i++)
		millet_watch_clear(&watches[i]);
	memset(core_uids, 0, sizeof(core_uids));
	memset(black_pids, 0, sizeof(black_pids));
	memset(black_uids, 0, sizeof(black_uids));
	WRITE_ONCE(freezebinder, false);
}

void millet_policy_reset(void)
{
	unsigned long flags;

	spin_lock_irqsave(&policy_lock, flags);
	policy_clear_locked();
	spin_unlock_irqrestore(&policy_lock, flags);
}

bool millet_freezebinder_enabled(void)
{
	return READ_ONCE(freezebinder);
}

bool millet_binder_caller_allowed(int uid, int pid, int target_uid)
{
	unsigned long flags;
	bool allowed;
	int app_id = uid % 100000;

	spin_lock_irqsave(&policy_lock, flags);
	if (uid <= 0 || !freezebinder ||
	    array_has(core_uids, ARRAY_SIZE(core_uids), target_uid))
		allowed = true;
	else if (array_has(black_pids, ARRAY_SIZE(black_pids), pid))
		allowed = false;
	else if (app_id < READ_ONCE(frozen_uid_min))
		allowed = !array_has(black_uids, ARRAY_SIZE(black_uids), app_id);
	else
		allowed = array_has(core_uids, ARRAY_SIZE(core_uids), uid);
	spin_unlock_irqrestore(&policy_lock, flags);
	return allowed;
}

int millet_policy_command(const struct millet_userconf *msg)
{
	int cmd = msg->priv.pkg.cmd;
	int value = msg->priv.pkg.uid;
	struct millet_data ack = { };
	unsigned long flags;
	bool notify = false;
	unsigned int i;
	int ret = 0;

	if (cmd != MILLET_PKG_NOP && cmd != MILLET_PKG_CLEAR_UID && value <= 0)
		return -EINVAL;
	spin_lock_irqsave(&policy_lock, flags);
	switch (cmd) {
	case MILLET_PKG_NOP:
		break;
	case MILLET_PKG_ADD_UID:
		if (value < MILLET_UID_MIN)
			ret = -EINVAL;
		else
			ret = millet_watch_arm(watches, ARRAY_SIZE(watches), value);
		break;
	case MILLET_PKG_DEL_UID:
		for (i = 0; i < ARRAY_SIZE(watches); i++)
			if (watches[i].uid == value)
				millet_watch_clear(&watches[i]);
		break;
	case MILLET_PKG_CLEAR_UID:
		policy_clear_locked();
		break;
	case MILLET_PKG_ADD_CORE_UID:
		if (value == MILLET_FREEZEBINDER_TOKEN) {
			WRITE_ONCE(freezebinder, true);
			notify = true;
		} else {
			ret = array_add(core_uids, ARRAY_SIZE(core_uids), value);
		}
		break;
	case MILLET_PKG_DEL_CORE_UID:
		if (value == MILLET_FREEZEBINDER_TOKEN)
			WRITE_ONCE(freezebinder, false);
		else
			array_del(core_uids, ARRAY_SIZE(core_uids), value);
		break;
	case MILLET_PKG_ADD_BLACK_PID:
		ret = array_add(black_pids, ARRAY_SIZE(black_pids), value);
		break;
	case MILLET_PKG_DEL_BLACK_PID:
		array_del(black_pids, ARRAY_SIZE(black_pids), value);
		break;
	case MILLET_PKG_ADD_BLACK_UID:
		ret = array_add(black_uids, ARRAY_SIZE(black_uids), value);
		break;
	case MILLET_PKG_DEL_BLACK_UID:
		array_del(black_uids, ARRAY_SIZE(black_uids), value);
		break;
	default:
		ret = -EINVAL;
		break;
	}
	spin_unlock_irqrestore(&policy_lock, flags);
	if (notify) {
		/* Legacy reportNet(111) acknowledgment enables the extended ABI. */
		ack.owner = MILLET_TYPE_PKG;
		ack.msg_type = MILLET_MSG_TO_USER;
		ack.uid = MILLET_FREEZEBINDER_TOKEN;
		ack.priv.pkg.pkg_owner = MILLET_FREEZEBINDER_TOKEN;
		ret = millet_send_event(&ack);
	}
	return ret;
}

void millet_policy_counts(unsigned int *monitored, unsigned int *core,
			  unsigned int *black_pid, unsigned int *black_uid)
{
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&policy_lock, flags);
	*monitored = 0;
	for (i = 0; i < ARRAY_SIZE(watches); i++)
		*monitored += !!watches[i].uid;
	*core = array_count(core_uids, ARRAY_SIZE(core_uids));
	*black_pid = array_count(black_pids, ARRAY_SIZE(black_pids));
	*black_uid = array_count(black_uids, ARRAY_SIZE(black_uids));
	spin_unlock_irqrestore(&policy_lock, flags);
}

static unsigned int millet_pkg_in(void *priv, struct sk_buff *skb,
				  const struct nf_hook_state *state)
{
	struct millet_data data = { };
	struct millet_ticket ticket;
	unsigned long flags;
	struct sock *sk;
	bool reserved;
	uid_t uid;
	int ret;

	if (state->pf == NFPROTO_IPV4) {
		if (!pskb_may_pull(skb, sizeof(struct iphdr)) ||
		    ip_hdr(skb)->protocol != IPPROTO_TCP)
			return NF_ACCEPT;
	} else if (state->pf == NFPROTO_IPV6) {
		unsigned int offset = 0;
		unsigned short frag = 0;

		if (ipv6_find_hdr(skb, &offset, -1, &frag, NULL) != IPPROTO_TCP)
			return NF_ACCEPT;
	} else {
		return NF_ACCEPT;
	}
	sk = skb_to_full_sk(skb);
	if (!sk || !sk_fullsock(sk))
		return NF_ACCEPT;
	uid = from_kuid(&init_user_ns, sock_i_uid(sk));
	if (uid < MILLET_UID_MIN || uid > INT_MAX)
		return NF_ACCEPT;

	spin_lock_irqsave(&policy_lock, flags);
	reserved = millet_watch_reserve(watches, ARRAY_SIZE(watches), uid, &ticket);
	spin_unlock_irqrestore(&policy_lock, flags);
	if (!reserved)
		return NF_ACCEPT;

	data.owner = MILLET_TYPE_PKG;
	data.msg_type = MILLET_MSG_TO_USER;
	data.uid = uid;
	data.priv.pkg.pkg_owner = uid;
	ret = millet_send_event(&data);
	spin_lock_irqsave(&policy_lock, flags);
	millet_watch_finish(watches, &ticket, !ret);
	spin_unlock_irqrestore(&policy_lock, flags);
	return NF_ACCEPT;
}

static const struct nf_hook_ops millet_nf_ops[] = {
	{
		.hook = millet_pkg_in,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_SELINUX_LAST + 1,
	},
	{
		.hook = millet_pkg_in,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_LOCAL_IN,
		.priority = NF_IP6_PRI_SELINUX_LAST + 1,
	},
};

int millet_pkg_register(void)
{
	int ret;

	ret = nf_register_net_hooks(&init_net, millet_nf_ops,
				    ARRAY_SIZE(millet_nf_ops));
	if (!ret)
		pkg_registered = true;
	return ret;
}

void millet_pkg_unregister(void)
{
	if (pkg_registered) {
		nf_unregister_net_hooks(&init_net, millet_nf_ops,
					ARRAY_SIZE(millet_nf_ops));
		pkg_registered = false;
	}
}
