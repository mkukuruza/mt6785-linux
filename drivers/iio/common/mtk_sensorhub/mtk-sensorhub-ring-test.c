// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the MediaTek SCP sensorhub ring parser.
 *
 * The ring is the one thing between the SCP and the IIO front end that can be
 * fed a malicious or broken buffer: a firmware that reports a truncated frame,
 * an unknown type or a wrap that does not add up must be rejected instead of
 * producing samples with garbage timestamps. Each test below builds such a ring
 * by hand, including a deliberately corrupted frame, and checks the parser's
 * verdict. Run with:
 *
 *	tools/testing/kunit/kunit.py run --kunitconfig=drivers/iio/common/mtk_sensorhub
 */
#include <kunit/test.h>
#include <linux/sizes.h>
#include <linux/unaligned.h>

#include "mtk-sensorhub-msg.h"
#include "mtk-sensorhub-scale.h"
#include "mtk-sensorhub-ring.h"

#define FRAME_ACCEL	40	/* header 12 + struct sensor_vec_t 28 */
#define FRAME_LIGHT	16	/* header 12 + s32 4 */

static void fill_vec_frame(u8 *p, u8 type, u8 flush, u64 ts, s32 x)
{
	memset(p, 0, MTK_SH_DATA_UNIT_SIZE);
	p[0] = type;
	p[1] = flush;
	put_unaligned_le64(ts, p + 4);
	put_unaligned_le32(x, p + 12);
}

static void fill_scalar_frame(u8 *p, u8 type, u8 flush, u64 ts, s32 val)
{
	memset(p, 0, MTK_SH_DATA_UNIT_SIZE);
	p[0] = type;
	p[1] = flush;
	put_unaligned_le64(ts, p + 4);
	put_unaligned_le32(val, p + 12);
}

static void mtk_sh_test_frame_size(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, mtk_sh_frame_size(MTK_SH_TYPE_ACCEL), FRAME_ACCEL);
	KUNIT_EXPECT_EQ(test, mtk_sh_frame_size(MTK_SH_TYPE_GYRO), FRAME_ACCEL);
	KUNIT_EXPECT_EQ(test, mtk_sh_frame_size(MTK_SH_TYPE_MAG), FRAME_ACCEL);
	KUNIT_EXPECT_EQ(test, mtk_sh_frame_size(MTK_SH_TYPE_LIGHT), FRAME_LIGHT);
	KUNIT_EXPECT_EQ(test, mtk_sh_frame_size(MTK_SH_TYPE_PROXIMITY), FRAME_LIGHT);
	/* an unknown type has no size, and that is how the parser spots it */
	KUNIT_EXPECT_EQ(test, mtk_sh_frame_size(0x7e), 0);
}

static void mtk_sh_test_ring_valid(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, mtk_sh_ring_valid(0, FRAME_ACCEL * 2, 4096), 0);
	KUNIT_EXPECT_EQ(test, mtk_sh_ring_valid(4096, 0, 4096), -EINVAL);
	KUNIT_EXPECT_EQ(test, mtk_sh_ring_valid(0, 4096, 4096), -EINVAL);
	KUNIT_EXPECT_EQ(test, mtk_sh_ring_valid(0, 0, 0), -EINVAL);
}

