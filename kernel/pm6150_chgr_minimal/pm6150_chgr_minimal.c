// SPDX-License-Identifier: GPL-2.0
/*
 * pm6150_chgr_minimal: minimal SMB5 charger init for PM6150 on
 * Xiaomi joyeuse / miatoll (SM7125). Mainline has no driver bound to
 * PM6150's CHGR/USB_CHGPTH/BAT_IF/MISC peripherals; bootloader leaves
 * ICL at the SDP fallback (~500 mA) and PD never raises it because the
 * mainline TCPM here doesn't complete a power contract.
 *
 * This module walks the SPMI bus, grabs PM6150's regmap, and on USB
 * plug-in fires the same register sequence downstream qpnp-smb5 uses
 * in SW_OVERRIDE_HC_MODE: disable AICL, set ICL/FCC, override APSD,
 * unsuspend input, enable charging. Result: 1.8 A stable ICL instead
 * of 500 mA trickle. Adds termination at 100 % SoC, hot-side USBIN
 * suspend, and a four-band software JEITA (cold/cool/normal/warm) that
 * down-scales FCC outside the safe band. Hardware JEITA is not enabled.
 *
 * Module params: see individual MODULE_PARM_DESC below. The thermal
 * bands and percent scalers are all tunable at runtime via
 * /sys/module/pm6150_chgr_minimal/parameters/<name>.
 */

#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/device.h>
#include <linux/notifier.h>
#include <linux/power_supply.h>
#include <linux/bits.h>
#include <linux/err.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>

#define QG_NAME           "qcom_qg"
#define PM6150_SPMI_NAME  "0-00"

#define USBIN_BASE  0x1300
#define CHGR_BASE   0x1000
#define MISC_BASE   0x1600

#define USBIN_INT_RT_STS_REG        (USBIN_BASE + 0x10) /* 0x1310 */
#define USBIN_CMD_IL_REG            (USBIN_BASE + 0x40) /* 0x1340 */
#define USBIN_CMD_ICL_OVERRIDE_REG  (USBIN_BASE + 0x42) /* 0x1342 */
#define USBIN_LOAD_CFG_REG          (USBIN_BASE + 0x65) /* 0x1365 */
#define USBIN_ICL_OPTIONS_REG       (USBIN_BASE + 0x66) /* 0x1366 */
#define USBIN_CURRENT_LIMIT_CFG_REG (USBIN_BASE + 0x70) /* 0x1370 */
#define USBIN_AICL_OPTIONS_CFG_REG  (USBIN_BASE + 0x80) /* 0x1380 */
#define USBIN_PLUGIN_RT_STS_BIT     BIT(4)

#define CHARGING_ENABLE_CMD_REG     (CHGR_BASE + 0x42)  /* 0x1042 */
#define FAST_CHARGE_CURRENT_CFG_REG (CHGR_BASE + 0x61)  /* 0x1061 */

#define MISC_AICL_CMD_REG           (MISC_BASE + 0x80)  /* 0x1680 */

#define USBIN_SUSPEND_BIT           BIT(0)
#define ICL_OVERRIDE_BIT            BIT(0)
#define ICL_OVERRIDE_AFTER_APSD_BIT BIT(4)
#define USBIN_MODE_CHG_BIT          BIT(0)  /* in 0x1366: high-current charger mode */
#define USB51_MODE_BIT              BIT(1)  /* in 0x1366: USB2 500/100 mA select */
#define CHARGING_ENABLE_BIT         BIT(0)
#define AICL_RERUN_BIT              BIT(0)
#define AICL_RESTART_BIT            BIT(1)

#define MA_TO_RAW(ma) (((ma) / 50) & 0x7F)

static int icl_ma = 1800;
module_param(icl_ma, int, 0644);
MODULE_PARM_DESC(icl_ma, "USB input current limit in mA (default 1800)");

static int fcc_ma = 2000;
module_param(fcc_ma, int, 0644);
MODULE_PARM_DESC(fcc_ma, "Battery fast-charge current target in mA (default 2000)");

static bool enable_writes = true;
module_param(enable_writes, bool, 0644);
MODULE_PARM_DESC(enable_writes,
	"true: apply the SMB5 init sequence on plug-in; "
	"false: snapshot registers only (read-only safety mode)");

static int reassert_period_ms = 5000;
module_param(reassert_period_ms, int, 0644);
MODULE_PARM_DESC(reassert_period_ms,
	"how often to re-check + re-apply the charger config while plugged in "
	"(0 disables). Defends against silent register reverts from APSD/AICL/TCPM events.");

