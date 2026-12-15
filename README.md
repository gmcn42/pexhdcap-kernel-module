# PEXHDCAP Linux driver (work in progress)

An attempt at a V4L2 driver for the StarTech PEXHDCAP PCIe capture card
(also sold as Micomsoft SC-500N1), with the goal of getting it upstream.

**Status: HDMI and VGA capture work** (progressive modes, YUYV,
v4l2-compliance clean). HDMI is tested from 640x400@70 to 1920x1080p30. On the
analog (VGA) input the DMT and IBM VGA modes are detected leniently,
and the sampling phase and picture position are found automatically.
Tested from 640x400 to 1024x768@75 with an S3 ViRGE. DVI-D, component,
audio and source change events are not done yet.

## Hardware

| Part | Chip |
|---|---|
| PCIe bridge, DMA | NXP (Philips) SAA7160, PCI ID `1131:7160`, subsystem `7501:12ab` |
| HDMI receiver, ADC for VGA/component | MStar MST3367 |

Inputs: HDMI, DVI-I (digital and analog RGB), component and stereo audio
through a mini-DIN breakout. The receiver's EDID tops out at 1080p30.

## Drivers

- `drivers/media/pci/saa7160/`: video-only bridge driver for the SAA7160
  on this card (clocks, I2C, GPIO, VI0 capture with zero-copy DMA).
- `drivers/media/i2c/mst3367.c`: the MST3367 subdevice driver accepted
  into media.git in November 2026, copied here until it reaches
  distribution kernels, plus small changes for this board as separate
  commits.

## Plan

1. VGA: manual position controls, 640/720 detection for 400-line
   modes. DVI-D input.
2. Source change events, audio.
3. Upstream submission of the `mst3367` changes and the bridge driver.

## Layout and build

The tree mirrors where the files would go in the kernel
(`drivers/media/pci/saa7160/`, `drivers/media/i2c/`), and `Kbuild`
stands in for Kconfig. Build against the running kernel or another tree:

    make
    make KDIR=/path/to/linux

The kernel headers must be installed (`linux-headers-$(uname -r)` on
Debian/Ubuntu). DKMS support will follow.

Load the modules from the build tree (as root; the V4L2 core modules come
from the distribution kernel):

    modprobe -a videodev v4l2-dv-timings videobuf2-v4l2 videobuf2-dma-sg
    insmod drivers/media/i2c/mst3367.ko
    insmod drivers/media/pci/saa7160/saa7160.ko

Then, for example:

    v4l2-ctl -d /dev/videoN --set-dv-bt-timings query
    v4l2-ctl -d /dev/videoN --stream-mmap --stream-count=60 --stream-to=out.yuyv

## Related work

- MST3367 subdevice and USB3HDCAP driver by Matthew Laux, accepted into
  the media tree:
  https://patchwork.linuxtv.org/project/linux-media/list/?series=34795
- SAA7160 V4L2 capture for other boards:
  https://github.com/notsugi/saa716x-capture-linux
- MST3367 VGA programming, user space:
  https://github.com/maslevin/open-usb3hdcap
- SAA716x DVB driver: https://github.com/s-moch/linux-saa716x

## License

GPL-2.0-only (see `COPYING`), unless a file's SPDX line says otherwise.
Code taken from other GPL projects keeps its license, copyright and
author lines.
