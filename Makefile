# SPDX-License-Identifier: GPL-2.0
#
# avmcv710 - kernel capture driver for the AVerMedia ExtremeCap U3 (CV710)
#
# In-tree (Linux media tree):
#   drivers/media/usb/avmcv710/Makefile
#
# Out-of-tree build against the running kernel:
#   make -C /lib/modules/$(uname -r)/build M=$(pwd) modules
#   (BSD make will not work; this requires GNU make.)

# Kbuild sets obj and src. DKMS may also set KERNELRELEASE on the wrapper.
avm_src := $(abspath $(if $(obj),$(src),$(CURDIR)))
# DKMS stages the generator inputs inside its source tree.
AVM_INPUTS ?= $(if $(wildcard $(avm_src)/build-inputs),$(avm_src)/build-inputs,$(avm_src)/../cv710userspace)
bmp_dir := $(AVM_INPUTS)/assets
bmp_files := $(addprefix $(bmp_dir)/aver_custom_,$(addsuffix .bmp,no_signal out_of_range hdcp_protection content_protection))
cvx_json := $(AVM_INPUTS)/tools/cvx8897/cvx8897_tables.json
PYTHON3 ?= python3

ifneq ($(obj),)

avmcv710-y := avmcv710-hw.o avmcv710-parser.o avmcv710-usb.o avmcv710-video.o avmcv710-cvx8897.o avmcv710-audio.o avmcv710-status.o

# In-tree: built according to Kconfig.  Out-of-tree (no CONFIG symbol):
# build as a standalone module.
ifdef CONFIG_VIDEO_AVMCV710
obj-$(CONFIG_VIDEO_AVMCV710) += avmcv710.o
else
obj-m += avmcv710.o
endif

ccflags-y += -Wframe-larger-than=2048 -I$(obj)

targets += avmcv710-bmp.h avmcv710-cvx8897.h
clean-files += avmcv710-bmp.h.tmp avmcv710-cvx8897.h.tmp

quiet_cmd_avm_bmp = GEN     $@
      cmd_avm_bmp = $(PYTHON3) "$<" "$(bmp_dir)" "$@.tmp" && mv -f "$@.tmp" "$@"

quiet_cmd_avm_cvx = GEN     $@
      cmd_avm_cvx = $(PYTHON3) "$<" "$(cvx_json)" > "$@.tmp" && mv -f "$@.tmp" "$@"

$(obj)/avmcv710-bmp.h: $(src)/tools/gen_bmp.py $(bmp_files) FORCE
	$(call if_changed,avm_bmp)

$(obj)/avmcv710-cvx8897.h: $(src)/tools/gen_cvx8897.py $(cvx_json) FORCE
	$(call if_changed,avm_cvx)

$(obj)/avmcv710-status.o: $(obj)/avmcv710-bmp.h
$(obj)/avmcv710-cvx8897.o: $(obj)/avmcv710-cvx8897.h

else

# Convenience wrapper for out-of-tree builds:
KDIR ?= $(shell if [ -d "/lib/modules/$$(uname -r)/build" ]; then echo "/lib/modules/$$(uname -r)/build"; else ls -d /lib/modules/*/build 2>/dev/null | sort -V | tail -n 1; fi)
LLVM ?= $(shell grep -q '^CONFIG_CC_IS_CLANG=y' "$(KDIR)/.config" 2>/dev/null && echo 1)
KBUILD_ARGS := $(if $(LLVM),LLVM=$(LLVM))

PKG_NAME := avmcv710
PKG_VER  := 0.1.0
DKMS_DIR := /usr/src/$(PKG_NAME)-$(PKG_VER)

.PHONY: modules clean install dkms-install dkms-remove
modules:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_ARGS) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_ARGS) clean

install: modules
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_ARGS) modules_install

dkms-install: $(bmp_files) $(cvx_json)
	install -d $(DKMS_DIR)
	install -m 0644 Makefile Kconfig dkms.conf *.c avmcv710.h avmcv710-bootstrap.h $(DKMS_DIR)/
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

endif
