// SPDX-License-Identifier: GPL-2.0-only
/*
 * MT6359 coulomb-counting fuel gauge. Calibration and current conversion
 * follow MediaTek mt6359_mt6785_gauge.c. The charge counter is signed and
 * free-running. Its changes are relative to a boot or rested voltage anchor.
 * No offset, spare PMIC registers or charger settings are written here.
 */
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/iio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/debugfs.h>
#include <linux/of.h>
#include <linux/seq_file.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>

#include "mt6359_gauge_calc.h"

/*
 * Two counters live in the gauge, and they are not the same register pair:
 *
 *   MT6359_FGADC_CAR_CON0/CON1   0xd16/0xd18   the coulomb counter, mapped as
 *                                              PMIC_FG_CAR_15_00/31_16
 *                                              (upmu_hw.h:8623-8628)
 *   MT6359_FGADC_NCAR_CON0/CON1  0xd24/0xd26   the *negative* counter, mapped as
 *                                              PMIC_FG_NCAR_15_00/31_16
 *                                              (upmu_hw.h:8647-8653), which only
 *                                              moves in the discharge direction
 *
 * The first version of this driver read the NCAR pair, which is why a phone on the
 * charger reported a counter of 0 and a current of 0 for as long as it was plugged in.
 */
#define MT6359_FGADC_CAR_CON0	0xd16
#define MT6359_FGADC_CAR_CON1	0xd18

/* The gauge itself must be switched on before either counter moves. */
#define MT6359_FGADC_CON0	0xd08
#define MT6359_FG_ON		BIT(0)	/* upmu_hw.h:8419-8422, PMIC_FG_ON */

/* Hardware current, in the vendor's own register (MTK: PMIC_FG_CURRENT_OUT). */
/* The vendor's averaged-current accumulator, 28 bits over two registers (upmu_hw.h:562-563). */
#define MT6359_FGADC_IAVG_CON0	0xd2c
#define MT6359_FGADC_IAVG_CON1	0xd2e

#define MT6359_FGADC_CUR_CON0	0xd8a

/* MT6785 upmu_hw.h: FG_SW_READ_PRE, FG_SW_CLEAR and FG_LATCHDATA_ST. */
#define MT6359_FGADC_CON1		0xd0a
#define MT6359_FGADC_CON1_READ_PRE	BIT(0)
#define MT6359_FGADC_CON1_SW_CLEAR	BIT(3)
#define MT6359_FGADC_CON1_ST		BIT(15)
#define MT6359_FGADC_COMMAND		(MT6359_FGADC_CON1_READ_PRE | MT6359_FGADC_CON1_SW_CLEAR)
#define MT6359_POLL_US			20
#define MT6359_TIMEOUT_US		20000

#define MT6359_REST_UA		20000
#define MT6359_REST_MS		180000
/* Allow one 30 s policy poll and scheduling slack, never a missed period. */
#define MT6359_MAX_GAP_MS	45000

struct mt6359_rest {
	u64 start_ms;
	u64 last_ms;
	s32 last_car;
	int mode;
	bool tracking;
};

struct mt6359_gauge {
	/* State may take the snapshot lock, never the other way around. */
	struct mutex state_lock;
	struct mutex lock;
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	struct iio_channel *vbat;
	struct iio_channel *ntc;
	unsigned int r_fg_value;
	unsigned int car_tune_value;
	long long charge_full_uah;
	long long base_uah;
	s32 base_car_raw;
	bool anchored;
	bool has_supplier;
	struct mt6359_rest rest;
	struct power_supply_battery_info *batt;
};

