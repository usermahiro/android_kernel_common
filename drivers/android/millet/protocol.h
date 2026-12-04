/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MILLET_PROTOCOL_H
#define _MILLET_PROTOCOL_H

#include <linux/errno.h>
#include <linux/uidgid.h>
#include <net/netlink.h>
#include "wire.h"

static inline bool millet_valid_type(int type)
{
	return type > MILLET_TYPE_NONE && type < MILLET_TYPE_COUNT;
}

static inline int millet_route(int owner)
{
	if (owner == MILLET_TYPE_BINDER_ST)
		return MILLET_TYPE_BINDER;
	if (owner == MILLET_TYPE_HANDSHAKE)
		return MILLET_TYPE_SIGNAL;
	return owner;
}

/* Do not touch the payload until the complete netlink frame is validated. */
static inline int millet_parse_request(const struct nlmsghdr *nlh, int len,
				       kuid_t uid,
				       const struct millet_userconf **request)
{
	const struct millet_userconf *msg;

	*request = NULL;
	if (!uid_eq(uid, GLOBAL_ROOT_UID) && !uid_eq(uid, KUIDT_INIT(1000)))
		return -EPERM;
	if (len < NLMSG_HDRLEN || !nlmsg_ok(nlh, len) ||
	    nlmsg_len(nlh) != sizeof(*msg))
		return -EMSGSIZE;

	msg = nlmsg_data(nlh);
	if (!millet_valid_type(msg->owner) ||
	    (msg->msg_type != MILLET_MSG_LOOPBACK &&
	     msg->msg_type != MILLET_MSG_TO_KERN) ||
	    msg->src_port != MILLET_USER_ID || msg->dst_port != MILLET_KERNEL_ID)
		return -EINVAL;

	*request = msg;
	return 0;
}

#endif
