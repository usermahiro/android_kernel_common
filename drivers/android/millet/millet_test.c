// SPDX-License-Identifier: GPL-2.0
#include <kunit/test.h>

#include "packet_state.h"
#include "protocol.h"

struct millet_test_frame {
	struct nlmsghdr header;
	struct millet_userconf payload;
};

static void init_frame(struct millet_test_frame *frame)
{
	memset(frame, 0, sizeof(*frame));
	frame->header.nlmsg_len = NLMSG_LENGTH(sizeof(frame->payload));
	frame->payload.owner = MILLET_TYPE_SIGNAL;
	frame->payload.msg_type = MILLET_MSG_LOOPBACK;
	frame->payload.src_port = MILLET_USER_ID;
	frame->payload.dst_port = MILLET_KERNEL_ID;
}

static void millet_protocol_valid_test(struct kunit *test)
{
	const struct millet_userconf *parsed;
	struct millet_test_frame frame;

	init_frame(&frame);
	KUNIT_EXPECT_EQ(test, sizeof(frame.payload), (size_t)80);
	KUNIT_EXPECT_EQ(test, sizeof(struct millet_data), (size_t)144);
	KUNIT_EXPECT_EQ(test, offsetof(struct millet_data, priv), (size_t)104);
	KUNIT_ASSERT_EQ(test, millet_parse_request(&frame.header, sizeof(frame),
						   GLOBAL_ROOT_UID, &parsed), 0);
	KUNIT_EXPECT_PTR_EQ(test, parsed, &frame.payload);
	frame.payload.msg_type = MILLET_MSG_TO_KERN;
	KUNIT_EXPECT_EQ(test, millet_parse_request(&frame.header, sizeof(frame),
						   KUIDT_INIT(1000), &parsed), 0);
	KUNIT_EXPECT_EQ(test, millet_parse_request(&frame.header, sizeof(frame),
						   KUIDT_INIT(10000), &parsed), -EPERM);
	KUNIT_EXPECT_PTR_EQ(test, parsed, NULL);
	KUNIT_EXPECT_EQ(test, millet_parse_request(&frame.header, sizeof(frame),
						   KUIDT_INIT(999), &parsed), -EPERM);
}

static void millet_protocol_length_test(struct kunit *test)
{
	const struct millet_userconf *parsed;
	struct millet_test_frame frame;
	unsigned int bad_lengths[] = { 0, NLMSG_HDRLEN - 1, NLMSG_HDRLEN,
				      sizeof(frame) - 1, sizeof(frame) + 1, U32_MAX };
	unsigned int i;

	init_frame(&frame);
	/* No read past a short/truncated receive buffer, including partial header. */
	for (i = 0; i < sizeof(frame); i++)
		KUNIT_EXPECT_EQ(test, millet_parse_request(&frame.header, i,
							   GLOBAL_ROOT_UID, &parsed), -EMSGSIZE);
	for (i = 0; i < ARRAY_SIZE(bad_lengths); i++) {
		frame.header.nlmsg_len = bad_lengths[i];
		KUNIT_EXPECT_EQ(test, millet_parse_request(&frame.header, sizeof(frame),
							   GLOBAL_ROOT_UID, &parsed), -EMSGSIZE);
		KUNIT_EXPECT_PTR_EQ(test, parsed, NULL);
	}
}

static void millet_protocol_fields_test(struct kunit *test)
{
	const struct millet_userconf *parsed;
	struct millet_test_frame frame;
	int invalid[] = { -1, MILLET_TYPE_NONE, MILLET_TYPE_COUNT, INT_MAX };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(invalid); i++) {
		init_frame(&frame);
		frame.payload.owner = invalid[i];
		KUNIT_EXPECT_EQ(test, millet_parse_request(&frame.header, sizeof(frame),
							   GLOBAL_ROOT_UID, &parsed), -EINVAL);
	}
	init_frame(&frame);
	frame.payload.msg_type = MILLET_MSG_TO_USER;
	KUNIT_EXPECT_EQ(test, millet_parse_request(&frame.header, sizeof(frame),
						   GLOBAL_ROOT_UID, &parsed), -EINVAL);
	init_frame(&frame);
	frame.payload.src_port++;
	KUNIT_EXPECT_EQ(test, millet_parse_request(&frame.header, sizeof(frame),
						   GLOBAL_ROOT_UID, &parsed), -EINVAL);
	init_frame(&frame);
	frame.payload.dst_port++;
	KUNIT_EXPECT_EQ(test, millet_parse_request(&frame.header, sizeof(frame),
						   GLOBAL_ROOT_UID, &parsed), -EINVAL);
}

