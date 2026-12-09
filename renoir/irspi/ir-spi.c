// SPDX-License-Identifier: GPL-2.0-only
/*
 * SPI driven IR LED char device driver (/dev/ir_spi)
 *
 * Ported from Xiaomi renoir 5.4 stock ir-spi driver for 6.18 GKI.
 * Provides the /dev/ir_spi interface expected by Xiaomi's
 * consumerir.lahaina.so HAL:
 *   - ioctl(fd, LIRC_SET_SEND_MODE, &len) to set transfer buffer length
 *   - write(fd, buf, len) to transmit pre-modulated 32-bit SPI bitstream
 *     at 1.92 MHz (IR_SPI_DEFAULT_FREQUENCY).
 *
 * Copyright (c) 2016 Samsung Electronics Co., Ltd.
 * Copyright (C) 2021 XiaoMi, Inc.
 */

#include <linux/compat.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/limits.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <uapi/linux/lirc.h>

#define IR_SPI_DRIVER_NAME		"ir-spi"

#define IR_SPI_DEFAULT_FREQUENCY	1920000
#define IR_SPI_BIT_PER_WORD		32
#define IR_SPI_DATA_BUFFER		(256 * 1024)
#define IR_SPI_MAX_BUFFER		(512 * 1024)

struct ir_spi_data {
	u16 nusers;
	size_t buffer_size;
	u8 *buffer;
	struct spi_device *spi;
	struct spi_transfer xfer;
	struct mutex mutex;
};

static struct ir_spi_data *ir_spi_data_g;

static ssize_t ir_spi_chardev_write(struct file *file,
				    const char __user *buffer,
				    size_t length, loff_t *offset)
{
	struct ir_spi_data *idata = file->private_data;
	u8 *tx_buf;
	bool reset_len = false;
	bool please_free = false;
	int ret;

	if (!length || length > IR_SPI_MAX_BUFFER)
		return -EINVAL;

	mutex_lock(&idata->mutex);

	if (!idata->spi) {
		ret = -ENODEV;
		goto out_unlock;
	}

	if (idata->xfer.len && idata->xfer.len != length) {
		ret = -EINVAL;
		goto out_unlock;
	}

	if (!idata->xfer.len) {
		reset_len = true;
		if (idata->buffer && length <= idata->buffer_size) {
			tx_buf = idata->buffer;
		} else {
			tx_buf = kmalloc(length, GFP_KERNEL);
			if (!tx_buf) {
				ret = -ENOMEM;
				goto out_unlock;
			}
			please_free = true;
		}
		idata->xfer.len = length;
	} else {
		if (!idata->buffer || idata->buffer_size < length) {
			ret = -ENOMEM;
			goto out_unlock;
		}
		tx_buf = idata->buffer;
	}

	if (copy_from_user(tx_buf, buffer, length)) {
		ret = -EFAULT;
		goto out_cleanup;
	}

	idata->xfer.tx_buf = tx_buf;
	idata->xfer.bits_per_word = IR_SPI_BIT_PER_WORD;
	idata->xfer.speed_hz = IR_SPI_DEFAULT_FREQUENCY;

	dev_dbg(&idata->spi->dev, "tx len=%u buf_size=%zu\n",
		idata->xfer.len, idata->buffer_size);

	ret = spi_sync_transfer(idata->spi, &idata->xfer, 1);
	if (ret)
		dev_err(&idata->spi->dev, "unable to deliver the signal: %d\n", ret);

out_cleanup:
	if (please_free)
		kfree(tx_buf);
	if (reset_len)
		idata->xfer.len = 0;

out_unlock:
	mutex_unlock(&idata->mutex);

	return ret ? ret : length;
}

static int ir_spi_chardev_open(struct inode *inode, struct file *file)
{
	struct ir_spi_data *idata = ir_spi_data_g;

	if (!idata)
		return -ENODEV;

	mutex_lock(&idata->mutex);
	if (unlikely(idata->nusers >= SHRT_MAX)) {
		mutex_unlock(&idata->mutex);
		dev_err(&idata->spi->dev, "device busy\n");
		return -EBUSY;
	}

	idata->nusers++;
	file->private_data = idata;
	mutex_unlock(&idata->mutex);

	return 0;
}

static int ir_spi_chardev_close(struct inode *inode, struct file *file)
{
	struct ir_spi_data *idata = file->private_data;

	if (!idata)
		return 0;

	mutex_lock(&idata->mutex);
	if (idata->nusers)
		idata->nusers--;

	if (!idata->nusers) {
		idata->xfer.len = 0;
		idata->xfer.speed_hz = IR_SPI_DEFAULT_FREQUENCY;
	}
	mutex_unlock(&idata->mutex);

	return 0;
}

