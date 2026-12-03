/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MediaTek SCP sensorhub: private state shared by the client and the IIO layer.
 */
#ifndef __MTK_SENSORHUB_H
#define __MTK_SENSORHUB_H

#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/mutex.h>
#include <linux/remoteproc/mtk_scp.h>
#include <linux/spinlock.h>
#include <linux/types.h>

#include "mtk-sensorhub-msg.h"
#include "mtk-sensorhub-ring.h"

/* one sensor of the board, as the client enables it and IIO exposes it */
struct mtk_sh_sensor {
	const char *name;
	u8 type;
	u32 rate_hz;
	struct iio_dev *indio;
};

struct mtk_sh {
	struct device *dev;
	struct mtk_scp *scp;
	void __iomem *ring;
	u8 *buf;			/* a copy of the ring, for the parser */
	phys_addr_t ring_phys;
	size_t ring_size;
	u32 fifo_size;
	struct mutex lock;		/* serialises ring drain and stats */
	struct mutex tx_lock;		/* serialises CHRE transactions */
	struct completion chre_rx_comp;
	struct completion init_done;
	spinlock_t chre_rx_lock;
	u8 chre_rx_buf[288];
	unsigned int chre_rx_len;
	u32 chre_seq;
	unsigned int active_mask;
	struct mtk_sh_sensor *sensors;
	unsigned int num_sensors;
	u32 last_wp;
	unsigned int frames;
	unsigned int errors;
	unsigned long first_seen[BITS_TO_LONGS(MTK_SH_TYPE_MAX)];
	struct dentry *debugfs;
};

int mtk_sh_send(struct mtk_sh *sh, const u8 *msg, int len, const char *what);
int mtk_sh_dvfs_vote(struct mtk_sh *sh, bool enable);
int mtk_sh_chre_write(struct mtk_sh *sh, const u8 *pkt, size_t len, u32 seq);
int mtk_sh_chre_config(struct mtk_sh *sh, u8 type, bool enable,
		       u64 period_ns, u64 latency_ns);

int mtk_sh_iio_register(struct mtk_sh *sh);
void mtk_sh_iio_push(struct mtk_sh *sh, const struct mtk_sh_frame *frame);

#endif /* __MTK_SENSORHUB_H */
