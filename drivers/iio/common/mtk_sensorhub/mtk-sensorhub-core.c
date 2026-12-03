// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek SCP sensorhub: the IPI client.
 *
 * The preload steps, in the order the vendor's stack does them
 * (scratch/wt/sensors/tmp/vendor/sensors/SCP_nanoHub.c, and the cezanne port at
 * cezanne-linux-port/linux/drivers/scp/sensor/mtk_nanohub_ipi.c):
 *
 *  1. the AP maps a ring in DRAM and tells the SCP where it is with
 *     SENSOR_HUB_SET_CONFIG (SCP_sensorHub.h:340-354) - the firmware keeps the
 *     address and writes samples there;
 *  2. per sensor, SENSOR_HUB_ACTIVATE and SENSOR_HUB_SET_DELAY or the newer
 *     ConfigCmd with CONFIG_CMD_ENABLE (:58-70), and SENSOR_HUB_SET_CUST for
 *     calibration (:357-370);
 *  3. the SCP raises IPI 8 with SENSOR_HUB_NOTIFY (:495-511) carrying its write
 *     pointer, and the AP copies the frames from its read pointer to that write
 *     pointer and advances the read pointer.
 *
 * This file is the transport and the bookkeeping; the IIO devices that consume
 * the frames come in the next step, which is why every stage logs its own line:
 * on a trial that stalls, dmesg then says which of the three stopped.
 */
#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/remoteproc/mtk_scp.h>
#include <linux/spinlock.h>

#include "mtk-sensorhub.h"

/* how long an IPI_SENSOR SET_CONFIG ACK may take */
#define MTK_SH_ACK_TIMEOUT_MS		200
/* CHRE handshake timeouts and retry limit (nanohub/comms.c) */
#define MTK_SH_CHRE_ACK_TIMEOUT_MS	100
#define MTK_SH_CHRE_REPLY_TIMEOUT_MS	70
#define MTK_SH_CHRE_MAX_RETRIES		10
/* the ring the vendor reserves for the hub: SENS_MEM_ID, 1 MiB */
#define MTK_SH_RING_MIN_SIZE		SZ_4K

static void mtk_sh_note_first_frame(struct mtk_sh *sh, u8 type)
{
	if (type >= MTK_SH_TYPE_MAX || test_and_set_bit(type, sh->first_seen))
		return;

	dev_info(sh->dev, "first frame of sensor type %u arrived\n", type);
}

/*
 * Read the bytes the SCP has written since our read pointer into sh->buf and
 * walk the frames there: the parser needs whole frames, and the ring can wrap,
 * so the copy is what makes the walk linear.
 */
static void mtk_sh_drain(struct mtk_sh *sh)
{
	struct mtk_sh_ring __iomem *hdr = sh->ring;
	u8 __iomem *data = sh->ring + sizeof(struct mtk_sh_ring);
	struct mtk_sh_frame frame;
	u32 rp, wp, size, next;
	size_t len, pos = 0;
	int ret;

	mutex_lock(&sh->lock);

	rp = readl(&hdr->rp);
	wp = readl(&hdr->wp);
	size = readl(&hdr->size);

	if (!size || size > sh->fifo_size || mtk_sh_ring_valid(rp, wp, size)) {
		dev_warn_once(sh->dev, "firmware reported an unusable ring\n");
		goto out_unlock;
	}

	if (wp > rp) {
		len = wp - rp;
		memcpy_fromio(sh->buf, data + rp, len);
	} else if (wp < rp) {
		size_t tail = size - rp;

		len = tail + wp;
		memcpy_fromio(sh->buf, data + rp, tail);
		if (wp)
			memcpy_fromio(sh->buf + tail, data, wp);
	} else {
		goto out_unlock;
	}

	while (pos < len) {
		ret = mtk_sh_next_frame(sh->buf, len, pos, &frame, &next);
		if (ret) {
			sh->errors++;
			dev_warn_ratelimited(sh->dev,
					     "dropping the ring at %zu (%d)\n",
					     pos, ret);
			break;
		}
		pos = next;
		if (frame.flush != MTK_SH_DATA_ACTION)
			continue;
		sh->frames++;
		mtk_sh_note_first_frame(sh, frame.type);
		mtk_sh_iio_push(sh, &frame);
	}

	writel(wp, &hdr->rp);
	sh->last_wp = wp;
	dev_dbg(sh->dev, "ring drained to %zu (rp %u wp %u, %u frames, %u errors)\n",
		pos, rp, wp, sh->frames, sh->errors);

out_unlock:
	mutex_unlock(&sh->lock);
}

