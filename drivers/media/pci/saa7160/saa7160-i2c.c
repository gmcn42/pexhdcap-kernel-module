// SPDX-License-Identifier: GPL-2.0-only
/*
 * NXP SAA7160 PCIe video bridge: I2C masters, polled
 *
 * Copyright (C) 2026 Andreas Zdziarstek
 *
 * Controller handling as in saa716x_i2c.c in polling mode: every FIFO
 * entry is one byte plus START/STOP flags, a read clocks in one byte per
 * dummy entry, and the end of the transfer shows in INT_STATUS.
 */

#include <linux/i2c.h>
#include <linux/iopoll.h>

#include "saa7160.h"

#define SAA7160_I2C_ERRORS	(I2C_INT_MTNA | I2C_INT_MAF | I2C_INT_IBE)
#define SAA7160_I2C_TIMEOUT_US	5000

static u32 i2c_rd(struct saa7160_i2c *i2c, u32 reg)
{
	return saa7160_rd(i2c->dev, i2c->base + reg);
}

static void i2c_wr(struct saa7160_i2c *i2c, u32 reg, u32 val)
{
	saa7160_wr(i2c->dev, i2c->base + reg, val);
}

/* saa716x_i2c_hwinit: flush, reset the core, 100 kHz */
static int saa7160_i2c_hw_init(struct saa7160_i2c *i2c)
{
	u32 val;
	int ret;

	if (!(i2c_rd(i2c, I2C_STATUS) & I2C_STATUS_IDLE_MASK))
		return -EIO;

	i2c_wr(i2c, I2C_CONTROL, I2C_CONTROL_FLUSH);
	i2c_wr(i2c, I2C_INT_CLR_ENABLE, 0x1fff);
	i2c_wr(i2c, I2C_INT_CLR_STATUS, 0x1fff);
	i2c_wr(i2c, I2C_CONTROL, I2C_CONTROL_RESET);
	ret = readl_poll_timeout(i2c->dev->mmio + i2c->base + I2C_CONTROL, val,
				 val == I2C_CONTROL_IDLE, 1000, 100000);
	if (ret)
		return ret;

	/* 0.5 * 27 MHz / 100 kHz, from saa716x */
	i2c_wr(i2c, I2C_CLOCK_DIV_HIGH, 0x68);
	i2c_wr(i2c, I2C_CLOCK_DIV_LOW, 0x87);
	i2c_wr(i2c, I2C_SDA_HOLD, 0x60);
	i2c_wr(i2c, I2C_INT_CLR_ENABLE, 0x1fff);
	i2c_wr(i2c, I2C_INT_CLR_STATUS, 0x1fff);

	return (i2c_rd(i2c, I2C_STATUS) & I2C_STATUS_IDLE_MASK) ? 0 : -EIO;
}

static int saa7160_i2c_error(struct saa7160_i2c *i2c)
{
	u32 st = i2c_rd(i2c, I2C_INT_STATUS);

	if (st & I2C_INT_MTNA)
		return -ENXIO;
	if (st & (I2C_INT_MAF | I2C_INT_IBE))
		return -EIO;
	return 0;
}

/* 1 = condition met, negative = bus error, 0 = keep waiting */
static int saa7160_i2c_tx_empty(struct saa7160_i2c *i2c)
{
	if (i2c_rd(i2c, I2C_STATUS) & I2C_STATUS_TX_EMPTY)
		return 1;
	return saa7160_i2c_error(i2c);
}

static int saa7160_i2c_rx_ready(struct saa7160_i2c *i2c)
{
	if (i2c_rd(i2c, I2C_RX_LEVEL) & 0x7f)
		return 1;
	return saa7160_i2c_error(i2c);
}

static int saa7160_i2c_finished(struct saa7160_i2c *i2c)
{
	int ret = saa7160_i2c_error(i2c);

	if (ret)
		return ret;
	return !!(i2c_rd(i2c, I2C_INT_STATUS) & I2C_INT_MTD);
}

#define saa7160_i2c_wait(cond, i2c, timeout_us)				\
({									\
	int __r, __err;							\
	__err = read_poll_timeout(cond, __r, __r, 10, timeout_us,	\
				  false, i2c);				\
	__err ? __err : (__r < 0 ? __r : 0);				\
})