static void mtk_sh_test_frames_in_order(struct kunit *test)
{
	u8 ring[MTK_SH_DATA_UNIT_SIZE * 3];
	struct mtk_sh_frame f;
	u32 pos = 0, next;

	fill_vec_frame(ring, MTK_SH_TYPE_ACCEL - 1, 0, 0x1122334455667788ULL, -7);
	fill_vec_frame(ring + MTK_SH_DATA_UNIT_SIZE, MTK_SH_TYPE_GYRO - 1, 1, 42, 9);
	fill_scalar_frame(ring + MTK_SH_DATA_UNIT_SIZE * 2,
			  MTK_SH_TYPE_LIGHT - 1, 0, 99, 320);

	KUNIT_ASSERT_EQ(test, mtk_sh_next_frame(ring, sizeof(ring), pos, &f, &next), 0);
	KUNIT_EXPECT_EQ(test, f.type, MTK_SH_TYPE_ACCEL);
	KUNIT_EXPECT_EQ(test, f.flush, 0);
	KUNIT_EXPECT_EQ(test, f.timestamp, 0x1122334455667788ULL);
	KUNIT_EXPECT_EQ(test, f.payload_len, 28);
	KUNIT_EXPECT_EQ(test, (s32)get_unaligned_le32(f.payload), -7);
	KUNIT_EXPECT_EQ(test, next, MTK_SH_DATA_UNIT_SIZE);
	pos = next;

	KUNIT_ASSERT_EQ(test, mtk_sh_next_frame(ring, sizeof(ring), pos, &f, &next), 0);
	KUNIT_EXPECT_EQ(test, f.type, MTK_SH_TYPE_GYRO);
	KUNIT_EXPECT_EQ(test, f.flush, 1);
	KUNIT_EXPECT_EQ(test, f.timestamp, 42);
	KUNIT_EXPECT_EQ(test, next, MTK_SH_DATA_UNIT_SIZE * 2);
	pos = next;

	KUNIT_ASSERT_EQ(test, mtk_sh_next_frame(ring, sizeof(ring), pos, &f, &next), 0);
	KUNIT_EXPECT_EQ(test, f.type, MTK_SH_TYPE_LIGHT);
	KUNIT_EXPECT_EQ(test, (s32)get_unaligned_le32(f.payload), 320);
	KUNIT_EXPECT_EQ(test, next, sizeof(ring));
}

/* the error case the test exists for: a frame of a type nothing defines */
static void mtk_sh_test_unknown_type_is_rejected(struct kunit *test)
{
	u8 ring[MTK_SH_DATA_UNIT_SIZE];
	struct mtk_sh_frame f;
	u32 next;

	fill_vec_frame(ring, 0x7e, 0, 1, 0);
	KUNIT_EXPECT_EQ(test, mtk_sh_next_frame(ring, sizeof(ring), 0, &f, &next),
			-EBADMSG);
	fill_vec_frame(ring, 0xff, 0, 1, 0);
	KUNIT_EXPECT_EQ(test, mtk_sh_next_frame(ring, sizeof(ring), 0, &f, &next),
			-EBADMSG);
}

/* a frame whose header is whole but whose slot runs past the buffer */
static void mtk_sh_test_truncated_frame_is_rejected(struct kunit *test)
{
	u8 ring[MTK_SH_DATA_UNIT_SIZE];
	struct mtk_sh_frame f;
	u32 next;

	fill_vec_frame(ring, MTK_SH_TYPE_ACCEL - 1, 0, 1, 0);
	KUNIT_EXPECT_EQ(test, mtk_sh_next_frame(ring, MTK_SH_DATA_UNIT_SIZE - 1,
						0, &f, &next), -EBADMSG);
	/* and a frame whose own header does not fit at all */
	KUNIT_EXPECT_EQ(test, mtk_sh_next_frame(ring, 11, 0, &f, &next), -EBADMSG);
}

static void mtk_sh_test_position_outside_buffer(struct kunit *test)
{
	u8 ring[MTK_SH_DATA_UNIT_SIZE];
	struct mtk_sh_frame f;
	u32 next;

	memset(ring, 0, sizeof(ring));
	KUNIT_EXPECT_EQ(test, mtk_sh_next_frame(ring, sizeof(ring),
						MTK_SH_DATA_UNIT_SIZE,
						&f, &next), -EINVAL);
}

/*
 * The encoders' byte layout, against the vendor's own sizes: a message whose
 * fields move is a hub that reads garbage, so the offsets are asserted one by
 * one and a planted wrong layout is shown to be caught below.
 */
static void mtk_sh_test_config_cmd_layout(struct kunit *test)
{
	u8 buf[32];

	KUNIT_EXPECT_EQ(test, sizeof(struct mtk_sh_config_cmd), 20);
	KUNIT_EXPECT_EQ(test, mtk_sh_encode_config_cmd(buf, sizeof(buf),
						       MTK_SH_TYPE_ACCEL,
						       MTK_SH_CFG_ENABLE,
						       50, 0, 0), 20);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf), MTK_SH_EVT_NO_SENSOR_CONFIG);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 4), 0);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf + 12), 50);
	KUNIT_EXPECT_EQ(test, buf[16], MTK_SH_TYPE_ACCEL);
	KUNIT_EXPECT_EQ(test, buf[17], MTK_SH_CFG_ENABLE);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(buf + 18), 0);
	/* and a shorter buffer must be refused instead of overflowing */
	KUNIT_EXPECT_EQ(test, mtk_sh_encode_config_cmd(buf, 19, 1, 1, 1, 1, 1),
			-ENOSPC);
}

