// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek SCP sensorhub: encoders for the messages to the hub.
 *
 * The vendor userland and HAL build these structures in host order and pass
 * them to the SCP build of the same header, which is little-endian ARM, so the
 * encoders write little-endian explicitly: the same buffers then also work from
 * a big-endian host and can be checked byte by byte in a test.
 */
#include <linux/math64.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "mtk-sensorhub-msg.h"

#define MTK_SH_HDR_LEN	4	/* sensorType, action, errCode/event, reserve */

/*
 * Unreflected MSB-first CRC-32/MPEG-2 nibble table (polynomial 0x04C11DB7)
 * matching nanoHub comms.c.
 */
static const u32 mtk_sh_crc_table[16] = {
	0x00000000, 0x04C11DB7, 0x09823B6E, 0x0D4326D9,
	0x130476DC, 0x17C56B6B, 0x1A864DB2, 0x1E475005,
	0x2608EDB8, 0x22C9F00F, 0x2F8AD6D6, 0x2B4BCB61,
	0x350C9B64, 0x31CD86D3, 0x3C8EA00A, 0x384FBDBD,
};

static u32 mtk_sh_crc32_word(u32 crc, u32 word)
{
	int i;

	crc ^= word;
	for (i = 0; i < 8; i++)
		crc = (crc << 4) ^ mtk_sh_crc_table[crc >> 28];

	return crc;
}

u32 mtk_sh_nanohub_crc32(const u8 *buf, size_t len, u32 init)
{
	u32 crc = init;
	size_t i;

	for (i = 0; i + 4 <= len; i += 4)
		crc = mtk_sh_crc32_word(crc, get_unaligned_le32(buf + i));

	if (i < len) {
		u32 word = 0;
		size_t j;

		for (j = 0; j < len - i; j++)
			word |= (u32)buf[i + j] << (j * 8);
		crc = mtk_sh_crc32_word(crc, word);
	}

	return crc;
}

u32 mtk_sh_ns_to_chre_rate(u64 period_ns)
{
	if (!period_ns)
		return 0;

	return div64_u64(1024000000000ULL, period_ns);
}

static int mtk_sh_check(u8 *buf, size_t size, size_t need)
{
	if (!buf || size < need)
		return -ENOSPC;

	memset(buf, 0, need);
	return 0;
}

int mtk_sh_encode_config_cmd(u8 *buf, size_t size, u8 sensor_type, u8 cmd,
			     u32 rate, u64 latency, u16 flags)
{
	int ret = mtk_sh_check(buf, size, sizeof(struct mtk_sh_config_cmd));

	if (ret)
		return ret;

	put_unaligned_le32(MTK_SH_EVT_NO_SENSOR_CONFIG, buf);
	put_unaligned_le64(latency, buf + 4);
	put_unaligned_le32(rate, buf + 12);
	buf[16] = sensor_type;
	buf[17] = cmd;
	put_unaligned_le16(flags, buf + 18);

	return sizeof(struct mtk_sh_config_cmd);
}

int mtk_sh_encode_activate(u8 *buf, size_t size, u8 sensor_type, bool enable)
{
	int ret = mtk_sh_check(buf, size, MTK_SH_ACTIVATE_LEN);

	if (ret)
		return ret;

	buf[0] = sensor_type;
	buf[1] = MTK_SH_ACTION_ACTIVATE;
	put_unaligned_le32(enable ? 1 : 0, buf + 4);

	return MTK_SH_ACTIVATE_LEN;
}

int mtk_sh_encode_set_delay(u8 *buf, size_t size, u8 sensor_type, u32 delay_ms)
{
	int ret = mtk_sh_check(buf, size, MTK_SH_SET_DELAY_LEN);

	if (ret)
		return ret;

	buf[0] = sensor_type;
	buf[1] = MTK_SH_ACTION_SET_DELAY;
	put_unaligned_le32(delay_ms, buf + 4);

	return MTK_SH_SET_DELAY_LEN;
}

int mtk_sh_encode_batch(u8 *buf, size_t size, u8 sensor_type, u8 flag,
			u32 period_ms, u32 timeout_ms)
{
	int ret = mtk_sh_check(buf, size, MTK_SH_BATCH_LEN);

	if (ret)
		return ret;

	buf[0] = sensor_type;
	buf[1] = MTK_SH_ACTION_BATCH;
	buf[2] = flag;
	put_unaligned_le32(period_ms, buf + 4);
	put_unaligned_le32(timeout_ms, buf + 8);

	return MTK_SH_BATCH_LEN;
}

int mtk_sh_encode_set_config(u8 *buf, size_t size, u8 sensor_type, u32 base,
			     u32 ring_size, u64 ap_ts, u64 arch_counter)
{
	int ret = mtk_sh_check(buf, size, MTK_SH_SET_CONFIG_LEN);

	if (ret)
		return ret;

	buf[0] = sensor_type;
	buf[1] = MTK_SH_ACTION_SET_CONFIG;
	put_unaligned_le32(base, buf + 4);
	put_unaligned_le32(ring_size, buf + 8);
	put_unaligned_le64(ap_ts, buf + 12);
	put_unaligned_le64(arch_counter, buf + 20);

	return MTK_SH_SET_CONFIG_LEN;
}