static int term_capacity = 100;
module_param(term_capacity, int, 0644);
MODULE_PARM_DESC(term_capacity,
	"capacity (percent) at which to suspend USBIN and stop charging "
	"(101 disables). Resumes when capacity drops by term_hysteresis.");

static int term_hysteresis = 3;
module_param(term_hysteresis, int, 0644);
MODULE_PARM_DESC(term_hysteresis,
	"resume threshold below term_capacity, in percent (default 3 -> "
	"resume at 97 when term_capacity is 100).");

static int temp_throttle_dc = 500;
module_param(temp_throttle_dc, int, 0644);
MODULE_PARM_DESC(temp_throttle_dc,
	"battery temp (deci-degC) above which USBIN is suspended for safety "
	"(default 500 = 50.0 C, 999 disables).");

static int temp_resume_dc = 450;
module_param(temp_resume_dc, int, 0644);
MODULE_PARM_DESC(temp_resume_dc,
	"battery temp (deci-degC) at or below which charging resumes after "
	"thermal suspend (default 450 = 45.0 C).");

/*
 * Software JEITA bands. Below `cold` and between `cold` and `cool` the
 * FCC is reduced (lithium plating risk at low temp). Between `warm` and
 * the hot suspend threshold the FCC is also reduced (cell ageing
 * acceleration). Default thresholds match conservative interpretations
 * of JEITA 1808.
 */
static int temp_cold_dc = 100;        /* 10.0 C */
module_param(temp_cold_dc, int, 0644);
MODULE_PARM_DESC(temp_cold_dc,
	"battery temp (deci-degC) at/below which to apply fcc_cold_pct (default 100 = 10.0 C).");

static int temp_cool_dc = 150;        /* 15.0 C */
module_param(temp_cool_dc, int, 0644);
MODULE_PARM_DESC(temp_cool_dc,
	"battery temp (deci-degC) at/below which to apply fcc_cool_pct (default 150 = 15.0 C).");

static int temp_warm_dc = 450;        /* 45.0 C */
module_param(temp_warm_dc, int, 0644);
MODULE_PARM_DESC(temp_warm_dc,
	"battery temp (deci-degC) at/above which to apply fcc_warm_pct (default 450 = 45.0 C).");

static int fcc_cold_pct = 25;
module_param(fcc_cold_pct, int, 0644);
MODULE_PARM_DESC(fcc_cold_pct,
	"percent of fcc_ma to use when temp <= temp_cold_dc (default 25).");

static int fcc_cool_pct = 50;
module_param(fcc_cool_pct, int, 0644);
MODULE_PARM_DESC(fcc_cool_pct,
	"percent of fcc_ma to use when temp_cold_dc < temp <= temp_cool_dc (default 50).");

static int fcc_warm_pct = 50;
module_param(fcc_warm_pct, int, 0644);
MODULE_PARM_DESC(fcc_warm_pct,
	"percent of fcc_ma to use when temp_warm_dc <= temp < temp_throttle_dc (default 50).");

static int temp_zone_hyst_dc = 20;    /* 2.0 C */
module_param(temp_zone_hyst_dc, int, 0644);
MODULE_PARM_DESC(temp_zone_hyst_dc,
	"hysteresis (deci-degC) applied when leaving a non-normal JEITA zone (default 20 = 2.0 C).");

static struct device *pm6150_dev;
static struct regmap *pm6150_rm;
static struct notifier_block plug_nb;
static bool was_plugged;
static DEFINE_MUTEX(apply_lock);

struct named_reg {
	const char *name;
	unsigned int addr;
};

