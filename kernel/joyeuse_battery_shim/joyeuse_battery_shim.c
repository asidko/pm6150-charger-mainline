// SPDX-License-Identifier: GPL-2.0
/*
 * joyeuse_battery_shim: synthesize POWER_SUPPLY_PROP_STATUS for Xiaomi
 * joyeuse (PM6150) under mainline. qcom_qg exposes no STATUS, and no
 * charger driver is bound to PM6150's SMB5 peripherals, so UPower sees
 * the battery as state=unknown / icon=missing.
 *
 * This shim registers a new "battery" power_supply that forwards every
 * property from qcom_qg and computes STATUS from
 *   /sys/class/typec/port0/power_role (sink = cable plugged in)
 * with qcom_qg/current_now as the unplugged Discharging/Charging signal.
 */

#include <linux/module.h>
#include <linux/power_supply.h>
#include <linux/notifier.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/workqueue.h>

#define QG_NAME        "qcom_qg"
#define TCPM_PREFIX    "tcpm-source-psy-"
#define TYPEC_ROLE_F   "/sys/class/typec/port0/power_role"
#define CHG_THRESH_UA  50000
#define REFRESH_MS     3000

static int qg_current_sign = -1;
module_param(qg_current_sign, int, 0644);
MODULE_PARM_DESC(qg_current_sign,
	"Multiplier applied to qcom_qg CURRENT_NOW to get kernel-convention "
	"sign (positive=charging). -1 for Qualcomm raw convention (default), "
	"+1 if upstream qcom_qg flips the sign itself.");

static struct power_supply *shim_psy;
static bool shim_published;
static DEFINE_MUTEX(publish_lock);

/*
 * Read the typec port's power_role sysfs attribute. When plugged in as
 * sink the file contains "source [sink]"; when sourcing OTG it's
 * "[source] sink"; unplugged it's typically empty brackets or just the
 * default role with no brackets. Anything containing "[sink]" means
 * VBUS is being received → charging.
 */
static bool typec_port_is_sink(void)
{
	struct file *f;
	char buf[64];
	loff_t pos = 0;
	ssize_t n;

	f = filp_open(TYPEC_ROLE_F, O_RDONLY, 0);
	if (IS_ERR(f))
		return false;
	n = kernel_read(f, buf, sizeof(buf) - 1, &pos);
	filp_close(f, NULL);
	if (n <= 0)
		return false;
	buf[n] = '\0';
	return strstr(buf, "[sink]") != NULL;
}

static int read_prop(const char *name, enum power_supply_property p,
		     union power_supply_propval *v)
{
	struct power_supply *src = power_supply_get_by_name(name);
	int rc;

	if (!src)
		return -ENODEV;
	rc = power_supply_get_property(src, p, v);
	power_supply_put(src);
	return rc;
}

static int shim_get(struct power_supply *psy,
		    enum power_supply_property prop,
		    union power_supply_propval *val)
{
	if (prop == POWER_SUPPLY_PROP_STATUS) {
		/*
		 * Truth-based STATUS:
		 *   ua = qcom_qg.current_now * qg_current_sign  (kernel convention,
		 *        positive = current INTO battery)
		 *   plugged = /sys/class/typec/port0/power_role contains "[sink]"
		 *
		 *   ua >  +THRESH                          -> Charging
		 *   ua <  -THRESH, plugged                 -> Not charging
		 *                                            (cable in but battery
		 *                                             losing power — weak
		 *                                             charger / data-only)
		 *   ua <  -THRESH, unplugged               -> Discharging
		 *   |ua| <= THRESH, plugged, cap >= 98     -> Full
		 *   |ua| <= THRESH, plugged                -> Not charging
		 *   |ua| <= THRESH, unplugged              -> Not charging
		 */
		union power_supply_propval cur = {0}, cap = {0};
		bool plugged = typec_port_is_sink();
		int rc, ua;

		rc = read_prop(QG_NAME, POWER_SUPPLY_PROP_CURRENT_NOW, &cur);
		if (rc)
			return rc;
		ua = cur.intval * qg_current_sign;

		if (ua > CHG_THRESH_UA) {
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		} else if (ua < -CHG_THRESH_UA) {
			/*
			 * Current is flowing OUT of the battery. Always
			 * Discharging — GNOME draws the lightning-bolt icon
			 * for anything else, including NOT_CHARGING, which
			 * would falsely suggest "plugged and charging".
			 */
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		} else {
			if (plugged && !read_prop(QG_NAME, POWER_SUPPLY_PROP_CAPACITY, &cap)
			    && cap.intval >= 98)
				val->intval = POWER_SUPPLY_STATUS_FULL;
			else
				val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		}
		return 0;
	}

