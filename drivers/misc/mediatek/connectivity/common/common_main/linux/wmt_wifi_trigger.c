// SPDX-License-Identifier: GPL-2.0
/*
 * wmt_wifi_trigger.c - /dev/wmtWifi Wi-Fi power node for the begonia (MT6785)
 * WMT/connsys forward-port.
 *
 * The stock node is the vendor wlan adaptor (wlan/adaptor/wmt_cdev_wifi.c),
 * which was not part of the begonia sources this port started from. This file
 * carries the parts of that adaptor the port uses, following the WMT-based
 * vendor copies (MT6763 and MT6771, kernel 4.4: HelloVolla
 * android_kernel_volla_mt6763 and gemian cosmo-linux-kernel-4.4,
 * drivers/misc/mediatek/connectivity/wlan/adaptor/wmt_cdev_wifi.c):
 *
 *  - a write of '1' / '0' turns Wi-Fi on / off through
 *    mtk_wcn_wmt_func_on/off(WMTDRV_TYPE_WIFI), with the adaptor's "powered"
 *    state and its write semaphore;
 *  - the whole-chip-reset contract with gen4m: on WMTRSTMSG_RESET_START gen4m
 *    calls wifi_reset_start(), which takes the write semaphore so no on/off
 *    runs during the reset; on RESET_END it calls wifi_reset_end(), which turns
 *    Wi-Fi on again if it was on before the reset, then releases the semaphore.
 *    The WMT core removes the wlan driver at the reset (wmt_func_wifi_off), so
 *    without this Wi-Fi stays off after every reset;
 *  - update_driver_loaded_status() from gen4m, used as the adaptor does in its
 *    mode writes: a '1' while "powered" but with no wlan driver loaded (a reset
 *    that failed) turns Wi-Fi on again instead of answering "already on".
 *
 * Not carried: the 'S'/'P'/'A' mode writes and the p2p mode handler (the port
 * starts the access point through cfg80211, not through this node), and the
 * WR-BUF/RM-BUF NVRAM writes.
 */
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/semaphore.h>
#include <linux/uaccess.h>
#include <linux/printk.h>

#include "osal_typedef.h"
#include "wmt_exp.h"

/* begonia fwport: register the BTIF HIF with the WMT core (wmt_dev.c) before the
 * first func_on - replaces the userspace launcher's WMT_IOCTL_SET_STP_MODE. */
int wmt_dev_set_hif_btif(void);

/* as in the vendor adaptor and gen4m's gl_rst.h */
enum ENUM_RESET_STATUS {
	RESET_FAIL,
	RESET_SUCCESS
};

static DEFINE_SEMAPHORE(wr_mtx, 1);
static int powered;
static u32 driver_loaded;

void update_driver_loaded_status(u8 loaded)
{
	pr_info("[wmtWifi] driver loaded status: %u\n", loaded);
	driver_loaded = loaded;
}
EXPORT_SYMBOL(update_driver_loaded_status);

/* WMTRSTMSG_RESET_START (gen4m glResetCallback): hold off on/off writes. */
int wifi_reset_start(void)
{
	down(&wr_mtx);
	pr_info("[wmtWifi] whole chip reset start, Wi-Fi was %s\n",
		powered ? "on" : "off");
	return 0;
}
EXPORT_SYMBOL(wifi_reset_start);

/* RESET_END / RESET_END_FAIL (gen4m mtk_wifi_reset work): restore Wi-Fi. */
int wifi_reset_end(enum ENUM_RESET_STATUS status)
{
	int ret = 0;

	if (status == RESET_SUCCESS && powered == 1) {
		pr_warn("[wmtWifi] whole chip reset end, turning Wi-Fi on again\n");
		if (mtk_wcn_wmt_func_on(WMTDRV_TYPE_WIFI) == MTK_WCN_BOOL_FALSE) {
			pr_err("[wmtWifi] func_on(WIFI) after the reset failed\n");
			ret = -1;
		} else {
			pr_info("[wmtWifi] WIFI function ON after the reset\n");
		}
	} else if (status != RESET_SUCCESS) {
		/* as the vendor: a failed reset does not bring Wi-Fi back */
		pr_err("[wmtWifi] whole chip reset failed, Wi-Fi stays off\n");
	}
	up(&wr_mtx);
	return ret;
}
EXPORT_SYMBOL(wifi_reset_end);

static ssize_t wmt_wifi_trigger_write(struct file *filp, const char __user *buf,
				      size_t count, loff_t *ppos)
{
	ssize_t ret = -EIO;
	char c = 0;

	if (count == 0)
		return 0;
	if (get_user(c, buf))
		return -EFAULT;

	down(&wr_mtx);
	if (c == '1' || c == 1) {
		if (powered == 1 && driver_loaded == 0) {
			pr_info("[wmtWifi] Wi-Fi was turned off under the node, resetting its state\n");
			powered = 0;
		}
		if (powered == 1) {
			ret = count;
			goto out;
		}
		/* register BTIF as the STP transport first (else stp_init has no
		 * hif info); idempotent after the first call. */
		wmt_dev_set_hif_btif();
		if (mtk_wcn_wmt_func_on(WMTDRV_TYPE_WIFI) == MTK_WCN_BOOL_FALSE) {
			pr_err("[wmtWifi] func_on(WIFI) failed\n");
			goto out;
		}
		powered = 1;
		ret = count;
		pr_info("[wmtWifi] WIFI function ON\n");
	} else if (c == '0' || c == 0) {
		if (powered == 0) {
			ret = count;
			goto out;
		}
		if (mtk_wcn_wmt_func_off(WMTDRV_TYPE_WIFI) == MTK_WCN_BOOL_FALSE) {
			pr_err("[wmtWifi] func_off(WIFI) failed\n");
			goto out;
		}
		powered = 0;
		ret = count;
		pr_info("[wmtWifi] WIFI function OFF\n");
	} else {
		ret = -EINVAL;
	}
out:
	up(&wr_mtx);
	return ret;
}

static const struct file_operations wmt_wifi_trigger_fops = {
	.owner = THIS_MODULE,
	.write = wmt_wifi_trigger_write,
	.llseek = noop_llseek,
};

static struct miscdevice wmt_wifi_trigger_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "wmtWifi",
	.fops = &wmt_wifi_trigger_fops,
	.mode = 0660,
};

int wmt_wifi_trigger_init(void)
{
	int ret = misc_register(&wmt_wifi_trigger_dev);

	if (ret)
		pr_err("[wmtWifi] misc_register failed (%d)\n", ret);
	else
		pr_info("[wmtWifi] /dev/wmtWifi ready (begonia fwport trigger)\n");
	return ret;
}

void wmt_wifi_trigger_exit(void)
{
	misc_deregister(&wmt_wifi_trigger_dev);
}
