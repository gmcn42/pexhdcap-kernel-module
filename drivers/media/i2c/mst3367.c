// SPDX-License-Identifier: GPL-2.0
/*
 * MStar MST3367 HDMI receiver and component ADC
 *
 * Based on reverse engineering of CY3014.X64.SYS
 *   (version 1.1.0.193 of Fri, 04 Jun 2021 09:37:45 UTC)
 * HDMI path based on hdcapm by Steven Toth
 */

#include <linux/delay.h>
#include <linux/hdmi.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/v4l2-dv-timings.h>
#include <media/i2c/mst3367.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-dv-timings.h>
#include <media/v4l2-subdev.h>

struct mst3367 {
	struct v4l2_subdev sd;
	struct media_pad pads[MST3367_NUM_PADS];
	struct device *dev;
	struct i2c_client *client;

	u32 input;
	u8 hdmi_source;
	u8 preroll_pixels, preroll_lines;
	int current_bank;
	bool bt601;
	enum v4l2_quantization quantization;
	struct v4l2_dv_timings timings;

	/* protects avi_buf and avi_valid */
	struct mutex avi_lock;
	u8 avi_buf[HDMI_INFOFRAME_SIZE(AVI)];
	bool avi_valid;

	struct dentry *debugfs_dir;
	struct v4l2_debugfs_if *infoframes;

	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *phase;
	struct v4l2_ctrl *auto_phase;
};

static inline struct mst3367 *to_mst3367(struct v4l2_subdev *sd)
{
	return container_of(sd, struct mst3367, sd);
}

static int mst3367_write(struct mst3367 *mst, u8 reg, u8 val)
{
	return i2c_smbus_write_byte_data(mst->client, reg, val);
}

static int mst3367_read(struct mst3367 *mst, u8 reg)
{
	return i2c_smbus_read_byte_data(mst->client, reg);
}

static int mst3367_rmw(struct mst3367 *mst, u8 reg, u8 mask, u8 bits)
{
	int val = mst3367_read(mst, reg);

	if (val < 0)
		return val;
	return mst3367_write(mst, reg, (val & mask) | bits);
}

static int mst3367_rmw_get_old(struct mst3367 *mst, u8 reg, u8 mask, u8 bits,
			       u8 *old)
{
	int val = mst3367_read(mst, reg);

	if (val < 0)
		return val;
	*old = val;
	return mst3367_write(mst, reg, (val & mask) | bits);
}

static const struct v4l2_dv_timings_cap mst3367_hdmi_timings_cap = {
	.type = V4L2_DV_BT_656_1120,
	.bt = {
		.min_width = 640,
		.max_width = 1920,
		.min_height = 400,
		.max_height = 1080,
		.min_pixelclock = 25175000, /* 640x480p60 */
		.max_pixelclock = 148500000, /* 1080p60 */
		.standards = V4L2_DV_BT_STD_CEA861 | V4L2_DV_BT_STD_DMT,
		.capabilities = V4L2_DV_BT_CAP_PROGRESSIVE |
				V4L2_DV_BT_CAP_INTERLACED,
	},
};

/* ------------------------------------------------------------------ */
/* Component scaler mode table                                        */
/* ------------------------------------------------------------------ */

struct component_mode {
	int refresh_rate;
	/* MST3367 bank 0 ADC/scaler registers (ref: SetADParameters) */
	u8 pllgain, clpdly, clpdur, hsopw;
	u8 adc_bw0, adc_bw1;
	u16 scaler_htotal;
	u16 hde_off;
	u8 vde_off;
	struct v4l2_dv_timings timings;
};

#define MST3367_DV_BT_CEA_720X240P59_94 { \
	.type = V4L2_DV_BT_656_1120, \
	V4L2_INIT_BT_TIMINGS(720, 240, 0, 0, \
		13500000, 19, 62, 57, 4, 3, 15, 0, 0, 0, \
		V4L2_DV_BT_STD_CEA861, \
		V4L2_DV_FL_IS_CE_VIDEO | V4L2_DV_FL_HAS_PICTURE_ASPECT | \
		V4L2_DV_FL_HAS_CEA861_VIC, { 4, 3 }, 8) \
}

#define MST3367_DV_BT_CEA_720X288P50 { \
	.type = V4L2_DV_BT_656_1120, \
	V4L2_INIT_BT_TIMINGS(720, 288, 0, 0, \
		13500000, 12, 63, 69, 2, 3, 19, 0, 0, 0, \
		V4L2_DV_BT_STD_CEA861, \
		V4L2_DV_FL_IS_CE_VIDEO | V4L2_DV_FL_HAS_PICTURE_ASPECT | \
		V4L2_DV_FL_HAS_CEA861_VIC, { 4, 3 }, 23) \
}

/*
 * Values from Windows driver table $140303810 + 240p and 288p
 */
static const struct component_mode component_modes[] = {
	/*    pll   clp   clp   hsop  adc   adc                     */
	/*Hz  gain  dly   dur   w     bw0   bw1   sclht  hde    vde */
	{ 60, 0x08, 0x08, 0x08, 0x18, 0x44, 0x04, 0x35a, 0x076, 0x12,
	  V4L2_DV_BT_CEA_720X480I59_94 },
	{ 60, 0x08, 0x08, 0x08, 0x18, 0x44, 0x04, 0x35a, 0x077, 0x13,
	  MST3367_DV_BT_CEA_720X240P59_94 },
	{ 50, 0x08, 0x08, 0x08, 0x18, 0x44, 0x04, 0x360, 0x083, 0x16,
	  V4L2_DV_BT_CEA_720X576I50 },
	{ 50, 0x08, 0x08, 0x08, 0x18, 0x44, 0x04, 0x360, 0x083, 0x17,
	  MST3367_DV_BT_CEA_720X288P50 },
	{ 60, 0x20, 0x08, 0x08, 0x18, 0x33, 0x03, 0x35a, 0x079, 0x24,
	  V4L2_DV_BT_CEA_720X480P59_94 },
	{ 50, 0x18, 0x08, 0x08, 0x18, 0x33, 0x03, 0x360, 0x083, 0x2c,
	  V4L2_DV_BT_CEA_720X576P50 },
	{ 24, 0x58, 0x38, 0x20, 0x30, 0x11, 0x01, 0xce4, 0x12b, 0x19,
	  V4L2_DV_BT_CEA_1280X720P24 },
	{ 25, 0x58, 0x38, 0x20, 0x30, 0x11, 0x01, 0xf78, 0x12b, 0x19,
	  V4L2_DV_BT_CEA_1280X720P25 },
	{ 30, 0x58, 0x38, 0x20, 0x30, 0x11, 0x01, 0xce4, 0x12b, 0x19,
	  V4L2_DV_BT_CEA_1280X720P30 },
	{ 50, 0x58, 0x38, 0x20, 0x30, 0x11, 0x01, 0x7bc, 0x12b, 0x19,
	  V4L2_DV_BT_CEA_1280X720P50 },
	{ 60, 0x58, 0x38, 0x20, 0x30, 0x11, 0x01, 0x672, 0x12b, 0x19,
	  V4L2_DV_BT_CEA_1280X720P60 },
	{ 50, 0x58, 0x38, 0x20, 0x30, 0x11, 0x01, 0xa50, 0x0eb, 0x14,
	  V4L2_DV_BT_CEA_1920X1080I50 },
	{ 60, 0x58, 0x38, 0x20, 0x30, 0x11, 0x01, 0x898, 0x0eb, 0x14,
	  V4L2_DV_BT_CEA_1920X1080I60 },
	{ 24, 0xe8, 0x38, 0x30, 0x60, 0x00, 0x00, 0xabe, 0x0eb, 0x29,
	  V4L2_DV_BT_CEA_1920X1080P24 },
	{ 25, 0xe8, 0x38, 0x30, 0x60, 0x00, 0x00, 0xa50, 0x0eb, 0x29,
	  V4L2_DV_BT_CEA_1920X1080P25 },
	{ 30, 0xe8, 0x38, 0x30, 0x60, 0x00, 0x00, 0x898, 0x0eb, 0x29,
	  V4L2_DV_BT_CEA_1920X1080P30 },
	{ 50, 0xe8, 0x38, 0x30, 0x60, 0x00, 0x00, 0xa50, 0x0eb, 0x29,
	  V4L2_DV_BT_CEA_1920X1080P50 },
	{ 60, 0xe8, 0x38, 0x30, 0x60, 0x00, 0x00, 0x898, 0x0eb, 0x29,
	  V4L2_DV_BT_CEA_1920X1080P60 },
};

static const struct v4l2_dv_timings_cap mst3367_component_timings_cap = {
	.type = V4L2_DV_BT_656_1120,
	.bt = {
		.min_width = 720,
		.max_width = 1920,
		.min_height = 240,
		.max_height = 1080,
		.min_pixelclock = 13500000, /* 480i */
		.max_pixelclock = 148500000, /* 1080p60 */
		.standards = V4L2_DV_BT_STD_CEA861,
		.capabilities = V4L2_DV_BT_CAP_PROGRESSIVE |
				V4L2_DV_BT_CAP_INTERLACED,
	},
};

