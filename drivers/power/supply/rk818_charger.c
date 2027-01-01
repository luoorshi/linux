// SPDX-License-Identifier: GPL-2.0-only
/*
 * Rockchip RK818 charger + fuel gauge
 *
 * 主线 7.3 只有 rk817-charger。本驱动按厂商 4.19 的
 * rk818_charger.c / rk818_battery.c 寄存器定义，改写成主线
 * power_supply + regmap 接口，给 X809 这类 RK818 板使用。
 *
 * 参考：
 *   Y:\RK3399\Docs\rk818.c          旧 MFD 子设备名 rk818-battery / rk818-power
 *   厂商 DTB battery 节点           ocv_table / design_capacity / sample_res
 *   drivers/power/supply/rk817_charger.c  主线写法
 */

#include <linux/devm-helpers.h>
#include <linux/mfd/rk808.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>

#define RK818_SUP_STS_REG		0xa0
#define RK818_CHRG_CTRL_REG1		0xa3
#define RK818_CHRG_CTRL_REG3		0xa5
#define RK818_TS_CTRL_REG		0xac
#define RK818_ADC_CTRL_REG		0xad
#define RK818_GGSTS_REG			0xb1
#define RK818_BAT_CUR_AVG_REGH		0xbc
#define RK818_BAT_CUR_AVG_REGL		0xbd
#define RK818_BAT_OCV_REGH		0xc2
#define RK818_BAT_OCV_REGL		0xc3
#define RK818_BAT_VOL_REGH		0xc4
#define RK818_BAT_VOL_REGL		0xc5
#define RK818_VCALIB0_REGH		0xd5
#define RK818_VCALIB0_REGL		0xd6
#define RK818_VCALIB1_REGH		0xd7
#define RK818_VCALIB1_REGL		0xd8
#define RK818_SOC_REG			0xe0
#define RK818_REMAIN_CAP_REG3		0xe1
#define RK818_REMAIN_CAP_REG2		0xe2
#define RK818_REMAIN_CAP_REG1		0xe3
#define RK818_REMAIN_CAP_REG0		0xe4
#define RK818_MISC_MARK_REG		0xee

#define RK818_VB_MON_REG		0x21

#define RK818_PLUG_IN_STS		BIT(6)
#define RK818_BAT_EXS			BIT(7)
#define RK818_CHRG_STATUS_MSK		0x70
#define RK818_CHRG_OFF			(0x0 << 4)
#define RK818_DEAD_CHRG			(0x1 << 4)
#define RK818_TRICKLE_CHRG		(0x2 << 4)
#define RK818_CC_OR_CV			(0x3 << 4)
#define RK818_CHRG_FINISH		(0x4 << 4)

#define RK818_CHRG_EN			BIT(7)
#define RK818_CHRG_CUR_MSK		0x0f
#define RK818_CHRG_VOL_MSK		0x70
#define RK818_CHRG_VOL_SHIFT		4
#define RK818_INPUT_CUR_MSK		0x0f
#define RK818_GG_EN			BIT(7)
#define RK818_ADC_CUR_EN		BIT(6)
#define RK818_ADC_TS1_EN		BIT(5)
#define RK818_FG_INIT			BIT(5)

#define RK818_OCV_POINTS		21

static const u16 rk818_chrg_vol_mv[] = {
	4050, 4100, 4150, 4200, 4250, 4300, 4350
};

static const u16 rk818_chrg_cur_ma[] = {
	1000, 1200, 1400, 1600, 1800, 2000, 2250, 2400, 2600, 2800, 3000
};

static const u16 rk818_input_cur_ma[] = {
	450, 80, 850, 1000, 1250, 1500, 1750, 2000, 2250, 2500, 2750, 3000
};

struct rk818_charger {
	struct device *dev;
	struct rk808 *rk818;
	struct regmap *regmap;
	struct power_supply *bat_psy;
	struct power_supply *chg_psy;
	struct delayed_work work;

	u32 ocv_table[RK818_OCV_POINTS];
	int ocv_count;
	int design_capacity_mah;
	int design_qmax_mah;
	int max_chrg_current_ma;
	int max_input_current_ma;
	int max_chrg_voltage_mv;
	int sample_res_mohm;
	int res_div;
	int voltage_k;
	int voltage_b;
	bool support_dc_chg;
	bool battery_present;
	bool plugged_in;
};