static void mtk_sh_test_action_messages_layout(struct kunit *test)
{
	const u32 cust[2] = { 0x11111111, 0x22222222 };
	u8 buf[64];

	KUNIT_ASSERT_EQ(test, mtk_sh_encode_activate(buf, sizeof(buf), 1, true), 8);
	KUNIT_EXPECT_EQ(test, buf[0], 1);
	KUNIT_EXPECT_EQ(test, buf[1], MTK_SH_ACTION_ACTIVATE);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf + 4), 1);

	KUNIT_ASSERT_EQ(test, mtk_sh_encode_set_delay(buf, sizeof(buf), 4, 20), 8);
	KUNIT_EXPECT_EQ(test, buf[1], MTK_SH_ACTION_SET_DELAY);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf + 4), 20);

	KUNIT_ASSERT_EQ(test, mtk_sh_encode_batch(buf, sizeof(buf), 1, 3, 200, 1000),
			16);
	KUNIT_EXPECT_EQ(test, buf[1], MTK_SH_ACTION_BATCH);
	KUNIT_EXPECT_EQ(test, buf[2], 3);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf + 4), 200);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf + 8), 1000);

	KUNIT_ASSERT_EQ(test, mtk_sh_encode_set_config(buf, sizeof(buf), 1,
						       0x50000000, 0x100000,
						       0x1122334455667788ULL,
						       0x99aabbccddeeff00ULL), 28);
	KUNIT_EXPECT_EQ(test, buf[1], MTK_SH_ACTION_SET_CONFIG);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf + 4), 0x50000000);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf + 8), 0x100000);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 12), 0x1122334455667788ULL);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 20), 0x99aabbccddeeff00ULL);

	KUNIT_ASSERT_EQ(test, mtk_sh_encode_set_cust(buf, sizeof(buf), 4,
						     MTK_SH_CUST_SET_CALI, cust, 2),
			16);
	KUNIT_EXPECT_EQ(test, buf[1], MTK_SH_ACTION_SET_CUST);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf + 4), MTK_SH_CUST_SET_CALI);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf + 8), 0x11111111);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf + 12), 0x22222222);
}

/*
 * The planted wrong layout: a message built with the enable flag at offset 8
 * instead of 4 - the mistake an unaligned or padded struct would produce - must
 * NOT match what the encoders promise, which is what the assertions above rest
 * on.
 */
static void mtk_sh_test_planted_wrong_layout(struct kunit *test)
{
	u8 good[16], planted[16];

	memset(planted, 0, sizeof(planted));
	mtk_sh_encode_activate(good, sizeof(good), 1, true);
	planted[0] = 1;
	planted[1] = MTK_SH_ACTION_ACTIVATE;
	put_unaligned_le32(1, planted + 8);

	KUNIT_EXPECT_EQ(test, memcmp(good, planted, 8), 0);
	KUNIT_EXPECT_NE(test, memcmp(good, planted, sizeof(good)), 0);
}

/*
 * The scale of each sensor, against the vendor's reported units: accel
 * m/s^2 * 1000, gyro rad/s * 1e6, magnetic uT * 100 (0.01 G each), orientation
 * degrees * 1000, light lux, proximity raw.
 */
static void mtk_sh_test_scales(struct kunit *test)
{
	s32 val, val2;

	KUNIT_EXPECT_EQ(test, mtk_sh_scale(MTK_SH_TYPE_ACCEL, &val, &val2),
			IIO_VAL_INT_PLUS_NANO);
	KUNIT_EXPECT_EQ(test, val, 0);
	KUNIT_EXPECT_EQ(test, val2, 1000000);

	KUNIT_EXPECT_EQ(test, mtk_sh_scale(MTK_SH_TYPE_GYRO, &val, &val2),
			IIO_VAL_INT_PLUS_NANO);
	KUNIT_EXPECT_EQ(test, val2, 1000);

	KUNIT_EXPECT_EQ(test, mtk_sh_scale(MTK_SH_TYPE_MAG, &val, &val2),
			IIO_VAL_INT_PLUS_NANO);
	KUNIT_EXPECT_EQ(test, val2, 100000);

	KUNIT_EXPECT_EQ(test, mtk_sh_scale(MTK_SH_TYPE_ORIENTATION, &val, &val2),
			IIO_VAL_INT_PLUS_NANO);
	KUNIT_EXPECT_EQ(test, val2, 1000000);

	KUNIT_EXPECT_EQ(test, mtk_sh_scale(MTK_SH_TYPE_LIGHT, &val, &val2),
			IIO_VAL_INT);
	KUNIT_EXPECT_EQ(test, val, 1);

	KUNIT_EXPECT_EQ(test, mtk_sh_scale(MTK_SH_TYPE_PROXIMITY, &val, &val2),
			IIO_VAL_INT);

	KUNIT_EXPECT_EQ(test, mtk_sh_scale(0x7e, &val, &val2), -EINVAL);
}