/* PC modes on the analog RGB input, from 640x350 up to 1600x1200 */
static const struct v4l2_dv_timings_cap mst3367_vga_timings_cap = {
	.type = V4L2_DV_BT_656_1120,
	.bt = {
		.min_width = 640,
		.max_width = 1920,
		.min_height = 350,
		.max_height = 1200,
		.min_pixelclock = 25000000,
		.max_pixelclock = 165000000,
		.standards = V4L2_DV_BT_STD_DMT,
		.capabilities = V4L2_DV_BT_CAP_PROGRESSIVE,
	},
};

static int mst_bank(struct mst3367 *mst, int bank)
{
	int ret;

	if (mst->current_bank == bank)
		return 0;
	ret = mst3367_write(mst, 0x00, bank);
	mst->current_bank = ret ? -1 : bank;
	return ret;
}

static void mst3367_config(struct mst3367 *mst)
{
	bool hotplug;

	mst_bank(mst, 0x00);
	mst3367_write(mst, 0x51, 0x80);
	mst3367_write(mst, 0x13, 0x08);
	/* RxTmdsHotPlug: all off */
	mst3367_rmw(mst, 0xb7, 0xff, 0x02);
	/* RxGeneralInit */
	mst3367_write(mst, 0x41, 0x6f);
	mst3367_write(mst, 0xb8, 0x00);
	/* RxVideoInit */
	mst3367_write(mst, 0xb0, 0x14);
	mst3367_rmw(mst, 0xae, ~0x04, 0x04);
	mst3367_write(mst, 0xad, 0x05); /* low-pass filter */
	mst3367_write(mst, 0xb1, 0xc0);
	mst3367_write(mst, 0xb2, 0x00);
	mst3367_write(mst, 0xb3, 0x00);
	mst3367_write(mst, 0xb4, 0x55);
	/* RxAudioInit */
	mst3367_rmw(mst, 0xb4, ~0x03, 0x00);

	/* RxTmdsInit */
	mst_bank(mst, 0x01);
	mst3367_write(mst, 0x0f, 0x02);
	mst3367_write(mst, 0x16, 0x30);
	mst3367_write(mst, 0x17, 0x00);
	mst3367_write(mst, 0x18, 0x00);
	mst3367_write(mst, 0x19, 0x00);
	mst3367_write(mst, 0x1a, 0x50);
	mst3367_rmw(mst, 0x2a, ~0x07, 0x07);
	/* RxHdcpInit */
	mst3367_write(mst, 0x24, 0x40);
	mst3367_write(mst, 0x25, 0x00);
	mst3367_write(mst, 0x30, 0x80);
	mst3367_write(mst, 0x31, 0x00);
	mst3367_write(mst, 0x32, 0x00);

	mst_bank(mst, 0x02);
	mst3367_write(mst, 0x08, 0x03);
	/* RxAudioInit (cont'd) */
	mst3367_write(mst, 0x01, 0x61);
	mst3367_write(mst, 0x02, 0xf5);
	mst3367_rmw(mst, 0x03, ~0x02, 0x02);
	mst3367_write(mst, 0x04, 0x01);
	mst3367_write(mst, 0x05, 0x00);
	mst3367_write(mst, 0x06, 0x08);
	mst3367_write(mst, 0x1c, 0x1a);
	mst3367_write(mst, 0x1d, 0x00);
	mst3367_write(mst, 0x1e, 0x00);
	mst3367_write(mst, 0x1f, 0x00);
	mst3367_rmw(mst, 0x25, 0xff ^ 0xa2, 0xa2);
	mst3367_rmw(mst, 0x02, 0x7f, 0x80);
	mst3367_rmw(mst, 0x07, ~0x04, 0x04);
	mst3367_write(mst, 0x17, 0xc0);
	mst3367_write(mst, 0x19, 0xff);
	mst3367_write(mst, 0x1a, 0xff);
	mst3367_write(mst, 0x1b, 0xfc);
	mst3367_write(mst, 0x20, 0x00);
	mst3367_rmw(mst, 0x21, ~0x03, 0x00);
	mst3367_write(mst, 0x22, 0x26);
	mst3367_write(mst, 0x27, 0x00);
	mst3367_rmw(mst, 0x2e, 0xff ^ 0xa1, 0xa1);

	mst_bank(mst, 0x00);

	hotplug = false;
	v4l2_subdev_notify(&mst->sd, MST3367_HOTPLUG, &hotplug);

	mst3367_rmw(mst, 0xb7, 0xff, 0x02);

	mst3367_write(mst, 0xab, 0x15); /* COLOR.RANGE */
	mst3367_write(mst, 0xac, 0x15); /* COLOR.RANGE */

	/* RxHdcpReset */
	mst3367_write(mst, 0xb8, 0x10);
	mst3367_write(mst, 0xb8, 0x00);

	/* RxHdmiReset */
	mst_bank(mst, 0x02);
	mst3367_write(mst, 0x07, 0xf4);
	mst3367_write(mst, 0x07, 0x04);

	/* RxSwitchSource: 0x81 = HDMI TMDS.A, 0x89 = TMDS.B */
	mst_bank(mst, 0x00);
	mst3367_write(mst, 0x51, mst->hdmi_source);

	hotplug = true;
	v4l2_subdev_notify(&mst->sd, MST3367_HOTPLUG, &hotplug);

	mst3367_rmw(mst, 0xb7, 0xfd, 0x00);
	msleep(200);

	/* FUN_00016640: RxHdmiInit / BT.656 output enable */
	mst_bank(mst, 0x02);
	mst3367_rmw(mst, 0x01, 0x0f, 0x60);
	mst3367_rmw(mst, 0x04, 0xff, 0x01);
	mst3367_write(mst, 0x06, 0x08);
	mst3367_rmw(mst, 0x09, 0xff, 0x20);

	mst_bank(mst, 0x00);
	mst3367_rmw(mst, 0x54, 0xef, 0x00);
	mst3367_rmw(mst, 0xac, 0xff, 0x80);
	mst3367_rmw(mst, 0xce, 0xff, 0x80);
	mst3367_rmw(mst, 0xcf, 0xfa, 0x02);

	mst3367_rmw(mst, 0x00, 0x7f, 0x00);
	mst_bank(mst, 0x00);
}

/* Identity CSC for component YPbPr */
static const u8 csc_identity_component[] = {
	0x10, 0x00,  0x00, 0x00,  0x00, 0x00, /* M11, M12, M13 */
	0x00, 0x00,  0x10, 0x00,  0x00, 0x00, /* M21, M22, M23 */
	0x00, 0x00,  0x00, 0x00,  0x10, 0x00, /* M31, M32, M33 */
	0x20, 0x00,  0x03, 0x80,  0x20, 0x00, /*  A1,  A2,  A3 */
};

/* Identity CSC for HDMI YCbCr */
static const u8 csc_identity_hdmi[] = {
	0x10, 0x00,  0x00, 0x00,  0x00, 0x00,
	0x00, 0x00,  0x10, 0x00,  0x00, 0x00,
	0x00, 0x00,  0x00, 0x00,  0x10, 0x00,
	0x20, 0x00,  0x00, 0x00,  0x20, 0x00,
};

/* BT.601 for SD (width <= 720) */
static const u8 csc_r2y_sd[] = {
	0x08, 0x02,  0x04, 0xc5,  0xfd, 0x4d,
	0xf9, 0x4a,  0x09, 0x5b,  0xfa, 0xb1,
	0xfe, 0xb4,  0x01, 0xd2,  0x08, 0x02,
	0x20, 0x00,  0x00, 0x00,  0x20, 0x00,
};

/* BT.709 for HD (width > 720) */
static const u8 csc_r2y_hd[] = {
	0x08, 0x02,  0x03, 0x65,  0xfe, 0x28,
	0xf8, 0xb9,  0x0b, 0x65,  0xf9, 0xd6,
	0xff, 0x45,  0x01, 0x27,  0x08, 0x02,
	0x20, 0x00,  0x00, 0x00,  0x20, 0x00,
};

/* Bank 2 HDMI packet registers */
#define MST3367_PKT_STATUS		0x0b
#define MST3367_PKT_STATUS_AVI		BIT(3)
/* AVI InfoFrame data bytes PB1..PB13 */
#define MST3367_AVI_PB1			0x48
#define MST3367_AVI_PB1_FLAG		BIT(7)

/*
 * Read the AVI InfoFrame, unpack it into @avi and cache the raw bytes for
 * debugfs. The cache is invalidated if no InfoFrame could be read. Returns
 * -ENODATA if no InfoFrame has been received.
 */
static int mst3367_read_avi(struct mst3367 *mst,
			    struct hdmi_avi_infoframe *avi)
{
	u8 buf[HDMI_INFOFRAME_SIZE(AVI)];
	u8 *pb = buf + HDMI_INFOFRAME_HEADER_SIZE;
	union hdmi_infoframe frame;
	u8 csum = 0;
	int k, ret;

	ret = mst_bank(mst, 0x02);
	if (ret)
		goto out;

	ret = mst3367_read(mst, MST3367_PKT_STATUS);
	if (ret < 0)
		goto out;
	if (!(ret & MST3367_PKT_STATUS_AVI)) {
		ret = -ENODATA;
		goto out;
	}