static void millet_protocol_route_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, millet_route(MILLET_TYPE_BINDER_ST), MILLET_TYPE_BINDER);
	KUNIT_EXPECT_EQ(test, millet_route(MILLET_TYPE_HANDSHAKE), MILLET_TYPE_SIGNAL);
	KUNIT_EXPECT_EQ(test, millet_route(MILLET_TYPE_PKG), MILLET_TYPE_PKG);
}

static void millet_packet_retry_test(struct kunit *test)
{
	struct millet_watch table[1] = { };
	struct millet_ticket ticket, other;

	KUNIT_ASSERT_EQ(test, millet_watch_arm(table, ARRAY_SIZE(table), 10001), 0);
	KUNIT_ASSERT_TRUE(test, millet_watch_reserve(table, 1, 10001, &ticket));
	KUNIT_EXPECT_FALSE(test, millet_watch_reserve(table, 1, 10001, &other));
	/* Failed delivery retains the watch and allows the next packet to retry. */
	millet_watch_finish(table, &ticket, false);
	KUNIT_ASSERT_TRUE(test, millet_watch_reserve(table, 1, 10001, &ticket));
	millet_watch_finish(table, &ticket, true);
	KUNIT_EXPECT_FALSE(test, millet_watch_reserve(table, 1, 10001, &other));
}

static void millet_packet_rearm_test(struct kunit *test)
{
	struct millet_watch table[1] = { };
	struct millet_ticket old, new;

	KUNIT_ASSERT_EQ(test, millet_watch_arm(table, 1, 10001), 0);
	KUNIT_ASSERT_TRUE(test, millet_watch_reserve(table, 1, 10001, &old));
	KUNIT_ASSERT_EQ(test, millet_watch_arm(table, 1, 10001), 0);
	KUNIT_ASSERT_TRUE(test, millet_watch_reserve(table, 1, 10001, &new));
	millet_watch_finish(table, &old, true);
	KUNIT_EXPECT_EQ(test, table[0].uid, (u32)10001);
	KUNIT_EXPECT_TRUE(test, table[0].in_flight);
	millet_watch_finish(table, &new, true);
	KUNIT_EXPECT_EQ(test, table[0].uid, (u32)0);
}

static void millet_packet_delete_test(struct kunit *test)
{
	struct millet_watch table[1] = { };
	struct millet_ticket old, new;

	KUNIT_ASSERT_EQ(test, millet_watch_arm(table, 1, 10001), 0);
	KUNIT_EXPECT_EQ(test, millet_watch_arm(table, 1, 10002), -ENOSPC);
	KUNIT_ASSERT_TRUE(test, millet_watch_reserve(table, 1, 10001, &old));
	millet_watch_clear(&table[0]);
	millet_watch_finish(table, &old, false);
	KUNIT_EXPECT_EQ(test, table[0].uid, (u32)0);
	KUNIT_ASSERT_EQ(test, millet_watch_arm(table, 1, 10002), 0);
	KUNIT_ASSERT_TRUE(test, millet_watch_reserve(table, 1, 10002, &new));
	millet_watch_finish(table, &old, true);
	KUNIT_EXPECT_TRUE(test, table[0].in_flight);
	KUNIT_EXPECT_EQ(test, table[0].uid, (u32)10002);
	millet_watch_finish(table, &new, true);
}

static struct kunit_case millet_cases[] = {
	KUNIT_CASE(millet_protocol_valid_test),
	KUNIT_CASE(millet_protocol_length_test),
	KUNIT_CASE(millet_protocol_fields_test),
	KUNIT_CASE(millet_protocol_route_test),
	KUNIT_CASE(millet_packet_retry_test),
	KUNIT_CASE(millet_packet_rearm_test),
	KUNIT_CASE(millet_packet_delete_test),
	{ }
};

static struct kunit_suite millet_suite = {
	.name = "android-millet",
	.test_cases = millet_cases,
};

kunit_test_suite(millet_suite);

MODULE_LICENSE("GPL");
