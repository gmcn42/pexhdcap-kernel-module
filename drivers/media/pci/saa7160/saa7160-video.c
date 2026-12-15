// SPDX-License-Identifier: GPL-2.0-only
/*
 * NXP SAA7160 PCIe video bridge: video capture through VI0
 *
 * Copyright (C) 2026 Andreas Zdziarstek
 *
 * The receiver feeds VI0 with 16-bit YUV 4:2:2. VI0 writes each frame to a
 * 2 MiB virtual window per DMA channel; the MMU translates it through one
 * page table per buffer slot, and the BAM steps through 8 slots and raises
 * TAGACK for every finished one. Every slot's page table points either to
 * a queued vb2 buffer or to a scratch page, so frames go straight into the
 * user's buffers and are dropped into the scratch page when none is
 * queued. Register sequences as saa716x_vip.c; window and format values
 * as the PEXHDCAP's Windows driver.
 */

#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/scatterlist.h>
#include <linux/v4l2-dv-timings.h>
#include <media/i2c/mst3367.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-dv-timings.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-dma-sg.h>

#include "saa7160.h"

/* progressive input, 16-bit YUV 4:2:2 with separate syncs */
#define VI_VIN_FORMAT_PROGRESSIVE	0x01004201
/* packed YUYV out */
#define VI_PSU_FORMAT_YUYV		0x000020a0

/* the receiver's inputs, in V4L2 input order */
static const struct {
	const char *name;
	u32 route;
	struct v4l2_dv_timings timings;
} saa7160_inputs[] = {
	[SAA7160_INPUT_HDMI] = {
		"HDMI", MST3367_INPUT_HDMI, V4L2_DV_BT_CEA_1280X720P60
	},
	[SAA7160_INPUT_VGA] = {
		"VGA (DVI-I analog)", MST3367_INPUT_VGA,
		V4L2_DV_BT_DMT_640X480P60
	},
};

/*
 * What the bridge itself can take: progressive, up to 1920 wide and 350
 * to 1200 lines, and a frame that fits the two DMA channels (4 MiB). The
 * receiver limits each input further (pixel clock, mode list).
 */
static const struct v4l2_dv_timings_cap saa7160_timings_cap = {
	.type = V4L2_DV_BT_656_1120,
	.reserved = { 0 },
	V4L2_INIT_BT_TIMINGS(640, 1920, 350, 1200, 25000000, 165000000,
			     V4L2_DV_BT_STD_CEA861 | V4L2_DV_BT_STD_DMT |
			     V4L2_DV_BT_STD_CVT | V4L2_DV_BT_STD_GTF,
			     V4L2_DV_BT_CAP_PROGRESSIVE)
};

static bool saa7160_fits(const struct v4l2_dv_timings *t, void *handle)
{
	return t->bt.width * 2 * t->bt.height <=
	       SAA7160_MAX_CHANNELS * SAA7160_CH_SIZE;
}

static bool saa7160_valid_timings(const struct v4l2_dv_timings *t)
{
	return v4l2_valid_dv_timings(t, &saa7160_timings_cap, saa7160_fits,
				     NULL);
}

static u32 saa7160_route(struct saa7160_dev *dev)
{
	return saa7160_inputs[dev->input].route;
}

static int saa7160_receiver_timings(struct saa7160_dev *dev,
				    struct v4l2_dv_timings *timings)
{
	return v4l2_subdev_call(dev->receiver, pad, s_dv_timings,
				saa7160_route(dev), timings);
}

static struct saa7160_buffer *to_saa7160_buffer(struct vb2_buffer *vb)
{
	return container_of(to_vb2_v4l2_buffer(vb), struct saa7160_buffer, vb);
}

static __le64 *saa7160_pt(struct saa7160_dev *dev, unsigned int ch,
			  unsigned int slot)
{
	return dev->pt + (ch * SAA7160_SLOTS + slot) * SAA7160_PT_ENTRIES;
}

static dma_addr_t saa7160_pt_dma(struct saa7160_dev *dev, unsigned int ch,
				 unsigned int slot)
{
	return dev->pt_dma + (ch * SAA7160_SLOTS + slot) *
			     SAA7160_PT_ENTRIES * sizeof(__le64);
}

