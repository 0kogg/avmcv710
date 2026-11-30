# SPDX-License-Identifier: GPL-2.0
#
# Out-of-tree convenience wrapper.  GNU make prefers GNUmakefile over
# Makefile, so `make`, DKMS and fix-driver.sh keep working while Makefile
# stays minimal enough to be dropped into drivers/media/usb/avmcv710/.

KDIR ?= $(shell if [ -d "/lib/modules/$$(uname -r)/build" ]; then echo "/lib/modules/$$(uname -r)/build"; else ls -d /lib/modules/*/build 2>/dev/null | sort -V | tail -n 1; fi)
LLVM ?= $(shell grep -q '^CONFIG_CC_IS_CLANG=y' "$(KDIR)/.config" 2>/dev/null && echo 1)
KBUILD_ARGS := $(if $(LLVM),LLVM=$(LLVM))

PKG_NAME := avmcv710
PKG_VER  := 0.1.0
DKMS_DIR := /usr/src/$(PKG_NAME)-$(PKG_VER)

avmcv710_src := $(CURDIR)
avmcv710_inputs ?= $(if $(wildcard $(avmcv710_src)/build-inputs),$(avmcv710_src)/build-inputs,$(avmcv710_src)/../cv710userspace)
bmp_dir := $(avmcv710_inputs)/assets
bmp_files := $(addprefix $(bmp_dir)/aver_custom_,$(addsuffix .bmp,no_signal out_of_range hdcp_protection content_protection))
cvx_json := $(avmcv710_inputs)/tools/cvx8897/cvx8897_tables.json

.PHONY: modules clean install dkms-install dkms-remove
modules:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_ARGS) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_ARGS) clean

install: modules
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_ARGS) modules_install

dkms-install: $(bmp_files) $(cvx_json)
	install -d $(DKMS_DIR)
	install -m 0644 Makefile GNUmakefile Kconfig dkms.conf *.c avmcv710.h avmcv710-bootstrap.h avmcv710-bmp.h avmcv710-cvx8897.h $(DKMS_DIR)/
	install -d $(DKMS_DIR)/tools $(DKMS_DIR)/build-inputs/assets $(DKMS_DIR)/build-inputs/tools/cvx8897
	install -m 0644 tools/gen_bmp.py tools/gen_cvx8897.py $(DKMS_DIR)/tools/
	install -m 0644 $(bmp_files) $(DKMS_DIR)/build-inputs/assets/
	install -m 0644 $(cvx_json) $(DKMS_DIR)/build-inputs/tools/cvx8897/
	dkms remove -m $(PKG_NAME) -v $(PKG_VER) --all 2>/dev/null || true
	dkms add -m $(PKG_NAME) -v $(PKG_VER)
	dkms build -m $(PKG_NAME) -v $(PKG_VER)
	dkms install -m $(PKG_NAME) -v $(PKG_VER) --force

dkms-remove:
	dkms remove -m $(PKG_NAME) -v $(PKG_VER) --all 2>/dev/null || true
	rm -rf $(DKMS_DIR)