static const struct named_reg snapshot_table[] = {
	{ "USBIN_INT_RT_STS  (0x1310)", USBIN_INT_RT_STS_REG },
	{ "USBIN_CMD_IL      (0x1340)", USBIN_CMD_IL_REG },
	{ "CMD_ICL_OVERRIDE  (0x1342)", USBIN_CMD_ICL_OVERRIDE_REG },
	{ "USBIN_LOAD_CFG    (0x1365)", USBIN_LOAD_CFG_REG },
	{ "USBIN_ICL_OPTIONS (0x1366)", USBIN_ICL_OPTIONS_REG },
	{ "USBIN_CURRENT_LIM (0x1370)", USBIN_CURRENT_LIMIT_CFG_REG },
	{ "USBIN_AICL_OPTS   (0x1380)", USBIN_AICL_OPTIONS_CFG_REG },
	{ "CHARGING_EN_CMD   (0x1042)", CHARGING_ENABLE_CMD_REG },
	{ "FAST_CHRG_CUR_CFG (0x1061)", FAST_CHARGE_CURRENT_CFG_REG },
	{ "MISC_AICL_CMD     (0x1680)", MISC_AICL_CMD_REG },
	{ "BAT_CHG_STATUS_1  (0x1006)", 0x1006 },
	{ "BAT_CHG_STATUS_2  (0x1007)", 0x1007 },
	{ "BAT_CHG_STATUS_3  (0x1009)", 0x1009 },
	{ "BAT_CHG_STATUS_4  (0x100A)", 0x100A },
	{ "BAT_CHG_STATUS_5  (0x100B)", 0x100B },
	{ "BAT_CHG_STATUS_6  (0x100C)", 0x100C },
	{ "BAT_CHG_STATUS_7  (0x100D)", 0x100D },
	{ "BAT_CHG_STATUS_8  (0x100E)", 0x100E },
	{ "CHGR_INT_RT_STS   (0x1010)", 0x1010 },
	{ "USBIN_INPUT_STAT  (0x1306)", 0x1306 },
	{ "APSD_STATUS       (0x1307)", 0x1307 },
	{ "APSD_RESULT       (0x1308)", 0x1308 },
	{ "TYPE_C_STATUS_4   (0x130E)", 0x130E },
	{ "USBIN_OPTIONS_1   (0x1362)", 0x1362 },
	{ "USBIN_OPTIONS_2   (0x1363)", 0x1363 },
	{ "WD_CFG            (0x1651)", 0x1651 },
	{ "BARK_BITE_WD      (0x1643)", 0x1643 },
};

/*
 * Reach PM6150's SPMI device by walking up from the qcom_qg PSY:
 *   qcom_qg (power_supply class device)
 *     -> parent = qgauge@4800 (platform_device under PM6150)
 *       -> parent = PM6150 SPMI device (slave "0-00", owns the regmap)
 * We keep a hold on the qg PSY for the lifetime of the module so the
 * device pointer chain stays valid.
 */
static struct power_supply *qg_psy;

static int find_pm6150(void)
{
	struct device *qgauge_dev;
	struct device *pmic_dev;

	qg_psy = power_supply_get_by_name(QG_NAME);
	if (!qg_psy) {
		pr_err("pm6150_chgr: %s power_supply not found\n", QG_NAME);
		return -ENODEV;
	}
	qgauge_dev = qg_psy->dev.parent;
	if (!qgauge_dev) {
		pr_err("pm6150_chgr: qcom_qg has no parent device\n");
		goto out_put_psy;
	}
	pmic_dev = qgauge_dev->parent;
	if (!pmic_dev) {
		pr_err("pm6150_chgr: qgauge has no parent (expected PM6150 SPMI)\n");
		goto out_put_psy;
	}
	if (strcmp(dev_name(pmic_dev), PM6150_SPMI_NAME) != 0) {
		pr_err("pm6150_chgr: unexpected parent '%s' (wanted %s)\n",
		       dev_name(pmic_dev), PM6150_SPMI_NAME);
		goto out_put_psy;
	}
	pm6150_rm = dev_get_regmap(pmic_dev, NULL);
	if (!pm6150_rm) {
		pr_err("pm6150_chgr: no regmap on %s\n", dev_name(pmic_dev));
		goto out_put_psy;
	}
	pm6150_dev = get_device(pmic_dev);
	return 0;

out_put_psy:
	power_supply_put(qg_psy);
	qg_psy = NULL;
	return -ENODEV;
}

static void release_pm6150(void)
{
	if (pm6150_dev) {
		put_device(pm6150_dev);
		pm6150_dev = NULL;
	}
	if (qg_psy) {
		power_supply_put(qg_psy);
		qg_psy = NULL;
	}
}

static void snapshot_regs(const char *tag)
{
	unsigned int v;
	int i, rc;

	pr_info("pm6150_chgr: register snapshot [%s]\n", tag);
	for (i = 0; i < ARRAY_SIZE(snapshot_table); i++) {
		rc = regmap_read(pm6150_rm, snapshot_table[i].addr, &v);
		if (rc) {
			pr_warn("pm6150_chgr:   %s = (read fail %d)\n",
				snapshot_table[i].name, rc);
			continue;
		}
		pr_info("pm6150_chgr:   %s = 0x%02x\n",
			snapshot_table[i].name, v & 0xFF);
	}
}

