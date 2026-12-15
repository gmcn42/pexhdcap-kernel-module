// SPDX-License-Identifier: GPL-2.0-only
/*
 * NXP SAA7160 PCIe video bridge: PCI, clocks, interrupts, board setup
 *
 * Copyright (C) 2026 Andreas Zdziarstek
 *
 * Start-up order as in the saa716x driver (saa716x_cgu_init,
 * saa716x_jetpack_init, saa716x_msi_init) and the PEXHDCAP's Windows
 * driver (generic SA7160 driver 1.1.0.126), which agree on it.
 */

#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <media/i2c/mst3367.h>

#include "saa7160.h"

/* Blocks the driver needs, with the clocks saa716x starts for them */
static const u32 saa7160_clocks[] = {
	CGU_PCR_GREG, CGU_PCR_PSS_MMU, CGU_PCR_PSS_DTL2MTL, CGU_PCR_MSI,
	CGU_PCR_I2C, CGU_PCR_PHI, CGU_PCR_GPIO, CGU_PCR_SPI, CGU_PCR_DCS,
	CGU_PCR_BOOT,
};

/* Of those, the ones that must run before the driver touches the block */
static const u32 saa7160_clocks_needed[] = {
	CGU_PCR_GREG, CGU_PCR_PSS_MMU, CGU_PCR_PSS_DTL2MTL, CGU_PCR_MSI,
	CGU_PCR_I2C, CGU_PCR_GPIO, CGU_PCR_DCS,
};

void saa7160_gpio_set(struct saa7160_dev *dev, u32 mask, u32 val)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->gpio_lock, flags);
	dev->gpio_wr = (dev->gpio_wr & ~mask) | (val & mask);
	saa7160_wr(dev, SAA7160_GPIO + GPIO_WR, dev->gpio_wr);
	spin_unlock_irqrestore(&dev->gpio_lock, flags);
}

/* Wait until a clock runs; its block must not be touched before. */
int saa7160_clock_wait(struct saa7160_dev *dev, u32 pcr)
{
	u32 val;

	return readl_poll_timeout(dev->mmio + SAA7160_CGU + CGU_PSR(pcr), val,
				  val == CGU_PSR_ACTIVE, 100, 100000);
}

/*
 * Run VI0 from the receiver's pixel clock or from the PLL through its
 * fractional divider. The divider is off while the external clock is used;
 * switched on again it stays stuck (PSR never reports the clock) until it
 * gets the reset pulse saa716x gives it when changing its frequency.
 */
void saa7160_vi0_clock(struct saa7160_dev *dev, bool external)
{
	u32 fdc;

	if (external) {
		saa7160_wr(dev, SAA7160_CGU + CGU_FS1_VI0, CGU_FS1_VI0_EXT);
		saa7160_wr(dev, SAA7160_CGU + CGU_ESR_VI0, 0);
		return;
	}

	saa7160_wr(dev, SAA7160_CGU + CGU_FS1_VI0, CGU_FS1_VI0_PLL);
	saa7160_wr(dev, SAA7160_CGU + CGU_ESR_VI0, CGU_ESR_FD_EN);
	fdc = saa7160_rd(dev, SAA7160_CGU + CGU_FDC_VI0) & ~CGU_FDC_RESET;
	saa7160_wr(dev, SAA7160_CGU + CGU_FDC_VI0, fdc | CGU_FDC_RESET);
	usleep_range(1000, 2000);
	saa7160_wr(dev, SAA7160_CGU + CGU_FDC_VI0, fdc);
}

/*
 * StarTech PEXHDCAP (Micomsoft SC-500N1), subsystem 7501:12ab: MST3367 on
 * I2C_A at 0x4e, HDMI on its TMDS port B. GPIO16/17 reset the receiver,
 * GPIO26 (HDMI) and GPIO20 (DVI) drive the hotplug signals, low = on.
 * GPIO5 is set by the Windows driver for the digital inputs.
 */
#define PEXHDCAP_GPIO_ANALOG_SEL	BIT(3)
#define PEXHDCAP_GPIO_INPUT_SEL	BIT(5)
#define PEXHDCAP_GPIO_RESET	BIT(16)
#define PEXHDCAP_GPIO_ENABLE	BIT(17)
#define PEXHDCAP_GPIO_HPD_DVI	BIT(20)
#define PEXHDCAP_GPIO_HPD_HDMI	BIT(26)