/* Queue one FIFO entry and wait until the controller has taken it. */
static int saa7160_i2c_send(struct saa7160_i2c *i2c, u32 entry)
{
	i2c_wr(i2c, I2C_FIFO, entry);
	return saa7160_i2c_wait(saa7160_i2c_tx_empty, i2c,
				SAA7160_I2C_TIMEOUT_US);
}

static int saa7160_i2c_recv(struct saa7160_i2c *i2c, u8 *byte)
{
	int ret = saa7160_i2c_wait(saa7160_i2c_rx_ready, i2c,
				   SAA7160_I2C_TIMEOUT_US);

	if (!ret)
		*byte = i2c_rd(i2c, I2C_FIFO) & 0xff;
	return ret;
}

static int saa7160_i2c_done(struct saa7160_i2c *i2c)
{
	return saa7160_i2c_wait(saa7160_i2c_finished, i2c,
				4 * SAA7160_I2C_TIMEOUT_US);
}

static int saa7160_i2c_msg(struct saa7160_i2c *i2c, struct i2c_msg *msg,
			   bool last)
{
	bool rd = msg->flags & I2C_M_RD;
	u32 stop;
	u16 i;
	int ret;

	ret = saa7160_i2c_send(i2c, I2C_FIFO_START | i2c_8bit_addr_from_msg(msg));
	if (ret)
		return ret;

	for (i = 0; i < msg->len; i++) {
		stop = last && i == msg->len - 1 ? I2C_FIFO_STOP : 0;
		if (rd) {
			/* a dummy entry clocks in one byte */
			ret = saa7160_i2c_send(i2c, stop);
			if (!ret)
				ret = saa7160_i2c_recv(i2c, &msg->buf[i]);
		} else {
			ret = saa7160_i2c_send(i2c, stop | msg->buf[i]);
		}
		if (ret)
			return ret;
	}
	return 0;
}

static int saa7160_i2c_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs,
			    int num)
{
	struct saa7160_i2c *i2c = i2c_get_adapdata(adap);
	int i, ret = 0;

	i2c_wr(i2c, I2C_INT_CLR_STATUS, 0x1fff);
	for (i = 0; i < num && !ret; i++)
		ret = saa7160_i2c_msg(i2c, &msgs[i], i == num - 1);
	if (!ret)
		ret = saa7160_i2c_done(i2c);

	if (ret) {
		/* NACK or a stuck bus: start from a clean controller */
		saa7160_i2c_hw_init(i2c);
		return ret;
	}
	return num;
}

static u32 saa7160_i2c_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C | (I2C_FUNC_SMBUS_EMUL & ~I2C_FUNC_SMBUS_QUICK);
}

static const struct i2c_algorithm saa7160_i2c_algo = {
	.xfer = saa7160_i2c_xfer,
	.functionality = saa7160_i2c_func,
};

/* A STOP needs a data byte in this FIFO, so there are no empty messages. */
static const struct i2c_adapter_quirks saa7160_i2c_quirks = {
	.flags = I2C_AQ_NO_ZERO_LEN,
};

int saa7160_i2c_register(struct saa7160_dev *dev)
{
	static const u32 base[] = { SAA7160_I2C_A, SAA7160_I2C_B };
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(dev->i2c); i++) {
		struct saa7160_i2c *i2c = &dev->i2c[i];

		i2c->dev = dev;
		i2c->base = base[i];
		ret = saa7160_i2c_hw_init(i2c);
		if (ret) {
			dev_err(&dev->pdev->dev, "I2C %c init failed: %d\n",
				'A' + i, ret);
			goto err;
		}

		i2c->adap.owner = THIS_MODULE;
		i2c->adap.algo = &saa7160_i2c_algo;
		i2c->adap.quirks = &saa7160_i2c_quirks;
		i2c->adap.dev.parent = &dev->pdev->dev;
		snprintf(i2c->adap.name, sizeof(i2c->adap.name),
			 "saa7160 %s I2C %c", pci_name(dev->pdev), 'A' + i);
		i2c_set_adapdata(&i2c->adap, i2c);
		ret = i2c_add_adapter(&i2c->adap);
		if (ret)
			goto err;
	}
	return 0;

err:
	while (i--)
		i2c_del_adapter(&dev->i2c[i].adap);
	return ret;
}

void saa7160_i2c_unregister(struct saa7160_dev *dev)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(dev->i2c); i++)
		i2c_del_adapter(&dev->i2c[i].adap);
}
