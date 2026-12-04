// SPDX-License-Identifier: GPL-2.0
#include <kunit/test.h>

#include "poc_selector_math.h"

static void poc_bit_select_test(struct kunit *test)
{
	u64 sparse = BIT_ULL(3) | BIT_ULL(31) | BIT_ULL(63);
	unsigned int bit;

	KUNIT_EXPECT_EQ(test, poc_ctz64(0), 64);
	KUNIT_EXPECT_EQ(test, poc_ptselect(0, 0), 64);
	for (bit = 0; bit < 64; bit++) {
		KUNIT_EXPECT_EQ(test, poc_ctz64(BIT_ULL(bit)), (int)bit);
		KUNIT_EXPECT_EQ(test, poc_ptselect(BIT_ULL(bit), 0), (int)bit);
		KUNIT_EXPECT_EQ(test, poc_ptselect(BIT_ULL(bit), 1), 64);
	}
	KUNIT_EXPECT_EQ(test, poc_ptselect(sparse, 0), 3);
	KUNIT_EXPECT_EQ(test, poc_ptselect(sparse, 1), 31);
	KUNIT_EXPECT_EQ(test, poc_ptselect(sparse, 2), 63);
	KUNIT_EXPECT_EQ(test, poc_ptselect(sparse, 3), 64);
}

static void poc_affinity_window_test(struct kunit *test)
{
	const unsigned long bits[] = {
		0x8000000000000001UL, 0xaaaaaaaaaaaaaaaaUL,
		0x0123456789abcdefUL, 0xffffffffffffffffUL,
	};
	unsigned int words, base, i;

	/* Compare bounded word extraction with an independent bit-by-bit oracle. */
	for (words = 0; words <= ARRAY_SIZE(bits); words++) {
		for (base = 0; base <= 320; base++) {
			u64 expected = 0;

			for (i = 0; i < 64; i++) {
				unsigned int source = base + i;

				if (source < words * 64 &&
				    (bits[source / 64] & BIT_ULL(source % 64)))
					expected |= BIT_ULL(i);
			}
			KUNIT_EXPECT_EQ(test, poc_extract_mask(bits, words, base), expected);
		}
	}
	KUNIT_EXPECT_EQ(test, poc_extract_mask(bits, ARRAY_SIZE(bits), U32_MAX), (u64)0);
}

static void poc_round_robin_test(struct kunit *test)
{
	const u64 masks[] = {
		BIT_ULL(63), BIT_ULL(0) | BIT_ULL(63),
		BIT_ULL(7) | BIT_ULL(31) | BIT_ULL(63),
		0xaaaaaaaaaaaaaaaaULL, U64_MAX,
	};
	unsigned int mode, m, counter;

	for (mode = 0; mode < 2; mode++) {
		KUNIT_EXPECT_EQ(test, poc_pick_rr(0, U32_MAX, mode), 64);
		for (m = 0; m < ARRAY_SIZE(masks); m++) {
			for (counter = 0; counter < 1024; counter++) {
				u32 seed = counter * 0x1000001U;
				int bit = poc_pick_rr(masks[m], seed, mode);

				KUNIT_ASSERT_TRUE(test, bit >= 0 && bit < 64);
				KUNIT_EXPECT_TRUE(test, masks[m] & BIT_ULL(bit));
			}
		}
	}
	/* The improved two-candidate strategy must alternate, including wrap. */
	for (counter = 0; counter < 64; counter++) {
		u64 mask = BIT_ULL(0) | BIT_ULL(63);
		u32 seed = U32_MAX - counter;

		KUNIT_EXPECT_NE(test, poc_pick_rr(mask, seed, true),
				poc_pick_rr(mask, seed + 1, true));
	}
}

static void poc_packed_priority_test(struct kunit *test)
{
	const u32 masks[] = { BIT(31), BIT(1) | BIT(31), 0xaaaaaaaaU, U32_MAX };
	unsigned int mode, m, counter;
	int level = -1;

	KUNIT_EXPECT_EQ(test, poc_pick_packed(0, U32_MAX, 0, true, &level), 64);
	for (mode = 0; mode < 2; mode++) {
		for (m = 0; m < ARRAY_SIZE(masks); m++) {
			for (counter = 0; counter < 256; counter++) {
				u32 cluster = masks[m] & 0x80000000U;
				int bit;

				bit = poc_pick_packed(masks[m], cluster, counter, mode, &level);
				KUNIT_ASSERT_TRUE(test, bit >= 0 && bit < 32);
				KUNIT_EXPECT_EQ(test, level, cluster ? 0 : 1);
				KUNIT_EXPECT_TRUE(test, (cluster ? cluster : masks[m]) & BIT(bit));
				bit = poc_pick_packed(masks[m], 0, counter, mode, &level);
				KUNIT_ASSERT_TRUE(test, bit >= 0 && bit < 32);
				KUNIT_EXPECT_EQ(test, level, 1);
				KUNIT_EXPECT_TRUE(test, masks[m] & BIT(bit));
			}
		}
	}
}

static struct kunit_case poc_selector_cases[] = {
	KUNIT_CASE(poc_bit_select_test),
	KUNIT_CASE(poc_affinity_window_test),
	KUNIT_CASE(poc_round_robin_test),
	KUNIT_CASE(poc_packed_priority_test),
	{ }
};

static struct kunit_suite poc_selector_suite = {
	.name = "sched-poc-selector",
	.test_cases = poc_selector_cases,
};

kunit_test_suite(poc_selector_suite);

MODULE_LICENSE("GPL");