	if (prop == POWER_SUPPLY_PROP_MODEL_NAME) {
		val->strval = "joyeuse-battery";
		return 0;
	}
	if (prop == POWER_SUPPLY_PROP_MANUFACTURER) {
		val->strval = "Xiaomi";
		return 0;
	}

	/*
	 * CURRENT_NOW / CURRENT_AVG come from qcom_qg in Qualcomm-raw form
	 * (positive = discharging on this PMIC); kernel power_supply class
	 * convention is positive = charging. Flip with qg_current_sign so
	 * UPower's own sign-based heuristics agree with our STATUS.
	 */
	if (prop == POWER_SUPPLY_PROP_CURRENT_NOW ||
	    prop == POWER_SUPPLY_PROP_CURRENT_AVG) {
		int rc = read_prop(QG_NAME, prop, val);
		if (!rc)
			val->intval *= qg_current_sign;
		return rc;
	}

	return read_prop(QG_NAME, prop, val);
}

static enum power_supply_property shim_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_AVG,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_AVG,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static const struct power_supply_desc shim_desc = {
	.name           = "battery",
	.type           = POWER_SUPPLY_TYPE_BATTERY,
	.properties     = shim_props,
	.num_properties = ARRAY_SIZE(shim_props),
	.get_property   = shim_get,
};

static int try_publish(void)
{
	struct power_supply_config cfg = {0};
	struct power_supply *qg;
	int rc = 0;

	mutex_lock(&publish_lock);
	if (shim_published)
		goto out;

	qg = power_supply_get_by_name(QG_NAME);
	if (!qg) {
		rc = -EAGAIN;
		goto out;
	}
	power_supply_put(qg);

	shim_psy = power_supply_register(NULL, &shim_desc, &cfg);
	if (IS_ERR(shim_psy)) {
		rc = PTR_ERR(shim_psy);
		shim_psy = NULL;
		pr_err("joyeuse_battery_shim: register failed (%d)\n", rc);
		goto out;
	}
	shim_published = true;
	pr_info("joyeuse_battery_shim: registered /sys/class/power_supply/battery\n");
out:
	mutex_unlock(&publish_lock);
	return rc;
}

static int shim_notify(struct notifier_block *nb, unsigned long ev, void *v)
{
	struct power_supply *src = v;

	if (!src || !src->desc || !src->desc->name)
		return NOTIFY_OK;
	if (src == shim_psy)
		return NOTIFY_OK;

	if (ev != PSY_EVENT_PROP_CHANGED)
		return NOTIFY_OK;

	if (!shim_published && !strcmp(src->desc->name, QG_NAME)) {
		try_publish();
		return NOTIFY_OK;
	}

	if (shim_published &&
	    (!strcmp(src->desc->name, QG_NAME) ||
	     !strncmp(src->desc->name, TCPM_PREFIX, sizeof(TCPM_PREFIX) - 1)))
		power_supply_changed(shim_psy);

	return NOTIFY_OK;
}

static struct notifier_block shim_nb = {
	.notifier_call = shim_notify,
};

/*
 * Periodic refresh — fire power_supply_changed on our shim every few
 * seconds so UPower stays in sync even when TCPM / qcom_qg don't emit
 * change events (e.g. cable still inserted but charger silently stopped).
 */
static struct delayed_work refresh_work;

static void refresh_fn(struct work_struct *w)
{
	if (shim_published)
		power_supply_changed(shim_psy);
	schedule_delayed_work(&refresh_work, msecs_to_jiffies(REFRESH_MS));
}

static int __init shim_init(void)
{
	int rc;

	rc = power_supply_reg_notifier(&shim_nb);
	if (rc)
		return rc;
	try_publish();
	INIT_DELAYED_WORK(&refresh_work, refresh_fn);
	schedule_delayed_work(&refresh_work, msecs_to_jiffies(REFRESH_MS));
	return 0;
}

static void __exit shim_exit(void)
{
	cancel_delayed_work_sync(&refresh_work);
	power_supply_unreg_notifier(&shim_nb);
	if (shim_published) {
		power_supply_unregister(shim_psy);
		shim_psy = NULL;
		shim_published = false;
	}
}

module_init(shim_init);
module_exit(shim_exit);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("alex / joyeuse mainline");
MODULE_DESCRIPTION("PM6150 battery STATUS shim: qcom_qg + tcpm -> battery");
MODULE_VERSION("0.1");
MODULE_SOFTDEP("pre: qcom_qg tcpm");