static int rk818_read(struct rk818_charger *chg, unsigned int reg)
{
	unsigned int val;
	int ret;

	ret = regmap_read(chg->regmap, reg, &val);
	if (ret)
		return ret;

	return val;
}

static int rk818_read16(struct rk818_charger *chg, unsigned int regh,
			unsigned int regl)
{
	int hi, lo;

	hi = rk818_read(chg, regh);
	lo = rk818_read(chg, regl);
	if (hi < 0 || lo < 0)
		return -EIO;

	return ((hi & 0xff) << 8) | (lo & 0xff);
}

static int rk818_select_le(const u16 *table, int count, int value)
{
	int i, best = 0;

	for (i = 0; i < count; i++) {
		if (table[i] <= value)
			best = i;
	}

	return best;
}

static void rk818_calib_voltage(struct rk818_charger *chg)
{
	int vcalib0, vcalib1, delta;

	vcalib0 = rk818_read16(chg, RK818_VCALIB0_REGH, RK818_VCALIB0_REGL);
	vcalib1 = rk818_read16(chg, RK818_VCALIB1_REGH, RK818_VCALIB1_REGL);
	if (vcalib0 < 0 || vcalib1 < 0) {
		chg->voltage_k = 1000;
		chg->voltage_b = 0;
		return;
	}

	delta = vcalib1 - vcalib0;
	if (delta == 0)
		delta = 1;

	/* 厂商公式：用 3.0V / 4.2V 两点校准 12bit ADC */
	chg->voltage_k = (4200 - 3000) * 1000 / delta;
	chg->voltage_b = 4200 - (chg->voltage_k * vcalib1) / 1000;
}

static int rk818_adc_to_mv(struct rk818_charger *chg, int adc)
{
	return chg->voltage_k * adc / 1000 + chg->voltage_b;
}

static int rk818_get_avg_voltage_mv(struct rk818_charger *chg)
{
	int adc = rk818_read16(chg, RK818_BAT_VOL_REGH, RK818_BAT_VOL_REGL);

	if (adc < 0)
		return adc;

	return rk818_adc_to_mv(chg, adc);
}

static int rk818_get_ocv_voltage_mv(struct rk818_charger *chg)
{
	int adc = rk818_read16(chg, RK818_BAT_OCV_REGH, RK818_BAT_OCV_REGL);

	if (adc < 0)
		return adc;

	return rk818_adc_to_mv(chg, adc);
}

static int rk818_get_avg_current_ma(struct rk818_charger *chg)
{
	int adc = rk818_read16(chg, RK818_BAT_CUR_AVG_REGH, RK818_BAT_CUR_AVG_REGL);

	if (adc < 0)
		return adc;

	if (adc & 0x800)
		adc -= 4096;

	/* 厂商：I(mA) = ADC * res_div * 1506 / 1000 */
	return adc * chg->res_div * 1506 / 1000;
}

static int rk818_get_remain_mah(struct rk818_charger *chg)
{
	int b3, b2, b1, b0;
	u32 raw;

	b3 = rk818_read(chg, RK818_REMAIN_CAP_REG3);
	b2 = rk818_read(chg, RK818_REMAIN_CAP_REG2);
	b1 = rk818_read(chg, RK818_REMAIN_CAP_REG1);
	b0 = rk818_read(chg, RK818_REMAIN_CAP_REG0);
	if (b3 < 0 || b2 < 0 || b1 < 0 || b0 < 0)
		return -EIO;

	raw = ((u32)b3 << 24) | ((u32)b2 << 16) | ((u32)b1 << 8) | (u32)b0;
	/* 厂商电量计容量单位是 0.001 mAh 量级的内部计数，这里按 mAh 近似 */
	return raw / 1000;
}

static int rk818_ocv_to_soc(struct rk818_charger *chg, int voltage_mv)
{
	int i;

	if (chg->ocv_count < 2)
		return 0;

	if (voltage_mv <= chg->ocv_table[0])
		return 0;
	if (voltage_mv >= chg->ocv_table[chg->ocv_count - 1])
		return 100;

	for (i = 1; i < chg->ocv_count; i++) {
		int v0 = chg->ocv_table[i - 1];
		int v1 = chg->ocv_table[i];
		int s0 = (i - 1) * 100 / (chg->ocv_count - 1);
		int s1 = i * 100 / (chg->ocv_count - 1);

		if (voltage_mv <= v1) {
			if (v1 == v0)
				return s1;
			return s0 + (voltage_mv - v0) * (s1 - s0) / (v1 - v0);
		}
	}

	return 100;
}