static void mtk_sh_ipi_handler(void *data, unsigned int len, void *priv)
{
	struct mtk_sh *sh = priv;
	struct mtk_sh_notify notify;
	int ret;

	if (len >= 2 && ((const u8 *)data)[1] != MTK_SH_ACTION_NOTIFY)
		return;

	ret = mtk_sh_decode_notify(data, len, &notify);
	if (ret) {
		dev_warn_ratelimited(sh->dev, "invalid notify (%d, %u bytes)\n",
				     ret, len);
		return;
	}

	switch (notify.event) {
	case MTK_SH_NOTIFY_INIT_DONE:
		dev_info(sh->dev, "SCP sensorhub init done\n");
		complete(&sh->init_done);
		break;
	case MTK_SH_NOTIFY_DIRECT_PUSH:
	case MTK_SH_NOTIFY_FIFO_FULL:
		mtk_sh_drain(sh);
		break;
	default:
		dev_dbg(sh->dev, "notify event %u wp %u\n",
			notify.event, notify.curr_wp);
		break;
	}
}

static void mtk_sh_chre_ipi_handler(void *data, unsigned int len, void *priv)
{
	struct mtk_sh *sh = priv;
	unsigned long flags;

	if (len > sizeof(sh->chre_rx_buf)) {
		dev_warn_ratelimited(sh->dev, "CHRE RX truncated (%u > %zu)\n",
				     len, sizeof(sh->chre_rx_buf));
		len = sizeof(sh->chre_rx_buf);
	}

	spin_lock_irqsave(&sh->chre_rx_lock, flags);
	memcpy(sh->chre_rx_buf, data, len);
	sh->chre_rx_len = len;
	spin_unlock_irqrestore(&sh->chre_rx_lock, flags);

	complete(&sh->chre_rx_comp);
}

int mtk_sh_send(struct mtk_sh *sh, const u8 *msg, int len, const char *what)
{
	int ret;

	if (len < 0)
		return len;

	ret = scp_ipi_send(sh->scp, SCP_IPI_SENSOR, msg, len,
			   MTK_SH_ACK_TIMEOUT_MS);
	if (ret)
		dev_warn(sh->dev, "%s: ipi_send failed %d\n", what, ret);
	else
		dev_dbg(sh->dev, "%s sent (%d bytes)\n", what, len);

	return ret;
}

static int mtk_sh_set_config(struct mtk_sh *sh)
{
	u8 msg[MTK_SH_SET_CONFIG_LEN];
	int len;

	len = mtk_sh_encode_set_config(msg, sizeof(msg), 0,
				       (u32)sh->ring_phys, sh->fifo_size,
				       0, ktime_get_ns());
	return mtk_sh_send(sh, msg, len, "SET_CONFIG");
}

static int mtk_sh_chre_read_and_ack(struct mtk_sh *sh, u8 *rx_buf,
				    size_t max_len, unsigned int *rx_len)
{
	unsigned long flags;
	unsigned int len;
	__le32 got_size;

	spin_lock_irqsave(&sh->chre_rx_lock, flags);
	len = min_t(unsigned int, sh->chre_rx_len, max_len);
	memcpy(rx_buf, sh->chre_rx_buf, len);
	spin_unlock_irqrestore(&sh->chre_rx_lock, flags);

	/* Rearm completion before ringing IPI_CHREX so fast replies are never missed. */
	reinit_completion(&sh->chre_rx_comp);
	got_size = cpu_to_le32(len);
	*rx_len = len;

	return scp_ipi_send(sh->scp, SCP_IPI_CHREX, &got_size,
			    sizeof(got_size), 0);
}