	buf[0] = HDMI_INFOFRAME_TYPE_AVI;
	buf[1] = 2;
	buf[2] = HDMI_AVI_INFOFRAME_SIZE;
	buf[3] = 0;

	for (k = 0; k < HDMI_AVI_INFOFRAME_SIZE; k++) {
		ret = mst3367_read(mst, MST3367_AVI_PB1 + k);
		if (ret < 0)
			goto out;
		pb[k] = ret;
	}
	pb[0] &= ~MST3367_AVI_PB1_FLAG;

	/* chip does not store the checksum, so regenerate it */
	for (k = 0; k < HDMI_INFOFRAME_SIZE(AVI); k++)
		csum += buf[k];
	buf[3] = -csum;

	ret = hdmi_infoframe_unpack(&frame, buf, sizeof(buf));
	if (!ret)
		*avi = frame.avi;

out:
	mutex_lock(&mst->avi_lock);
	mst->avi_valid = !ret;
	if (!ret)
		memcpy(mst->avi_buf, buf, sizeof(buf));
	mutex_unlock(&mst->avi_lock);

	return ret;
}

static ssize_t
mst3367_debugfs_if_read(u32 type, void *priv, struct file *filp,
			char __user *ubuf, size_t count, loff_t *ppos)
{
	struct mst3367 *mst = to_mst3367(priv);
	u8 buf[HDMI_INFOFRAME_SIZE(AVI)];
	bool valid;

	if (type != V4L2_DEBUGFS_IF_AVI || mst->input != MST3367_INPUT_HDMI)
		return 0;

	/* could be read while it's being updated */
	mutex_lock(&mst->avi_lock);
	valid = mst->avi_valid;
	memcpy(buf, mst->avi_buf, sizeof(buf));
	mutex_unlock(&mst->avi_lock);

	if (!valid)
		return -ENOENT;

	return simple_read_from_buffer(ubuf, count, ppos, buf, sizeof(buf));
}

static void mst3367_write_csc(struct mst3367 *mst)
{
	bool comp = (mst->input == MST3367_INPUT_COMPONENT);
	const u8 *csc;
	u8 old_ab = 0, reg_92;
	bool limited = false;
	/* this can be overridden by the source */
	bool bt601 = mst->timings.bt.width <= 720;
	int k;

	if (comp) {
		reg_92 = 0x66;
		csc = csc_identity_component;
	} else if (mst->input == MST3367_INPUT_VGA) {
		/* the ADC delivers full-range RGB */
		reg_92 = 0x40;
		csc = bt601 ? csc_r2y_sd : csc_r2y_hd;
		dev_info(mst->dev, "CSC: VGA RGB, %s, full range\n",
			 bt601 ? "BT.601" : "BT.709");
	} else {
		struct hdmi_avi_infoframe avi = {};
		struct v4l2_hdmi_colorimetry c;
		int ret;

		ret = mst3367_read_avi(mst, &avi);
		if (ret && ret != -ENODATA)
			dev_warn(mst->dev, "failed to read AVI InfoFrame: %d\n",
				 ret);

		c = v4l2_hdmi_rx_colorimetry(&avi, NULL, mst->timings.bt.height);
		limited = c.quantization == V4L2_QUANTIZATION_LIM_RANGE;

		dev_dbg(mst->dev,
			"AVI: %s colorspace=%d colorimetry=%d ec=%d q=%d yq=%d vic=%u\n",
			ret ? "absent" : "present", avi.colorspace,
			avi.colorimetry, avi.extended_colorimetry,
			avi.quantization_range, avi.ycc_quantization_range,
			avi.video_code);

		if (avi.colorspace == HDMI_COLORSPACE_RGB) {
			reg_92 = limited ? 0x55 : 0x40;
			csc = bt601 ? csc_r2y_sd : csc_r2y_hd;
		} else {
			switch (c.ycbcr_enc) {
			case V4L2_YCBCR_ENC_601:
			case V4L2_YCBCR_ENC_XV601:
				bt601 = true;
				break;
			case V4L2_YCBCR_ENC_709:
			case V4L2_YCBCR_ENC_XV709:
				bt601 = false;
				break;
			default:
				/* keep the size default */
				break;
			}
			reg_92 = limited ? 0x66 : 0x62;
			csc = csc_identity_hdmi;
		}

		dev_info(mst->dev, "CSC: HDMI %s, %s, %s range\n",
			 avi.colorspace == HDMI_COLORSPACE_RGB ? "RGB" : "YCbCr",
			 bt601 ? "BT.601" : "BT.709",
			 limited ? "limited" : "full");
	}

	mst->bt601 = bt601;
	/* the output keeps the range of the input */
	mst->quantization = comp || limited ? V4L2_QUANTIZATION_LIM_RANGE :
						 V4L2_QUANTIZATION_FULL_RANGE;

	mst_bank(mst, 0x00);

	/* BLANK.OUTPUT while changing CSC */
	mst3367_rmw_get_old(mst, 0xab, 0x7f, 0x80, &old_ab);

	/* COLOR.RANGE */
	mst3367_write(mst, 0x90, 0x15);
	mst3367_write(mst, 0x91, 0x15);
	mst3367_write(mst, 0x92, reg_92);

	mst3367_rmw(mst, 0xac, ~0x3f, 0x15);
	mst3367_write(mst, 0xad, 0x05);
	mst3367_write(mst, 0x1e, 0x11);
	mst3367_write(mst, 0x1f, 0x01);

	for (k = 0; k < 24; k++)
		mst3367_write(mst, 0x93 + k, csc[k]);

	if (!comp)
		mst3367_write(mst, 0xa7, limited ? 0x04 : 0x00);

	/* RX_OUTPUT_YUV422 / 08.BITS / EMBEDDED SYNC */
	mst3367_rmw(mst, 0xb0, 0xc2, 0x21);
	/* NORMAL.OUTPUT (un-blank) */
	mst3367_write(mst, 0xab, old_ab & 0x7f);

	mst3367_write(mst, 0xb3, 0x00);

	mst_bank(mst, 0x02);
	mst3367_write(mst, 0x27, 0x00);
	mst3367_write(mst, 0x20, 0x00);
}

/* ------------------------------------------------------------------ */
/* Signal detection polling                                           */
/* ------------------------------------------------------------------ */

#define HDMI_VTOTAL_TOLERANCE	5
#define HDMI_VFREQ_TOLERANCE	5

static int mst3367_read_vfreq(struct mst3367 *mst)
{
	int hi, lo, period;

	mst_bank(mst, 0x00);
	hi = mst3367_read(mst, 0x59);
	lo = mst3367_read(mst, 0x5a);
	if (hi < 0 || lo < 0)
		return 0;

	period = (hi & 0x3f) << 8 | lo;
	/* units of 0.1 Hz, ref: RxHdmiModeDetect */
	return period ? 1250000 / period : 0;
}

/*
 * The 70 Hz modes of the IBM VGA, which are in no VESA or CEA table but are
 * what PCs send in DOS: 640x400 for graphics (mode 13h is line doubled to
 * it) and 720x400 for text. 640x350 (EGA modes) has the same totals and
 * differs only in sync polarity, which is not read back, so it is left out.
 */
static const struct v4l2_dv_timings mst3367_vga_timings[] = {
	{
		.type = V4L2_DV_BT_656_1120,
		V4L2_INIT_BT_TIMINGS(640, 400, 0, V4L2_DV_VSYNC_POS_POL,
				     25175000, 16, 96, 48, 12, 2, 35,
				     0, 0, 0, 0, 0)
	},
	{
		.type = V4L2_DV_BT_656_1120,
		V4L2_INIT_BT_TIMINGS(720, 400, 0, V4L2_DV_VSYNC_POS_POL,
				     28322000, 18, 108, 54, 12, 2, 35,
				     0, 0, 0, 0, 0)
	},
	{ }
};

static const struct v4l2_dv_timings *match_hdmi_timing(int hactive, int vtotal,
						       int vfreq)
{
	const struct v4l2_dv_timings *best = NULL;
	int best_err = INT_MAX;
	int k, n_presets;

	for (n_presets = 0; v4l2_dv_timings_presets[n_presets].bt.width; )
		n_presets++;

	for (k = 0; k < n_presets + ARRAY_SIZE(mst3367_vga_timings) - 1; k++) {
		const struct v4l2_dv_timings *t = k < n_presets ?
			&v4l2_dv_timings_presets[k] :
			&mst3367_vga_timings[k - n_presets];
		const struct v4l2_bt_timings *bt = &t->bt;
		u32 frame_width = V4L2_DV_BT_FRAME_WIDTH(bt);
		u32 frame_height = V4L2_DV_BT_FRAME_HEIGHT(bt);
		int fields = bt->interlaced ? 2 : 1;
		int vtotal_err, vfreq_err, err;

		if (bt->width != hactive)
			continue;
		if (!v4l2_valid_dv_timings(t, &mst3367_hdmi_timings_cap,
					   NULL, NULL))
			continue;

		vtotal_err = abs(vtotal * fields - (int)frame_height);
		if (vtotal_err > HDMI_VTOTAL_TOLERANCE)
			continue;

		vfreq_err = abs(vfreq -
				(int)DIV_ROUND_CLOSEST_ULL(bt->pixelclock * 10 * fields,
							   frame_width * frame_height));
		if (vfreq_err > HDMI_VFREQ_TOLERANCE)
			continue;

		err = vtotal_err * 2 * HDMI_VFREQ_TOLERANCE + vfreq_err;
		if (err < best_err) {
			best_err = err;
			best = t;
		}
	}
	return best;
}