/* Do not leave either command asserted after an I/O failure or timeout. */
static int mt6359_gauge_release(struct mt6359_gauge *g)
{
	unsigned int status;
	int ret, drop;

	lockdep_assert_held(&g->lock);
	ret = regmap_update_bits(g->regmap, MT6359_FGADC_CON1,
				 MT6359_FGADC_COMMAND, MT6359_FGADC_CON1_SW_CLEAR);
	if (!ret)
		ret = regmap_read_poll_timeout(g->regmap, MT6359_FGADC_CON1,
					       status, !(status & MT6359_FGADC_CON1_ST),
					       MT6359_POLL_US, MT6359_TIMEOUT_US);
	drop = regmap_update_bits(g->regmap, MT6359_FGADC_CON1,
				  MT6359_FGADC_COMMAND, 0);
	return ret ?: drop;
}

/*
 * Read the entire group while the same snapshot is held. As in the
 * MT6785 vendor driver and masterxq's MT6359 implementation, bit 15
 * acknowledges the command. Treat a failed release as a failed sample.
 * Callers use private scratch values until the return value is zero.
 */
static int mt6359_gauge_snapshot(struct mt6359_gauge *g, const unsigned int *regs,
				 unsigned int *values, size_t count)
{
	unsigned int status;
	int ret, release;
	size_t i;

	guard(mutex)(&g->lock);
	ret = regmap_read(g->regmap, MT6359_FGADC_CON1, &status);
	if (ret)
		return ret;
	/* An earlier transaction or the bootloader may have left stale data. */
	if (status & (MT6359_FGADC_COMMAND | MT6359_FGADC_CON1_ST)) {
		ret = mt6359_gauge_release(g);
		if (ret)
			return ret;
	}

	ret = regmap_update_bits(g->regmap, MT6359_FGADC_CON1,
				 MT6359_FGADC_COMMAND, MT6359_FGADC_CON1_READ_PRE);
	if (!ret)
		ret = regmap_read_poll_timeout(g->regmap, MT6359_FGADC_CON1,
					       status, status & MT6359_FGADC_CON1_ST,
					       MT6359_POLL_US, MT6359_TIMEOUT_US);
	for (i = 0; !ret && i < count; i++)
		ret = regmap_read(g->regmap, regs[i], &values[i]);
	release = mt6359_gauge_release(g);
	return ret ?: release;
}

/* LK strings do not always include a trailing NUL. */
static int mt6359_chosen_int(struct device_node *chosen, const char *name, long *out)
{
	const char *prop;
	char buf[16];
	int len;
	long v;
	int ret;

	prop = of_get_property(chosen, name, &len);
	if (!prop || len <= 0)
		return -ENODATA;
	if (len > (int)sizeof(buf) - 1)
		return -EINVAL;
	memcpy(buf, prop, len);
	buf[len] = '\0';
	ret = kstrtol(buf, 10, &v);
	if (ret)
		return ret;
	*out = v;
	return 0;
}

/* Only the bootloader's open-circuit estimate is an OCV. boot_voltage
 * and a terminal voltage sampled once under load are not substitutes.
 */
static int mt6359_chosen_ocv(void)
{
	struct device_node *chosen;
	long mv01;
	int ret;

	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return -ENODEV;
	ret = mt6359_chosen_int(chosen, "atag,fg_swocv_v", &mv01);
	of_node_put(chosen);
	if (ret)
		return ret;
	if (mv01 <= 30000 || mv01 > 50000)
		return -ENODATA;
	return mv01 * 100;
}

static s32 mt6359_gauge_car(const unsigned int *values)
{
	return (s32)((values[1] & 0xffff) << 16 | (values[0] & 0xffff));
}

static int mt6359_gauge_read_car(struct mt6359_gauge *g, long long *car)
{
	static const unsigned int regs[] = {
		MT6359_FGADC_CAR_CON0, MT6359_FGADC_CAR_CON1,
	};
	unsigned int values[ARRAY_SIZE(regs)];
	int ret;

	ret = mt6359_gauge_snapshot(g, regs, values, ARRAY_SIZE(regs));
	if (!ret)
		*car = mt6359_gauge_car(values);
	return ret;
}

