/* SPDX-License-Identifier: GPL-2.0 */
/* Adapted from POC Selector 3.0.2, Copyright (C) 2026 Masahito Suzuki. */
#ifndef _KERNEL_SCHED_POC_SELECTOR_MATH_H
#define _KERNEL_SCHED_POC_SELECTOR_MATH_H

#include <linux/bitops.h>
#include <linux/types.h>

static inline int poc_ctz64(u64 value)
{
	return value ? __builtin_ctzll(value) : 64;
}

static inline int poc_ptselect(u64 mask, unsigned int index)
{
	while (index-- && mask)
		mask &= mask - 1;
	return poc_ctz64(mask);
}

/* Exactly one or two bounded loads, including a partial final word. */
static inline u64 poc_extract_mask(const unsigned long *bits, unsigned int words,
				   unsigned int base)
{
	unsigned int word = base / 64;
	unsigned int shift = base % 64;
	u64 lo, hi;

	if (word >= words)
		return 0;
	lo = bits[word];
	if (!shift)
		return lo;
	hi = word + 1 < words ? bits[word + 1] : 0;
	return (lo >> shift) | (hi << (64 - shift));
}

static const u16 poc_rr_step[64] = {
	     0, 0x8000, 0x5556, 0x4000,	0x3334, 0x2AAB, 0x2493, 0x2000,	/*  1.. 8 */
	0x1C72, 0x199A, 0x1746, 0x1556,	0x13B2, 0x124A, 0x1112, 0x1000,	/*  9..16 */
	0x0F10, 0x0E39, 0x0D7A, 0x0CCD,	0x0C31, 0x0BA3, 0x0B22, 0x0AAB,	/* 17..24 */
	0x0A3E, 0x09D9, 0x097C, 0x0925,	0x08D4, 0x0889, 0x0843, 0x0800,	/* 25..32 */
	0x07C2, 0x0788, 0x0751, 0x071D,	0x06EC, 0x06BD, 0x0691, 0x0667,	/* 33..40 */
	0x063F, 0x0619, 0x05F5, 0x05D2,	0x05B1, 0x0591, 0x0573, 0x0556,	/* 41..48 */
	0x053A, 0x051F, 0x0506, 0x04ED,	0x04D5, 0x04BE, 0x04A8, 0x0493,	/* 49..56 */
	0x047E, 0x046A, 0x0457, 0x0445,	0x0433, 0x0422, 0x0411, 0x0400,	/* 57..64 */
};


static inline u32 poc_scramble(u32 counter)
{
	return counter * 0x9e3779b9U;
}

/* Return a relative bit, or 64 when no candidate exists. */
static inline int poc_pick_rr(u64 mask, u32 counter, bool improved)
{
	unsigned int count = hweight64(mask);
	unsigned int index;

	if (!count)
		return 64;
	if (improved) {
		if (count <= 2) {
			if (count == 2 && (counter & 1))
				mask &= mask - 1;
			return poc_ctz64(mask);
		}
		index = ((u64)poc_scramble(counter) * count) >> 32;
	} else {
		u16 phase = counter * (u32)poc_rr_step[count - 1];

		index = ((u32)phase * count) >> 16;
	}
	return poc_ptselect(mask, index);
}

/* The packed path is used only for LLC ranges of at most 32 CPU IDs. */
static inline int poc_pick_packed(u32 mask, u32 cluster, u32 counter,
				  bool improved, int *level)
{
	unsigned int rotation = improved ? poc_scramble(counter) >> 27 : counter & 31;
	u64 packed = (u64)ror32(cluster & mask, rotation) |
		     ((u64)ror32(mask, rotation) << 32);
	int raw;

	if (!packed)
		return 64;
	raw = poc_ctz64(packed);
	*level = raw >> 5;
	return ((raw & 31) + rotation) & 31;
}

#endif
