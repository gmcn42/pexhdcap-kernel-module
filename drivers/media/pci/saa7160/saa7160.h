/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * NXP SAA7160 PCIe video bridge, video-only driver for HDMI capture cards
 *
 * Copyright (C) 2026 Andreas Zdziarstek
 *
 * Register layout from the saa716x driver (Manu Abraham and others) and
 * saa716x-capture-linux (notsugi); board details from tracing the StarTech
 * PEXHDCAP and its Windows driver.
 */

#ifndef SAA7160_H
#define SAA7160_H

#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/spinlock.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-dv-timings.h>
#include <media/videobuf2-v4l2.h>

/* Register blocks in BAR0, 4 KiB each */
#define SAA7160_VI0		0x00000
#define SAA7160_BAM		0x08000
#define SAA7160_MMU		0x09000
#define SAA7160_MSI		0x0a000
#define SAA7160_I2C_B		0x0b000
#define SAA7160_I2C_A		0x0c000
#define SAA7160_GPIO		0x0e000
#define SAA7160_GREG		0x12000
#define SAA7160_CGU		0x13000
#define SAA7160_DCS		0x14000

/* Every block but CGU and DCS */
#define SAA7160_SW_RST		0xff0
#define SAA7160_MODULE_ID	0xffc

/*
 * CGU, clock generation. Each clock domain has a switch (SCR), frequency
 * select (FS1), power (PCR), power status (PSR) and divider enable (ESR)
 * register; PCR/PSR/ESR exist per branch, so their offsets are listed.
 * After a reset only the CGU and DCS answer: an access to a block whose
 * clock is stopped never completes and hangs the host. Start the clock
 * and check its PSR before the first access to a block.
 */
#define CGU_PCR_RUN		BIT(0)
#define CGU_SCR_ENF1		BIT(0)
#define CGU_ESR_FD_EN		BIT(0)
#define CGU_PSR_ACTIVE		0x3
/* PCR/PSR of the blocks the driver needs, in saa716x order */
#define CGU_PCR_GREG		0x0f8
#define CGU_PCR_PSS_MMU		0x0ec
#define CGU_PCR_PSS_DTL2MTL	0x0f0
#define CGU_PCR_MSI		0x0f4
#define CGU_PCR_I2C		0x118
#define CGU_PCR_PHI		0x120
#define CGU_PCR_GPIO		0x0fc
#define CGU_PCR_SPI		0x10c
#define CGU_PCR_DCS		0x104
#define CGU_PCR_BOOT		0x114
#define CGU_PSR(pcr)		((pcr) + 0x68)
/* clock domain 5: VI0 */
#define CGU_SCR_VI0		0x014
#define CGU_FS1_VI0		0x04c
#define CGU_FS1_VI0_PLL		0x0
#define CGU_FS1_VI0_EXT		0x2	/* pixel clock from the video port */
#define CGU_PCR_VI0		0x124
#define CGU_ESR_VI0		0x1f4
#define CGU_FDC_VI0		0x22c	/* fractional divider */
#define CGU_FDC_RESET		BIT(1)

/* DCS, device control: bus timeout for blocks without clock */
#define DCSC_CTRL		0x000
#define DCSC_CTRL_TIMEOUT	0x16	/* saa716x ENABLE_TIMEOUT */
#define DCSC_ADDR		0x00c
#define DCSC_STAT		0x010

/* GREG, global registers */
#define GREG_SUBSYS_CONFIG	0x000
#define GREG_VI_CTRL		0x010
#define GREG_FGPI_CTRL		0x014
#define GREG_VIDEO_IN_CTRL	0x028

/* GPIO */
#define GPIO_RD			0x000
#define GPIO_WR			0x004
#define GPIO_WR_MODE		0x008
#define GPIO_OEN		0x00c	/* 1 = input */

