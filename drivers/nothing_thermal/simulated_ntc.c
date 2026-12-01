// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2022 Nothing. All rights reserved.
 *
 * Three virtual thermal zones (front, frame, back) whose temperature is
 * written from userspace (sltntc) through /proc/shell-temp.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/err.h>
#include <linux/idr.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/thermal.h>
#include <linux/uaccess.h>
#include <trace/hooks/thermal.h>

enum {
	SHELL_FRONT = 0,
	SHELL_FRAME,
	SHELL_BACK,
	SHELL_MAX,
};

/* Two passive trips for thermal-engine and the thermal HAL */
#define TRIPS_NUM	2
#define TRIPS_HYST	1000
#define TRIPS_TEMP	125000
#define BUF_LEN		256

struct slntc_shell_temp {
	struct thermal_zone_device *tzd;
	int shell_id;
	int prev_low_trip;
	int prev_high_trip;
	int prev_temp;
};

struct trip_window {
	int temp;
	int low;
	int high;
};

static DEFINE_IDA(shell_temp_ida);
static DEFINE_SPINLOCK(slntc_lock);
static int shell_temp[SHELL_MAX];
static struct slntc_shell_temp *shell_list[SHELL_MAX];

static const struct of_device_id slntc_shell_of_match[] = {
	{ .compatible = "nothing,simulated-ntc" },
	{ .compatible = "nothing,virtual-ntc" },
	{},
};

static int slntc_get_shell_temp(struct thermal_zone_device *tz, int *temp)
{
	struct slntc_shell_temp *hst = thermal_zone_device_priv(tz);

	*temp = READ_ONCE(shell_temp[hst->shell_id]);
	return 0;
}

/* Makes trip_point_N_temp writable; the core stores the value once this returns 0 */
static int slntc_set_trip_temp(struct thermal_zone_device *tz,
			       const struct thermal_trip *trip, int temp)
{
	return 0;
}

static const struct thermal_zone_device_ops shell_thermal_zone_ops = {
	.get_temp = slntc_get_shell_temp,
	.set_trip_temp = slntc_set_trip_temp,
};

/* Our zones never poll, so they must stay IRQ-wakeable across suspend */
static void slntc_tz_is_irq(void *unused, struct thermal_zone_device *tz,
			    int *irq_wakeable)
{
	int i;

	for (i = 0; i < SHELL_MAX; i++) {
		struct slntc_shell_temp *hst = READ_ONCE(shell_list[i]);

		if (hst && hst->tzd == tz) {
			*irq_wakeable = 1;
			return;
		}
	}
}

static const struct thermal_zone_params shell_thermal_params = {
	.governor_name = "user_space",
	.no_hwmon = true,
};

static int slntc_trip_window(struct thermal_trip *trip, void *data)
{
	struct trip_window *w = data;
	int trip_low = trip->temperature - trip->hysteresis;

	if (trip_low < w->temp && trip_low > w->low)
		w->low = trip_low;
	if (trip->temperature > w->temp && trip->temperature < w->high)
		w->high = trip->temperature;

	return 0;
}

static int slntc_shell_probe(struct platform_device *pdev)
{
	struct thermal_trip trips[TRIPS_NUM];
	struct slntc_shell_temp *hst;
	int i, id;

	hst = devm_kzalloc(&pdev->dev, sizeof(*hst), GFP_KERNEL);
	if (!hst)
		return -ENOMEM;

	id = ida_alloc_max(&shell_temp_ida, SHELL_MAX - 1, GFP_KERNEL);
	if (id < 0) {
		dev_err(&pdev->dev, "no free shell id\n");
		return id;
	}

	hst->shell_id = id;
	hst->prev_high_trip = INT_MAX;
	hst->prev_low_trip = -INT_MAX;

	for (i = 0; i < TRIPS_NUM; i++) {
		trips[i].temperature = TRIPS_TEMP;
		trips[i].hysteresis = TRIPS_HYST;
		trips[i].type = THERMAL_TRIP_PASSIVE;
	}

	hst->tzd = thermal_zone_device_register_with_trips(pdev->dev.of_node->name,
			trips, TRIPS_NUM, hst, &shell_thermal_zone_ops,
			&shell_thermal_params, 0, 0);
	if (IS_ERR(hst->tzd)) {
		dev_err(&pdev->dev, "register thermal zone failed\n");
		ida_free(&shell_temp_ida, id);
		return PTR_ERR(hst->tzd);
	}

	thermal_zone_device_enable(hst->tzd);
	platform_set_drvdata(pdev, hst);
	WRITE_ONCE(shell_list[id], hst);

	return 0;
}