static bool is_usb_plugged(void)
{
	unsigned int v;

	if (regmap_read(pm6150_rm, USBIN_INT_RT_STS_REG, &v))
		return false;
	return !!(v & USBIN_PLUGIN_RT_STS_BIT);
}

static int apply_charge_config(void)
{
	u8 icl_raw = MA_TO_RAW(icl_ma);
	u8 fcc_raw = MA_TO_RAW(fcc_ma);
	int rc;

	pr_info("pm6150_chgr: applying SMB5 init  ICL=%d mA (raw 0x%02x)  FCC=%d mA (raw 0x%02x)\n",
		icl_ma, icl_raw, fcc_ma, fcc_raw);

	/* 1. clear AICL RERUN/RESTART command bits */
	rc = regmap_update_bits(pm6150_rm, MISC_AICL_CMD_REG,
				AICL_RERUN_BIT | AICL_RESTART_BIT, 0);
	if (rc) goto err;

	/* 2. disable hardware AICL (so the static ICL stays put) */
	rc = regmap_write(pm6150_rm, USBIN_AICL_OPTIONS_CFG_REG, 0x00);
	if (rc) goto err;

	/* 3. set USB input current limit */
	rc = regmap_write(pm6150_rm, USBIN_CURRENT_LIMIT_CFG_REG, icl_raw);
	if (rc) goto err;

	/* 4. set battery fast-charge current */
	rc = regmap_write(pm6150_rm, FAST_CHARGE_CURRENT_CFG_REG, fcc_raw);
	if (rc) goto err;

	/* 5. set USBIN_MODE_CHG (high-current), clear USB51_MODE */
	rc = regmap_update_bits(pm6150_rm, USBIN_ICL_OPTIONS_REG,
				USBIN_MODE_CHG_BIT | USB51_MODE_BIT,
				USBIN_MODE_CHG_BIT);
	if (rc) goto err;

	/* 6. enable ICL_OVERRIDE — software value beats APSD/typec */
	rc = regmap_update_bits(pm6150_rm, USBIN_CMD_ICL_OVERRIDE_REG,
				ICL_OVERRIDE_BIT, ICL_OVERRIDE_BIT);
	if (rc) goto err;

	/* 7. ICL_OVERRIDE_AFTER_APSD — survives APSD reruns */
	rc = regmap_update_bits(pm6150_rm, USBIN_LOAD_CFG_REG,
				ICL_OVERRIDE_AFTER_APSD_BIT,
				ICL_OVERRIDE_AFTER_APSD_BIT);
	if (rc) goto err;

	/* 8. clear USBIN_SUSPEND — let current through */
	rc = regmap_update_bits(pm6150_rm, USBIN_CMD_IL_REG,
				USBIN_SUSPEND_BIT, 0);
	if (rc) goto err;

	/* 9. master charging enable */
	rc = regmap_update_bits(pm6150_rm, CHARGING_ENABLE_CMD_REG,
				CHARGING_ENABLE_BIT, CHARGING_ENABLE_BIT);
	if (rc) goto err;

	pr_info("pm6150_chgr: SMB5 init sequence applied OK\n");
	return 0;
err:
	pr_err("pm6150_chgr: SMB5 init sequence failed at rc=%d\n", rc);
	return rc;
}

/*
 * Periodic re-assert: while a cable is plugged in, repeatedly check the
 * critical bits and re-apply if any have drifted. PMIC events (APSD
 * rerun, AICL rerun, TCPM CC flap, USB type re-detection) can quietly
 * clobber USBIN_MODE_CHG / ICL_OVERRIDE; the snapshot above proves the
 * config holds in steady state but unplug/replug or some plug-events
 * tear it down briefly. Cheap to re-apply if redundant.
 */
static struct delayed_work reassert_work;

static bool needs_reapply(void)
{
	unsigned int v;

	if (regmap_read(pm6150_rm, USBIN_ICL_OPTIONS_REG, &v))
		return false;
	if ((v & USBIN_MODE_CHG_BIT) == 0)
		return true;
	if (v & USB51_MODE_BIT)
		return true;
	if (regmap_read(pm6150_rm, USBIN_CMD_ICL_OVERRIDE_REG, &v))
		return false;
	if ((v & ICL_OVERRIDE_BIT) == 0)
		return true;
	return false;
}

/*
 * Set or clear USBIN_SUSPEND. Setting it stops current draw from VBUS
 * entirely without affecting the rest of the charger config — used for
 * full-charge termination and over-temperature pause.
 */