static void mst3367_enable_auto_position(struct mst3367 *mst)
{
	mst_bank(mst, 0x00);
	mst3367_write(mst, 0xe2, 0x80);
	/* report the digital DE window */
	mst3367_write(mst, 0xe3, 0x08);
	/* position threshold */
	mst3367_write(mst, 0xe4, 0x00);
}

static int hdmi_poll_signal(struct mst3367 *mst,
			    struct v4l2_dv_timings *timings)
{
	int k, status;
	int prev_htotal = -1, prev_vtotal = -1, prev_hactive = -1;
	int stable_count = 0;
	int any_signal_detected = 0;

	mst3367_enable_auto_position(mst);
	msleep(100);

	for (k = 0; k < 100; k++) {
		int htotal, vtotal, hactive, vfreq, tmds_ratio;
		const struct v4l2_dv_timings *std;

		msleep(100);

		mst_bank(mst, 0x00);
		status = mst3367_read(mst, 0x55);
		if (status < 0)
			continue;

		if (!(status & 0x3c)) {
			/* Not locked yet */
			mst3367_enable_auto_position(mst);
			if (k % 10 == 0)
				dev_info(mst->dev,
					 "HDMI signal poll[%d]: lock=0x%02x (no signal)\n",
					 k, status);
			stable_count = 0;
			continue;
		}

		any_signal_detected = 1;
		htotal = (mst3367_read(mst, 0x6a) << 8 |
			  mst3367_read(mst, 0x6b)) & 0xfff;
		vtotal = (mst3367_read(mst, 0x5b) << 8 |
			  mst3367_read(mst, 0x5c)) & 0x7ff;

		mst_bank(mst, 0x02);
		hactive = (mst3367_read(mst, 0x29) << 8 |
			   mst3367_read(mst, 0x28)) & 0x1fff;

		if (k % 5 == 0)
			dev_info(mst->dev,
				 "HDMI poll[%d]: lock=0x%02x ht=%d vt=%d ha=%d stable=%d\n",
				 k, status, htotal, vtotal, hactive, stable_count);

		/*
		 * Require non-zero timings and consecutive matching readings
		 * before accepting (within one vertical line for interlaced)
		 */
		if (htotal == 0 || vtotal == 0 || hactive == 0 ||
		    htotal != prev_htotal || abs(vtotal - prev_vtotal) > 1 ||
		    hactive != prev_hactive) {
			prev_htotal = htotal;
			prev_vtotal = vtotal;
			prev_hactive = hactive;
			stable_count = 0;
			continue;
		}

		if (++stable_count < 2)
			continue;

		vfreq = mst3367_read_vfreq(mst);

		dev_info(mst->dev,
			 "HDMI locked: htotal=%d vtotal=%d hactive=%d vfreq=%d.%d\n",
			 htotal, vtotal, hactive, vfreq / 10, vfreq % 10);

		std = match_hdmi_timing(hactive, vtotal, vfreq);
		if (!std) {
			dev_err(mst->dev,
				"unsupported HDMI timing: htotal=%d vtotal=%d hactive=%d vfreq=%d.%d\n",
				htotal, vtotal, hactive, vfreq / 10, vfreq % 10);
			return -ERANGE;
		}

		/* 100 = 8 bit, 125 = 10 bit, 150 = 12 bit deep color */
		tmds_ratio = htotal * 100 / V4L2_DV_BT_FRAME_WIDTH(&std->bt);
		dev_info(mst->dev,
			 "HDMI mode: %ux%u%s, TMDS clock = %d.%02dx pixel clock\n",
			 std->bt.width, std->bt.height,
			 std->bt.interlaced ? "i" : "p",
			 tmds_ratio / 100, tmds_ratio % 100);

		*timings = *std;

		/* DISABLE AUTO POSITION */
		mst_bank(mst, 0x00);
		mst3367_write(mst, 0xe2, 0x00);

		return 0;
	}

	dev_err(mst->dev, "No HDMI signal lock after 10s\n");
	return any_signal_detected ? -ENOLCK : -ENOLINK;
}

/* ------------------------------------------------------------------ */
/* ADC front-end config (component/VGA only)                          */
/* ------------------------------------------------------------------ */

static void mst3367_adc_config(struct mst3367 *mst)
{
	/* RxAdcInit */
	mst_bank(mst, 0x00);
	mst3367_write(mst, 0x00, 0x80);
	mst3367_write(mst, 0x24, 0xc0);
	mst3367_write(mst, 0x00, 0x00);
	mst3367_rmw(mst, 0x21, ~0x07, 0x01);
	mst3367_write(mst, 0x04, 0x00); /* ADC phase */
	mst3367_rmw(mst, 0x10, 0x0f, 0xd0);
	mst3367_write(mst, 0x11, 0x2d);
	mst3367_write(mst, 0x20, 0xc0);
	mst3367_write(mst, 0x21, 0x04);
	/* bits 5:4 = sync source: 0x30 = SOG for component */
	mst3367_rmw(mst, 0x0e, 0xcf, 0x30);
}

static const struct component_mode *
find_component_mode(const struct v4l2_dv_timings *t)
{
	int k;

	for (k = 0; k < ARRAY_SIZE(component_modes); k++)
		if (v4l2_match_dv_timings(t, &component_modes[k].timings, 0, false))
			return &component_modes[k];
	return NULL;
}

#define COMPONENT_VTOTAL_TOLERANCE	25
#define COMPONENT_HFREQ_TOLERANCE	8

/* Picks the mode closest to the measured line count and line rate */
static const struct component_mode *match_component_mode(int vtotal, int hfreq,
							 bool interlaced)
{
	const struct component_mode *best = NULL;
	int best_err = INT_MAX;
	int k;

	for (k = 0; k < ARRAY_SIZE(component_modes); k++) {
		const struct component_mode *m = &component_modes[k];
		const struct v4l2_bt_timings *bt = &m->timings.bt;
		int std_vtotal = V4L2_DV_BT_FRAME_HEIGHT(bt) /
				 (bt->interlaced ? 2 : 1);
		int std_hfreq = (u32)bt->pixelclock /
				(V4L2_DV_BT_FRAME_WIDTH(bt) * 100);
		int vtotal_err = abs(vtotal - std_vtotal);
		int hfreq_err = abs(hfreq - std_hfreq);
		int err;

		if (vtotal_err > COMPONENT_VTOTAL_TOLERANCE ||
		    hfreq_err > COMPONENT_HFREQ_TOLERANCE)
			continue;

		err = vtotal_err + hfreq_err;
		if (!bt->interlaced != !interlaced)
			err += COMPONENT_VTOTAL_TOLERANCE +
			       COMPONENT_HFREQ_TOLERANCE + 1;
		if (err < best_err) {
			best_err = err;
			best = m;
		}
	}
	return best;
}

/* ------------------------------------------------------------------ */
/* Component scaler register write                                    */
/* ------------------------------------------------------------------ */

static void component_write_scaler(struct mst3367 *mst,
				   const struct component_mode *m)
{
	const struct v4l2_bt_timings *bt = &m->timings.bt;
	int width = bt->width;
	int height = bt->interlaced ? bt->height / 2 : bt->height;
	int ht = m->scaler_htotal - 1;
	int is_720_low_rr = width == 1280 && height == 720 &&
			(m->refresh_rate == 24 ||
				m->refresh_rate == 25 ||
				m->refresh_rate == 30);

	mst_bank(mst, 0x00);

	/*
	 * edge case for low frame rate 720p:
	 * if (((*(int *)(uVar30 + 0x30) == 0x500) && (*(int *)(uVar30 + 0x34) == 0x2d0)) &&
	 *     ((*(int *)(uVar30 + 0x38) == 0x1e ||
	 *     ((*(int *)(uVar30 + 0x38) == 0x19 || (*(int *)(uVar30 + 0x38) == 0x18)))))) {
	 *   uVar37 = 0;
	 * } else {
	 *   uVar37 = 4;
	 * }
	 * send_mst(param_1,0,0x12,uVar37);
	 */
	mst3367_write(mst, 0x12, is_720_low_rr ? 0x00 : 0x04);

	/* SetADParameters */
	mst3367_write(mst, 0x03, m->pllgain);
	mst3367_write(mst, 0x05, m->clpdly);
	mst3367_write(mst, 0x06, m->clpdur);
	mst3367_write(mst, 0x07, m->hsopw);

	/* ADC gain: Y, Cb, Cr */
	mst3367_write(mst, 0x08, 0xa0);
	mst3367_write(mst, 0x09, 0xc0);
	mst3367_write(mst, 0x0a, 0xa0);

	/* grade scale (clamp level): Y, Cb, Cr */
	mst3367_write(mst, 0x0b, 0x80);
	mst3367_write(mst, 0x0c, 0x60);
	mst3367_write(mst, 0x0d, 0x80);

	/* clamp offset: Y, Cb, Cr */
	mst3367_write(mst, 0x18, 0x10);
	mst3367_write(mst, 0x19, 0x10);
	mst3367_write(mst, 0x1a, 0x10);
	mst3367_write(mst, 0x1b, 0x00);
	mst3367_write(mst, 0x1c, 0x00);
	mst3367_write(mst, 0x1d, 0x00);

	/* ADCSetAutoDetectFormat: output htotal */
	mst3367_write(mst, 0x01, ht >> 4);
	mst3367_write(mst, 0x02, (ht & 0x0f) << 4);
	mst3367_write(mst, 0x1e, m->adc_bw0);
	mst3367_write(mst, 0x1f, m->adc_bw1);

	/* output data enable start pos after sync */
	mst3367_write(mst, 0x80, (m->hde_off >> 8) & 0x0f);
	mst3367_write(mst, 0x81, m->hde_off & 0xff);
	mst3367_write(mst, 0x82, (width >> 8) & 0xff);
	mst3367_write(mst, 0x83, width & 0xff);
	mst3367_write(mst, 0x84, m->vde_off);
	mst3367_write(mst, 0x85,
		      ((height >> 8) & 0x0f) | (bt->interlaced ? 0x20 : 0x00));
	mst3367_write(mst, 0x86, height & 0xff);

	mst3367_write(mst, 0x2d, 0x11);
	mst3367_write(mst, 0x2e, 0x11);
	mst3367_write(mst, 0x39, (u8)(m->clpdly + m->clpdur - 0x78));
	mst3367_write(mst, 0x2c, 0x9d);
	mst3367_write(mst, 0x3a, 0x0c);
	mst3367_write(mst, 0x3b, 0x08);

	mst3367_rmw(mst, 0x10, 0xfa, 0x05);
	mst3367_rmw(mst, 0x0f, 0xff, 0x20);
	mst3367_rmw(mst, 0x17, 0xff, 0x02);
	mst3367_rmw(mst, 0x2f, 0xff, 0x02);
	mst3367_rmw(mst, 0x60, 0xfb, 0x00);
}