static int rk818_get_soc(struct rk818_charger *chg)
{
	int soc, ocv_mv;

	soc = rk818_read(chg, RK818_SOC_REG);
	if (soc >= 0 && soc <= 100)
		return soc;

	ocv_mv = rk818_get_ocv_voltage_mv(chg);
	if (ocv_mv < 0)
		ocv_mv = rk818_get_avg_voltage_mv(chg);
	if (ocv_mv < 0)
		return 0;

	return rk818_ocv_to_soc(chg, ocv_mv);
}

static bool rk818_is_plugged(struct rk818_charger *chg)
{
	int val = rk818_read(chg, RK818_VB_MON_REG);

	return val >= 0 && (val & RK818_PLUG_IN_STS);
}

static bool rk818_bat_present(struct rk818_charger *chg)
{
	int val = rk818_read(chg, RK818_SUP_STS_REG);

	return val >= 0 && (val & RK818_BAT_EXS);
}

static int rk818_charge_status_hw(struct rk818_charger *chg)
{
	int val = rk818_read(chg, RK818_SUP_STS_REG);

	if (val < 0)
		return RK818_CHRG_OFF;

	return val & RK818_CHRG_STATUS_MSK;
}

static int rk818_enable_gauge(struct rk818_charger *chg)
{
	int ret;

	ret = regmap_update_bits(chg->regmap, RK818_TS_CTRL_REG,
				 RK818_GG_EN | RK818_ADC_CUR_EN,
				 RK818_GG_EN | RK818_ADC_CUR_EN);
	if (ret)
		return ret;

	return regmap_update_bits(chg->regmap, RK818_ADC_CTRL_REG,
				  RK818_ADC_TS1_EN, RK818_ADC_TS1_EN);
}

static int rk818_apply_charge_param(struct rk818_charger *chg)
{
	int vol_sel, cur_sel, in_sel;
	int cur_ma = chg->max_chrg_current_ma;
	int in_ma;
	int ret;

	if (chg->res_div > 1)
		cur_ma /= chg->res_div;

	vol_sel = rk818_select_le(rk818_chrg_vol_mv,
				  ARRAY_SIZE(rk818_chrg_vol_mv),
				  chg->max_chrg_voltage_mv);
	cur_sel = rk818_select_le(rk818_chrg_cur_ma,
				  ARRAY_SIZE(rk818_chrg_cur_ma), cur_ma);

	/*
	 * 厂商：USB 口默认 450mA 输入；DC / support_dc_chg 走板级最大输入电流。
	 * X809 厂商 DTB 写了 rk818,support_dc_chg = <1>。
	 */
	if (chg->support_dc_chg)
		in_ma = chg->max_input_current_ma;
	else
		in_ma = 450;
	in_sel = rk818_select_le(rk818_input_cur_ma,
				 ARRAY_SIZE(rk818_input_cur_ma), in_ma);

	ret = regmap_update_bits(chg->regmap, RK818_USB_CTRL_REG,
				 RK818_INPUT_CUR_MSK, in_sel);
	if (ret)
		return ret;

	ret = regmap_update_bits(chg->regmap, RK818_CHRG_CTRL_REG1,
				 RK818_CHRG_EN | RK818_CHRG_VOL_MSK |
				 RK818_CHRG_CUR_MSK,
				 RK818_CHRG_EN |
				 (vol_sel << RK818_CHRG_VOL_SHIFT) |
				 cur_sel);
	if (ret)
		return ret;

	return regmap_update_bits(chg->regmap, RK818_CHRG_CTRL_REG3,
				  RK818_CHRG_EN, RK818_CHRG_EN);
}

static void rk818_refresh(struct rk818_charger *chg)
{
	chg->battery_present = rk818_bat_present(chg);
	chg->plugged_in = rk818_is_plugged(chg);
}

static enum power_supply_property rk818_bat_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
};

static enum power_supply_property rk818_chg_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_MAX,
};

static int rk818_bat_get_prop(struct power_supply *psy,
			      enum power_supply_property psp,
			      union power_supply_propval *val)
{
	struct rk818_charger *chg = power_supply_get_drvdata(psy);
	int hw, volt_mv, curr_ma, soc;