/* I2C master, one block per bus */
#define I2C_FIFO		0x000	/* write: TX, read: RX */
#define I2C_FIFO_START		BIT(8)
#define I2C_FIFO_STOP		BIT(9)
#define I2C_STATUS		0x008
#define I2C_STATUS_TX_EMPTY	BIT(6)
#define I2C_STATUS_IDLE_MASK	0xd
#define I2C_CONTROL		0x00c
#define I2C_CONTROL_FLUSH	0xcc
#define I2C_CONTROL_RESET	0xc1
#define I2C_CONTROL_IDLE	0xc0
#define I2C_CLOCK_DIV_HIGH	0x010
#define I2C_CLOCK_DIV_LOW	0x014
#define I2C_RX_LEVEL		0x01c
#define I2C_SDA_HOLD		0x028
#define I2C_INT_CLR_ENABLE	0xfd8
#define I2C_INT_STATUS		0xfe0
#define I2C_INT_MTD		BIT(0)
#define I2C_INT_MAF		BIT(1)
#define I2C_INT_MTNA		BIT(2)
#define I2C_INT_IBE		BIT(6)
#define I2C_INT_CLR_STATUS	0xfe8

/* MSI, interrupt collection */
#define MSI_DELAY_TIMER		0x000
#define MSI_INTA_POLARITY	0x004
#define MSI_CONFIG(n)		(0x008 + 4 * (n))
#define MSI_CONFIG_EDGE_RISE	BIT(24)
#define MSI_SOURCES		51
#define MSI_INT_STATUS_L	0xfc0
#define MSI_INT_STATUS_H	0xfc4
#define MSI_INT_STATUS_CLR_L	0xfc8
#define MSI_INT_STATUS_CLR_H	0xfcc
#define MSI_INT_ENA_L		0xfd8
#define MSI_INT_ENA_H		0xfdc
#define MSI_INT_ENA_CLR_L	0xfe0
#define MSI_INT_ENA_CLR_H	0xfe4
#define MSI_INT_ENA_SET_L	0xfe8
#define MSI_INT_TAGACK_VI0_0	BIT(0)

/* MMU, DMA address translation: 8 page tables per DMA channel */
#define MMU_MODE		0x000
#define MMU_MODE_DEFAULT	0x14
#define MMU_DMA_CONFIG(ch)	(0x004 + 4 * (ch))
#define MMU_DMA_CONFIG_PREFETCH	BIT(6)
#define MMU_DMA_CONFIG_READY	BIT(7)
#define MMU_PTA_LSB(ch, i)	(0x044 + 0x40 * (ch) + 8 * (i))
#define MMU_PTA_MSB(ch, i)	(0x048 + 0x40 * (ch) + 8 * (i))

/* BAM, buffer address manager */
#define BAM_DMA_BUF_MODE(ch)	(0x000 + 0x24 * (ch))
#define BAM_DMA_BUF_MODE_RESET	0x40
#define BAM_WRITE_INDEX(v)	(((v) >> 3) & 0x7)
#define BAM_ADDR_OFFSET(ch, i)	(0x004 + 0x24 * (ch) + 4 * (i))

/* VI, video input */
#define VI_MODE			0x000
#define VI_MODE_CFEN_BOTH	(3u << 30)
#define VI_MODE_OSM		BIT(29)
#define VI_MODE_FSEQ		BIT(28)
#define VI_MODE_RST_ON_ERR	BIT(17)
#define VI_MODE_SOFT_RESET	BIT(16)
#define VI_ANC_DID_FIELD0	0x020
#define VI_ANC_DID_FIELD1	0x024
#define VI_LINE_THRESH		0x040
#define VI_VIN_FORMAT		0x100
#define VI_WIN_XYSTART		0x140
#define VI_WIN_XYEND		0x144
#define VI_PRE_DIT_CTRL		0x160
#define VI_POST_DIT_CTRL	0x164
#define VI_CSM_CKEY		0x284
#define VI_PSU_FORMAT		0x300
#define VI_PSU_WINDOW		0x304
#define VI_PSU_BASE1		0x340
#define VI_PSU_PITCH1		0x344
#define VI_PSU_BASE2		0x348
#define VI_PSU_PITCH2		0x34c
#define VI_PSU_BASE3		0x350
#define VI_PSU_BASE4		0x354
#define VI_PSU_BASE5		0x358
#define VI_PSU_BASE6		0x35c
#define VI_INT_STATUS		0xfe0
#define VI_INT_ENABLE		0xfe4
#define VI_INT_CLR_STATUS	0xfe8
#define VI_POWER_DOWN		0xff4
#define VI_MODULE_ID_SAA716X	0x011a5100

