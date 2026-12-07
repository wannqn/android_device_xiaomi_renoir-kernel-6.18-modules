// SPDX-License-Identifier: GPL-2.0-only
#include <linux/init.h>
#include <linux/module.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/string.h>
#include <linux/mmhardware_sysfs.h>

static ssize_t mm_register_show(struct kobject *dev,
				struct kobj_attribute *a, char *buf)
{
	struct mm_info *mi = container_of(a, struct mm_info, k_attr);

	switch (mi->mm_id) {
	case MM_HW_ADSP:
	case MM_HW_CODEC:
		if (!mi->on_register)
			pr_info("%s: 0x%x is not registered\n", __func__, mi->mm_id);
		return sysfs_emit(buf, "%d\n", mi->on_register);
	case MM_HW_PA_1:
	case MM_HW_PA_2:
	case MM_HW_PA_3:
	case MM_HW_PA_4:
	case MM_HW_PA_5:
	case MM_HW_PA_6:
	case MM_HW_PA_7:
	case MM_HW_PA_8:
		if (!mi->on_register)
			pr_info("%s: 0x%x is not registered\n", __func__, mi->mm_id);
		return sysfs_emit(buf, "%d\n%d\n", mi->on_register, mi->on_calibration);
	default:
		break;
	}
	return 0;
}

static ssize_t mm_register_store(struct kobject *dev,
				 struct kobj_attribute *a,
				 const char *buf, size_t count)
{
	return count;
}

MM_INFO(MM_HW_ADSP, adsp);
MM_INFO(MM_HW_CODEC, codec);
MM_INFO(MM_HW_PA_1, pa1);
MM_INFO(MM_HW_PA_2, pa2);
MM_INFO(MM_HW_PA_3, pa3);
MM_INFO(MM_HW_PA_4, pa4);
MM_INFO(MM_HW_PA_5, pa5);
MM_INFO(MM_HW_PA_6, pa6);
MM_INFO(MM_HW_PA_7, pa7);
MM_INFO(MM_HW_PA_8, pa8);

static struct attribute *mm_attrs[] = {
	&adsp_info.k_attr.attr,
	&codec_info.k_attr.attr,
	&pa1_info.k_attr.attr,
	&pa2_info.k_attr.attr,
	&pa3_info.k_attr.attr,
	&pa4_info.k_attr.attr,
	&pa5_info.k_attr.attr,
	&pa6_info.k_attr.attr,
	&pa7_info.k_attr.attr,
	&pa8_info.k_attr.attr,
	NULL,
};

static const struct attribute_group mm_attr_group = {
	.attrs = mm_attrs,
};

static struct kobject *mm_sysfs_kobj;

int mmhardware_initialize_sysfs(void)
{
	int err;

	/* create /sys/mm_hardware */
	mm_sysfs_kobj = kobject_create_and_add(MM_HARDWARE_SYSFS_ROOT_FOLDER,
					       kernel_kobj->parent);
	if (!mm_sysfs_kobj) {
		pr_err("mmhardware_sysfs: failed to create kobj\n");
		return -ENOMEM;
	}

	err = sysfs_create_group(mm_sysfs_kobj, &mm_attr_group);
	if (err) {
		pr_err("mmhardware_sysfs: failed to create sysfs group: %d\n", err);
		kobject_put(mm_sysfs_kobj);
		mm_sysfs_kobj = NULL;
		return err;
	}

	return 0;
}

void mmhardware_cleanup_sysfs(void)
{
	if (mm_sysfs_kobj) {
		sysfs_remove_group(mm_sysfs_kobj, &mm_attr_group);
		kobject_put(mm_sysfs_kobj);
		mm_sysfs_kobj = NULL;
	}
}

int register_kobj_under_mmsysfs(enum hardware_id mm_id, const char *name)
{
	int iter = 0;
	struct attribute *a;

	if (!name) {
		pr_err("%s: device_name is empty\n", __func__);
		return -2;
	}

	while ((a = mm_attrs[iter++]) != NULL) {
		struct kobj_attribute *mi_attr =
			container_of(a, struct kobj_attribute, attr);
		struct mm_info *mi =
			container_of(mi_attr, struct mm_info, k_attr);

		if (mm_id == mi->mm_id) {
			if (mi->on_register) {
				pr_info("%s: device(id:%d name:%s) has already registered\n",
					__func__, mi->mm_id, name);
				return -4;
			}
			mi->on_register = 1;
			return 0;
		}
	}

	pr_err("%s: Can't find correct hardware_id: 0x%x\n", __func__, mm_id);
	return -3;
}
EXPORT_SYMBOL(register_kobj_under_mmsysfs);

int on_calibration_under_mmsysfs(enum hardware_id mm_id, const char *name)
{
	int iter = 0;
	struct attribute *a;

	if (!name) {
		pr_err("%s: device_name is empty\n", __func__);
		return -2;
	}

	while ((a = mm_attrs[iter++]) != NULL) {
		struct kobj_attribute *mi_attr =
			container_of(a, struct kobj_attribute, attr);
		struct mm_info *mi =
			container_of(mi_attr, struct mm_info, k_attr);

		if (mm_id == mi->mm_id) {
			switch (mm_id) {
			case MM_HW_PA_1:
			case MM_HW_PA_2:
			case MM_HW_PA_3:
			case MM_HW_PA_4:
			case MM_HW_PA_5:
			case MM_HW_PA_6:
			case MM_HW_PA_7:
			case MM_HW_PA_8:
				mi->on_calibration = 1;
				break;
			default:
				break;
			}
			return 0;
		}
	}

	pr_err("%s: Can't find correct hardware_id: 0x%x\n", __func__, mm_id);
	return -3;
}
EXPORT_SYMBOL(on_calibration_under_mmsysfs);

module_init(mmhardware_initialize_sysfs);
module_exit(mmhardware_cleanup_sysfs);
MODULE_AUTHOR("xiaomi mm");
MODULE_DESCRIPTION("Multimedia hardware detection");
MODULE_LICENSE("GPL");