static int set_usbin_suspended(bool suspended)
{
	return regmap_update_bits(pm6150_rm, USBIN_CMD_IL_REG,
		USBIN_SUSPEND_BIT, suspended ? USBIN_SUSPEND_BIT : 0);
}

/*
 * Write FCC_CFG with a value derived from `ma`, clamped to the SMB5
 * supported range (50–3000 mA in 50 mA steps). Returns the actual
 * milliamps committed (post-rounding) or a negative errno.
 */
static int set_fcc_ma(int ma)
{
	int clamped, raw;

	if (ma < 100)
		clamped = 100;
	else if (ma > 3000)
		clamped = 3000;
	else
		clamped = ma;
	raw = MA_TO_RAW(clamped);
	if (regmap_write(pm6150_rm, FAST_CHARGE_CURRENT_CFG_REG, raw))
		return -EIO;
	return raw * 50;
}

/*
 * Software JEITA zone state. We pick a zone from the current battery
 * temperature with hysteresis on the exit edges, then dial FCC to a
 * percent of the user-configured target. Hot-side suspension stays in
 * supervise_safety() — JEITA only down-scales FCC, never raises VBUS or
 * extends the safe band.
 */
enum jeita_zone { JZ_NORMAL = 0, JZ_COLD, JZ_COOL, JZ_WARM };

static enum jeita_zone current_zone = JZ_NORMAL;

static const char *zone_name(enum jeita_zone z)
{
	switch (z) {
	case JZ_COLD: return "cold";
	case JZ_COOL: return "cool";
	case JZ_WARM: return "warm";
	default:        return "normal";
	}
}

static enum jeita_zone classify_zone(int temp_dc)
{
	int hyst = temp_zone_hyst_dc;

	switch (current_zone) {
	case JZ_COLD:
		if (temp_dc > temp_cold_dc + hyst)
			break;
		return JZ_COLD;
	case JZ_COOL:
		if (temp_dc > temp_cool_dc + hyst)
			break;
		if (temp_dc <= temp_cold_dc)
			return JZ_COLD;
		return JZ_COOL;
	case JZ_WARM:
		if (temp_dc < temp_warm_dc - hyst)
			break;
		return JZ_WARM;
	default:
		break;
	}

	if (temp_dc <= temp_cold_dc)
		return JZ_COLD;
	if (temp_dc <= temp_cool_dc)
		return JZ_COOL;
	if (temp_dc >= temp_warm_dc && temp_dc < temp_throttle_dc)
		return JZ_WARM;
	return JZ_NORMAL;
}

static int zone_fcc_ma(enum jeita_zone z)
{
	int pct;

	switch (z) {
	case JZ_COLD: pct = fcc_cold_pct; break;
	case JZ_COOL: pct = fcc_cool_pct; break;
	case JZ_WARM: pct = fcc_warm_pct; break;
	default:        return fcc_ma;
	}
	if (pct < 1) pct = 1;
	if (pct > 100) pct = 100;
	return (fcc_ma * pct) / 100;
}

static void supervise_jeita(int temp_dc)
{
	enum jeita_zone next;
	int target;

	if (!enable_writes)
		return;

	next = classify_zone(temp_dc);
	if (next == current_zone)
		return;

	target = zone_fcc_ma(next);
	pr_info("pm6150_chgr: JEITA zone %s -> %s (temp=%d.%d C, FCC -> %d mA)\n",
		zone_name(current_zone), zone_name(next),
		temp_dc / 10, abs(temp_dc) % 10, target);
	if (set_fcc_ma(target) >= 0)
		current_zone = next;
}

static int read_qg_int(enum power_supply_property prop, int *out)
{
	union power_supply_propval v = {0};
	struct power_supply *src = power_supply_get_by_name(QG_NAME);
	int rc;

	if (!src)
		return -ENODEV;
	rc = power_supply_get_property(src, prop, &v);
	power_supply_put(src);
	if (rc)
		return rc;
	*out = v.intval;
	return 0;
}

/*
 * Safety supervision: suspend USBIN when battery is full (cap >= term_capacity)
 * or hot (temp > temp_throttle_dc), resume when conditions clear with hysteresis.
 * Called from the reassert periodic worker; cheap state machine in a single static.
 */
static bool safety_suspend_active;