/* ------------------------------------------------------------------ */
/* Component ADC signal polling                                       */
/* ------------------------------------------------------------------ */

static int component_poll_signal(struct mst3367 *mst,
				 const struct component_mode **detected)
{
	const struct component_mode *mode;
	int k, status, vtotal, hperiod, hfreq, interlaced;
	int signal_count = 0;

	/*
	 * RxAdcModeDetect()
	 *   regs[0x14] & 0x90 == 0x90: H+V locked
	 *   regs[0x14] & 0x90 == 0x80: H lock only
	 *   regs[0x14] == 0x00 && regs[0x15] & 0x40: none
	 */
	for (k = 0; k < 100; k++) {
		int signal_type;

		mst_bank(mst, 0x00);

		/* trigger timing measurement? */
		mst3367_write(mst, 0x0e, 0x40);

		status = mst3367_read(mst, 0x14);
		mst3367_read(mst, 0x15);

		/* Check signal presence from 0x14 bits 7,4 */
		signal_type = status & 0x90;
		if (signal_type == 0x90 || signal_type == 0x80 ||
		    (signal_type == 0x00 && (status & 0x02)))
			signal_count++;
		else
			signal_count = 0;

		hperiod = ((mst3367_read(mst, 0x57) & 0x3f) << 8) |
			   mst3367_read(mst, 0x58);

		/* scale ADC sample rate to H period */
		if (hperiod > 0)
			mst3367_write(mst, 0x11,
				      (hperiod < 0x401 ? 0x400 : hperiod) >> 7);

		/* V period (timer counts) */
		mst3367_read(mst, 0x59);
		mst3367_read(mst, 0x5a);

		/* V total (lines) */
		mst3367_read(mst, 0x5b);
		mst3367_read(mst, 0x5c);

		/* H total (pixels), interlace flag */
		mst3367_read(mst, 0x5d);
		mst3367_read(mst, 0x5e);
		interlaced = mst3367_read(mst, 0x5f);
		interlaced = interlaced < 0 ? 0 : !!(interlaced & 0x02);

		mst_bank(mst, 0x02);
		mst3367_read(mst, 0x11);
		mst3367_read(mst, 0x12);
		mst3367_write(mst, 0x20, 0x00);

		if (k % 10 == 0)
			dev_info(mst->dev,
				 "component poll[%d]: 0x14=0x%02x count=%d\n",
				 k, status, signal_count);

		if (signal_count < 3) {
			msleep(100);
			continue;
		}

		/* Signal stable - read vtotal and determine format */
		mst_bank(mst, 0x00);
		vtotal = ((mst3367_read(mst, 0x5b) & 0x07) << 8) |
			  mst3367_read(mst, 0x5c);

		/* units are 0.1 kHz, ref: RxAdcModeDetect */
		hfreq = hperiod > 0 ? 1600000 / hperiod : 0;

		dev_info(mst->dev,
			 "component locked: vtotal=%d hfreq=%d.%d kHz %s 0x14=0x%02x\n",
			 vtotal, hfreq / 10, hfreq % 10,
			 interlaced ? "interlaced" : "progressive", status);

		mode = match_component_mode(vtotal, hfreq, interlaced);
		if (!mode) {
			dev_err(mst->dev,
				"unsupported component timing: vtotal=%d hfreq=%d.%d kHz\n",
				vtotal, hfreq / 10, hfreq % 10);
			return -ERANGE;
		}
		*detected = mode;
		return 0;
	}

	dev_err(mst->dev, "No component signal lock after 10s\n");
	return -ENOLINK;
}

/* ------------------------------------------------------------------ */
/* Subdev ops                                                         */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* VGA: analog RGB with separate syncs                                */
/* ------------------------------------------------------------------ */

/* line period counter, bank 0 0x57/0x58: ~160.15 MHz reference */
#define MST3367_HPERIOD_REF_HZ	160150000

/*
 * Find the PC mode with this line rate, line count and field rate among
 * the DMT presets and the IBM VGA 70 Hz modes. The ADC sees no active
 * width, so modes that differ only in pixel clock look alike: 640x400@70
 * and 720x400@70 both match, and the first, 640x400, is reported.
 */
static const struct v4l2_dv_timings *match_vga_timing(u32 hfreq, int vtotal,
						      int vfreq)
{
	const struct v4l2_dv_timings *best = NULL;
	int best_err = INT_MAX;
	int k, n_presets;

	for (n_presets = 0; v4l2_dv_timings_presets[n_presets].bt.width; )
		n_presets++;

	for (k = 0; k < n_presets + ARRAY_SIZE(mst3367_vga_timings) - 1; k++) {
		const struct v4l2_dv_timings *t = k < n_presets ?
			&v4l2_dv_timings_presets[k] :
			&mst3367_vga_timings[k - n_presets];
		const struct v4l2_bt_timings *bt = &t->bt;
		u32 fw = V4L2_DV_BT_FRAME_WIDTH(bt);
		u32 fh = V4L2_DV_BT_FRAME_HEIGHT(bt);
		u32 t_hfreq, t_vfreq;
		int herr, verr, err;

		if (bt->interlaced ||
		    !v4l2_valid_dv_timings(t, &mst3367_vga_timings_cap,
					   NULL, NULL))
			continue;
		/*
		 * Real cards are a few lines off: an S3 ViRGE in 640x480@60
		 * reads 522 to 523 lines at 31.32 kHz instead of 525 at 31.47.
		 */
		if (abs(vtotal - (int)fh) > max_t(int, 3, fh / 100))
			continue;

		t_hfreq = div_u64(bt->pixelclock, fw);
		herr = abs((int)hfreq - (int)t_hfreq);
		if (herr > t_hfreq / 100)
			continue;

		t_vfreq = DIV_ROUND_CLOSEST_ULL(bt->pixelclock * 10, fw * fh);
		verr = abs(vfreq - (int)t_vfreq);
		if (verr > 5)
			continue;

		err = herr / 10 + verr + 10 * abs(vtotal - (int)fh);
		if (err < best_err) {
			best_err = err;
			best = t;
		}
	}
	return best;
}

static int vga_poll_signal_once(struct mst3367 *mst,
				struct v4l2_dv_timings *timings);

/*
 * The measurement rewrites 0x0e, which vga_write_scaler() set for the
 * current mode: put it back, so a query does not disturb a running capture.
 */
static int vga_poll_signal(struct mst3367 *mst,
			   struct v4l2_dv_timings *timings)
{
	int r0e, ret;

	mst_bank(mst, 0x00);
	r0e = mst3367_read(mst, 0x0e);
	ret = vga_poll_signal_once(mst, timings);
	if (r0e >= 0) {
		mst_bank(mst, 0x00);
		mst3367_write(mst, 0x0e, r0e);
	}
	return ret;
}

static int vga_poll_signal_once(struct mst3367 *mst,
				struct v4l2_dv_timings *timings)
{
	int k, status, hperiod, vtotal, vfreq, interlaced;
	int prev_hperiod = 0, prev_vtotal = 0, stable = 0;
	const struct v4l2_dv_timings *t;
	u32 hfreq;