/* Signed modulo difference also handles the 0x7fffffff boundary. */
static s32 mt6359_car_delta(s32 car, s32 base)
{
	return (s32)((u32)car - (u32)base);
}

static long long mt6359_gauge_charge(struct mt6359_gauge *g, s32 car)
{
	return mt6359_charge_from_anchor(g->base_uah,
				mt6359_car_delta(car, g->base_car_raw),
				0, MT6359_R_FG_NOMINAL);
}

enum mt6359_mode {
	MT6359_LEGACY,
	MT6359_UNPLUGGED,
	MT6359_INHIBITED,
};

/* No supplier is described on old boards. Keep using the two current
 * tests there. A failed read of a declared supplier must break the window.
 */
static int mt6359_gauge_mode(struct mt6359_gauge *g)
{
	union power_supply_propval val;
	int ret;

	if (!g->has_supplier)
		return MT6359_LEGACY;
	ret = power_supply_get_property_from_supplier(g->psy, POWER_SUPPLY_PROP_ONLINE, &val);
	if (ret)
		return ret;
	if (!val.intval)
		return MT6359_UNPLUGGED;
	ret = power_supply_get_property_from_supplier(g->psy,
						     POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR, &val);
	if (ret)
		return ret;
	if (val.intval != POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE)
		return -EBUSY;

	return MT6359_INHIBITED;
}

/*
 * Observe rest at each capacity query, without a polling worker. Also
 * reject net charge movement between samples: one tick is 85 nAh, so
 * ticks * 85 * 3600 / dt_ms is the mean current in uA. A read is not
 * continuous telemetry: opposite pulses between queries can cancel.
 */
static bool mt6359_at_rest(struct mt6359_rest *r, u64 now, int mode,
			   int ua, s32 car)
{
	u64 dt = now - r->last_ms;
	s64 delta = mt6359_car_delta(car, r->last_car);

	if (mode < 0 || ua <= -MT6359_REST_UA || ua >= MT6359_REST_UA) {
		r->tracking = false;
		return false;
	}
	if (!r->tracking || r->mode != mode || dt > MT6359_MAX_GAP_MS ||
	    abs(delta) * MT6359_CAR_UAH_X1000 * 3600 >
	    (s64)MT6359_REST_UA * dt) {
		r->start_ms = now;
		r->mode = mode;
		r->tracking = true;
	}
	r->last_ms = now;
	r->last_car = car;
	if (now - r->start_ms < MT6359_REST_MS)
		return false;
	r->tracking = false;
	return true;
}

static bool mt6359_anchor(struct mt6359_gauge *g, s32 car, int uv)
{
	int pct;

	if (uv <= 0 || !g->batt || g->charge_full_uah <= 0)
		return false;
	pct = power_supply_batinfo_ocv2cap(g->batt, uv, g->batt->ocv_temp[0]);
	if (pct < 0 || pct > 100)
		return false;
	g->base_uah = g->charge_full_uah * pct / 100;
	g->base_car_raw = car;
	g->anchored = true;
	dev_dbg(g->dev, "OCV %d uV, anchor %d %% at %d\n", uv, pct, car);
	return true;
}

/* Caller holds state_lock. Even an unanchored gauge must see samples. */
static int mt6359_gauge_capacity(struct mt6359_gauge *g, int *capacity, u64 now)
{
	static const unsigned int regs[] = {
		MT6359_FGADC_CAR_CON0, MT6359_FGADC_CAR_CON1, MT6359_FGADC_CUR_CON0,
	};
	unsigned int raw[ARRAY_SIZE(regs)];
	int ret, mode, ua, mv;
	s32 car;

	lockdep_assert_held(&g->state_lock);
	if (!g->batt || g->charge_full_uah <= 0)
		return -ENODATA;

	mode = mt6359_gauge_mode(g);
	ret = mt6359_gauge_snapshot(g, regs, raw, ARRAY_SIZE(regs));
	if (ret) {
		g->rest.tracking = false;
		return ret;
	}
	car = mt6359_gauge_car(raw);
	ua = mt6359_current_to_ua((s16)raw[2], g->r_fg_value, g->car_tune_value);
	if (g->vbat && mt6359_at_rest(&g->rest, now, mode, ua, car)) {
		ret = iio_read_channel_processed(g->vbat, &mv);
		if (ret >= 0 && mv >= 2500 && mv <= 5000 && mode == mt6359_gauge_mode(g))
			mt6359_anchor(g, car, mv * 1000);
	}
	if (!g->anchored)
		return -ENODATA;
	*capacity = mt6359_uah_to_capacity(mt6359_gauge_charge(g, car),
					   g->charge_full_uah);
	return 0;
}

