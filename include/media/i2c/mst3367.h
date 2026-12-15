/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MStar MST3367 HDMI receiver and component ADC
 */

#ifndef _MEDIA_I2C_MST3367_H_
#define _MEDIA_I2C_MST3367_H_

enum mst3367_pads {
	MST3367_PAD_HDMI,
	MST3367_PAD_COMPONENT,
	MST3367_PAD_VGA,
	MST3367_PAD_SOURCE,
	MST3367_NUM_PADS,
};

/* Inputs for the s_routing video op */
#define MST3367_INPUT_HDMI	MST3367_PAD_HDMI
#define MST3367_INPUT_COMPONENT	MST3367_PAD_COMPONENT
#define MST3367_INPUT_VGA	MST3367_PAD_VGA
#define MST3367_INPUT_NONE	MST3367_NUM_PADS

/*
 * Notification sent with v4l2_subdev_notify() before the receiver changes its
 * hotplug detect output, for bridge devices to use. The argument is a bool *
 */
#define MST3367_HOTPLUG		1

/**
 * struct mst3367_platform_data - MST3367 board configuration
 * @hdmi_port_b: the HDMI input is wired to TMDS port B instead of port A
 * @analog_preroll_pixels: on the analog inputs, open the output window this
 *	many samples before the picture, for a bridge that skips them
 * @analog_preroll_lines: the same in lines
 */
struct mst3367_platform_data {
	bool hdmi_port_b;
	u8 analog_preroll_pixels;
	u8 analog_preroll_lines;
};

#endif
