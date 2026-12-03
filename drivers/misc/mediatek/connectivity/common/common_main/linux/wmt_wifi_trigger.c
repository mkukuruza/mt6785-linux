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
#include <linux/mutex.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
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

enum wmt_wifi_state {
	WIFI_OFF = 0,
	WIFI_STARTING,
	WIFI_ON,
	WIFI_STOPPING,
	WIFI_RESETTING,
};

/*
 * Lock order when both are taken: func_op_lock -> state_lock.
 * state_lock protects only short in-memory state transitions; it is NEVER held
 * across mtk_wcn_wmt_func_on/off() or workqueue waits so whole-chip reset
 * callbacks (which only take state_lock) cannot AB-BA deadlock against writes.
 * func_op_lock serializes mtk_wcn_wmt_func_on/off() between /dev/wmtWifi writes
 * and reset_restore_work.
 */
static DEFINE_MUTEX(state_lock);
static DEFINE_MUTEX(func_op_lock);
static enum wmt_wifi_state wifi_state = WIFI_OFF;
static bool restore_after_reset;
static bool restore_work_pending;
static u32 state_gen;
static u32 driver_loaded;

static void wmt_wifi_reset_restore_fn(struct work_struct *work)
{
	MTK_WCN_BOOL ok;
	bool should_restore;
	u32 my_gen;

	mutex_lock(&func_op_lock);

	mutex_lock(&state_lock);
	should_restore = (wifi_state == WIFI_STARTING && restore_work_pending);
	restore_work_pending = false;
	my_gen = state_gen;
	mutex_unlock(&state_lock);

	if (!should_restore) {
		mutex_unlock(&func_op_lock);
		return;
	}

	pr_warn("[wmtWifi] whole chip reset end, turning Wi-Fi on again\n");
	ok = mtk_wcn_wmt_func_on(WMTDRV_TYPE_WIFI);

	mutex_lock(&state_lock);
	if (wifi_state == WIFI_STARTING && state_gen == my_gen) {
		if (ok == MTK_WCN_BOOL_FALSE) {
			pr_err("[wmtWifi] func_on(WIFI) after the reset failed\n");
			wifi_state = WIFI_OFF;
		} else {
			wifi_state = WIFI_ON;
			pr_info("[wmtWifi] WIFI function ON after the reset\n");
		}
	}
	mutex_unlock(&state_lock);

	mutex_unlock(&func_op_lock);
}

static DECLARE_WORK(reset_restore_work, wmt_wifi_reset_restore_fn);

void update_driver_loaded_status(u8 loaded)
{
	pr_info("[wmtWifi] driver loaded status: %u\n", loaded);
	mutex_lock(&state_lock);
	driver_loaded = loaded;
	mutex_unlock(&state_lock);
}
EXPORT_SYMBOL(update_driver_loaded_status);

/* WMTRSTMSG_RESET_START (gen4m glResetCallback): record state without blocking on func_on. */
int wifi_reset_start(void)
{
	mutex_lock(&state_lock);
	restore_after_reset = (wifi_state == WIFI_ON || wifi_state == WIFI_STARTING);
	wifi_state = WIFI_RESETTING;
	restore_work_pending = false;
	state_gen++;
	pr_info("[wmtWifi] whole chip reset start, Wi-Fi was %s\n",
		restore_after_reset ? "on" : "off");
	mutex_unlock(&state_lock);
	return 0;
}
EXPORT_SYMBOL(wifi_reset_start);

/* RESET_END / RESET_END_FAIL (gen4m mtk_wifi_reset work): schedule async Wi-Fi restore. */
int wifi_reset_end(enum ENUM_RESET_STATUS status)
{
	bool do_restore = false;

	mutex_lock(&state_lock);
	if (status == RESET_SUCCESS && restore_after_reset) {
		wifi_state = WIFI_STARTING;
		restore_work_pending = true;
		do_restore = true;
	} else {
		if (status != RESET_SUCCESS)
			pr_err("[wmtWifi] whole chip reset failed, Wi-Fi stays off\n");
		wifi_state = WIFI_OFF;
		restore_work_pending = false;
	}
	restore_after_reset = false;
	mutex_unlock(&state_lock);

	if (do_restore)
		schedule_work(&reset_restore_work);
	return 0;
}
EXPORT_SYMBOL(wifi_reset_end);

