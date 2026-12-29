// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2022 Nothing. All rights reserved.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/init.h>
#include <linux/module.h>
#include <linux/types.h>
#include <linux/err.h>
#include <linux/platform_device.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/thermal.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/spinlock.h>
#include <linux/seq_file.h>
#include <linux/version.h>

enum {
	SHELL_FRONT = 0,
	SHELL_FRAME,
	SHELL_BACK,
	SHELL_MAX,
};

/* trips config */
#define TRIPS_NUM 2
#define TRIPS_HYST 1000
#define TRIPS_TEMP 125000

/* Serialize publication, writing and removal of the three named zones. */
static DEFINE_MUTEX(shell_list_lock);
static DEFINE_SPINLOCK(slntc_lock);
static int shell_temp[SHELL_MAX];
static bool shell_valid[SHELL_MAX];
static struct proc_dir_entry *shell_proc_entry;

struct sl_thermal_trip {
        int temperature;
        int hysteresis;
        enum thermal_trip_type type;
};


struct slntc_shell_temp {
	struct thermal_zone_device *tzd;
	int shell_id;

	/* trip data */
	int ntrips;
	struct sl_thermal_trip *trips;
	s64 prev_low_trip;
	s64 prev_high_trip;
	int prev_temp;

	spinlock_t trips_lock;
};

static struct slntc_shell_temp *shell_list[SHELL_MAX];

/* Keep the stock userspace index ABI independent of probe order. */
static int slntc_shell_index(const char *name)
{
	if (!strcmp(name, "shell_front"))
		return SHELL_FRONT;
	if (!strcmp(name, "shell_frame"))
		return SHELL_FRAME;
	if (!strcmp(name, "shell_back"))
		return SHELL_BACK;
	return -EINVAL;
}

static const struct of_device_id slntc_shell_of_match[] = {
	{ .compatible = "nothing,simulated-ntc" },
	{},
};

static int slntc_get_shell_temp(struct thermal_zone_device *tz,
					int *temp)
{
	struct slntc_shell_temp *hst;
	unsigned long flags;
	int ret = -EAGAIN;

	if (!temp || !tz || !tz->devdata)
		return -EINVAL;

	hst = tz->devdata;
	spin_lock_irqsave(&slntc_lock, flags);
	if (shell_valid[hst->shell_id]) {
		*temp = shell_temp[hst->shell_id];
		ret = 0;
	}
	spin_unlock_irqrestore(&slntc_lock, flags);
	return ret;
}

static int slntc_get_trip_type(struct thermal_zone_device *tz, int trip,
				    enum thermal_trip_type *type)
{
	struct slntc_shell_temp *hst = tz->devdata;

	if (trip >= hst->ntrips || trip < 0)
		return -EDOM;

	*type = hst->trips[trip].type;

	return 0;
}

static int slntc_get_trip_temp(struct thermal_zone_device *tz, int trip,
				    int *temp)
{
	struct slntc_shell_temp *hst = tz->devdata;
	unsigned long flags;

	if (trip >= hst->ntrips || trip < 0)
		return -EDOM;

	spin_lock_irqsave(&hst->trips_lock, flags);
	*temp = hst->trips[trip].temperature;
	spin_unlock_irqrestore(&hst->trips_lock, flags);

	return 0;
}

static int slntc_set_trip_temp(struct thermal_zone_device *tz, int trip,
				    int temp)
{
	struct slntc_shell_temp *hst = tz->devdata;
	unsigned long flags;

	if (trip >= hst->ntrips || trip < 0)
		return -EDOM;

	spin_lock_irqsave(&hst->trips_lock, flags);
	hst->trips[trip].temperature = temp;
	spin_unlock_irqrestore(&hst->trips_lock, flags);

	pr_info("trips[%d].temperature = %d\n", trip, temp);

	return 0;
}

static int slntc_get_trip_hyst(struct thermal_zone_device *tz, int trip,
				    int *hyst)
{
	struct slntc_shell_temp *hst = tz->devdata;
	unsigned long flags;

	if (trip >= hst->ntrips || trip < 0)
		return -EDOM;

	spin_lock_irqsave(&hst->trips_lock, flags);
	*hyst = hst->trips[trip].hysteresis;
	spin_unlock_irqrestore(&hst->trips_lock, flags);
	return 0;
}

static int slntc_set_trip_hyst(struct thermal_zone_device *tz, int trip,
				    int hyst)
{
	struct slntc_shell_temp *hst = tz->devdata;
	unsigned long flags;

	if (trip >= hst->ntrips || trip < 0)
		return -EDOM;

	spin_lock_irqsave(&hst->trips_lock, flags);
	hst->trips[trip].hysteresis = hyst;
	spin_unlock_irqrestore(&hst->trips_lock, flags);

	pr_info("trips[%d].hysteresis = %d\n", trip, hyst);

	return 0;
}

