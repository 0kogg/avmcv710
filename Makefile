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