static int mtk_sh_chre_write_locked(struct mtk_sh *sh, const u8 *pkt,
				    size_t len, u32 seq)
{
	u8 rx_buf[sizeof(sh->chre_rx_buf)];
	const u8 *payload;
	unsigned int rx_len;
	u32 rx_seq, reason;
	u8 payload_len;
	int attempt, ret = -EIO;

	for (attempt = 0; attempt < MTK_SH_CHRE_MAX_RETRIES; attempt++) {
		reinit_completion(&sh->chre_rx_comp);
		ret = scp_ipi_send(sh->scp, SCP_IPI_CHRE, pkt, len, 0);
		if (ret)
			return ret;

		if (!wait_for_completion_timeout(&sh->chre_rx_comp,
				msecs_to_jiffies(MTK_SH_CHRE_ACK_TIMEOUT_MS)))
			return -ETIMEDOUT;

		ret = mtk_sh_chre_read_and_ack(sh, rx_buf, sizeof(rx_buf),
					       &rx_len);
		if (ret)
			return ret;

		ret = mtk_sh_decode_chre_packet(rx_buf, rx_len, &rx_seq,
						&reason, &payload, &payload_len);
		if (ret)
			return ret;
		if (rx_seq != seq)
			return -EBADMSG;

		if (reason == MTK_SH_CMD_NACK) {
			udelay(10);
			ret = -EIO;
			continue;
		}
		if (reason == MTK_SH_CMD_BUSY) {
			usleep_range(100000, 200000);
			ret = -EBUSY;
			continue;
		}
		if (reason == MTK_SH_CMD_WRITE) {
			if (payload_len < 1 || !payload) {
				dev_warn(sh->dev, "CHRE short write reply (seq=%u plen=%u)\n",
					 rx_seq, payload_len);
				return -EBADMSG;
			}
			return payload[0] == 1 ? 0 : -EIO;
		}
		if (reason != MTK_SH_CMD_ACK) {
			dev_warn(sh->dev, "CHRE unexpected reply seq=%u reason=%#x plen=%u\n",
				 rx_seq, reason, payload_len);
			return -EPROTO;
		}

		if (!wait_for_completion_timeout(&sh->chre_rx_comp,
				msecs_to_jiffies(MTK_SH_CHRE_REPLY_TIMEOUT_MS)))
			return -ETIMEDOUT;

		ret = mtk_sh_chre_read_and_ack(sh, rx_buf, sizeof(rx_buf),
					       &rx_len);
		if (ret)
			return ret;

		ret = mtk_sh_decode_chre_packet(rx_buf, rx_len, &rx_seq,
						&reason, &payload, &payload_len);
		if (ret)
			return ret;
		if (rx_seq != seq || payload_len < 1 || !payload)
			return -EBADMSG;

		return payload[0] == 1 ? 0 : -EIO;
	}

	return ret;
}

int mtk_sh_chre_write(struct mtk_sh *sh, const u8 *pkt, size_t len, u32 seq)
{
	int ret;

	mutex_lock(&sh->tx_lock);
	ret = mtk_sh_chre_write_locked(sh, pkt, len, seq);
	mutex_unlock(&sh->tx_lock);

	return ret;
}

int mtk_sh_dvfs_vote(struct mtk_sh *sh, bool enable)
{
	/*
	 * mtk_scp already keeps the SCP on mainpll_d2_d4 (136.5 MHz); sending
	 * SCP_IPI_DVFS_SET_FREQ without programming EXPECTED_FREQ_REG triggers
	 * an SCP watchdog reset on MT6785.
	 */
	return 0;
}

int mtk_sh_chre_config(struct mtk_sh *sh, u8 type, bool enable,
		       u64 period_ns, u64 latency_ns)
{
	u8 pkt[MTK_SH_CHRE_CONFIG_PKT_LEN];
	u8 cmd = enable ? MTK_SH_CFG_ENABLE : MTK_SH_CFG_DISABLE;
	u32 seq;
	int len, ret;

	if (type >= MTK_SH_TYPE_MAX)
		return -EINVAL;

	mutex_lock(&sh->tx_lock);

	if (enable && !sh->active_mask) {
		ret = mtk_sh_dvfs_vote(sh, true);
		if (ret)
			goto out_unlock;
	}

	seq = ++sh->chre_seq;
	len = mtk_sh_encode_chre_config(pkt, sizeof(pkt), seq, type, cmd,
					enable ? period_ns : 0,
					enable ? latency_ns : 0, 0);
	if (len < 0) {
		ret = len;
		goto out_unlock;
	}

	ret = mtk_sh_chre_write_locked(sh, pkt, len, seq);
	if (ret)
		goto out_unlock;

	if (enable) {
		sh->active_mask |= BIT(type);
	} else {
		sh->active_mask &= ~BIT(type);
		if (!sh->active_mask)
			mtk_sh_dvfs_vote(sh, false);
	}

out_unlock:
	mutex_unlock(&sh->tx_lock);
	return ret;
}