/*
 * The planted wrong scale: a gyro reported as if the hub sent rad/s * 1000
 * instead of * 1e6 would scale ten times off, and the numbers above must catch
 * exactly that, so assert the wrong value is NOT what the function returns.
 */
static void mtk_sh_test_planted_wrong_scale(struct kunit *test)
{
	s32 val, val2;

	KUNIT_ASSERT_EQ(test, mtk_sh_scale(MTK_SH_TYPE_GYRO, &val, &val2),
			IIO_VAL_INT_PLUS_NANO);
	KUNIT_EXPECT_NE(test, val2, 1000000);
	KUNIT_EXPECT_NE(test, val2, 100);
}

static void mtk_sh_set_cust_frame_test(struct kunit *test)
{
	u8 buf[64];
	u32 cal[3] = { 0x11223344u, 0x55667788u, 0x99aabbccu };
	int len;

	len = mtk_sh_build_set_cust(buf, sizeof(buf), MTK_SH_TYPE_ACCEL,
				    cal, sizeof(cal));
	KUNIT_ASSERT_EQ(test, len, MTK_SH_SET_CUST_LEN(3));
	KUNIT_EXPECT_EQ(test, buf[0], MTK_SH_TYPE_ACCEL);
	KUNIT_EXPECT_EQ(test, buf[1], MTK_SH_ACTION_SET_CUST);
	KUNIT_EXPECT_EQ(test, buf[4], MTK_SH_CUST_SET_CALI);
	KUNIT_EXPECT_EQ(test, buf[8], 0x44);
	KUNIT_EXPECT_EQ(test, buf[11], 0x11);

	/* Reject overflow, short buffer, and unaligned payload lengths */
	KUNIT_EXPECT_EQ(test,
			mtk_sh_build_set_cust(buf, sizeof(buf), MTK_SH_TYPE_ACCEL,
					      cal, MTK_SH_SET_CUST_MAX_BYTES + 4),
			-E2BIG);
	KUNIT_EXPECT_EQ(test,
			mtk_sh_build_set_cust(buf, 12, MTK_SH_TYPE_ACCEL,
					      cal, sizeof(cal)),
			-ENOSPC);
	KUNIT_EXPECT_EQ(test,
			mtk_sh_build_set_cust(buf, sizeof(buf), MTK_SH_TYPE_ACCEL,
					      cal, 3),
			-EINVAL);
}

static void build_chre_test_pkt(u8 *buf, u32 seq, u32 reason,
				const u8 *payload, u8 plen)
{
	size_t body_len = MTK_SH_CHRE_HDR_LEN + plen;
	u32 crc;

	buf[0] = MTK_SH_COMMS_SYNC;
	put_unaligned_le32(seq, buf + 1);
	put_unaligned_le32(reason, buf + 5);
	buf[9] = plen;
	if (plen && payload)
		memcpy(buf + MTK_SH_CHRE_HDR_LEN, payload, plen);
	crc = mtk_sh_nanohub_crc32(buf, body_len, ~0U);
	put_unaligned_le32(crc, buf + body_len);
}

