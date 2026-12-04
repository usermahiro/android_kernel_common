/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ANDROID_MILLET_H
#define _ANDROID_MILLET_H

#include <linux/atomic.h>
#include <linux/sched.h>
#include "wire.h"

extern unsigned int frozen_uid_min;
extern unsigned long binder_warn_ahead_space;
extern bool millet_binder_switch;

int millet_send_event(const struct millet_data *data);
bool millet_task_is_frozen(struct task_struct *task);
int millet_policy_command(const struct millet_userconf *msg);
void millet_note_binder_command(const struct millet_userconf *msg);
bool millet_binder_caller_allowed(int uid, int pid, int target_uid);
bool millet_freezebinder_enabled(void);
bool millet_binder_registry_ready(void);
void millet_policy_reset(void);
void millet_policy_counts(unsigned int *monitored, unsigned int *core,
			  unsigned int *black_pid, unsigned int *black_uid);
int millet_pkg_register(void);
void millet_pkg_unregister(void);
int millet_signal_register(void);
void millet_signal_unregister(void);
int millet_binder_register(void);
void millet_binder_unregister(void);

#endif
