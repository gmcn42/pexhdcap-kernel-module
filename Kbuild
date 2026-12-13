# SPDX-License-Identifier: GPL-2.0-only
#
# Out-of-tree stand-in for Kconfig. The directories below mirror where
# the code would live upstream, and their Makefiles are written as they
# would be there, so the files can move into a kernel tree unchanged.
#
# Set a symbol to n on the command line to use the running kernel's own
# module instead, e.g. "make CONFIG_VIDEO_MST3367=n" once mst3367 ships
# in the distribution kernel.

export CONFIG_VIDEO_MST3367 ?= m
export CONFIG_VIDEO_SAA7160 ?= m

# Headers that live under include/ upstream, e.g. <media/i2c/mst3367.h>
subdir-ccflags-y += -I$(src)/include

obj-y += drivers/media/i2c/
# Each further directory is enabled by the commit that adds its code:
# obj-y += drivers/media/pci/saa7160/