static void mtk_sh_test_nanohub_crc32(struct kunit *test)
{
	static const u8 aligned_vec[8] = {
		0x31, 0xe0, 0x00, 0x00, 0x00, 0x91, 0x10, 0x00,
	};
	u8 pkt[MTK_SH_CHRE_CONFIG_PKT_LEN];
	u32 crc_aligned, crc_tail;

	crc_aligned = mtk_sh_nanohub_crc32(aligned_vec, sizeof(aligned_vec), ~0U);
	KUNIT_EXPECT_EQ(test, crc_aligned, 0xe0fc39e8U);
	/* Must not match IEEE 802.3 reflected CRC32 (with or without final XOR). */
	KUNIT_EXPECT_NE(test, crc_aligned, 0x99f6ea0bU);
	KUNIT_EXPECT_NE(test, crc_aligned, ~0x99f6ea0bU);

	KUNIT_ASSERT_EQ(test, mtk_sh_encode_chre_config(pkt, sizeof(pkt), 0xe0,
							MTK_SH_TYPE_ACCEL,
							MTK_SH_CFG_ENABLE,
							80000000ULL,
							2000000000ULL, 0),
			MTK_SH_CHRE_CONFIG_PKT_LEN);
	crc_tail = mtk_sh_nanohub_crc32(pkt, 30, ~0U);
	KUNIT_EXPECT_EQ(test, crc_tail, 0x9fbc4a7eU);
	KUNIT_EXPECT_NE(test, crc_tail, 0xdb1c4c22U);
	KUNIT_EXPECT_NE(test, crc_tail, 0x24e3b3ddU);
}

static void mtk_sh_test_chre_config_packet(struct kunit *test)
{
	u8 buf[MTK_SH_CHRE_CONFIG_PKT_LEN];
	const u8 *payload;
	u32 seq, reason;
	u8 plen;
	int len;

	len = mtk_sh_encode_chre_config(buf, sizeof(buf), 0xe0,
					MTK_SH_TYPE_ACCEL, MTK_SH_CFG_ENABLE,
					80000000ULL, 2000000000ULL, 0);
	KUNIT_ASSERT_EQ(test, len, MTK_SH_CHRE_CONFIG_PKT_LEN);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf), 0x0000e031U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf + 4), 0x00109100U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf + 8), 0x03001400U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(buf + 14), 2000000000ULL);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(buf + 22), 12800U);
	KUNIT_EXPECT_EQ(test, buf[26], MTK_SH_TYPE_ACCEL);
	KUNIT_EXPECT_EQ(test, buf[27], MTK_SH_CFG_ENABLE);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(buf + 28), 0);

	KUNIT_ASSERT_EQ(test, mtk_sh_decode_chre_packet(buf, len, &seq, &reason,
							&payload, &plen), 0);
	KUNIT_EXPECT_EQ(test, seq, 0xe0U);
	KUNIT_EXPECT_EQ(test, reason, MTK_SH_CMD_WRITE);
	KUNIT_EXPECT_EQ(test, plen, 20);

	/* A single-bit flip anywhere in the packet must fail CRC validation. */
	buf[15] ^= 0x01;
	KUNIT_EXPECT_EQ(test, mtk_sh_decode_chre_packet(buf, len, &seq, &reason,
							&payload, &plen),
			-EBADMSG);

	KUNIT_EXPECT_EQ(test, mtk_sh_encode_chre_config(buf, sizeof(buf) - 1,
							1, MTK_SH_TYPE_ACCEL,
							MTK_SH_CFG_ENABLE,
							20000000ULL, 0, 0),
			-ENOSPC);
}