/* Point a slot's page tables at a buffer, or at the scratch page. */
static void saa7160_fill_slot(struct saa7160_dev *dev, unsigned int slot,
			      struct saa7160_buffer *buf)
{
	unsigned int n = 0, total = dev->channels * SAA7160_PT_ENTRIES;
	dma_addr_t addr = dev->scratch_dma;

	if (buf) {
		struct sg_table *sgt = vb2_dma_sg_plane_desc(&buf->vb.vb2_buf, 0);
		struct sg_dma_page_iter iter;

		for_each_sgtable_dma_page(sgt, &iter, 0) {
			if (n == total)
				break;
			addr = sg_page_iter_dma_address(&iter);
			saa7160_pt(dev, n / SAA7160_PT_ENTRIES, slot)
				[n % SAA7160_PT_ENTRIES] = cpu_to_le64(addr);
			n++;
		}
	}
	/* the rest repeats the last page, as saa716x does */
	for (; n < total; n++)
		saa7160_pt(dev, n / SAA7160_PT_ENTRIES, slot)
			[n % SAA7160_PT_ENTRIES] = cpu_to_le64(addr);
	dma_wmb();
}

/*
 * Give queued buffers to free slots ahead of the hardware. The BAM writes
 * slot write_index now, and the MMU may already hold entries of the next
 * one, so start two slots ahead. Called with qlock held while streaming.
 */
static void saa7160_assign_slots(struct saa7160_dev *dev)
{
	struct saa7160_buffer *buf;
	unsigned int write_index, k, slot;

	write_index = BAM_WRITE_INDEX(saa7160_rd(dev, SAA7160_BAM +
						 BAM_DMA_BUF_MODE(0)));
	for (k = 2; k < SAA7160_SLOTS; k++) {
		slot = (write_index + k) % SAA7160_SLOTS;
		if (dev->slot[slot])
			continue;
		buf = list_first_entry_or_null(&dev->buf_list,
					       struct saa7160_buffer, list);
		if (!buf)
			return;
		list_del(&buf->list);
		dev->slot[slot] = buf;
		saa7160_fill_slot(dev, slot, buf);
	}
}

/* Called from the interrupt handler on TAGACK of VI0's first channel. */
void saa7160_video_irq(struct saa7160_dev *dev)
{
	struct saa7160_buffer *buf;
	unsigned int write_index;
	u64 now = ktime_get_ns();

	spin_lock(&dev->qlock);
	if (!dev->channels) {
		spin_unlock(&dev->qlock);
		return;
	}

	write_index = BAM_WRITE_INDEX(saa7160_rd(dev, SAA7160_BAM +
						 BAM_DMA_BUF_MODE(0)));
	while (dev->read_index != write_index) {
		unsigned int slot = dev->read_index;

		buf = dev->slot[slot];
		if (buf) {
			buf->vb.vb2_buf.timestamp = now;
			buf->vb.field = V4L2_FIELD_NONE;
			buf->vb.sequence = dev->sequence;
			vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_DONE);
		}
		dev->sequence++;

		/* the buffer is the user's now: no more DMA into it */
		dev->slot[slot] = NULL;
		saa7160_fill_slot(dev, slot, NULL);

		dev->read_index = (slot + 1) % SAA7160_SLOTS;
	}
	saa7160_assign_slots(dev);
	spin_unlock(&dev->qlock);
}