	rk818_refresh(chg);

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		if (!chg->battery_present) {
			val->intval = POWER_SUPPLY_STATUS_UNKNOWN;
			break;
		}
		if (!chg->plugged_in) {
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
			break;
		}
		hw = rk818_charge_status_hw(chg);
		if (hw == RK818_CHRG_FINISH)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else if (hw == RK818_CHRG_OFF)
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = chg->battery_present;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		volt_mv = rk818_get_avg_voltage_mv(chg);
		if (volt_mv < 0)
			return volt_mv;
		val->intval = volt_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		volt_mv = rk818_get_ocv_voltage_mv(chg);
		if (volt_mv < 0)
			return volt_mv;
		val->intval = volt_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		curr_ma = rk818_get_avg_current_ma(chg);
		if (curr_ma == -EIO)
			return curr_ma;
		val->intval = curr_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		soc = rk818_get_soc(chg);
		val->intval = clamp(soc, 0, 100);
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = chg->design_capacity_mah * 1000;
		break;
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		soc = rk818_get_remain_mah(chg);
		if (soc < 0)
			return soc;
		val->intval = soc * 1000;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		val->intval = chg->max_chrg_voltage_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		val->intval = 3400 * 1000;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int rk818_chg_get_prop(struct power_supply *psy,
			      enum power_supply_property psp,
			      union power_supply_propval *val)
{
	struct rk818_charger *chg = power_supply_get_drvdata(psy);

	rk818_refresh(chg);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = chg->plugged_in;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		if (!chg->plugged_in)
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		else if (rk818_charge_status_hw(chg) == RK818_CHRG_FINISH)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		val->intval = chg->max_chrg_voltage_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		val->intval = chg->max_chrg_current_ma * 1000;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static const struct power_supply_desc rk818_bat_desc = {
	.name = "rk818-battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = rk818_bat_props,
	.num_properties = ARRAY_SIZE(rk818_bat_props),
	.get_property = rk818_bat_get_prop,
};

static const struct power_supply_desc rk818_chg_desc = {
	.name = "rk818-charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = rk818_chg_props,
	.num_properties = ARRAY_SIZE(rk818_chg_props),
	.get_property = rk818_chg_get_prop,
};

static irqreturn_t rk818_plugin_isr(int irq, void *data)
{
	struct rk818_charger *chg = data;

	rk818_refresh(chg);
	if (chg->plugged_in)
		rk818_apply_charge_param(chg);
	power_supply_changed(chg->chg_psy);
	power_supply_changed(chg->bat_psy);
	return IRQ_HANDLED;
}

static void rk818_monitor(struct work_struct *work)
{
	struct rk818_charger *chg = container_of(work, struct rk818_charger,
						 work.work);

	rk818_refresh(chg);
	if (chg->bat_psy)
		power_supply_changed(chg->bat_psy);
	if (chg->chg_psy)
		power_supply_changed(chg->chg_psy);
	schedule_delayed_work(&chg->work, msecs_to_jiffies(5000));
}

static int rk818_parse_battery_node(struct rk818_charger *chg,
				    struct device_node *np)
{
	int ret, i;
	u32 val;

	if (!np)
		return -ENODEV;

	chg->ocv_count = of_property_count_u32_elems(np, "ocv_table");
	if (chg->ocv_count <= 0 || chg->ocv_count > RK818_OCV_POINTS)
		return -EINVAL;

	ret = of_property_read_u32_array(np, "ocv_table", chg->ocv_table,
					 chg->ocv_count);
	if (ret)
		return ret;

	/* 厂商表是 mV；若误写成 uV 则缩回 mV */
	for (i = 0; i < chg->ocv_count; i++) {
		if (chg->ocv_table[i] > 10000)
			chg->ocv_table[i] /= 1000;
	}

	if (!of_property_read_u32(np, "design_capacity", &val))
		chg->design_capacity_mah = val;
	if (!of_property_read_u32(np, "design_qmax", &val))
		chg->design_qmax_mah = val;
	if (!of_property_read_u32(np, "max_chrg_current", &val))
		chg->max_chrg_current_ma = val;
	if (!of_property_read_u32(np, "max_input_current", &val))
		chg->max_input_current_ma = val;
	if (!of_property_read_u32(np, "max_chrg_voltage", &val))
		chg->max_chrg_voltage_mv = val;
	if (!of_property_read_u32(np, "sample_res", &val))
		chg->sample_res_mohm = val;