	for (k = 0; k < 50; k++) {
		mst_bank(mst, 0x00);
		/* restart the measurement */
		mst3367_write(mst, 0x0e, 0x40);

		/* 0x14 bits 7 and 4: H and V sync locked */
		status = mst3367_read(mst, 0x14);
		hperiod = ((mst3367_read(mst, 0x57) & 0x3f) << 8) |
			  mst3367_read(mst, 0x58);
		vtotal = ((mst3367_read(mst, 0x5b) & 0x07) << 8) |
			 mst3367_read(mst, 0x5c);
		interlaced = mst3367_read(mst, 0x5f);
		if (hperiod > 0)
			mst3367_write(mst, 0x11,
				      (hperiod < 0x401 ? 0x400 : hperiod) >> 7);

		if (status < 0 || (status & 0x90) != 0x90 || hperiod <= 0 ||
		    abs(hperiod - prev_hperiod) > 2 || vtotal != prev_vtotal) {
			if (k % 10 == 0)
				dev_dbg(mst->dev,
					"VGA poll[%d]: 0x14=0x%02x hperiod=%d vtotal=%d\n",
					k, status, hperiod, vtotal);
			prev_hperiod = hperiod;
			prev_vtotal = vtotal;
			stable = 0;
			msleep(100);
			continue;
		}
		if (++stable < 3) {
			msleep(100);
			continue;
		}

		hfreq = MST3367_HPERIOD_REF_HZ / hperiod;
		vfreq = mst3367_read_vfreq(mst);
		dev_info(mst->dev,
			 "VGA locked: %u.%02u kHz, %d lines, %d.%d Hz%s\n",
			 hfreq / 1000, hfreq % 1000 / 10, vtotal,
			 vfreq / 10, vfreq % 10,
			 interlaced > 0 && (interlaced & 0x02) ?
			 ", interlaced" : "");
		if (interlaced > 0 && (interlaced & 0x02))
			return -ERANGE;

		t = match_vga_timing(hfreq, vtotal, vfreq);
		if (!t) {
			dev_err(mst->dev, "unsupported VGA timing\n");
			return -ERANGE;
		}
		dev_info(mst->dev, "VGA mode: %ux%u, %u Hz pixel clock\n",
			 t->bt.width, t->bt.height, (u32)t->bt.pixelclock);
		*timings = *t;
		return 0;
	}

	dev_err(mst->dev, "No VGA signal lock after 5s\n");
	return -ENOLINK;
}

/*
 * Sample the source's own pixels: the PLL divider is the line total, the
 * window starts after sync and back porch. Front end values by pixel
 * clock and the RGB gain, clamp and mode values as the vendor driver's
 * VGA setup recorded on the USB3HDCAP (open-usb3hdcap, docs/PROTOCOL.md).
 */
/*
 * By pixel clock: PLL gain, clamp delay, clamp width, sync output width
 * (0x03, 0x05-0x07) and ADC bandwidth (0x1e, 0x1f)
 */
static const struct {
	u32 below_mhz;
	u8 val[6];
} vga_frontend[] = {
	{ 20, { 0x08, 0x08, 0x08, 0x18, 0x44, 0x04 } },
	{ 45, { 0x20, 0x08, 0x08, 0x20, 0x33, 0x03 } },
	{ 105, { 0x58, 0x38, 0x20, 0x30, 0x11, 0x01 } },
	{ U32_MAX, { 0xe8, 0x38, 0x30, 0xa0, 0x00, 0x00 } },
};

/*
 * Sharpness meter (observed behaviour, open-usb3hdcap docs/PROTOCOL.md):
 * 0xe0 = 0x80 starts it, 0x40 latches it, 0xe9[1:0]:0xe8:0xe7:0xe6 is a
 * total that is highest when the samples land in the middle of the
 * source's pixels. 0x1e/0x1f are cleared while measuring.
 */
static u32 mst3367_meter(struct mst3367 *mst, int phase)
{
	int b[4], k;

	mst3367_write(mst, 0x04, (phase & 0x3f) << 2);
	mst3367_write(mst, 0xe0, 0x80);
	msleep(50);
	mst3367_write(mst, 0xe0, 0x40);
	for (k = 0; k < 4; k++) {
		b[k] = mst3367_read(mst, 0xe6 + k);
		if (b[k] < 0)
			return 0;
	}
	return (b[3] & 0x03) << 24 | b[2] << 16 | b[1] << 8 | b[0];
}

/*
 * Find the sampling phase. The meter's level does not mark the right
 * phase on the PEXHDCAP (its peak can sit where samples land on pixel
 * edges), but its steadiness does: where samples land on the edges they
 * flip between neighbouring pixels from frame to frame and the reading
 * jumps. Read it three times at each of 16 phases and take the phase
 * farthest from where it jumps: the one with the least jitter weighted by
 * closeness, squared so the worst phases count most. Too few readings to
 * find a steady run directly, enough to find the unsteady region, whose
 * opposite is the middle of the pixels.
 */
#define MST3367_PHASE_STEPS	16
#define MST3367_PHASE_READS	3

static int mst3367_auto_phase(struct mst3367 *mst)
{
	u32 spread[MST3367_PHASE_STEPS], hi = 0;
	u64 score, best_score = U64_MAX;
	int k, j, r, best = 0, phase;

	mst_bank(mst, 0x00);
	mst3367_write(mst, 0xe0, 0x00);
	for (k = 0; k < MST3367_PHASE_STEPS; k++) {
		u32 lo = U32_MAX, v;

		hi = 0;
		for (r = 0; r < MST3367_PHASE_READS; r++) {
			v = mst3367_meter(mst, k * 64 / MST3367_PHASE_STEPS);
			lo = min(lo, v);
			hi = max(hi, v);
		}
		/* spread in 1/10000 of the reading */
		spread[k] = hi ? div_u64((u64)(hi - lo) * 10000, hi) : 0;
	}
	mst3367_write(mst, 0xe0, 0x00);

	dev_dbg(mst->dev, "phase meter spread (1/10000): %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u\n",
		spread[0], spread[1], spread[2], spread[3], spread[4],
		spread[5], spread[6], spread[7], spread[8], spread[9],
		spread[10], spread[11], spread[12], spread[13], spread[14],
		spread[15]);

	if (!hi) {
		dev_dbg(mst->dev, "auto phase: no picture to judge by, phase 0\n");
		phase = 0;
		goto out;
	}
	for (k = 0; k < MST3367_PHASE_STEPS; k++) {
		score = 0;
		for (j = 0; j < MST3367_PHASE_STEPS; j++) {
			int d = abs(k - j);

			d = min(d, MST3367_PHASE_STEPS - d);
			score += (u64)spread[j] * spread[j] *
				 (MST3367_PHASE_STEPS / 2 - d);
		}
		if (score < best_score) {
			best_score = score;
			best = k;
		}
	}
	phase = best * 64 / MST3367_PHASE_STEPS;
	dev_dbg(mst->dev, "auto phase: %d\n", phase);
out:
	mst3367_write(mst, 0x04, phase << 2);
	return phase;
}

/*
 * Auto position (as the vendor driver's analog mode setup): the chip
 * finds the first and last samples and lines above a brightness threshold.
 * Its start is the picture's start, in the units of the window formula
 * below, when for that axis
 *  - the area has the size of the mode: the picture fills the frame, or
 *  - the area is larger but runs to the last sample or line of the frame,
 *    and starts near where the timings put the picture: a card that is
 *    not black in the blanking after the picture (an S3 ViRGE at 15 and
 *    16 bits per pixel).
 * Otherwise (black at the picture's edge) the start is not known: on an
 * analog signal black picture and blanking look the same. Sets *hstart
 * and *vstart for the axes found and returns them as MST3367_AREA_* bits.
 * Leaves the auto position off.
 */
#define MST3367_AREA_H	BIT(0)
#define MST3367_AREA_V	BIT(1)

static bool mst3367_area_axis(int start, int end, int last, int size,
			      int expected, int porch, int tolerance)
{
	int found = end - start + 1;

	if (abs(found - size) <= tolerance)
		return true;
	return found > size && end >= last &&
	       abs(start - expected) <= porch / 2;
}