static void mtk_sh_test_chre_ack_reply_decode(struct kunit *test)
{
	u8 pkt[32];
	u8 notify_buf[24];
	const u8 *payload;
	struct mtk_sh_notify notify;
	u8 reply_ok = 1;
	u32 seq, reason;
	u8 plen;

	build_chre_test_pkt(pkt, 0xe0, MTK_SH_CMD_ACK, NULL, 0);
	KUNIT_ASSERT_EQ(test, mtk_sh_decode_chre_packet(pkt,
							MTK_SH_CHRE_MIN_PKT_LEN,
							&seq, &reason,
							&payload, &plen), 0);
	KUNIT_EXPECT_EQ(test, seq, 0xe0U);
	KUNIT_EXPECT_EQ(test, reason, MTK_SH_CMD_ACK);
	KUNIT_EXPECT_EQ(test, plen, 0);

	build_chre_test_pkt(pkt, 0xe0, MTK_SH_CMD_WRITE, &reply_ok, 1);
	KUNIT_ASSERT_EQ(test, mtk_sh_decode_chre_packet(pkt, 15, &seq, &reason,
							&payload, &plen), 0);
	KUNIT_EXPECT_EQ(test, seq, 0xe0U);
	KUNIT_EXPECT_EQ(test, reason, MTK_SH_CMD_WRITE);
	KUNIT_ASSERT_EQ(test, plen, 1);
	KUNIT_EXPECT_EQ(test, payload[0], 1);

	build_chre_test_pkt(pkt, 0xe1, MTK_SH_CMD_NACK, NULL, 0);
	KUNIT_ASSERT_EQ(test, mtk_sh_decode_chre_packet(pkt, 14, &seq, &reason,
							&payload, &plen), 0);
	KUNIT_EXPECT_EQ(test, reason, MTK_SH_CMD_NACK);

	build_chre_test_pkt(pkt, 0xe2, MTK_SH_CMD_BUSY, NULL, 0);
	KUNIT_ASSERT_EQ(test, mtk_sh_decode_chre_packet(pkt, 14, &seq, &reason,
							&payload, &plen), 0);
	KUNIT_EXPECT_EQ(test, reason, MTK_SH_CMD_BUSY);

	/* Reject truncated, wrong-sync, and mismatched-length packets. */
	KUNIT_EXPECT_EQ(test, mtk_sh_decode_chre_packet(pkt, 13, &seq, &reason,
							&payload, &plen),
			-EBADMSG);
	KUNIT_EXPECT_EQ(test, mtk_sh_decode_chre_packet(pkt, 15, &seq, &reason,
							&payload, &plen),
			-EBADMSG);
	pkt[0] = 0x30;
	KUNIT_EXPECT_EQ(test, mtk_sh_decode_chre_packet(pkt, 14, &seq, &reason,
							&payload, &plen),
			-EBADMSG);

	memset(notify_buf, 0, sizeof(notify_buf));
	notify_buf[0] = MTK_SH_TYPE_ACCEL;
	notify_buf[1] = MTK_SH_ACTION_NOTIFY;
	notify_buf[2] = MTK_SH_NOTIFY_DIRECT_PUSH;
	put_unaligned_le32(88, notify_buf + 4);
	KUNIT_ASSERT_EQ(test, mtk_sh_decode_notify(notify_buf,
						   sizeof(notify_buf), &notify),
			0);
	KUNIT_EXPECT_EQ(test, notify.sensor_type, MTK_SH_TYPE_ACCEL);
	KUNIT_EXPECT_EQ(test, notify.action, MTK_SH_ACTION_NOTIFY);
	KUNIT_EXPECT_EQ(test, notify.event, MTK_SH_NOTIFY_DIRECT_PUSH);
	KUNIT_EXPECT_EQ(test, notify.curr_wp, 88U);

	notify_buf[1] = MTK_SH_ACTION_SET_CONFIG;
	KUNIT_EXPECT_EQ(test, mtk_sh_decode_notify(notify_buf,
						   sizeof(notify_buf), &notify),
			-EBADMSG);
}

static void mtk_sh_test_ns_to_chre_rate(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, mtk_sh_ns_to_chre_rate(80000000ULL), 12800U);
	KUNIT_EXPECT_EQ(test, mtk_sh_ns_to_chre_rate(20000000ULL), 51200U);
	KUNIT_EXPECT_EQ(test, mtk_sh_ns_to_chre_rate(10000000ULL), 102400U);
	KUNIT_EXPECT_EQ(test, mtk_sh_ns_to_chre_rate(66667000ULL), 15359U);
	KUNIT_EXPECT_EQ(test, mtk_sh_ns_to_chre_rate(0), 0U);
}

