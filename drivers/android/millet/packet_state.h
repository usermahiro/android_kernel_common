/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MILLET_PACKET_STATE_H
#define _MILLET_PACKET_STATE_H

#include <linux/errno.h>
#include <linux/types.h>

struct millet_watch {
	u64 generation;
	u32 uid;
	bool in_flight;
};

struct millet_ticket {
	u64 generation;
	u32 uid;
	unsigned int slot;
};

/* The caller serializes all access to the watch table. */
static inline void millet_watch_clear(struct millet_watch *watch)
{
	watch->generation++;
	watch->uid = 0;
	watch->in_flight = false;
}

static inline int millet_watch_arm(struct millet_watch *table, unsigned int nr,
				   u32 uid)
{
	int empty = -1;
	unsigned int i;

	for (i = 0; i < nr; i++) {
		if (table[i].uid == uid) {
			empty = i;
			break;
		}
		if (!table[i].uid && empty < 0)
			empty = i;
	}
	if (empty < 0)
		return -ENOSPC;
	millet_watch_clear(&table[empty]);
	table[empty].uid = uid;
	return 0;
}

static inline bool millet_watch_reserve(struct millet_watch *table,
					unsigned int nr, u32 uid,
					struct millet_ticket *ticket)
{
	unsigned int i;

	for (i = 0; i < nr; i++) {
		if (table[i].uid != uid || table[i].in_flight)
			continue;
		table[i].in_flight = true;
		ticket->slot = i;
		ticket->uid = uid;
		ticket->generation = table[i].generation;
		return true;
	}
	return false;
}

static inline void millet_watch_finish(struct millet_watch *table,
				       const struct millet_ticket *ticket,
				       bool delivered)
{
	struct millet_watch *watch = &table[ticket->slot];

	/* An old completion must neither erase a rearm nor resurrect a delete. */
	if (watch->uid != ticket->uid || watch->generation != ticket->generation)
		return;
	if (delivered)
		millet_watch_clear(watch);
	else
		watch->in_flight = false;
}

#endif
