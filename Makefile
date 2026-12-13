# SPDX-License-Identifier: GPL-2.0-only
#
# Wrapper for building the modules out of tree against an installed
# kernel's build directory. kbuild itself reads ./Kbuild.
#
#   make                       build against the running kernel
#   make KDIR=/path/to/linux   build against another tree
#   make modules_install       install (needs root)

KDIR ?= /lib/modules/$(shell uname -r)/build

ifeq ($(wildcard $(KDIR)/Makefile),)
$(error KDIR=$(KDIR) is not a kernel build directory; install the headers or set KDIR)
endif

KBUILD = $(MAKE) -C $(KDIR) M=$(CURDIR)

all: modules

modules modules_install clean compile_commands.json:
	$(KBUILD) $@

help:
	@echo 'Targets: modules (default), modules_install, clean, compile_commands.json'
	@echo 'Variables: KDIR (default: $(KDIR))'

.PHONY: all modules modules_install clean compile_commands.json help