static void mtk_sh_test_ring_44b_stride_and_wrap(struct kunit *test)
{
	u8 ring_data[MTK_SH_DATA_UNIT_SIZE * 4];
	u8 linear[MTK_SH_DATA_UNIT_SIZE * 3];
	struct mtk_sh_frame f;
	u32 fifo_size, rp, wp, tail, pos, next;

	KUNIT_EXPECT_EQ(test, MTK_SH_DATA_UNIT_SIZE, 44);
	fifo_size = mtk_sh_ring_fifo_size(SZ_1M);
	KUNIT_EXPECT_EQ(test, fifo_size, 0xfffc8U);
	KUNIT_EXPECT_EQ(test, fifo_size % MTK_SH_DATA_UNIT_SIZE, 0U);
	KUNIT_EXPECT_EQ(test, mtk_sh_ring_fifo_size(sizeof(struct mtk_sh_ring)),
			0U);

	/* 4-slot ring where wp wraps past end (rp = slot 2, wp = slot 1). */
	memset(ring_data, 0, sizeof(ring_data));
	fill_scalar_frame(ring_data, MTK_SH_TYPE_LIGHT - 1,
			  MTK_SH_DATA_ACTION, 300, 512);
	fill_vec_frame(ring_data + MTK_SH_DATA_UNIT_SIZE * 2,
		       MTK_SH_TYPE_ACCEL - 1, MTK_SH_DATA_ACTION, 100, -12);
	fill_vec_frame(ring_data + MTK_SH_DATA_UNIT_SIZE * 3,
		       MTK_SH_TYPE_GYRO - 1, MTK_SH_DATA_ACTION, 200, 34);

	rp = MTK_SH_DATA_UNIT_SIZE * 2;
	wp = MTK_SH_DATA_UNIT_SIZE;
	tail = sizeof(ring_data) - rp;
	memcpy(linear, ring_data + rp, tail);
	memcpy(linear + tail, ring_data, wp);

	pos = 0;
	KUNIT_ASSERT_EQ(test, mtk_sh_next_frame(linear, tail + wp, pos,
						&f, &next), 0);
	KUNIT_EXPECT_EQ(test, f.type, MTK_SH_TYPE_ACCEL);
	KUNIT_EXPECT_EQ(test, f.timestamp, 100ULL);
	KUNIT_EXPECT_EQ(test, (s32)get_unaligned_le32(f.payload), -12);
	KUNIT_EXPECT_EQ(test, next, 44U);
	pos = next;

	KUNIT_ASSERT_EQ(test, mtk_sh_next_frame(linear, tail + wp, pos,
						&f, &next), 0);
	KUNIT_EXPECT_EQ(test, f.type, MTK_SH_TYPE_GYRO);
	KUNIT_EXPECT_EQ(test, f.timestamp, 200ULL);
	KUNIT_EXPECT_EQ(test, (s32)get_unaligned_le32(f.payload), 34);
	KUNIT_EXPECT_EQ(test, next, 88U);
	pos = next;

	KUNIT_ASSERT_EQ(test, mtk_sh_next_frame(linear, tail + wp, pos,
						&f, &next), 0);
	KUNIT_EXPECT_EQ(test, f.type, MTK_SH_TYPE_LIGHT);
	KUNIT_EXPECT_EQ(test, f.timestamp, 300ULL);
	KUNIT_EXPECT_EQ(test, (s32)get_unaligned_le32(f.payload), 512);
	KUNIT_EXPECT_EQ(test, next, 132U);
}

static struct kunit_case mtk_sh_test_cases[] = {
	KUNIT_CASE(mtk_sh_test_scales),
	KUNIT_CASE(mtk_sh_test_planted_wrong_scale),
	KUNIT_CASE(mtk_sh_test_config_cmd_layout),
	KUNIT_CASE(mtk_sh_test_action_messages_layout),
	KUNIT_CASE(mtk_sh_test_planted_wrong_layout),
	KUNIT_CASE(mtk_sh_set_cust_frame_test),
	KUNIT_CASE(mtk_sh_test_frame_size),
	KUNIT_CASE(mtk_sh_test_ring_valid),
	KUNIT_CASE(mtk_sh_test_frames_in_order),
	KUNIT_CASE(mtk_sh_test_unknown_type_is_rejected),
	KUNIT_CASE(mtk_sh_test_truncated_frame_is_rejected),
	KUNIT_CASE(mtk_sh_test_position_outside_buffer),
	KUNIT_CASE(mtk_sh_test_nanohub_crc32),
	KUNIT_CASE(mtk_sh_test_chre_config_packet),
	KUNIT_CASE(mtk_sh_test_chre_ack_reply_decode),
	KUNIT_CASE(mtk_sh_test_ns_to_chre_rate),
	KUNIT_CASE(mtk_sh_test_ring_44b_stride_and_wrap),
	{}
};

static struct kunit_suite mtk_sh_test_suite = {
	.name = "mtk-sensorhub-ring",
	.test_cases = mtk_sh_test_cases,
};

kunit_test_suite(mtk_sh_test_suite);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KUnit tests for the MediaTek SCP sensorhub ring parser");