static void pexhdcap_receiver_reset(struct saa7160_dev *dev)
{
	saa7160_gpio_set(dev, PEXHDCAP_GPIO_RESET | PEXHDCAP_GPIO_ENABLE,
			 PEXHDCAP_GPIO_ENABLE);
	msleep(50);
	saa7160_gpio_set(dev, PEXHDCAP_GPIO_RESET, PEXHDCAP_GPIO_RESET);
	msleep(50);
	saa7160_gpio_set(dev, PEXHDCAP_GPIO_RESET, 0);
	msleep(50);
}

static void pexhdcap_hotplug(struct saa7160_dev *dev, bool on)
{
	u32 mask = PEXHDCAP_GPIO_HPD_DVI | PEXHDCAP_GPIO_HPD_HDMI |
		   PEXHDCAP_GPIO_INPUT_SEL;

	/*
	 * The analog input keeps both hotplug signals off and has GPIO3 high
	 * and GPIO5 low; the digital inputs the other way round. What the
	 * pair switches is not known; the Windows driver sets it like this.
	 */
	if (dev->input != SAA7160_INPUT_HDMI) {
		saa7160_gpio_set(dev, PEXHDCAP_GPIO_ANALOG_SEL |
				 PEXHDCAP_GPIO_INPUT_SEL,
				 PEXHDCAP_GPIO_ANALOG_SEL);
		on = false;
	} else {
		saa7160_gpio_set(dev, PEXHDCAP_GPIO_ANALOG_SEL, 0);
	}

	saa7160_gpio_set(dev, mask, on ? PEXHDCAP_GPIO_HPD_DVI |
				   PEXHDCAP_GPIO_INPUT_SEL :
				   PEXHDCAP_GPIO_HPD_DVI | PEXHDCAP_GPIO_HPD_HDMI);
}

static const struct saa7160_board pexhdcap_board = {
	.name = "StarTech PEXHDCAP",
	.receiver_reset = pexhdcap_receiver_reset,
	.hotplug = pexhdcap_hotplug,
	.gpio_outputs = PEXHDCAP_GPIO_ANALOG_SEL | PEXHDCAP_GPIO_INPUT_SEL |
			PEXHDCAP_GPIO_RESET |
			PEXHDCAP_GPIO_ENABLE | PEXHDCAP_GPIO_HPD_DVI |
			PEXHDCAP_GPIO_HPD_HDMI,
};

/*
 * On the analog input VI0 skips the first 4 samples of the receiver's
 * output window, and the window formula puts the picture 3 lines after
 * VI0's first line: let the receiver open its window that much earlier.
 * Measured with an S3 ViRGE in five modes.
 */
static struct mst3367_platform_data pexhdcap_mst3367 = {
	.hdmi_port_b = true,
	.analog_preroll_pixels = 4,
	.analog_preroll_lines = 3,
};