static struct thermal_zone_device_ops shell_thermal_zone_ops = {
	.get_temp = slntc_get_shell_temp,
	.get_trip_type = slntc_get_trip_type,
	.get_trip_temp = slntc_get_trip_temp,
	.set_trip_temp = slntc_set_trip_temp,
	.get_trip_hyst = slntc_get_trip_hyst,
	.set_trip_hyst = slntc_set_trip_hyst,
};

static struct thermal_zone_params sltntc_thermal_params = {
    .governor_name = "user_space",
    .no_hwmon = true,
};

static int build_trips(struct slntc_shell_temp *hst)
{
	int i, ret = 0;

	/*2 trips for qcom thermal-engine and thermal-hal*/
	hst->ntrips = TRIPS_NUM;

	hst->trips = kcalloc(hst->ntrips, sizeof(*hst->trips), GFP_KERNEL);
	if (!hst->trips) {
		ret = -ENOMEM;
		return ret;
	}

	/*Initialize the trip configuration*/
	for(i = 0; i < hst->ntrips; i++){
		hst->trips[i].hysteresis = TRIPS_HYST;
		hst->trips[i].temperature = TRIPS_TEMP;
		hst->trips[i].type = THERMAL_TRIP_PASSIVE;
	}

	return ret;
}

static int slntc_shell_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *dev_node = dev->of_node;
	struct thermal_zone_device *tz_dev;
	struct slntc_shell_temp *hst;
	int ret, index, mask = 0, i;

	if (!of_device_is_available(dev_node))
		return -ENODEV;

	index = slntc_shell_index(dev_node->name);
	if (index < 0)
		return index;

	hst = kzalloc(sizeof(*hst), GFP_KERNEL);
	if (!hst)
		return -ENOMEM;

	hst->shell_id = index;
	hst->prev_high_trip = INT_MAX;
	hst->prev_low_trip = -INT_MAX;
	spin_lock_init(&hst->trips_lock);

	ret = build_trips(hst);
	if (ret)
		goto err_free_mem;

	for (i = 0; i < hst->ntrips; i++)
		mask |= 1 << i;

	mutex_lock(&shell_list_lock);
	if (shell_list[index]) {
		ret = -EBUSY;
		goto err_unlock;
	}

	/* Registration can invoke our callbacks, so the state is ready first. */
	tz_dev = thermal_zone_device_register(dev_node->name,
			hst->ntrips, mask, hst, &shell_thermal_zone_ops,
			&sltntc_thermal_params, 0, 0);
	if (IS_ERR_OR_NULL(tz_dev)) {
		ret = tz_dev ? PTR_ERR(tz_dev) : -ENODEV;
		goto err_unlock;
	}

	hst->tzd = tz_dev;
	shell_list[index] = hst;
	platform_set_drvdata(pdev, hst);
	mutex_unlock(&shell_list_lock);
	return 0;

err_unlock:
	mutex_unlock(&shell_list_lock);
	kfree(hst->trips);
err_free_mem:
	kfree(hst);
	return ret;
}

static int slntc_shell_remove(struct platform_device *pdev)
{
	struct slntc_shell_temp *hst = platform_get_drvdata(pdev);
	unsigned long flags;

	if (!hst)
		return 0;

	mutex_lock(&shell_list_lock);
	shell_list[hst->shell_id] = NULL;
	spin_lock_irqsave(&slntc_lock, flags);
	shell_valid[hst->shell_id] = false;
	spin_unlock_irqrestore(&slntc_lock, flags);
	platform_set_drvdata(pdev, NULL);
	mutex_unlock(&shell_list_lock);

	thermal_zone_device_unregister(hst->tzd);
	kfree(hst->trips);
	kfree(hst);
	return 0;
}

static struct platform_driver slntc_shell_platdrv = {
	.driver = {
		.name		= "slntc-shell-temp",
		.owner		= THIS_MODULE,
		.of_match_table = slntc_shell_of_match,
	},
	.probe	= slntc_shell_probe,
	.remove = slntc_shell_remove,
};

