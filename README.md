# PEXHDCAP Linux driver (work in progress)

An attempt at a V4L2 driver for the StarTech PEXHDCAP PCIe capture card
(also sold as Micomsoft SC-500N1), with the goal of getting it upstream.

**Status: nothing works yet.** This repository only has the build
scaffolding so far.

## Hardware

| Part | Chip |
|---|---|
| PCIe bridge, DMA | NXP (Philips) SAA7160, PCI ID `1131:7160`, subsystem `7501:12ab` |
| HDMI receiver, ADC for VGA/component | MStar MST3367 |

Inputs: HDMI, DVI-I (digital and analog RGB), component and stereo audio
through a mini-DIN breakout. The receiver's EDID tops out at 1080p30.

## Plan

1. Find out how this board wires the MST3367 to the SAA7160 (video port,
   GPIOs, I2C addresses), from the Windows driver and by trying registers
   on the card. Tracing the Windows driver in a VM is the fallback.
2. A small, video-only SAA7160 bridge driver.
3. VGA (analog RGB) input for the upstream `mst3367` subdevice driver,
   which so far does HDMI and component only.

## Layout and build

The tree mirrors where the files would go in the kernel
(`drivers/media/pci/saa7160/`, `drivers/media/i2c/`), and `Kbuild`
stands in for Kconfig. Build against the running kernel or another tree:

    make
    make KDIR=/path/to/linux

The kernel headers must be installed (`linux-headers-$(uname -r)` on
Debian/Ubuntu). DKMS support will follow once there is a module to build.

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