	return 0;
}

static int rk818_charger_probe(struct platform_device *pdev)
{
	struct rk808 *rk818 = dev_get_drvdata(pdev->dev.parent);
	struct device *dev = &pdev->dev;
	struct device_node *bat_np;
	struct power_supply_config pscfg = {};
	struct rk818_charger *chg;
	int plugin_irq, plugout_irq;
	int ret;

	if (!rk818 || !rk818->regmap)
		return -ENODEV;

	chg = devm_kzalloc(dev, sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;

	chg->dev = dev;
	chg->rk818 = rk818;
	chg->regmap = rk818->regmap;
	chg->design_capacity_mah = 4200;
	chg->design_qmax_mah = 4350;
	chg->max_chrg_current_ma = 1800;
	chg->max_input_current_ma = 1800;
	chg->max_chrg_voltage_mv = 4350;
	chg->sample_res_mohm = 10;
	platform_set_drvdata(pdev, chg);

	bat_np = of_get_child_by_name(dev->parent->of_node, "battery");
	ret = rk818_parse_battery_node(chg, bat_np);
	of_node_put(bat_np);
	if (ret)
		return dev_err_probe(dev, ret, "missing/invalid battery node\n");

	chg->res_div = (chg->sample_res_mohm >= 20) ? 2 : 1;
	chg->support_dc_chg = device_property_read_bool(dev->parent,
							"rk818,support_dc_chg");

	rk818_calib_voltage(chg);
	ret = rk818_enable_gauge(chg);
	if (ret)
		return dev_err_probe(dev, ret, "enable fuel gauge failed\n");

	ret = rk818_apply_charge_param(chg);
	if (ret)
		return dev_err_probe(dev, ret, "set charge param failed\n");

	rk818_refresh(chg);

	pscfg.drv_data = chg;
	pscfg.fwnode = dev_fwnode(dev->parent);

	chg->bat_psy = devm_power_supply_register(dev, &rk818_bat_desc, &pscfg);
	if (IS_ERR(chg->bat_psy))
		return dev_err_probe(dev, PTR_ERR(chg->bat_psy),
				     "register battery psy failed\n");

	chg->chg_psy = devm_power_supply_register(dev, &rk818_chg_desc, &pscfg);
	if (IS_ERR(chg->chg_psy))
		return dev_err_probe(dev, PTR_ERR(chg->chg_psy),
				     "register charger psy failed\n");

	plugin_irq = platform_get_irq_byname_optional(pdev, "plug_in");
	if (plugin_irq < 0)
		plugin_irq = platform_get_irq(pdev, 0);
	plugout_irq = platform_get_irq_byname_optional(pdev, "plug_out");
	if (plugout_irq < 0)
		plugout_irq = platform_get_irq(pdev, 1);

	if (plugin_irq >= 0) {
		ret = devm_request_threaded_irq(dev, plugin_irq, NULL,
						rk818_plugin_isr, IRQF_ONESHOT,
						"rk818_plug_in", chg);
		if (ret)
			dev_warn(dev, "plugin irq request failed: %d\n", ret);
	}
	if (plugout_irq >= 0) {
		ret = devm_request_threaded_irq(dev, plugout_irq, NULL,
						rk818_plugin_isr, IRQF_ONESHOT,
						"rk818_plug_out", chg);
		if (ret)
			dev_warn(dev, "plugout irq request failed: %d\n", ret);
	}

	ret = devm_delayed_work_autocancel(dev, &chg->work, rk818_monitor);
	if (ret)
		return ret;
	schedule_delayed_work(&chg->work, msecs_to_jiffies(5000));

	dev_info(dev,
		 "rk818-charger: present=%d plug=%d v=%dmV i=%dmA soc=%d dc=%d\n",
		 chg->battery_present, chg->plugged_in,
		 rk818_get_avg_voltage_mv(chg),
		 rk818_get_avg_current_ma(chg),
		 rk818_get_soc(chg), chg->support_dc_chg);

	return 0;
}

static const struct of_device_id rk818_charger_of_match[] = {
	{ .compatible = "rk818-battery" },
	{ .compatible = "rockchip,rk818-charger" },
	{ }
};
MODULE_DEVICE_TABLE(of, rk818_charger_of_match);

static struct platform_driver rk818_charger_driver = {
	.probe = rk818_charger_probe,
	.driver = {
		.name = "rk818-charger",
		.of_match_table = rk818_charger_of_match,
	},
};
module_platform_driver(rk818_charger_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("X809 RK3399 port");
MODULE_DESCRIPTION("Rockchip RK818 battery charger and fuel gauge");
MODULE_ALIAS("platform:rk818-charger");