static void supervise_safety(void)
{
	int cap, temp_dc;
	bool want_suspend = false;
	const char *reason = "";

	if (!enable_writes)
		return;

	if (!read_qg_int(POWER_SUPPLY_PROP_CAPACITY, &cap)) {
		if (safety_suspend_active) {
			if (cap >= term_capacity)
				want_suspend = true;
			else if (cap >= term_capacity - term_hysteresis)
				want_suspend = true;
		} else if (cap >= term_capacity && term_capacity <= 100) {
			want_suspend = true;
			reason = "termination";
		}
	}

	if (!read_qg_int(POWER_SUPPLY_PROP_TEMP, &temp_dc)) {
		if (safety_suspend_active) {
			if (temp_dc > temp_resume_dc)
				want_suspend = true;
		} else if (temp_dc > temp_throttle_dc && temp_throttle_dc < 999) {
			want_suspend = true;
			reason = "thermal";
		}
	}

	if (want_suspend && !safety_suspend_active) {
		pr_info("pm6150_chgr: suspending USBIN (%s; cap=%d temp=%d.%d C)\n",
			reason, cap, temp_dc / 10, temp_dc % 10);
		if (!set_usbin_suspended(true))
			safety_suspend_active = true;
	} else if (!want_suspend && safety_suspend_active) {
		pr_info("pm6150_chgr: resuming USBIN (cap=%d temp=%d.%d C)\n",
			cap, temp_dc / 10, temp_dc % 10);
		if (!set_usbin_suspended(false))
			safety_suspend_active = false;
	}
}

static void reassert_fn(struct work_struct *w)
{
	int temp_dc;

	if (is_usb_plugged()) {
		if (enable_writes && needs_reapply()) {
			mutex_lock(&apply_lock);
			pr_info("pm6150_chgr: drift detected, re-applying SMB5 init\n");
			apply_charge_config();
			current_zone = JZ_NORMAL;
			mutex_unlock(&apply_lock);
		}
		supervise_safety();
		if (!read_qg_int(POWER_SUPPLY_PROP_TEMP, &temp_dc))
			supervise_jeita(temp_dc);
	} else {
		if (safety_suspend_active)
			safety_suspend_active = false;
		current_zone = JZ_NORMAL;
	}
	if (reassert_period_ms > 0)
		schedule_delayed_work(&reassert_work,
			msecs_to_jiffies(reassert_period_ms));
}

static int plug_notify(struct notifier_block *nb, unsigned long ev, void *v)
{
	bool plugged;

	if (ev != PSY_EVENT_PROP_CHANGED)
		return NOTIFY_OK;

	plugged = is_usb_plugged();
	if (plugged && !was_plugged) {
		mutex_lock(&apply_lock);
		pr_info("pm6150_chgr: plug-in event\n");
		if (enable_writes)
			apply_charge_config();
		current_zone = JZ_NORMAL;
		snapshot_regs("post-plug-in");
		mutex_unlock(&apply_lock);
	} else if (!plugged && was_plugged) {
		pr_info("pm6150_chgr: unplug event\n");
		current_zone = JZ_NORMAL;
	}
	was_plugged = plugged;
	return NOTIFY_OK;
}

static int __init pm6150_chgr_init(void)
{
	int rc;

	rc = find_pm6150();
	if (rc)
		return rc;
	pr_info("pm6150_chgr: bound to PM6150 (%s)\n", dev_name(pm6150_dev));

	snapshot_regs("at-insmod");

	was_plugged = is_usb_plugged();
	if (was_plugged) {
		mutex_lock(&apply_lock);
		pr_info("pm6150_chgr: cable already plugged in\n");
		if (enable_writes)
			apply_charge_config();
		snapshot_regs("post-init");
		mutex_unlock(&apply_lock);
	}

	plug_nb.notifier_call = plug_notify;
	rc = power_supply_reg_notifier(&plug_nb);
	if (rc) {
		release_pm6150();
		return rc;
	}

	INIT_DELAYED_WORK(&reassert_work, reassert_fn);
	if (reassert_period_ms > 0)
		schedule_delayed_work(&reassert_work,
			msecs_to_jiffies(reassert_period_ms));
	return 0;
}

static void __exit pm6150_chgr_exit(void)
{
	cancel_delayed_work_sync(&reassert_work);
	power_supply_unreg_notifier(&plug_nb);
	release_pm6150();
}

module_init(pm6150_chgr_init);
module_exit(pm6150_chgr_exit);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("alex / joyeuse mainline");
MODULE_DESCRIPTION("PM6150 SMB5 minimal charger init for Xiaomi joyeuse");
MODULE_VERSION("0.2");
MODULE_SOFTDEP("pre: qcom_qg");