static int saa7160_hw_init(struct saa7160_dev *dev)
{
	struct device *d = &dev->pdev->dev;
	unsigned int i;
	u32 id;
	int ret;

	/* saa716x_getbootscript_setup: block clocks on */
	for (i = 0; i < ARRAY_SIZE(saa7160_clocks); i++)
		saa7160_wr(dev, SAA7160_CGU + saa7160_clocks[i], CGU_PCR_RUN);
	for (i = 0; i < ARRAY_SIZE(saa7160_clocks_needed); i++) {
		ret = saa7160_clock_wait(dev, saa7160_clocks_needed[i]);
		if (ret) {
			dev_err(d, "clock at PCR 0x%03x does not start\n",
				saa7160_clocks_needed[i]);
			return ret;
		}
	}

	/* saa716x_jetpack_init: bus timeout for blocks without clock */
	saa7160_wr(dev, SAA7160_DCS + DCSC_CTRL, DCSC_CTRL_TIMEOUT);
	saa7160_wr(dev, SAA7160_MSI + SAA7160_SW_RST, 1);
	saa7160_wr(dev, SAA7160_MMU + SAA7160_SW_RST, 1);
	saa7160_wr(dev, SAA7160_BAM + SAA7160_SW_RST, 1);
	usleep_range(1000, 2000);
	saa7160_wr(dev, SAA7160_MMU + MMU_MODE, MMU_MODE_DEFAULT);

	/* video routing, as the Windows driver and saa716x-capture */
	saa7160_wr(dev, SAA7160_GREG + GREG_VI_CTRL, 0x06080f8c);
	saa7160_wr(dev, SAA7160_GREG + GREG_FGPI_CTRL, 0x321);
	saa7160_wr(dev, SAA7160_GREG + GREG_VIDEO_IN_CTRL, 0);

	/* VI0 clock from the PLL until capture starts (CLKRUN(5)) */
	saa7160_wr(dev, SAA7160_CGU + CGU_PCR_VI0, CGU_PCR_RUN);
	saa7160_wr(dev, SAA7160_CGU + CGU_SCR_VI0, CGU_SCR_ENF1);
	saa7160_vi0_clock(dev, false);
	ret = saa7160_clock_wait(dev, CGU_PCR_VI0);
	if (ret) {
		dev_err(d, "VI0 clock does not start\n");
		return ret;
	}
	saa7160_wr(dev, SAA7160_VI0 + VI_MODE, VI_MODE_SOFT_RESET);
	id = saa7160_rd(dev, SAA7160_VI0 + SAA7160_MODULE_ID);
	if (id != VI_MODULE_ID_SAA716X) {
		dev_err(d, "unknown VI module ID 0x%08x\n", id);
		return -ENODEV;
	}

	/* saa716x_msi_init: edge triggered, all sources off */
	saa7160_wr(dev, SAA7160_MSI + MSI_DELAY_TIMER, 0);
	saa7160_wr(dev, SAA7160_MSI + MSI_INTA_POLARITY, 1);
	for (i = 0; i < MSI_SOURCES; i++)
		saa7160_wr(dev, SAA7160_MSI + MSI_CONFIG(i),
			   MSI_CONFIG_EDGE_RISE);
	saa7160_wr(dev, SAA7160_MSI + MSI_INT_ENA_CLR_L, ~0u);
	saa7160_wr(dev, SAA7160_MSI + MSI_INT_ENA_CLR_H, ~0u);
	saa7160_wr(dev, SAA7160_MSI + MSI_INT_STATUS_CLR_L, ~0u);
	saa7160_wr(dev, SAA7160_MSI + MSI_INT_STATUS_CLR_H, ~0u);

	/* board GPIOs: outputs low first, then enable them */
	dev->gpio_wr = 0;
	saa7160_wr(dev, SAA7160_GPIO + GPIO_WR_MODE, 0);
	saa7160_wr(dev, SAA7160_GPIO + GPIO_WR, 0);
	saa7160_wr(dev, SAA7160_GPIO + GPIO_OEN, ~dev->board->gpio_outputs);
	dev->board->hotplug(dev, false);

	return 0;
}

static irqreturn_t saa7160_irq(int irq, void *data)
{
	struct saa7160_dev *dev = data;
	u32 stat_l, stat_h;

	stat_l = saa7160_rd(dev, SAA7160_MSI + MSI_INT_STATUS_L) &
		 saa7160_rd(dev, SAA7160_MSI + MSI_INT_ENA_L);
	stat_h = saa7160_rd(dev, SAA7160_MSI + MSI_INT_STATUS_H) &
		 saa7160_rd(dev, SAA7160_MSI + MSI_INT_ENA_H);
	if (!stat_l && !stat_h)
		return IRQ_NONE;

	if (stat_l)
		saa7160_wr(dev, SAA7160_MSI + MSI_INT_STATUS_CLR_L, stat_l);
	if (stat_h)
		saa7160_wr(dev, SAA7160_MSI + MSI_INT_STATUS_CLR_H, stat_h);

	if (stat_l & MSI_INT_TAGACK_VI0_0)
		saa7160_video_irq(dev);

	return IRQ_HANDLED;
}

static void saa7160_notify(struct v4l2_subdev *sd, unsigned int notification,
			   void *arg)
{
	struct saa7160_dev *dev = container_of(sd->v4l2_dev,
					       struct saa7160_dev, v4l2_dev);

	if (notification == MST3367_HOTPLUG)
		dev->board->hotplug(dev, *(bool *)arg);
}

static int saa7160_receiver_init(struct saa7160_dev *dev)
{
	struct i2c_board_info info = {
		I2C_BOARD_INFO("mst3367", 0x4e),
		.platform_data = &pexhdcap_mst3367,
	};
	int ret;

	dev->board->receiver_reset(dev);

	dev->receiver = v4l2_i2c_new_subdev_board(&dev->v4l2_dev,
						  &dev->i2c[0].adap, &info,
						  NULL);
	if (!dev->receiver) {
		dev_err(&dev->pdev->dev, "no MST3367 found\n");
		return -ENODEV;
	}

	ret = v4l2_subdev_call(dev->receiver, video, s_routing,
			       MST3367_INPUT_HDMI, 0, 0);
	if (ret)
		dev_err(&dev->pdev->dev, "cannot select HDMI: %d\n", ret);
	return ret;
}