/*
 * Stage 1 sensorhub scope: ICM-40607 accelerometer and gyroscope.
 */
static struct mtk_sh_sensor mtk_sh_sensors[] = {
	{ "accel", MTK_SH_TYPE_ACCEL, 50 },
	{ "gyro", MTK_SH_TYPE_GYRO, 50 },
};

static int mtk_sh_debugfs_show(struct seq_file *s, void *unused)
{
	struct mtk_sh *sh = s->private;
	struct mtk_sh_ring __iomem *hdr = sh->ring;

	seq_printf(s, "ring phys %pa size %zu fifo %u\n",
		   &sh->ring_phys, sh->ring_size, sh->fifo_size);
	seq_printf(s, "rp %u wp %u size %u last_wp %u\n",
		   readl(&hdr->rp), readl(&hdr->wp), readl(&hdr->size),
		   sh->last_wp);
	seq_printf(s, "frames %u errors %u active 0x%x\n",
		   sh->frames, sh->errors, sh->active_mask);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mtk_sh_debugfs);

static int mtk_sh_map_ring(struct mtk_sh *sh)
{
	struct mtk_sh_ring __iomem *hdr;
	struct resource res;
	u32 fifo_size;
	int ret;

	ret = of_reserved_mem_region_to_resource(sh->dev->of_node, 0, &res);
	if (ret)
		return dev_err_probe(sh->dev, ret, "cannot read the ring's region\n");

	sh->ring_size = resource_size(&res);
	if (sh->ring_size < MTK_SH_RING_MIN_SIZE)
		return dev_err_probe(sh->dev, -EINVAL, "ring too small: %zu\n",
				     sh->ring_size);

	fifo_size = mtk_sh_ring_fifo_size(sh->ring_size);
	if (!fifo_size)
		return dev_err_probe(sh->dev, -EINVAL, "invalid ring fifo size\n");

	sh->fifo_size = fifo_size;
	sh->buf = devm_kzalloc(sh->dev, sh->fifo_size, GFP_KERNEL);
	if (!sh->buf)
		return -ENOMEM;

	sh->ring_phys = res.start;
	sh->ring = devm_ioremap(sh->dev, sh->ring_phys, sh->ring_size);
	if (!sh->ring)
		return dev_err_probe(sh->dev, -ENOMEM, "cannot map the ring\n");

	/* a ring left over from a previous boot may hold stale pointers */
	hdr = sh->ring;
	writel(0, &hdr->rp);
	writel(0, &hdr->wp);
	writel(sh->fifo_size, &hdr->size);

	dev_info(sh->dev, "ring mapped: %pa, %zu bytes (fifo %u)\n",
		 &sh->ring_phys, sh->ring_size, sh->fifo_size);

	return 0;
}

static void mtk_sh_replay_calibration(struct mtk_sh *sh,
				      const struct mtk_sh_sensor *s)
{
	char name[64];
	u8 msg[MTK_SH_SET_CUST_LEN(MTK_SH_SET_CUST_MAX_WORDS)];
	const struct firmware *fw;
	int len;

	snprintf(name, sizeof(name), "mediatek/rosemary/sensor-cali-%s.bin", s->name);
	if (firmware_request_nowarn(&fw, name, sh->dev))
		return;

	len = mtk_sh_build_set_cust(msg, sizeof(msg), s->type, fw->data, fw->size);
	if (len > 0)
		mtk_sh_send(sh, msg, len, "SET_CUST_CALI");
	else
		dev_warn(sh->dev, "%s: invalid calibration blob (%zu bytes, %d)\n",
			 name, fw->size, len);
	release_firmware(fw);
}