/* A current read by another consumer can disprove rest between polls.
 * Keep this inside the same state transaction as the counter snapshot.
 */
static int mt6359_gauge_current(struct mt6359_gauge *g, bool average, int *ua)
{
	static const unsigned int regs[] = {
		MT6359_FGADC_CUR_CON0, MT6359_FGADC_IAVG_CON0, MT6359_FGADC_IAVG_CON1,
	};
	unsigned int raw[ARRAY_SIZE(regs)];
	int ret, instant;

	guard(mutex)(&g->state_lock);
	ret = mt6359_gauge_snapshot(g, regs, raw, average ? ARRAY_SIZE(regs) : 1);
	if (ret) {
		g->rest.tracking = false;
		return ret;
	}
	instant = mt6359_current_to_ua((s16)raw[0], g->r_fg_value, g->car_tune_value);
	if (average && mt6359_iavg_valid(raw[2]))
		*ua = mt6359_iavg_to_ua(raw[1], raw[2], g->car_tune_value, g->r_fg_value);
	else
		*ua = instant;
	if (abs(instant) >= MT6359_REST_UA || abs((s64)*ua) >= MT6359_REST_UA)
		g->rest.tracking = false;
	return 0;
}

static int mt6359_gauge_get_property(struct power_supply *psy,
				     enum power_supply_property psp,
				     union power_supply_propval *val)
{
	struct mt6359_gauge *g = power_supply_get_drvdata(psy);
	long long car;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS: {
		int ua;

		ret = mt6359_gauge_current(g, false, &ua);
		if (ret)
			return ret;
		if (ua < -MT6359_REST_UA) {
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		} else if (ua > MT6359_REST_UA) {
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		} else {
			union power_supply_propval online;

			ret = power_supply_get_property_from_supplier(psy,
							POWER_SUPPLY_PROP_ONLINE, &online);
			if (ret)
				val->intval = POWER_SUPPLY_STATUS_UNKNOWN;
			else if (online.intval)
				val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
			else
				val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		}
		return 0;
	}
	case POWER_SUPPLY_PROP_CHARGE_COUNTER: {
		guard(mutex)(&g->state_lock);
		if (!g->anchored)
			return -ENODATA;
		ret = mt6359_gauge_read_car(g, &car);
		if (ret) {
			g->rest.tracking = false;
			return ret;
		}
		val->intval = mt6359_gauge_charge(g, car);
		return 0;
	}
	case POWER_SUPPLY_PROP_CAPACITY: {
		guard(mutex)(&g->state_lock);
		return mt6359_gauge_capacity(g, &val->intval, ktime_to_ms(ktime_get_boottime()));
	}
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		if (!g->charge_full_uah)
			return -ENODATA;
		val->intval = g->charge_full_uah;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_AVG:
		return mt6359_gauge_current(g, true, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		return mt6359_gauge_current(g, false, &val->intval);
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		if (!g->vbat)
			return -ENODATA;
		ret = iio_read_channel_processed(g->vbat, &val->intval);
		if (ret < 0)
			return ret;
		/*
		 * The converter reports mV and the power_supply ABI wants uV: the generic
		 * adc-battery on the same channel shows 3878000 for the 3878 the gauge was
		 * publishing.
		 */
		val->intval *= 1000;
		return 0;
	case POWER_SUPPLY_PROP_TEMP:
		/*
		 * The battery NTC is the MT6359 AUXADC's BAT_TEMP channel (index 1), the one
		 * that fell from 1085 to 961 under a four-CPU load while the charger was
		 * attached - an NTC, and the only temperature channel that moved that way.
		 */
		if (!g->ntc)
			return -ENODATA;
		ret = iio_read_channel_raw(g->ntc, &val->intval);
		if (ret < 0)
			return ret;
		val->intval = mt6359_ntc_raw_to_temp((unsigned int)val->intval);
		if (val->intval == -ENODATA)
			return -ENODATA;
		return 0;
	default:
		return -EINVAL;
	}
}