#define BUF_LEN		256
static ssize_t proc_shell_write(struct file *filp, const char __user *buf,
				size_t count, loff_t *pos)
{
	struct slntc_shell_temp *hst;
	int ret, temp, i;
	unsigned int index;
	char tmp[BUF_LEN + 1], *cursor, *token;
	unsigned long flags;
	s64 low = -INT_MAX, high = INT_MAX, delta;
	bool trigger = false;

	if (!count)
		return 0;
	if (count > BUF_LEN)
		return -E2BIG;
	if (copy_from_user(tmp, buf, count))
		return -EFAULT;

	/* Accept either text or a final NUL, but not embedded NUL data. */
	if (memchr(tmp, '\0', count - 1))
		return -EINVAL;
	tmp[count] = '\0';
	cursor = strim(tmp);

	/* Init invalidates the last samples when the native feeder stops. */
	if (!strcmp(cursor, "invalidate")) {
		mutex_lock(&shell_list_lock);
		spin_lock_irqsave(&slntc_lock, flags);
		memset(shell_valid, 0, sizeof(shell_valid));
		spin_unlock_irqrestore(&slntc_lock, flags);
		mutex_unlock(&shell_list_lock);
		return count;
	}

	token = strsep(&cursor, " \t\n\r");
	if (!cursor || kstrtouint(token, 10, &index) || index >= SHELL_MAX)
		return -EINVAL;
	ret = kstrtoint(strim(cursor), 10, &temp);
	if (ret)
		return ret;

	mutex_lock(&shell_list_lock);
	hst = shell_list[index];
	if (!hst) {
		mutex_unlock(&shell_list_lock);
		return -ENODEV;
	}

	spin_lock_irqsave(&hst->trips_lock, flags);
	for (i = 0; i < hst->ntrips; i++) {
		s64 trip_low, trip_high;

		trip_low = (s64)hst->trips[i].temperature -
				hst->trips[i].hysteresis;
		trip_high = hst->trips[i].temperature;
		if (trip_low < temp && trip_low > low)
			low = trip_low;
		if (trip_high > temp && trip_high < high)
			high = trip_high;
	}
	if (temp >= hst->prev_high_trip || temp <= hst->prev_low_trip) {
		pr_info("trigger is true !shell_list[%d]: prev_low_trip = %lld, prev_high_trip = %lld\n",
			index, hst->prev_low_trip, hst->prev_high_trip);
		pr_info("shell_list[%d]: trip_low = %lld, trip_high = %lld, temp = %d\n",
			index, low, high, temp);
		trigger = true;
	}
	hst->prev_low_trip = low;
	hst->prev_high_trip = high;
	spin_unlock_irqrestore(&hst->trips_lock, flags);

	delta = (s64)hst->prev_temp - temp;
	if (delta >= 1000 || delta <= -1000)
		trigger = true;

	spin_lock_irqsave(&slntc_lock, flags);
	if (!shell_valid[index])
		trigger = true;
	shell_temp[index] = temp;
	shell_valid[index] = true;
	spin_unlock_irqrestore(&slntc_lock, flags);
	hst->prev_temp = temp;

	if (trigger)
		thermal_zone_device_update(hst->tzd, THERMAL_TRIP_VIOLATED);
	mutex_unlock(&shell_list_lock);
	return count;
}

static int proc_shell_show(struct seq_file *m, void *v)
{
	int temp = INT_MIN, index;
	unsigned long flags;

	/* A successful read proves all three calibrated samples are ready. */
	spin_lock_irqsave(&slntc_lock, flags);
	for (index = 0; index < SHELL_MAX; index++) {
		if (!shell_valid[index]) {
			spin_unlock_irqrestore(&slntc_lock, flags);
			return -EAGAIN;
		}
		if (shell_temp[index] > temp)
			temp = shell_temp[index];
	}
	spin_unlock_irqrestore(&slntc_lock, flags);
	seq_printf(m, "%d", temp);
	return 0;
}

static int proc_shell_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_shell_show, NULL);
}


#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0))
static const struct proc_ops proc_shell_fops = {
	.proc_open = proc_shell_open,
	.proc_write = proc_shell_write,
	.proc_read = seq_read,
	.proc_release = single_release,
};
#else
static const struct file_operations proc_shell_fops = {
	.owner = THIS_MODULE,
	.open = proc_shell_open,
	.write = proc_shell_write,
	.read = seq_read,
	.release = single_release,
};
#endif

static int __init slntc_shell_init(void)
{
	int ret;

	ret = platform_driver_register(&slntc_shell_platdrv);
	if (ret)
		return ret;

	/* Android init gives the native feeder's system group write access. */
	shell_proc_entry = proc_create("shell-temp", 0660, NULL,
				      &proc_shell_fops);
	if (!shell_proc_entry) {
		platform_driver_unregister(&slntc_shell_platdrv);
		return -ENOMEM;
	}
	return 0;
}

static void __exit slntc_shell_exit(void)
{
	proc_remove(shell_proc_entry);
	platform_driver_unregister(&slntc_shell_platdrv);
}

module_init(slntc_shell_init);
module_exit(slntc_shell_exit);
MODULE_LICENSE("GPL v2");