static int mtk_sh_probe(struct platform_device *pdev)
{
	struct mtk_sh *sh;
	size_t i;
	int ret;

	sh = devm_kzalloc(&pdev->dev, sizeof(*sh), GFP_KERNEL);
	if (!sh)
		return -ENOMEM;

	sh->dev = &pdev->dev;
	sh->sensors = mtk_sh_sensors;
	sh->num_sensors = ARRAY_SIZE(mtk_sh_sensors);
	mutex_init(&sh->lock);
	mutex_init(&sh->tx_lock);
	spin_lock_init(&sh->chre_rx_lock);
	init_completion(&sh->chre_rx_comp);
	init_completion(&sh->init_done);

	sh->scp = scp_get(pdev);
	if (!sh->scp)
		return -EPROBE_DEFER;

	ret = rproc_boot(scp_get_rproc(sh->scp));
	if (ret) {
		scp_put(sh->scp);
		return dev_err_probe(sh->dev, ret, "failed to boot SCP\n");
	}

	ret = mtk_sh_map_ring(sh);
	if (ret)
		goto err_rproc_shutdown;

	ret = scp_ipi_register(sh->scp, SCP_IPI_SENSOR, mtk_sh_ipi_handler, sh);
	if (ret) {
		dev_err_probe(sh->dev, ret, "cannot register IPI %d\n",
			      SCP_IPI_SENSOR);
		goto err_rproc_shutdown;
	}
	dev_info(sh->dev, "IPI %d registered\n", SCP_IPI_SENSOR);

	ret = scp_ipi_register(sh->scp, SCP_IPI_CHRE, mtk_sh_chre_ipi_handler,
			       sh);
	if (ret) {
		dev_err_probe(sh->dev, ret, "cannot register IPI %d\n",
			      SCP_IPI_CHRE);
		goto err_unreg_sensor;
	}
	dev_info(sh->dev, "IPI %d registered\n", SCP_IPI_CHRE);

	sh->debugfs = debugfs_create_dir(dev_name(sh->dev), NULL);
	debugfs_create_file("ring", 0444, sh->debugfs, sh, &mtk_sh_debugfs_fops);

	platform_set_drvdata(pdev, sh);

	/* Wait for the SCP sensorhub task to announce init done before SET_CONFIG */
	wait_for_completion_timeout(&sh->init_done, msecs_to_jiffies(2500));

	/* announce the DRAM FIFO once before any sensor is used */
	ret = mtk_sh_set_config(sh);
	if (ret)
		goto err_remove_debugfs;

	for (i = 0; i < sh->num_sensors; i++)
		mtk_sh_replay_calibration(sh, &sh->sensors[i]);

	/*
	 * The IIO devices are what the user sees; each sensor is enabled via
	 * CHRE ConfigCmd when its buffer is enabled, so nothing samples at probe.
	 */
	ret = mtk_sh_iio_register(sh);
	if (ret)
		goto err_remove_debugfs;

	return 0;

err_remove_debugfs:
	debugfs_remove_recursive(sh->debugfs);
	scp_ipi_unregister(sh->scp, SCP_IPI_CHRE);
err_unreg_sensor:
	scp_ipi_unregister(sh->scp, SCP_IPI_SENSOR);
err_rproc_shutdown:
	rproc_shutdown(scp_get_rproc(sh->scp));
	scp_put(sh->scp);
	return ret;
}

static void mtk_sh_remove(struct platform_device *pdev)
{
	struct mtk_sh *sh = platform_get_drvdata(pdev);

	debugfs_remove_recursive(sh->debugfs);
	scp_ipi_unregister(sh->scp, SCP_IPI_CHRE);
	scp_ipi_unregister(sh->scp, SCP_IPI_SENSOR);
	rproc_shutdown(scp_get_rproc(sh->scp));
	scp_put(sh->scp);
}

static const struct of_device_id mtk_sh_of_match[] = {
	{ .compatible = "mediatek,mt6785-sensorhub" },
	{}
};
MODULE_DEVICE_TABLE(of, mtk_sh_of_match);

static struct platform_driver mtk_sh_driver = {
	.probe = mtk_sh_probe,
	.remove = mtk_sh_remove,
	.driver = {
		.name = "mtk6785-sensorhub",
		.of_match_table = mtk_sh_of_match,
	},
};
module_platform_driver(mtk_sh_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MediaTek SCP sensorhub IPI client");