static unsigned int mst3367_measure_area(struct mst3367 *mst,
					 const struct v4l2_bt_timings *bt,
					 int *hstart, int *vstart)
{
	int k, hs = 0, prev = 0, he, vs, ve, vtotal;
	unsigned int found = 0;

	mst_bank(mst, 0x00);
	mst3367_write(mst, 0xe2, 0x80);
	mst3367_write(mst, 0xe3, 0x00);
	/* raise the threshold until the start no longer moves */
	for (k = 1; k < 6; k++) {
		mst3367_write(mst, 0xe4, k * 50);
		msleep(50);
		hs = (mst3367_read(mst, 0xf4) & 0x0f) << 8 |
		     mst3367_read(mst, 0xf3);
		if (hs && hs <= prev)
			break;
		prev = hs;
	}
	if (k == 6)
		k = 5;
	mst3367_write(mst, 0xe4, k * 50 - 22);
	msleep(100);
	hs = (mst3367_read(mst, 0xf4) & 0x0f) << 8 | mst3367_read(mst, 0xf3);
	he = (mst3367_read(mst, 0xf6) & 0x0f) << 8 | mst3367_read(mst, 0xf5);
	vs = (mst3367_read(mst, 0xf8) & 0x0f) << 8 | mst3367_read(mst, 0xf7);
	ve = (mst3367_read(mst, 0xfa) & 0x0f) << 8 | mst3367_read(mst, 0xf9);
	vtotal = (mst3367_read(mst, 0x5b) & 0x07) << 8 |
		 mst3367_read(mst, 0x5c);
	mst3367_write(mst, 0xe2, 0x00);

	dev_dbg(mst->dev,
		"VGA area: h %d..%d (%d wide), v %d..%d of %d (%d high), threshold %d; timings: h start %u, v start %u\n",
		hs, he, he - hs, vs, ve, vtotal, ve - vs + 1, k * 50 - 22,
		bt->hsync + bt->hbackporch, bt->vsync + bt->vbackporch);

	/*
	 * The horizontal end is one past the last bright sample (a 640
	 * wide picture gives end - start = 640). The start is 4 samples
	 * and 3 lines before where the window formula puts the picture
	 * (hsync + back porch - 1, vsync + back porch), found with an S3
	 * ViRGE in five modes.
	 */
	if (mst3367_area_axis(hs, he - 1, V4L2_DV_BT_FRAME_WIDTH(bt) - 2,
			      bt->width, bt->hsync + bt->hbackporch - 5,
			      bt->hbackporch, 4)) {
		*hstart = hs + 4;
		found |= MST3367_AREA_H;
	}
	if (vtotal && mst3367_area_axis(vs, ve, vtotal - 1, bt->height,
					bt->vsync + bt->vbackporch - 3,
					bt->vbackporch, 2)) {
		*vstart = vs + 3;
		found |= MST3367_AREA_V;
	}
	return found;
}

static void vga_write_window(struct mst3367 *mst,
			     const struct v4l2_bt_timings *bt,
			     int hstart, int vstart)
{
	hstart = max(hstart - mst->preroll_pixels, 0);
	vstart = max(vstart - mst->preroll_lines, 0);

	mst_bank(mst, 0x00);
	mst3367_write(mst, 0x80, (hstart >> 8) & 0x0f);
	mst3367_write(mst, 0x81, hstart & 0xff);
	mst3367_write(mst, 0x82, (bt->width >> 8) & 0x0f);
	mst3367_write(mst, 0x83, bt->width & 0xff);
	mst3367_write(mst, 0x84, vstart);
	mst3367_write(mst, 0x85, (bt->height >> 8) & 0x0f);
	mst3367_write(mst, 0x86, bt->height & 0xff);
}

static void vga_write_scaler(struct mst3367 *mst,
			     const struct v4l2_dv_timings *t)
{
	const struct v4l2_bt_timings *bt = &t->bt;
	u32 div = V4L2_DV_BT_FRAME_WIDTH(bt) - 1;
	u32 hstart = bt->hsync + bt->hbackporch - 1;
	u32 vstart = bt->vsync + bt->vbackporch;
	u32 mhz = div_u64(bt->pixelclock, 1000000);
	const u8 *fe;
	int r02, r14, k;

	for (k = 0; mhz >= vga_frontend[k].below_mhz; k++)
		;
	fe = vga_frontend[k].val;

	mst_bank(mst, 0x00);
	mst3367_write(mst, 0x12, 0x04);
	mst3367_write(mst, 0x03, fe[0]);
	mst3367_write(mst, 0x05, fe[1]);
	mst3367_write(mst, 0x06, fe[2]);
	mst3367_write(mst, 0x07, fe[3]);

	/* ADC gain, clamp level and offset: the same for R, G and B */
	for (k = 0; k < 3; k++) {
		mst3367_write(mst, 0x08 + k, 0x9e);
		mst3367_write(mst, 0x0b + k, 0x7a);
		mst3367_write(mst, 0x18 + k, 0x00);
		mst3367_write(mst, 0x1b + k, 0x00);
	}

	r02 = mst3367_read(mst, 0x02);
	mst3367_write(mst, 0x01, div >> 4);
	mst3367_write(mst, 0x02, ((div & 0x0f) << 4) | (r02 < 0 ? 0 : r02 & 0x0f));
	mst3367_write(mst, 0x1e, fe[4]);
	mst3367_write(mst, 0x1f, fe[5]);

	vga_write_window(mst, bt, hstart, vstart);

	/*
	 * Output syncs: 0x14 bits 2 and 5 follow the polarity of the input
	 * syncs; 0xb2 bits 0 and 1 invert the output syncs. The vendor
	 * driver sets 0xb2 to the inverse of those bits, so the bridge sees
	 * the same polarity whatever the source sends.
	 */
	r14 = mst3367_read(mst, 0x14);
	if (r14 >= 0)
		mst3367_write(mst, 0xb2, (!(r14 & BIT(2)) ? BIT(0) : 0) |
					 (!(r14 & BIT(5)) ? BIT(1) : 0));
	mst3367_write(mst, 0xb5, 0x00);

	/* RGB clamping */
	mst3367_write(mst, 0x39, 0x00);
	mst3367_write(mst, 0x2c, 0xcc);
	mst3367_write(mst, 0x60, 0x10);
	mst3367_write(mst, 0x0f, 0x08);
	mst3367_write(mst, 0x10, 0xd8);
	mst3367_write(mst, 0x0e, 0x48);
	mst3367_write(mst, 0x54, 0x20);

	/*
	 * Auto position off: with it on, the output timing follows the first
	 * and last bright pixels of the picture instead of the window above,
	 * and the picture moves with its content.
	 */
	mst3367_write(mst, 0xe2, 0x00);

	/* ADC sampling phase, 64 steps across one pixel */
	mst3367_write(mst, 0x04, mst->phase->val << 2);
}

/* Mode change on the analog RGB input: window, then measure and tune */
static void vga_set_mode(struct mst3367 *mst, const struct v4l2_dv_timings *t)
{
	static const char * const how[] = {
		"from the timings", "measured h, timings v",
		"measured v, timings h", "on the measured picture",
	};
	int hs = t->bt.hsync + t->bt.hbackporch - 1;
	int vs = t->bt.vsync + t->bt.vbackporch;
	unsigned int found;

	vga_write_scaler(mst, t);
	msleep(100);
	/* phase first: which sample first crosses the threshold depends on it */
	if (mst->auto_phase->val)
		__v4l2_ctrl_s_ctrl(mst->phase, mst3367_auto_phase(mst));
	found = mst3367_measure_area(mst, &t->bt, &hs, &vs);
	if (found)
		vga_write_window(mst, &t->bt, hs, vs);
	dev_info(mst->dev, "VGA %ux%u: phase %d%s, window %s\n",
		 t->bt.width, t->bt.height, mst->phase->val,
		 mst->auto_phase->val ? " (auto)" : "", how[found]);
}

#define MST3367_CID_ADC_PHASE	(V4L2_CID_USER_BASE | 0xf010)
#define MST3367_CID_AUTO_PHASE	(V4L2_CID_USER_BASE | 0xf011)

static int mst3367_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct mst3367 *mst = container_of(ctrl->handler, struct mst3367,
					   ctrl_handler);

	switch (ctrl->id) {
	case MST3367_CID_AUTO_PHASE:
		return 0;
	case MST3367_CID_ADC_PHASE:
		if (mst->input != MST3367_INPUT_VGA &&
		    mst->input != MST3367_INPUT_COMPONENT)
			return 0;
		mst_bank(mst, 0x00);
		return mst3367_write(mst, 0x04, ctrl->val << 2);
	}
	return -EINVAL;
}

static const struct v4l2_ctrl_ops mst3367_ctrl_ops = {
	.s_ctrl = mst3367_s_ctrl,
};

static const struct v4l2_ctrl_config mst3367_ctrl_phase = {
	.ops = &mst3367_ctrl_ops,
	.id = MST3367_CID_ADC_PHASE,
	.name = "ADC Sampling Phase",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.min = 0, .max = 63, .step = 1, .def = 0,
};

static const struct v4l2_ctrl_config mst3367_ctrl_auto_phase = {
	.ops = &mst3367_ctrl_ops,
	.id = MST3367_CID_AUTO_PHASE,
	.name = "ADC Auto Phase",
	.type = V4L2_CTRL_TYPE_BOOLEAN,
	.min = 0, .max = 1, .step = 1, .def = 1,
};

static int mst3367_s_routing(struct v4l2_subdev *sd, u32 input, u32 output,
			     u32 config)
{
	struct mst3367 *mst = to_mst3367(sd);

	if (input > MST3367_INPUT_NONE)
		return -EINVAL;

	mst->current_bank = -1;
	mst->input = input;
	memset(&mst->timings, 0, sizeof(mst->timings));

	mutex_lock(&mst->avi_lock);
	mst->avi_valid = false;
	mutex_unlock(&mst->avi_lock);

	if (input == MST3367_INPUT_NONE) {
		mst_bank(mst, 0x00);
		mst3367_write(mst, 0x51, 0x80);
		return 0;
	}

	mst3367_config(mst);

	if (input == MST3367_INPUT_COMPONENT) {
		/* RxSwitchSource: 0x21 = component ADC (YPbPr) */
		mst_bank(mst, 0x00);
		mst3367_write(mst, 0x51, 0x21);

		mst3367_adc_config(mst);
	}

	if (input == MST3367_INPUT_VGA) {
		/* RxSwitchSource: 0x01 = ADC, RGB */
		mst_bank(mst, 0x00);
		mst3367_write(mst, 0x51, 0x01);

		mst3367_adc_config(mst);
		/* separate H and V sync instead of sync on green */
		mst3367_rmw(mst, 0x0e, 0xcf, 0x20);
	}

	return 0;
}