/* saa716x_vip_setparams + saa716x_vip_start for VI0, DMA channels 0/1 */
static int saa7160_vip_start(struct saa7160_dev *dev)
{
	const struct v4l2_bt_timings *bt = &dev->timings.bt;
	u32 xstart = V4L2_DV_BT_FRAME_WIDTH(bt) - bt->width - 4;
	struct device *d = &dev->pdev->dev;
	unsigned int ch, i;
	u32 val, mode;
	int ret;

	for (ch = 0; ch < dev->channels; ch++) {
		saa7160_wr(dev, SAA7160_BAM + BAM_DMA_BUF_MODE(ch),
			   BAM_DMA_BUF_MODE_RESET);
		saa7160_wr(dev, SAA7160_MMU + MMU_DMA_CONFIG(ch),
			   SAA7160_SLOTS - 1);
		for (i = 0; i < SAA7160_SLOTS; i++) {
			dma_addr_t pt = saa7160_pt_dma(dev, ch, i);

			saa7160_wr(dev, SAA7160_MMU + MMU_PTA_LSB(ch, i),
				   lower_32_bits(pt));
			saa7160_wr(dev, SAA7160_MMU + MMU_PTA_MSB(ch, i),
				   upper_32_bits(pt));
		}
	}

	saa7160_wr(dev, SAA7160_VI0 + VI_POWER_DOWN, 0);
	saa7160_wr(dev, SAA7160_VI0 + VI_ANC_DID_FIELD0, 0);
	saa7160_wr(dev, SAA7160_VI0 + VI_ANC_DID_FIELD1, 0);
	saa7160_wr(dev, SAA7160_VI0 + VI_LINE_THRESH, 0);
	saa7160_wr(dev, SAA7160_VI0 + VI_VIN_FORMAT, VI_VIN_FORMAT_PROGRESSIVE);
	saa7160_wr(dev, SAA7160_VI0 + VI_PRE_DIT_CTRL, 0);
	saa7160_wr(dev, SAA7160_VI0 + VI_POST_DIT_CTRL, 0);
	saa7160_wr(dev, SAA7160_VI0 + VI_CSM_CKEY, 0);
	/* the active picture starts 4 pixels before the end of the blanking */
	saa7160_wr(dev, SAA7160_VI0 + VI_WIN_XYSTART, xstart << 16);
	saa7160_wr(dev, SAA7160_VI0 + VI_WIN_XYEND,
		   (xstart + bt->width) << 16 | bt->height);
	saa7160_wr(dev, SAA7160_VI0 + VI_PSU_WINDOW,
		   bt->width << 16 | bt->height);
	saa7160_wr(dev, SAA7160_VI0 + VI_PSU_FORMAT, VI_PSU_FORMAT_YUYV);
	saa7160_wr(dev, SAA7160_VI0 + VI_PSU_BASE1, 0); /* channel 0 << 21 */
	saa7160_wr(dev, SAA7160_VI0 + VI_PSU_PITCH1, dev->fmt.bytesperline);
	saa7160_wr(dev, SAA7160_VI0 + VI_PSU_BASE2, 0);
	saa7160_wr(dev, SAA7160_VI0 + VI_PSU_PITCH2, 0);
	saa7160_wr(dev, SAA7160_VI0 + VI_PSU_BASE3, 0);
	saa7160_wr(dev, SAA7160_VI0 + VI_PSU_BASE4, 0);
	saa7160_wr(dev, SAA7160_VI0 + VI_PSU_BASE5, 0);
	saa7160_wr(dev, SAA7160_VI0 + VI_PSU_BASE6, 0);
	saa7160_wr(dev, SAA7160_VI0 + VI_INT_ENABLE, 0);

	for (ch = 0; ch < dev->channels; ch++) {
		ret = readl_poll_timeout(dev->mmio + SAA7160_BAM +
					 BAM_DMA_BUF_MODE(ch), val, !val,
					 1000, 3000000);
		if (ret) {
			dev_err(d, "BAM channel %u reset failed\n", ch);
			return ret;
		}
		saa7160_wr(dev, SAA7160_BAM + BAM_DMA_BUF_MODE(ch),
			   SAA7160_SLOTS - 1);
		for (i = 0; i < SAA7160_SLOTS; i++)
			saa7160_wr(dev, SAA7160_BAM + BAM_ADDR_OFFSET(ch, i), 0);
	}

	/* fetch the first page table entries */
	for (ch = 0; ch < dev->channels; ch++) {
		val = saa7160_rd(dev, SAA7160_MMU + MMU_DMA_CONFIG(ch));
		saa7160_wr(dev, SAA7160_MMU + MMU_DMA_CONFIG(ch),
			   val & ~MMU_DMA_CONFIG_PREFETCH);
		saa7160_wr(dev, SAA7160_MMU + MMU_DMA_CONFIG(ch),
			   val | MMU_DMA_CONFIG_PREFETCH);
	}
	for (ch = 0; ch < dev->channels; ch++) {
		ret = readl_poll_timeout(dev->mmio + SAA7160_MMU +
					 MMU_DMA_CONFIG(ch), val,
					 val & MMU_DMA_CONFIG_READY,
					 1000, 5000000);
		if (ret) {
			dev_err(d, "page table prefetch failed on channel %u\n",
				ch);
			return ret;
		}
	}

	saa7160_wr(dev, SAA7160_MSI + MSI_INT_STATUS_CLR_L,
		   MSI_INT_TAGACK_VI0_0);
	saa7160_wr(dev, SAA7160_MSI + MSI_INT_ENA_SET_L, MSI_INT_TAGACK_VI0_0);

	mode = saa7160_rd(dev, SAA7160_VI0 + VI_MODE);
	mode &= ~(VI_MODE_CFEN_BOTH | VI_MODE_FSEQ | VI_MODE_OSM |
		  VI_MODE_RST_ON_ERR);
	mode |= VI_MODE_CFEN_BOTH | VI_MODE_FSEQ;

	/*
	 * From here VI0 runs on the receiver's pixel clock. Without one the
	 * block would have no clock, so check before writing to it.
	 */
	saa7160_vi0_clock(dev, true);
	ret = saa7160_clock_wait(dev, CGU_PCR_VI0);
	if (ret) {
		dev_err(d, "no pixel clock from the receiver\n");
		saa7160_wr(dev, SAA7160_MSI + MSI_INT_ENA_CLR_L,
			   MSI_INT_TAGACK_VI0_0);
		saa7160_vi0_clock(dev, false);
		saa7160_clock_wait(dev, CGU_PCR_VI0);
		return -ENOLINK;
	}
	saa7160_wr(dev, SAA7160_VI0 + VI_MODE, mode);
	return 0;
}