int mtk_sh_encode_set_cust(u8 *buf, size_t size, u8 sensor_type,
			   enum mtk_sh_cust_action cust,
			   const u32 *data, size_t words)
{
	size_t len = MTK_SH_SET_CUST_LEN(words);
	size_t i;
	int ret;

	ret = mtk_sh_check(buf, size, len);
	if (ret)
		return ret;

	buf[0] = sensor_type;
	buf[1] = MTK_SH_ACTION_SET_CUST;
	put_unaligned_le32(cust, buf + MTK_SH_HDR_LEN);
	for (i = 0; i < words; i++)
		put_unaligned_le32(data[i], buf + MTK_SH_HDR_LEN + 4 + 4 * i);

	return len;
}

int mtk_sh_build_set_cust(u8 *buf, size_t size, u8 sensor_type,
			  const void *calib, size_t calib_len)
{
	u32 words[MTK_SH_SET_CUST_MAX_WORDS];
	size_t nwords, i;

	if (!calib || !calib_len || (calib_len % 4) != 0)
		return -EINVAL;
	if (calib_len > MTK_SH_SET_CUST_MAX_BYTES)
		return -E2BIG;

	nwords = calib_len / 4;
	for (i = 0; i < nwords; i++)
		words[i] = get_unaligned_le32((const u8 *)calib + 4 * i);

	return mtk_sh_encode_set_cust(buf, size, sensor_type,
				      MTK_SH_CUST_SET_CALI, words, nwords);
}

int mtk_sh_encode_chre_config(u8 *buf, size_t size, u32 seq, u8 sensor_type,
			      u8 cmd, u64 period_ns, u64 latency_ns, u16 flags)
{
	const size_t body_len = MTK_SH_CHRE_HDR_LEN +
				sizeof(struct mtk_sh_config_cmd);
	u32 crc;
	int ret;

	ret = mtk_sh_check(buf, size, MTK_SH_CHRE_CONFIG_PKT_LEN);
	if (ret)
		return ret;

	buf[0] = MTK_SH_COMMS_SYNC;
	put_unaligned_le32(seq, buf + 1);
	put_unaligned_le32(MTK_SH_CMD_WRITE, buf + 5);
	buf[9] = sizeof(struct mtk_sh_config_cmd);

	ret = mtk_sh_encode_config_cmd(buf + MTK_SH_CHRE_HDR_LEN,
				       size - MTK_SH_CHRE_HDR_LEN,
				       sensor_type, cmd,
				       mtk_sh_ns_to_chre_rate(period_ns),
				       latency_ns, flags);
	if (ret < 0)
		return ret;

	crc = mtk_sh_nanohub_crc32(buf, body_len, ~0U);
	put_unaligned_le32(crc, buf + body_len);

	return MTK_SH_CHRE_CONFIG_PKT_LEN;
}

int mtk_sh_decode_chre_packet(const u8 *buf, size_t len, u32 *seq, u32 *reason,
			      const u8 **payload, u8 *payload_len)
{
	u32 calc_crc, pkt_crc;
	u8 plen;

	if (!buf || len < MTK_SH_CHRE_MIN_PKT_LEN)
		return -EBADMSG;

	if (buf[0] != MTK_SH_COMMS_SYNC)
		return -EBADMSG;

	plen = buf[9];
	if (len != (size_t)MTK_SH_CHRE_MIN_PKT_LEN + plen)
		return -EBADMSG;

	calc_crc = mtk_sh_nanohub_crc32(buf, MTK_SH_CHRE_HDR_LEN + plen, ~0U);
	pkt_crc = get_unaligned_le32(buf + MTK_SH_CHRE_HDR_LEN + plen);
	if (calc_crc != pkt_crc)
		return -EBADMSG;

	if (seq)
		*seq = get_unaligned_le32(buf + 1);
	if (reason)
		*reason = get_unaligned_le32(buf + 5);
	if (payload)
		*payload = plen ? (buf + MTK_SH_CHRE_HDR_LEN) : NULL;
	if (payload_len)
		*payload_len = plen;

	return 0;
}

int mtk_sh_decode_notify(const u8 *buf, size_t len,
			 struct mtk_sh_notify *notify)
{
	if (!buf || !notify)
		return -EINVAL;

	if (len < MTK_SH_NOTIFY_MIN_LEN)
		return -EBADMSG;

	notify->sensor_type = buf[0];
	notify->action = buf[1];
	notify->event = buf[2];
	notify->curr_wp = get_unaligned_le32(buf + 4);

	if (notify->action != MTK_SH_ACTION_NOTIFY)
		return -EBADMSG;

	return 0;
}
