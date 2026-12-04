/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ANDROID_MILLET_WIRE_H
#define _ANDROID_MILLET_WIRE_H

#include <linux/types.h>

/* Legacy arm64 MIUI wire ABI. Task-address fields are reserved and zeroed. */
#define MILLET_NETLINK_PROTO 31
#define MILLET_KERNEL_ID 0x12341234UL
#define MILLET_USER_ID   0xabcddcbaUL
#define MILLET_UID_MIN 10000
#define MILLET_EXT_LEN 6

enum millet_msg_type {
	MILLET_MSG_NONE = 0,
	MILLET_MSG_LOOPBACK = 1,
	MILLET_MSG_TO_USER = 2,
	MILLET_MSG_TO_KERN = 3,
};

enum millet_type {
	MILLET_TYPE_NONE = 0,
	MILLET_TYPE_SIGNAL = 1,
	MILLET_TYPE_BINDER = 2,
	MILLET_TYPE_BINDER_ST = 3,
	MILLET_TYPE_MEM = 4,
	MILLET_TYPE_PKG = 5,
	MILLET_TYPE_HANDSHAKE = 6,
	MILLET_TYPE_COUNT = 7,
};

enum millet_pkg_cmd {
	MILLET_PKG_NOP = 0,
	MILLET_PKG_ADD_UID = 1,
	MILLET_PKG_DEL_UID = 2,
	MILLET_PKG_CLEAR_UID = 3,
	MILLET_PKG_ADD_CORE_UID = 100,
	MILLET_PKG_DEL_CORE_UID = 101,
	MILLET_PKG_ADD_BLACK_PID = 102,
	MILLET_PKG_DEL_BLACK_PID = 103,
	MILLET_PKG_ADD_BLACK_UID = 104,
	MILLET_PKG_DEL_BLACK_UID = 105,
};

enum millet_binder_extra {
	MILLET_BINDER_BUFF_WARN = 0,
	MILLET_BINDER_REPLY = 1,
	MILLET_BINDER_TRANS = 2,
	MILLET_BINDER_THREAD_HAS_WORK = 3,
};

enum millet_binder_stat {
	BINDER_IN_IDLE = 0,
	BINDER_IN_BUSY = 1,
	BINDER_THREAD_IN_BUSY = 2,
	BINDER_PROC_IN_BUSY = 3,
	BINDER_IN_TRANSACTION = 4,
};

struct millet_timestamp {
	__u64 sec;
	__s64 nsec;
};

struct millet_signal_data {
	__u64 caller_task;
	__u64 killed_task;
	__s32 killed_pid;
	__s32 reason;
};

struct millet_binder_stat_data {
	__u64 task;
	__s32 pid;
	__s32 tid;
	__s32 reason;
};

struct millet_binder_trans_data {
	__u64 src_task;
	__u64 dst_task;
	__s32 caller_uid;
	__s32 caller_pid;
	__s32 caller_tid;
	__s32 dst_pid;
	__u8 tf_oneway;
	__u8 reserved[3];
	__u32 code;
};

struct millet_pkg_data {
	__s32 pkg_owner;
	__s32 owner_pid;
};

union millet_kernel_private {
	struct millet_signal_data signal;
	union {
		struct millet_binder_stat_data stat;
		struct millet_binder_trans_data trans;
	} binder;
	struct millet_pkg_data pkg;
	__u8 raw[40];
};

struct millet_data {
	__s32 owner;
	__s32 monitor;
	__s32 msg_type;
	__u32 align0;
	__u64 src_port;
	__u64 dst_port;
	__s32 uid;
	__u32 align1;
	struct millet_timestamp tm;
	__u64 pri[MILLET_EXT_LEN];
	union millet_kernel_private priv;
};

struct millet_userconf {
	__s32 owner;
	__s32 msg_type;
	__u64 src_port;
	__u64 dst_port;
	__u64 pri[MILLET_EXT_LEN];
	union {
		__u64 data;
		struct {
			__s32 cmd;
			__s32 uid;
		} pkg;
		struct {
			__s32 uid;
			__s32 reserved;
		} binder_st;
	} priv;
};

#endif /* _ANDROID_MILLET_WIRE_H */