static void saa7160_vip_stop(struct saa7160_dev *dev)
{
	saa7160_wr(dev, SAA7160_MSI + MSI_INT_ENA_CLR_L, MSI_INT_TAGACK_VI0_0);

	/* VI0 may have lost its external clock along with the signal */
	if (!saa7160_clock_wait(dev, CGU_PCR_VI0))
		saa7160_wr(dev, SAA7160_VI0 + VI_MODE,
			   saa7160_rd(dev, SAA7160_VI0 + VI_MODE) &
			   ~VI_MODE_CFEN_BOTH);
	saa7160_vi0_clock(dev, false);
	if (!saa7160_clock_wait(dev, CGU_PCR_VI0))
		saa7160_wr(dev, SAA7160_VI0 + VI_MODE, VI_MODE_SOFT_RESET);
	else
		dev_err(&dev->pdev->dev, "VI0 clock does not return\n");
}

/*
 * The receiver converts to YCbCr with BT.601 or BT.709 and keeps the range
 * of its input (full-range RGB from a PC stays full range), so take the
 * colorimetry from it.
 */
static void saa7160_update_format(struct saa7160_dev *dev)
{
	const struct v4l2_bt_timings *bt = &dev->timings.bt;
	struct v4l2_subdev_format sfmt = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
		.pad = MST3367_PAD_SOURCE,
	};
	struct v4l2_pix_format *f = &dev->fmt;

	f->width = bt->width;
	f->height = bt->height;
	f->pixelformat = V4L2_PIX_FMT_YUYV;
	f->field = V4L2_FIELD_NONE;
	f->bytesperline = bt->width * 2;
	f->sizeimage = f->bytesperline * f->height;
	f->colorspace = V4L2_COLORSPACE_REC709;
	f->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	f->quantization = V4L2_QUANTIZATION_LIM_RANGE;
	f->xfer_func = V4L2_XFER_FUNC_DEFAULT;

	if (v4l2_subdev_call(dev->receiver, pad, get_fmt, NULL, &sfmt))
		return;
	f->colorspace = sfmt.format.colorspace;
	f->ycbcr_enc = sfmt.format.ycbcr_enc;
	if (sfmt.format.quantization != V4L2_QUANTIZATION_DEFAULT)
		f->quantization = sfmt.format.quantization;
}

/* vb2 */

static int saa7160_queue_setup(struct vb2_queue *vq, unsigned int *nbuffers,
			       unsigned int *nplanes, unsigned int sizes[],
			       struct device *alloc_devs[])
{
	struct saa7160_dev *dev = vb2_get_drv_priv(vq);