/* The core already parsed monitored-battery. Initialize the reference
 * before the supply is published and any property callback can run.
 */
static int mt6359_gauge_init(struct power_supply *psy)
{
	struct mt6359_gauge *g = power_supply_get_drvdata(psy);
	struct power_supply_battery_info *info = psy->battery_info;
	long long car;
	int ret;

	g->psy = psy;
	if (!info)
		return 0;
	if (info->charge_full_design_uah > 0)
		g->charge_full_uah = info->charge_full_design_uah;
	if (!info->ocv_table[0] || info->ocv_table_size[0] <= 0)
		return 0;
	g->batt = info;
	ret = mt6359_gauge_read_car(g, &car);
	if (ret)
		return ret;
	if (!mt6359_anchor(g, car, mt6359_chosen_ocv()))
		dev_info(g->dev, "waiting for a rested battery voltage\n");
	return 0;
}

static void mt6359_gauge_invalidate(struct power_supply *psy)
{
	struct mt6359_gauge *g = power_supply_get_drvdata(psy);

	guard(mutex)(&g->state_lock);
	g->rest.tracking = false;
}

static const enum power_supply_property mt6359_gauge_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_AVG,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_TEMP,
};

static const struct power_supply_desc mt6359_gauge_desc = {
	.name = "mt6359_fg",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = mt6359_gauge_props,
	.num_properties = ARRAY_SIZE(mt6359_gauge_props),
	.init = mt6359_gauge_init,
	.get_property = mt6359_gauge_get_property,
	.external_power_changed = mt6359_gauge_invalidate,
};

static int mt6359_gauge_car_show(struct seq_file *s, void *unused)
{
	struct mt6359_gauge *g = s->private;
	long long car;
	int ret;

	guard(mutex)(&g->state_lock);
	if (!g->anchored) {
		seq_puts(s, "unanchored\n");
		return 0;
	}
	ret = mt6359_gauge_read_car(g, &car);
	if (ret) {
		g->rest.tracking = false;
		return ret;
	}
	seq_printf(s, "%lld %d\n", car, mt6359_car_delta(car, g->base_car_raw));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mt6359_gauge_car);

static void mt6359_gauge_debugfs_remove(void *file)
{
	debugfs_remove(file);
}