static int mst3367_query_dv_timings(struct v4l2_subdev *sd, unsigned int pad,
				    struct v4l2_dv_timings *timings)
{
	struct mst3367 *mst = to_mst3367(sd);
	const struct component_mode *mode;
	int ret;

	switch (mst->input) {
	case MST3367_INPUT_HDMI:
		return hdmi_poll_signal(mst, timings);
	case MST3367_INPUT_COMPONENT:
		ret = component_poll_signal(mst, &mode);
		if (ret < 0)
			return ret;
		*timings = mode->timings;
		return 0;
	case MST3367_INPUT_VGA:
		return vga_poll_signal(mst, timings);
	default:
		return -ENODATA;
	}
}

static int mst3367_s_dv_timings(struct v4l2_subdev *sd, unsigned int pad,
				struct v4l2_dv_timings *timings)
{
	struct mst3367 *mst = to_mst3367(sd);
	const struct component_mode *mode;

	switch (mst->input) {
	case MST3367_INPUT_HDMI:
		if (!v4l2_valid_dv_timings(timings, &mst3367_hdmi_timings_cap,
					   NULL, NULL))
			return -ERANGE;
		if (timings->bt.width & 1)
			return -ERANGE;
		mst->timings = *timings;
		break;
	case MST3367_INPUT_COMPONENT:
		mode = find_component_mode(timings);
		if (!mode)
			return -ERANGE;
		mst->timings = *timings;
		component_write_scaler(mst, mode);
		break;
	case MST3367_INPUT_VGA:
		if (!v4l2_valid_dv_timings(timings, &mst3367_vga_timings_cap,
					   NULL, NULL))
			return -ERANGE;
		mst->timings = *timings;
		v4l2_ctrl_lock(mst->phase);
		vga_set_mode(mst, timings);
		v4l2_ctrl_unlock(mst->phase);
		break;
	default:
		return -ENODATA;
	}

	mst3367_write_csc(mst);
	return 0;
}

static int mst3367_g_dv_timings(struct v4l2_subdev *sd, unsigned int pad,
				struct v4l2_dv_timings *timings)
{
	struct mst3367 *mst = to_mst3367(sd);

	if (!mst->timings.bt.width)
		return -ENODATA;

	*timings = mst->timings;
	return 0;
}

static int mst3367_enum_dv_timings(struct v4l2_subdev *sd,
				   struct v4l2_enum_dv_timings *timings)
{
	switch (timings->pad) {
	case MST3367_PAD_HDMI:
		return v4l2_enum_dv_timings_cap(timings,
						&mst3367_hdmi_timings_cap,
						NULL, NULL);
	case MST3367_PAD_COMPONENT:
		if (timings->index >= ARRAY_SIZE(component_modes))
			return -EINVAL;

		timings->timings = component_modes[timings->index].timings;
		return 0;
	case MST3367_PAD_VGA:
		return v4l2_enum_dv_timings_cap(timings,
						&mst3367_vga_timings_cap,
						NULL, NULL);
	default:
		return -EINVAL;
	}
}

static int mst3367_dv_timings_cap(struct v4l2_subdev *sd,
				  struct v4l2_dv_timings_cap *cap)
{
	unsigned int pad = cap->pad;

	switch (pad) {
	case MST3367_PAD_HDMI:
		*cap = mst3367_hdmi_timings_cap;
		break;
	case MST3367_PAD_COMPONENT:
		*cap = mst3367_component_timings_cap;
		break;
	case MST3367_PAD_VGA:
		*cap = mst3367_vga_timings_cap;
		break;
	default:
		return -EINVAL;
	}

	cap->pad = pad;
	return 0;
}

static int mst3367_enum_mbus_code(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_UYVY8_2X8;
	return 0;
}

static int mst3367_get_fmt(struct v4l2_subdev *sd,
			   struct v4l2_subdev_state *sd_state,
			   struct v4l2_subdev_format *fmt)
{
	struct mst3367 *mst = to_mst3367(sd);
	const struct v4l2_bt_timings *bt = &mst->timings.bt;

	fmt->format.code = MEDIA_BUS_FMT_UYVY8_2X8;
	fmt->format.width = bt->width;
	fmt->format.height = bt->interlaced ? bt->height / 2 : bt->height;
	fmt->format.field = bt->interlaced ?
		V4L2_FIELD_ALTERNATE : V4L2_FIELD_NONE;
	fmt->format.colorspace = mst->bt601 ?
		V4L2_COLORSPACE_SMPTE170M : V4L2_COLORSPACE_REC709;
	fmt->format.ycbcr_enc = mst->bt601 ?
		V4L2_YCBCR_ENC_601 : V4L2_YCBCR_ENC_709;
	fmt->format.quantization = mst->quantization;
	return 0;
}

static const struct v4l2_subdev_video_ops mst3367_video_ops = {
	.s_routing = mst3367_s_routing,
};

static const struct v4l2_subdev_pad_ops mst3367_pad_ops = {
	.enum_mbus_code = mst3367_enum_mbus_code,
	.get_fmt = mst3367_get_fmt,
	.s_dv_timings = mst3367_s_dv_timings,
	.g_dv_timings = mst3367_g_dv_timings,
	.query_dv_timings = mst3367_query_dv_timings,
	.enum_dv_timings = mst3367_enum_dv_timings,
	.dv_timings_cap = mst3367_dv_timings_cap,
};

static const struct v4l2_subdev_ops mst3367_ops = {
	.video = &mst3367_video_ops,
	.pad = &mst3367_pad_ops,
};

static int mst3367_probe(struct i2c_client *client)
{
	struct mst3367_platform_data *pdata = dev_get_platdata(&client->dev);
	struct device *dev = &client->dev;
	struct mst3367 *mst;
	int ret;

	if (!i2c_check_functionality(client->adapter,
				     I2C_FUNC_SMBUS_BYTE_DATA))
		return -EIO;

	mst = devm_kzalloc(dev, sizeof(*mst), GFP_KERNEL);
	if (!mst)
		return -ENOMEM;

	mst->dev = dev;
	mst->client = client;
	mst->input = MST3367_INPUT_NONE;
	mst->hdmi_source = pdata && pdata->hdmi_port_b ? 0x89 : 0x81;
	if (pdata) {
		mst->preroll_pixels = pdata->analog_preroll_pixels;
		mst->preroll_lines = pdata->analog_preroll_lines;
	}
	mst->current_bank = -1;

	ret = devm_mutex_init(dev, &mst->avi_lock);
	if (ret)
		return ret;

	v4l2_i2c_subdev_init(&mst->sd, client, &mst3367_ops);

	v4l2_ctrl_handler_init(&mst->ctrl_handler, 2);
	mst->phase = v4l2_ctrl_new_custom(&mst->ctrl_handler,
					  &mst3367_ctrl_phase, NULL);
	mst->auto_phase = v4l2_ctrl_new_custom(&mst->ctrl_handler,
					       &mst3367_ctrl_auto_phase, NULL);
	if (mst->ctrl_handler.error)
		return mst->ctrl_handler.error;
	mst->sd.ctrl_handler = &mst->ctrl_handler;

	mst->debugfs_dir = debugfs_create_dir(mst->sd.name, v4l2_debugfs_root());
	mst->infoframes = v4l2_debugfs_if_alloc(mst->debugfs_dir,
						V4L2_DEBUGFS_IF_AVI,
						&mst->sd,
						mst3367_debugfs_if_read);

	mst->pads[MST3367_PAD_HDMI].flags = MEDIA_PAD_FL_SINK;
	mst->pads[MST3367_PAD_COMPONENT].flags = MEDIA_PAD_FL_SINK;
	mst->pads[MST3367_PAD_VGA].flags = MEDIA_PAD_FL_SINK;
	mst->pads[MST3367_PAD_SOURCE].flags = MEDIA_PAD_FL_SOURCE;
	mst->sd.entity.function = MEDIA_ENT_F_DV_DECODER;

	return media_entity_pads_init(&mst->sd.entity, MST3367_NUM_PADS,
				      mst->pads);
}

static void mst3367_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct mst3367 *mst = to_mst3367(sd);

	v4l2_debugfs_if_free(mst->infoframes);
	debugfs_remove_recursive(mst->debugfs_dir);
	v4l2_ctrl_handler_free(&mst->ctrl_handler);
	v4l2_device_unregister_subdev(sd);
	media_entity_cleanup(&sd->entity);
}

static const struct i2c_device_id mst3367_id[] = {
	{ .name = "mst3367" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mst3367_id);

static struct i2c_driver mst3367_driver = {
	.driver = {
		.name = "mst3367",
	},
	.probe = mst3367_probe,
	.remove = mst3367_remove,
	.id_table = mst3367_id,
};
module_i2c_driver(mst3367_driver);

MODULE_AUTHOR("Matthew Laux <matthew.laux@gmail.com>");
MODULE_DESCRIPTION("MStar MST3367 HDMI receiver and component ADC driver");
MODULE_LICENSE("GPL");