	if (*nplanes)
		return sizes[0] < dev->fmt.sizeimage ? -EINVAL : 0;
	*nplanes = 1;
	sizes[0] = dev->fmt.sizeimage;
	return 0;
}

static int saa7160_buf_prepare(struct vb2_buffer *vb)
{
	struct saa7160_dev *dev = vb2_get_drv_priv(vb->vb2_queue);

	if (vb2_plane_size(vb, 0) < dev->fmt.sizeimage)
		return -EINVAL;
	vb2_set_plane_payload(vb, 0, dev->fmt.sizeimage);
	return 0;
}

static void saa7160_buf_queue(struct vb2_buffer *vb)
{
	struct saa7160_dev *dev = vb2_get_drv_priv(vb->vb2_queue);
	struct saa7160_buffer *buf = to_saa7160_buffer(vb);
	unsigned long flags;

	spin_lock_irqsave(&dev->qlock, flags);
	list_add_tail(&buf->list, &dev->buf_list);
	if (dev->channels)
		saa7160_assign_slots(dev);
	spin_unlock_irqrestore(&dev->qlock, flags);
}

static void saa7160_return_buffers(struct saa7160_dev *dev,
				   enum vb2_buffer_state state)
{
	struct saa7160_buffer *buf, *tmp;
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&dev->qlock, flags);
	for (i = 0; i < SAA7160_SLOTS; i++) {
		if (dev->slot[i])
			vb2_buffer_done(&dev->slot[i]->vb.vb2_buf, state);
		dev->slot[i] = NULL;
	}
	list_for_each_entry_safe(buf, tmp, &dev->buf_list, list) {
		list_del(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
	dev->channels = 0;
	spin_unlock_irqrestore(&dev->qlock, flags);
}

static int saa7160_start_streaming(struct vb2_queue *vq, unsigned int count)
{
	struct saa7160_dev *dev = vb2_get_drv_priv(vq);
	struct saa7160_buffer *buf;
	unsigned long flags;
	unsigned int i;
	int ret;

	spin_lock_irqsave(&dev->qlock, flags);
	dev->channels = DIV_ROUND_UP(dev->fmt.sizeimage, SAA7160_CH_SIZE);
	dev->sequence = 0;
	dev->read_index = 0;
	for (i = 0; i < SAA7160_SLOTS; i++) {
		buf = list_first_entry_or_null(&dev->buf_list,
					       struct saa7160_buffer, list);
		if (buf)
			list_del(&buf->list);
		dev->slot[i] = buf;
		saa7160_fill_slot(dev, i, buf);
	}
	spin_unlock_irqrestore(&dev->qlock, flags);

	ret = saa7160_vip_start(dev);
	if (ret)
		saa7160_return_buffers(dev, VB2_BUF_STATE_QUEUED);
	return ret;
}

static void saa7160_stop_streaming(struct vb2_queue *vq)
{
	struct saa7160_dev *dev = vb2_get_drv_priv(vq);

	saa7160_vip_stop(dev);
	saa7160_return_buffers(dev, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops saa7160_qops = {
	.queue_setup = saa7160_queue_setup,
	.buf_prepare = saa7160_buf_prepare,
	.buf_queue = saa7160_buf_queue,
	.start_streaming = saa7160_start_streaming,
	.stop_streaming = saa7160_stop_streaming,
};

/* ioctls */

static int saa7160_querycap(struct file *file, void *priv,
			    struct v4l2_capability *cap)
{
	struct saa7160_dev *dev = video_drvdata(file);

	strscpy(cap->driver, KBUILD_MODNAME, sizeof(cap->driver));
	strscpy(cap->card, dev->board->name, sizeof(cap->card));
	return 0;
}

static int saa7160_enum_fmt(struct file *file, void *priv,
			    struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;
	f->pixelformat = V4L2_PIX_FMT_YUYV;
	return 0;
}

static int saa7160_g_fmt(struct file *file, void *priv,
			 struct v4l2_format *f)
{
	struct saa7160_dev *dev = video_drvdata(file);

	f->fmt.pix = dev->fmt;
	return 0;
}

static int saa7160_s_fmt(struct file *file, void *priv,
			 struct v4l2_format *f)
{
	struct saa7160_dev *dev = video_drvdata(file);

	if (vb2_is_busy(&dev->queue))
		return -EBUSY;
	/* the format follows the DV timings */
	f->fmt.pix = dev->fmt;
	return 0;
}

static int saa7160_enum_input(struct file *file, void *priv,
			      struct v4l2_input *i)
{
	if (i->index >= ARRAY_SIZE(saa7160_inputs))
		return -EINVAL;
	i->type = V4L2_INPUT_TYPE_CAMERA;
	i->capabilities = V4L2_IN_CAP_DV_TIMINGS;
	strscpy(i->name, saa7160_inputs[i->index].name, sizeof(i->name));
	return 0;
}

static int saa7160_g_input(struct file *file, void *priv, unsigned int *i)
{
	struct saa7160_dev *dev = video_drvdata(file);

	*i = dev->input;
	return 0;
}

/* Route the receiver to an input and give it that input's default mode. */
static int saa7160_select_input(struct saa7160_dev *dev, unsigned int i)
{
	int ret;

	dev->input = i;
	ret = v4l2_subdev_call(dev->receiver, video, s_routing,
			       saa7160_route(dev), 0, 0);
	if (ret)
		return ret;

	dev->timings = saa7160_inputs[i].timings;
	ret = saa7160_receiver_timings(dev, &dev->timings);
	if (ret)
		dev_warn(&dev->pdev->dev,
			 "receiver rejects the default timings: %d\n", ret);
	saa7160_update_format(dev);
	return 0;
}

static int saa7160_s_input(struct file *file, void *priv, unsigned int i)
{
	struct saa7160_dev *dev = video_drvdata(file);

	if (i >= ARRAY_SIZE(saa7160_inputs))
		return -EINVAL;
	if (i == dev->input)
		return 0;
	if (vb2_is_busy(&dev->queue))
		return -EBUSY;
	return saa7160_select_input(dev, i);
}

static int saa7160_s_dv_timings(struct file *file, void *priv,
				struct v4l2_dv_timings *timings)
{
	struct saa7160_dev *dev = video_drvdata(file);
	int ret;

	if (!saa7160_valid_timings(timings))
		return -EINVAL;
	/*
	 * On the analog input the same timings are set up again: the
	 * receiver then measures where the picture is, which can change
	 * without the timings changing (a PC switching from one 640x480
	 * mode to another).
	 */
	if (v4l2_match_dv_timings(timings, &dev->timings, 0, false) &&
	    (dev->input != SAA7160_INPUT_VGA || vb2_is_busy(&dev->queue)))
		return 0;
	if (vb2_is_busy(&dev->queue))
		return -EBUSY;

	ret = saa7160_receiver_timings(dev, timings);
	if (ret)
		return ret;
	dev->timings = *timings;
	saa7160_update_format(dev);
	return 0;
}

static int saa7160_g_dv_timings(struct file *file, void *priv,
				struct v4l2_dv_timings *timings)
{
	struct saa7160_dev *dev = video_drvdata(file);

	*timings = dev->timings;
	return 0;
}

static int saa7160_query_dv_timings(struct file *file, void *priv,
				    struct v4l2_dv_timings *timings)
{
	struct saa7160_dev *dev = video_drvdata(file);
	int ret;

	ret = v4l2_subdev_call(dev->receiver, pad, query_dv_timings,
			       saa7160_route(dev), timings);
	if (ret)
		return ret;
	if (!saa7160_valid_timings(timings))
		return -ERANGE;
	return 0;
}

/* The receiver's modes for the current input that the bridge can take */
static int saa7160_enum_dv_timings(struct file *file, void *priv,
				   struct v4l2_enum_dv_timings *timings)
{
	struct saa7160_dev *dev = video_drvdata(file);
	struct v4l2_enum_dv_timings e = { .pad = saa7160_route(dev) };
	u32 n = 0;

	if (timings->pad)
		return -EINVAL;
	for (e.index = 0; ; e.index++) {
		if (v4l2_subdev_call(dev->receiver, pad, enum_dv_timings, &e))
			return -EINVAL;
		if (!saa7160_valid_timings(&e.timings))
			continue;
		if (n++ == timings->index)
			break;
	}
	timings->timings = e.timings;
	return 0;
}

static int saa7160_dv_timings_cap(struct file *file, void *priv,
				  struct v4l2_dv_timings_cap *cap)
{
	struct saa7160_dev *dev = video_drvdata(file);
	const struct v4l2_bt_timings_cap *b = &saa7160_timings_cap.bt;
	struct v4l2_dv_timings_cap rc = { .pad = saa7160_route(dev) };

	if (cap->pad)
		return -EINVAL;
	if (v4l2_subdev_call(dev->receiver, pad, dv_timings_cap, &rc)) {
		*cap = saa7160_timings_cap;
		return 0;
	}
	*cap = rc;
	cap->pad = 0;
	cap->bt.min_width = max(rc.bt.min_width, b->min_width);
	cap->bt.max_width = min(rc.bt.max_width, b->max_width);
	cap->bt.min_height = max(rc.bt.min_height, b->min_height);
	cap->bt.max_height = min(rc.bt.max_height, b->max_height);
	cap->bt.min_pixelclock = max(rc.bt.min_pixelclock, b->min_pixelclock);
	cap->bt.max_pixelclock = min(rc.bt.max_pixelclock, b->max_pixelclock);
	cap->bt.capabilities &= b->capabilities;
	return 0;
}

static int saa7160_g_parm(struct file *file, void *priv,
			  struct v4l2_streamparm *parm)
{
	struct saa7160_dev *dev = video_drvdata(file);

	if (parm->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	parm->parm.capture.readbuffers = 2;
	parm->parm.capture.timeperframe =
		v4l2_calc_timeperframe(&dev->timings);
	return 0;
}

static int saa7160_log_status(struct file *file, void *priv)
{
	struct saa7160_dev *dev = video_drvdata(file);
	struct device *d = &dev->pdev->dev;

	dev_info(d, "input %u (%s), %ux%u, %s, sequence %u\n", dev->input,
		 saa7160_inputs[dev->input].name, dev->fmt.width,
		 dev->fmt.height, dev->channels ? "streaming" : "idle",
		 dev->sequence);
	dev_info(d, "GPIO RD %08x WR %08x OEN %08x, MSI status %08x enable %08x\n",
		 saa7160_rd(dev, SAA7160_GPIO + GPIO_RD), dev->gpio_wr,
		 saa7160_rd(dev, SAA7160_GPIO + GPIO_OEN),
		 saa7160_rd(dev, SAA7160_MSI + MSI_INT_STATUS_L),
		 saa7160_rd(dev, SAA7160_MSI + MSI_INT_ENA_L));
	dev_info(d, "BAM mode %08x, DCS status %08x, VI0 clock PSR %u\n",
		 saa7160_rd(dev, SAA7160_BAM + BAM_DMA_BUF_MODE(0)),
		 saa7160_rd(dev, SAA7160_DCS + DCSC_STAT),
		 saa7160_rd(dev, SAA7160_CGU + CGU_PSR(CGU_PCR_VI0)));
	/* VI0 only with a clock, it hangs the bus otherwise */
	if (!saa7160_clock_wait(dev, CGU_PCR_VI0))
		dev_info(d, "VI0 mode %08x status %08x (line count %u)\n",
			 saa7160_rd(dev, SAA7160_VI0 + VI_MODE),
			 saa7160_rd(dev, SAA7160_VI0 + VI_INT_STATUS),
			 (saa7160_rd(dev, SAA7160_VI0 + VI_INT_STATUS) >> 16) &
			 0x7ff);
	v4l2_device_call_all(&dev->v4l2_dev, 0, core, log_status);
	return 0;
}

static int saa7160_subscribe_event(struct v4l2_fh *fh,
				   const struct v4l2_event_subscription *sub)
{
	if (sub->type == V4L2_EVENT_SOURCE_CHANGE)
		return v4l2_src_change_event_subscribe(fh, sub);
	return v4l2_ctrl_subscribe_event(fh, sub);
}

static const struct v4l2_ioctl_ops saa7160_ioctl_ops = {
	.vidioc_querycap = saa7160_querycap,
	.vidioc_enum_fmt_vid_cap = saa7160_enum_fmt,
	.vidioc_g_fmt_vid_cap = saa7160_g_fmt,
	.vidioc_s_fmt_vid_cap = saa7160_s_fmt,
	.vidioc_try_fmt_vid_cap = saa7160_g_fmt,
	.vidioc_enum_input = saa7160_enum_input,
	.vidioc_g_input = saa7160_g_input,
	.vidioc_s_input = saa7160_s_input,
	.vidioc_s_dv_timings = saa7160_s_dv_timings,
	.vidioc_g_dv_timings = saa7160_g_dv_timings,
	.vidioc_query_dv_timings = saa7160_query_dv_timings,
	.vidioc_enum_dv_timings = saa7160_enum_dv_timings,
	.vidioc_dv_timings_cap = saa7160_dv_timings_cap,
	.vidioc_g_parm = saa7160_g_parm,
	.vidioc_log_status = saa7160_log_status,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
	.vidioc_subscribe_event = saa7160_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static const struct v4l2_file_operations saa7160_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.read = vb2_fop_read,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

int saa7160_video_register(struct saa7160_dev *dev)
{
	struct device *d = &dev->pdev->dev;
	struct vb2_queue *q = &dev->queue;
	struct video_device *vdev = &dev->vdev;
	int ret;

	mutex_init(&dev->lock);
	spin_lock_init(&dev->qlock);
	INIT_LIST_HEAD(&dev->buf_list);

	dev->pt = dma_alloc_coherent(d, SAA7160_MAX_CHANNELS * SAA7160_SLOTS *
				     PAGE_SIZE, &dev->pt_dma, GFP_KERNEL);
	if (!dev->pt)
		return -ENOMEM;
	dev->scratch = dma_alloc_coherent(d, PAGE_SIZE, &dev->scratch_dma,
					  GFP_KERNEL);
	if (!dev->scratch) {
		ret = -ENOMEM;
		goto err_pt;
	}

	/* the receiver is routed to HDMI by probe: give it the default mode */
	dev->input = SAA7160_INPUT_HDMI;
	dev->timings = saa7160_inputs[dev->input].timings;
	ret = v4l2_subdev_call(dev->receiver, pad, s_dv_timings,
			       saa7160_route(dev), &dev->timings);
	if (ret)
		dev_warn(d, "receiver rejects the default timings: %d\n", ret);
	saa7160_update_format(dev);

	q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	q->io_modes = VB2_MMAP | VB2_DMABUF | VB2_READ;
	q->drv_priv = dev;
	q->buf_struct_size = sizeof(struct saa7160_buffer);
	q->ops = &saa7160_qops;
	q->mem_ops = &vb2_dma_sg_memops;
	q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	q->min_queued_buffers = 2;
	q->lock = &dev->lock;
	q->dev = d;
	ret = vb2_queue_init(q);
	if (ret)
		goto err_scratch;

	strscpy(vdev->name, KBUILD_MODNAME, sizeof(vdev->name));
	vdev->v4l2_dev = &dev->v4l2_dev;
	vdev->fops = &saa7160_fops;
	vdev->ioctl_ops = &saa7160_ioctl_ops;
	vdev->lock = &dev->lock;
	vdev->queue = q;
	vdev->release = video_device_release_empty;
	vdev->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_READWRITE |
			    V4L2_CAP_STREAMING;
	video_set_drvdata(vdev, dev);
	ret = video_register_device(vdev, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto err_scratch;

	dev_info(d, "registered %s\n", video_device_node_name(vdev));
	return 0;

err_scratch:
	dma_free_coherent(d, PAGE_SIZE, dev->scratch, dev->scratch_dma);
err_pt:
	dma_free_coherent(d, SAA7160_MAX_CHANNELS * SAA7160_SLOTS * PAGE_SIZE,
			  dev->pt, dev->pt_dma);
	return ret;
}

void saa7160_video_unregister(struct saa7160_dev *dev)
{
	struct device *d = &dev->pdev->dev;

	vb2_video_unregister_device(&dev->vdev);
	dma_free_coherent(d, PAGE_SIZE, dev->scratch, dev->scratch_dma);
	dma_free_coherent(d, SAA7160_MAX_CHANNELS * SAA7160_SLOTS * PAGE_SIZE,
			  dev->pt, dev->pt_dma);
}