static long ir_spi_chardev_ioctl(struct file *file, unsigned int cmd,
				 unsigned long arg)
{
	struct ir_spi_data *idata = file->private_data;
	__u32 p;
	int ret = 0;

	switch (cmd) {
	case LIRC_SET_SEND_MODE:
		if (get_user(p, (__u32 __user *)arg))
			return -EFAULT;

		if (p > IR_SPI_MAX_BUFFER)
			return -EINVAL;

		mutex_lock(&idata->mutex);

		if (!idata->spi) {
			ret = -ENODEV;
			goto out_unlock;
		}

		if (idata->xfer.len == p)
			goto out_unlock;

		if (idata->nusers > 1) {
			ret = -EPERM;
			goto out_unlock;
		}

		if (p > 0 && (p > idata->buffer_size || !idata->buffer)) {
			u8 *new_buf = kmalloc(p, GFP_KERNEL);

			if (!new_buf) {
				ret = -ENOMEM;
				goto out_unlock;
			}
			kfree(idata->buffer);
			idata->buffer = new_buf;
			idata->buffer_size = p;
		}

		idata->xfer.len = p;

out_unlock:
		mutex_unlock(&idata->mutex);
		return ret;
	default:
		return -EINVAL;
	}
}

static const struct file_operations ir_spi_fops = {
	.owner		= THIS_MODULE,
	.write		= ir_spi_chardev_write,
	.open		= ir_spi_chardev_open,
	.release	= ir_spi_chardev_close,
	.llseek		= noop_llseek,
	.unlocked_ioctl	= ir_spi_chardev_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

static struct miscdevice ir_spi_dev_drv = {
	.minor		= MISC_DYNAMIC_MINOR,
	.name		= "ir_spi",
	.fops		= &ir_spi_fops,
	.nodename	= "ir_spi",
	.mode		= 0666,
};

static int ir_spi_probe(struct spi_device *spi)
{
	struct ir_spi_data *idata;
	int ret;

	idata = devm_kzalloc(&spi->dev, sizeof(*idata), GFP_KERNEL);
	if (!idata)
		return -ENOMEM;

	mutex_init(&idata->mutex);

	idata->spi = spi;
	spi_set_drvdata(spi, idata);

	idata->xfer.bits_per_word = IR_SPI_BIT_PER_WORD;
	idata->xfer.speed_hz = IR_SPI_DEFAULT_FREQUENCY;

	idata->buffer = kmalloc(IR_SPI_DATA_BUFFER, GFP_KERNEL);
	if (!idata->buffer)
		return -ENOMEM;
	idata->buffer_size = IR_SPI_DATA_BUFFER;

	ir_spi_data_g = idata;

	ret = misc_register(&ir_spi_dev_drv);
	if (ret) {
		ir_spi_data_g = NULL;
		kfree(idata->buffer);
		idata->buffer = NULL;
		dev_err(&spi->dev, "failed to register /dev/ir_spi: %d\n", ret);
		return ret;
	}

	dev_info(&spi->dev, "registered /dev/ir_spi (buf=%zu)\n",
		 idata->buffer_size);
	return 0;
}

static void ir_spi_remove(struct spi_device *spi)
{
	struct ir_spi_data *idata = spi_get_drvdata(spi);

	misc_deregister(&ir_spi_dev_drv);
	if (ir_spi_data_g == idata)
		ir_spi_data_g = NULL;
	if (idata) {
		mutex_lock(&idata->mutex);
		idata->spi = NULL;
		kfree(idata->buffer);
		idata->buffer = NULL;
		idata->buffer_size = 0;
		mutex_unlock(&idata->mutex);
	}
}

static const struct of_device_id ir_spi_of_match[] = {
	{ .compatible = "ir-spi" },
	{ .compatible = "ir-spi-led" },
	{},
};
MODULE_DEVICE_TABLE(of, ir_spi_of_match);

static const struct spi_device_id ir_spi_ids[] = {
	{ "ir-spi", 0 },
	{ "ir-spi-led", 0 },
	{},
};
MODULE_DEVICE_TABLE(spi, ir_spi_ids);

static struct spi_driver ir_spi_driver = {
	.probe = ir_spi_probe,
	.remove = ir_spi_remove,
	.id_table = ir_spi_ids,
	.driver = {
		.name = IR_SPI_DRIVER_NAME,
		.of_match_table = ir_spi_of_match,
		.suppress_bind_attrs = true,
	},
};

module_spi_driver(ir_spi_driver);

MODULE_AUTHOR("Andi Shyti <andi.shyti@samsung.com>");
MODULE_DESCRIPTION("SPI IR LED char device driver (/dev/ir_spi)");
MODULE_LICENSE("GPL");