/* inputs, index into saa7160_inputs[] */
#define SAA7160_INPUT_HDMI	0
#define SAA7160_INPUT_VGA	1

/* DMA: one page table (512 x u64) maps 2 MiB, 8 buffer slots per channel */
#define SAA7160_PT_ENTRIES	512
#define SAA7160_CH_SIZE		(SAA7160_PT_ENTRIES * PAGE_SIZE)
#define SAA7160_SLOTS		8
#define SAA7160_MAX_CHANNELS	2	/* 1920x1080 YUYV needs two */

struct saa7160_dev;

/**
 * struct saa7160_board - per-card wiring
 * @name: card name
 * @receiver_reset: pulse the receiver's reset GPIOs
 * @hotplug: assert or deassert the HDMI hotplug signal
 * @gpio_outputs: GPIOs the driver drives
 */
struct saa7160_board {
	const char *name;
	void (*receiver_reset)(struct saa7160_dev *dev);
	void (*hotplug)(struct saa7160_dev *dev, bool on);
	u32 gpio_outputs;
};

struct saa7160_i2c {
	struct saa7160_dev *dev;
	struct i2c_adapter adap;
	u32 base;
};

struct saa7160_buffer {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
};

struct saa7160_dev {
	struct pci_dev *pdev;
	void __iomem *mmio;
	const struct saa7160_board *board;

	struct saa7160_i2c i2c[2];	/* 0 = I2C_A, 1 = I2C_B */
	struct v4l2_device v4l2_dev;
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_subdev *receiver;
	unsigned int input;		/* index into saa7160_inputs */

	/* protects the GPIO_WR shadow */
	spinlock_t gpio_lock;
	u32 gpio_wr;

	/* video */
	struct video_device vdev;
	struct vb2_queue queue;
	struct mutex lock;		/* ioctls and vb2 */
	spinlock_t qlock;		/* buf_list, slot[], read_index */
	struct list_head buf_list;	/* queued, not yet in a slot */
	struct saa7160_buffer *slot[SAA7160_SLOTS];
	unsigned int read_index;
	unsigned int channels;
	unsigned int sequence;
	struct v4l2_dv_timings timings;
	struct v4l2_pix_format fmt;

	/* page tables, [channel][slot], and a scratch page for empty slots */
	__le64 *pt;
	dma_addr_t pt_dma;
	void *scratch;
	dma_addr_t scratch_dma;
};

static inline u32 saa7160_rd(struct saa7160_dev *dev, u32 reg)
{
	return readl(dev->mmio + reg);
}

static inline void saa7160_wr(struct saa7160_dev *dev, u32 reg, u32 val)
{
	writel(val, dev->mmio + reg);
}

/* saa7160-core.c */
void saa7160_gpio_set(struct saa7160_dev *dev, u32 mask, u32 val);
int saa7160_clock_wait(struct saa7160_dev *dev, u32 pcr);
void saa7160_vi0_clock(struct saa7160_dev *dev, bool external);

/* saa7160-i2c.c */
int saa7160_i2c_register(struct saa7160_dev *dev);
void saa7160_i2c_unregister(struct saa7160_dev *dev);

/* saa7160-video.c */
int saa7160_video_register(struct saa7160_dev *dev);
void saa7160_video_unregister(struct saa7160_dev *dev);
void saa7160_video_irq(struct saa7160_dev *dev);

#endif