static ssize_t wmt_wifi_trigger_write(struct file *filp, const char __user *buf,
				      size_t count, loff_t *ppos)
{
	MTK_WCN_BOOL ok;
	char c = 0;

	if (count == 0)
		return 0;
	if (get_user(c, buf))
		return -EFAULT;

	if (c == '1' || c == 1) {
		u32 my_gen;

		/* Let any pending/active post-reset restore settle before checking state. */
		flush_work(&reset_restore_work);

		mutex_lock(&func_op_lock);
		mutex_lock(&state_lock);
		if (wifi_state == WIFI_ON && driver_loaded == 0) {
			pr_info("[wmtWifi] Wi-Fi was turned off under the node, resetting its state\n");
			wifi_state = WIFI_OFF;
		}
		if (wifi_state == WIFI_ON) {
			mutex_unlock(&state_lock);
			mutex_unlock(&func_op_lock);
			return count;
		}
		if (wifi_state == WIFI_RESETTING || wifi_state == WIFI_STARTING ||
		    wifi_state == WIFI_STOPPING) {
			mutex_unlock(&state_lock);
			mutex_unlock(&func_op_lock);
			return -EBUSY;
		}
		wifi_state = WIFI_STARTING;
		my_gen = state_gen;
		mutex_unlock(&state_lock);

		/* register BTIF as the STP transport first (else stp_init has no
		 * hif info); idempotent after the first call. */
		wmt_dev_set_hif_btif();
		ok = mtk_wcn_wmt_func_on(WMTDRV_TYPE_WIFI);

		mutex_lock(&state_lock);
		if (ok == MTK_WCN_BOOL_FALSE) {
			if (wifi_state == WIFI_STARTING && state_gen == my_gen)
				wifi_state = WIFI_OFF;
			mutex_unlock(&state_lock);
			mutex_unlock(&func_op_lock);
			pr_err("[wmtWifi] func_on(WIFI) failed\n");
			return -EIO;
		}
		if (wifi_state == WIFI_STARTING && state_gen == my_gen)
			wifi_state = WIFI_ON;
		mutex_unlock(&state_lock);
		mutex_unlock(&func_op_lock);

		pr_info("[wmtWifi] WIFI function ON\n");
		return count;
	}

	if (c == '0' || c == 0) {
		u32 my_gen;

		/* Cancel a queued restore or wait for an active one before stopping. */
		cancel_work_sync(&reset_restore_work);

		mutex_lock(&func_op_lock);
		mutex_lock(&state_lock);
		if (wifi_state == WIFI_STARTING && restore_work_pending) {
			restore_work_pending = false;
			wifi_state = WIFI_OFF;
		}
		if (wifi_state == WIFI_OFF) {
			mutex_unlock(&state_lock);
			mutex_unlock(&func_op_lock);
			return count;
		}
		if (wifi_state == WIFI_RESETTING || wifi_state == WIFI_STARTING ||
		    wifi_state == WIFI_STOPPING) {
			mutex_unlock(&state_lock);
			mutex_unlock(&func_op_lock);
			return -EBUSY;
		}
		wifi_state = WIFI_STOPPING;
		my_gen = state_gen;
		mutex_unlock(&state_lock);

		ok = mtk_wcn_wmt_func_off(WMTDRV_TYPE_WIFI);

		mutex_lock(&state_lock);
		if (ok == MTK_WCN_BOOL_FALSE) {
			if (wifi_state == WIFI_STOPPING && state_gen == my_gen)
				wifi_state = WIFI_ON;
			mutex_unlock(&state_lock);
			mutex_unlock(&func_op_lock);
			pr_err("[wmtWifi] func_off(WIFI) failed\n");
			return -EIO;
		}
		if (wifi_state == WIFI_STOPPING && state_gen == my_gen)
			wifi_state = WIFI_OFF;
		mutex_unlock(&state_lock);
		mutex_unlock(&func_op_lock);

		pr_info("[wmtWifi] WIFI function OFF\n");
		return count;
	}

	return -EINVAL;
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
	cancel_work_sync(&reset_restore_work);
	misc_deregister(&wmt_wifi_trigger_dev);
}