static int mt6359_gauge_probe(struct platform_device *pdev)
{
	struct mt6397_chip *chip = dev_get_drvdata(pdev->dev.parent);
	struct power_supply_config cfg = { };
	struct mt6359_gauge *g;
	struct power_supply *psy;
	struct dentry *file;
	u32 val;
	int ret;

	if (!chip || !chip->regmap)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "no MT6397 chip or regmap from the parent\n");

	g = devm_kzalloc(&pdev->dev, sizeof(*g), GFP_KERNEL);
	if (!g)
		return -ENOMEM;
	ret = devm_mutex_init(&pdev->dev, &g->lock);
	if (ret)
		return ret;
	ret = devm_mutex_init(&pdev->dev, &g->state_lock);
	if (ret)
		return ret;
	g->dev = &pdev->dev;
	g->regmap = chip->regmap;
	g->has_supplier = device_property_present(g->dev, "power-supplies");

	/* MT6785 downstream calibration units, not literal milliohms. */
	g->r_fg_value = 5;
	g->car_tune_value = 100;
	if (!device_property_read_u32(g->dev, "mediatek,r-fg-value", &val) && val)
		g->r_fg_value = val;
	if (!device_property_read_u32(g->dev, "mediatek,car-tune-value", &val) && val)
		g->car_tune_value = val;
	/* Retain the legacy binding if no design value exists in the battery. */
	if (!device_property_read_u32(g->dev, "mediatek,charge-full-microamp-hours", &val) &&
	    val <= INT_MAX)
		g->charge_full_uah = val;

	/*
	 * Both channels are optional: a board without them still gets charge, current
	 * and capacity from the counter, and the property reads return -ENODATA for
	 * the two it cannot answer. -ENODEV is how the IIO core says "not described".
	 */
	g->vbat = devm_iio_channel_get(&pdev->dev, "vbat");
	if (IS_ERR(g->vbat)) {
		if (PTR_ERR(g->vbat) != -ENODEV)
			return dev_err_probe(&pdev->dev, PTR_ERR(g->vbat),
					     "cannot get the vbat channel\n");
		g->vbat = NULL;
	}
	g->ntc = devm_iio_channel_get(&pdev->dev, "ntc");
	if (IS_ERR(g->ntc)) {
		if (PTR_ERR(g->ntc) != -ENODEV)
			return dev_err_probe(&pdev->dev, PTR_ERR(g->ntc),
					     "cannot get the ntc channel\n");
		g->ntc = NULL;
	}

	/*
	 * Switch the gauge on first: with FG_ON clear the counters stay at zero and the
	 * supply reports a flat battery on the charger, which is exactly what the first
	 * trial showed. Read-modify-write, because bits 1:2 of the same register are the
	 * calibration field (PMIC_FG_CAL, upmu_hw.h:8424-8426).
	 */
	ret = regmap_update_bits(g->regmap, MT6359_FGADC_CON0, MT6359_FG_ON,
				 MT6359_FG_ON);
	if (ret) {
		dev_err(&pdev->dev, "cannot switch the gauge on: %d\n", ret);
		return ret;
	}
	msleep(100);

	cfg.drv_data = g;
	cfg.fwnode = dev_fwnode(&pdev->dev);
	psy = devm_power_supply_register(g->dev, &mt6359_gauge_desc, &cfg);
	if (IS_ERR(psy))
		return dev_err_probe(g->dev, PTR_ERR(psy), "cannot register gauge\n");

	/* Remove the proxy before releasing the power supply or its data. */
	file = debugfs_create_file("car_raw", 0444, NULL, g, &mt6359_gauge_car_fops);
	if (IS_ERR_OR_NULL(file))
		return 0;
	return devm_add_action_or_reset(g->dev, mt6359_gauge_debugfs_remove, file);
}

static const struct of_device_id mt6359_gauge_of_match[] = {
	{ .compatible = "mediatek,mt6359-gauge" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6359_gauge_of_match);

static struct platform_driver mt6359_gauge_driver = {
	.probe = mt6359_gauge_probe,
	.driver = {
		.name = "mt6359-gauge",
		.of_match_table = mt6359_gauge_of_match,
	},
};
module_platform_driver(mt6359_gauge_driver);

/*
 * devm_iio_channel_get() and iio_read_channel_processed() are exported into the
 * IIO_CONSUMER symbol namespace, and a module that uses them must import it or
 * modpost refuses to link: "uses symbol ... from namespace IIO_CONSUMER, but does
 * not import it". Caught only by a build that runs modpost, which is why the check
 * in tools/checks looks for this class statically as well.
 */
MODULE_IMPORT_NS("IIO_CONSUMER");

MODULE_DESCRIPTION("MediaTek MT6359 fuel gauge");
MODULE_LICENSE("GPL");