static void slntc_shell_remove(struct platform_device *pdev)
{
	struct slntc_shell_temp *hst = platform_get_drvdata(pdev);

	WRITE_ONCE(shell_list[hst->shell_id], NULL);
	thermal_zone_device_unregister(hst->tzd);
	ida_free(&shell_temp_ida, hst->shell_id);
}

static struct platform_driver slntc_shell_platdrv = {
	.driver = {
		.name		= "slntc-shell-temp",
		.of_match_table	= slntc_shell_of_match,
	},
	.probe	= slntc_shell_probe,
	.remove	= slntc_shell_remove,
};

static ssize_t proc_shell_write(struct file *filp, const char __user *buf,
				size_t count, loff_t *pos)
{
	struct trip_window w = { .low = -INT_MAX, .high = INT_MAX };
	struct slntc_shell_temp *hst;
	unsigned int index;
	bool trigger = false;
	char tmp[BUF_LEN + 1];
	size_t len = min_t(size_t, count, BUF_LEN);

	if (!count)
		return 0;

	if (copy_from_user(tmp, buf, len))
		return -EFAULT;
	tmp[len] = '\0';

	if (sscanf(tmp, "%u %d", &index, &w.temp) != 2 || index >= SHELL_MAX) {
		pr_err("invalid write\n");
		return count;
	}

	hst = READ_ONCE(shell_list[index]);
	if (!hst) {
		pr_err("shell %u not registered\n", index);
		return count;
	}

	for_each_thermal_trip(hst->tzd, slntc_trip_window, &w);

	/* Update only when a trip window was left or the temp moved >= 1 C */
	if (w.temp >= hst->prev_high_trip || w.temp <= hst->prev_low_trip ||
	    abs(hst->prev_temp - w.temp) >= 1000)
		trigger = true;

	hst->prev_low_trip = w.low;
	hst->prev_high_trip = w.high;
	hst->prev_temp = w.temp;

	spin_lock(&slntc_lock);
	shell_temp[index] = w.temp;
	spin_unlock(&slntc_lock);

	if (trigger)
		thermal_zone_device_update(hst->tzd, THERMAL_TRIP_VIOLATED);

	return count;
}

/* Reads back the hottest shell temperature */
static int proc_shell_show(struct seq_file *m, void *v)
{
	int temp = 0, i;

	spin_lock(&slntc_lock);
	for (i = 0; i < SHELL_MAX; i++)
		temp = max(temp, shell_temp[i]);
	spin_unlock(&slntc_lock);

	seq_printf(m, "%d", temp);
	return 0;
}

static int proc_shell_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_shell_show, NULL);
}

static const struct proc_ops proc_shell_fops = {
	.proc_open	= proc_shell_open,
	.proc_write	= proc_shell_write,
	.proc_read	= seq_read,
	.proc_release	= single_release,
};

static int __init slntc_shell_init(void)
{
	int ret;

	if (!proc_create("shell-temp", 0666, NULL, &proc_shell_fops)) {
		pr_err("shell-temp proc create failed\n");
		return -ENOMEM;
	}

	ret = register_trace_android_vh_thermal_pm_notify_suspend(slntc_tz_is_irq, NULL);
	if (ret)
		goto err_proc;

	ret = platform_driver_register(&slntc_shell_platdrv);
	if (ret)
		goto err_hook;

	return 0;

err_hook:
	unregister_trace_android_vh_thermal_pm_notify_suspend(slntc_tz_is_irq, NULL);
err_proc:
	remove_proc_entry("shell-temp", NULL);
	return ret;
}

static void __exit slntc_shell_exit(void)
{
	platform_driver_unregister(&slntc_shell_platdrv);
	unregister_trace_android_vh_thermal_pm_notify_suspend(slntc_tz_is_irq, NULL);
	remove_proc_entry("shell-temp", NULL);
}

module_init(slntc_shell_init);
module_exit(slntc_shell_exit);
MODULE_DESCRIPTION("Nothing simulated shell temperature thermal zones");
MODULE_LICENSE("GPL");
