# SPDX-License-Identifier: GPL-2.0

avmcv710-y := avmcv710-hw.o avmcv710-parser.o avmcv710-usb.o \
	      avmcv710-video.o avmcv710-cvx8897.o avmcv710-audio.o \
	      avmcv710-status.o

# In-tree CONFIG is set; out-of-tree builds need an explicit obj-m.
ifeq ($(CONFIG_VIDEO_AVMCV710),)
obj-m += avmcv710.o
else
obj-$(CONFIG_VIDEO_AVMCV710) += avmcv710.o
endif

ccflags-y += -Wframe-larger-than=2048 -I$(obj)

# The generated headers are checked in.  When the companion checkout (or a
# DKMS-staged copy of it) is available, Kbuild can regenerate them.
avmcv710_inputs ?= $(if $(wildcard $(src)/build-inputs),$(src)/build-inputs,$(abspath $(src)/../cv710userspace))
bmp_dir := $(avmcv710_inputs)/assets
bmp_files := $(addprefix $(bmp_dir)/aver_custom_,$(addsuffix .bmp,no_signal out_of_range hdcp_protection content_protection))
cvx_json := $(avmcv710_inputs)/tools/cvx8897/cvx8897_tables.json
PYTHON3 ?= python3

ifneq ($(wildcard $(bmp_files) $(cvx_json)),)

targets += avmcv710-bmp.h avmcv710-cvx8897.h
clean-files += avmcv710-bmp.h.tmp avmcv710-cvx8897.h.tmp

quiet_cmd_avmcv710_bmp = GEN     $@
      cmd_avmcv710_bmp = $(PYTHON3) "$<" "$(bmp_dir)" "$@.tmp" && mv -f "$@.tmp" "$@"

quiet_cmd_avmcv710_cvx = GEN     $@
      cmd_avmcv710_cvx = $(PYTHON3) "$<" "$(cvx_json)" > "$@.tmp" && mv -f "$@.tmp" "$@"

$(obj)/avmcv710-bmp.h: $(src)/tools/gen_bmp.py $(bmp_files) FORCE
	$(call if_changed,avmcv710_bmp)

$(obj)/avmcv710-cvx8897.h: $(src)/tools/gen_cvx8897.py $(cvx_json) FORCE
	$(call if_changed,avmcv710_cvx)

$(obj)/avmcv710-status.o: $(obj)/avmcv710-bmp.h
$(obj)/avmcv710-cvx8897.o: $(obj)/avmcv710-cvx8897.h

endif
