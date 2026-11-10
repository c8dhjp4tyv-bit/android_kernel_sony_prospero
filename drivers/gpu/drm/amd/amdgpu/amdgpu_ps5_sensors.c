// SPDX-License-Identifier: GPL-2.0-only
/*
 * amdgpu runs without its SMU block on the PS5, so the standard pm sysfs
 * is never created. Export load, temperature and clock instead.
 */

#include <linux/hwmon.h>
#include <linux/hwmon-sysfs.h>
#include <linux/ps5.h>
#include <linux/units.h>

#include "amdgpu.h"

static ssize_t ps5_gpu_busy_percent_show(struct device *dev,
					 struct device_attribute *attr,
					 char *buf)
{
	struct drm_device *ddev = dev_get_drvdata(dev);
	struct amdgpu_device *adev = drm_to_adev(ddev);

	return sysfs_emit(buf, "%u\n", amdgpu_fence_ps5_busy_percent(adev));
}
static DEVICE_ATTR(gpu_busy_percent, 0444, ps5_gpu_busy_percent_show, NULL);

static ssize_t ps5_hwmon_temp1_input_show(struct device *dev,
					  struct device_attribute *attr,
					  char *buf)
{
	int temp, ret;

	ret = ps5_soc_temp(&temp);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d\n", temp);
}

static ssize_t ps5_hwmon_temp1_label_show(struct device *dev,
					  struct device_attribute *attr,
					  char *buf)
{
	return sysfs_emit(buf, "edge\n");
}

static ssize_t ps5_hwmon_freq1_input_show(struct device *dev,
					  struct device_attribute *attr,
					  char *buf)
{
	u32 mhz;
	int ret;

	ret = ps5_mp1_query_gfxclk(&mhz);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%llu\n", (u64)mhz * HZ_PER_MHZ);
}

static ssize_t ps5_hwmon_freq1_label_show(struct device *dev,
					  struct device_attribute *attr,
					  char *buf)
{
	return sysfs_emit(buf, "sclk\n");
}

static SENSOR_DEVICE_ATTR(temp1_input, 0444, ps5_hwmon_temp1_input_show, NULL, 0);
static SENSOR_DEVICE_ATTR(temp1_label, 0444, ps5_hwmon_temp1_label_show, NULL, 0);
static SENSOR_DEVICE_ATTR(freq1_input, 0444, ps5_hwmon_freq1_input_show, NULL, 0);
static SENSOR_DEVICE_ATTR(freq1_label, 0444, ps5_hwmon_freq1_label_show, NULL, 0);

static struct attribute *ps5_hwmon_attrs[] = {
	&sensor_dev_attr_temp1_input.dev_attr.attr,
	&sensor_dev_attr_temp1_label.dev_attr.attr,
	&sensor_dev_attr_freq1_input.dev_attr.attr,
	&sensor_dev_attr_freq1_label.dev_attr.attr,
	NULL
};
ATTRIBUTE_GROUPS(ps5_hwmon);

int amdgpu_ps5_sensors_init(struct amdgpu_device *adev)
{
	int ret;

	if (!amdgpu_ps5_sensors)
		return 0;

	ret = device_create_file(adev->dev, &dev_attr_gpu_busy_percent);
	if (ret)
		return ret;

	adev->ps5_hwmon = hwmon_device_register_with_groups(adev->dev,
							    "amdgpu", adev,
							    ps5_hwmon_groups);
	if (IS_ERR(adev->ps5_hwmon)) {
		ret = PTR_ERR(adev->ps5_hwmon);
		adev->ps5_hwmon = NULL;
		device_remove_file(adev->dev, &dev_attr_gpu_busy_percent);
		return ret;
	}
	return 0;
}

void amdgpu_ps5_sensors_fini(struct amdgpu_device *adev)
{
	if (!adev->ps5_hwmon)
		return;
	hwmon_device_unregister(adev->ps5_hwmon);
	adev->ps5_hwmon = NULL;
	device_remove_file(adev->dev, &dev_attr_gpu_busy_percent);
}