static int saa7160_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct saa7160_dev *dev;
	int ret;

	dev = devm_kzalloc(&pdev->dev, sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;
	dev->pdev = pdev;
	dev->board = (const struct saa7160_board *)id->driver_data;
	spin_lock_init(&dev->gpio_lock);
	pci_set_drvdata(pdev, dev);

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;
	dev->mmio = pcim_iomap_region(pdev, 0, KBUILD_MODNAME);
	if (IS_ERR(dev->mmio))
		return PTR_ERR(dev->mmio);
	pci_set_master(pdev);
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret)
		ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	ret = saa7160_hw_init(dev);
	if (ret)
		return ret;

	ret = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI | PCI_IRQ_INTX);
	if (ret < 0)
		return ret;
	ret = request_irq(pci_irq_vector(pdev, 0), saa7160_irq, IRQF_SHARED,
			  KBUILD_MODNAME, dev);
	if (ret)
		goto err_vectors;

	ret = v4l2_device_register(&pdev->dev, &dev->v4l2_dev);
	if (ret)
		goto err_irq;
	dev->v4l2_dev.notify = saa7160_notify;
	/* collects the receiver's controls */
	v4l2_ctrl_handler_init(&dev->ctrl_handler, 0);
	dev->v4l2_dev.ctrl_handler = &dev->ctrl_handler;

	ret = saa7160_i2c_register(dev);
	if (ret)
		goto err_v4l2;

	ret = saa7160_receiver_init(dev);
	if (ret)
		goto err_i2c;

	ret = saa7160_video_register(dev);
	if (ret)
		goto err_i2c;

	dev_info(&pdev->dev, "%s, subsystem %04x:%04x, %s interrupt\n",
		 dev->board->name, pdev->subsystem_vendor,
		 pdev->subsystem_device, pdev->msi_enabled ? "MSI" : "INTx");
	return 0;

err_i2c:
	v4l2_device_unregister(&dev->v4l2_dev);
	v4l2_ctrl_handler_free(&dev->ctrl_handler);
	saa7160_i2c_unregister(dev);
	free_irq(pci_irq_vector(pdev, 0), dev);
	pci_free_irq_vectors(pdev);
	return ret;
err_v4l2:
	v4l2_device_unregister(&dev->v4l2_dev);
	v4l2_ctrl_handler_free(&dev->ctrl_handler);
err_irq:
	free_irq(pci_irq_vector(pdev, 0), dev);
err_vectors:
	pci_free_irq_vectors(pdev);
	return ret;
}

static void saa7160_remove(struct pci_dev *pdev)
{
	struct saa7160_dev *dev = pci_get_drvdata(pdev);

	saa7160_video_unregister(dev);
	/* unregisters the receiver and its I2C client */
	v4l2_device_unregister(&dev->v4l2_dev);
	v4l2_ctrl_handler_free(&dev->ctrl_handler);
	saa7160_i2c_unregister(dev);

	saa7160_wr(dev, SAA7160_MSI + MSI_INT_ENA_CLR_L, ~0u);
	saa7160_wr(dev, SAA7160_MSI + MSI_INT_ENA_CLR_H, ~0u);
	free_irq(pci_irq_vector(pdev, 0), dev);
	pci_free_irq_vectors(pdev);
}

static const struct pci_device_id saa7160_pci_ids[] = {
	{
		PCI_DEVICE_SUB(PCI_VENDOR_ID_PHILIPS, 0x7160, 0x7501, 0x12ab),
		.driver_data = (kernel_ulong_t)&pexhdcap_board,
	},
	{ }
};
MODULE_DEVICE_TABLE(pci, saa7160_pci_ids);

static struct pci_driver saa7160_pci_driver = {
	.name = KBUILD_MODNAME,
	.id_table = saa7160_pci_ids,
	.probe = saa7160_probe,
	.remove = saa7160_remove,
};
module_pci_driver(saa7160_pci_driver);

MODULE_DESCRIPTION("NXP SAA7160 HDMI capture bridge driver");
MODULE_AUTHOR("Andreas Zdziarstek");
MODULE_LICENSE("GPL");
