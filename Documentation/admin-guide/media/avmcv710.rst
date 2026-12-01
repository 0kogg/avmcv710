========================================
AVerMedia ExtremeCap U3 (CV710) driver
========================================

The ``avmcv710`` driver supports the AVerMedia ExtremeCap U3 (CV710, USB ID
``07ca:0710``). The device is a Cypress FX3 CYUSB3014 microcontroller, an
Analog Devices ADV7604 HDMI receiver and a Lattice ECP3 FPGA. Video and
embedded HDMI audio arrive on one bulk IN endpoint using a vendor-specific
``C0``/``C1`` framing protocol; the FX3 control pipe (bulk endpoint 1) is
used to replay the vendor bring-up sequence at probe time.

The driver exposes a standard V4L2 YUYV capture node and an ALSA capture PCM
named ``AVMCV710``.

Module parameters
=================

``cvx8897`` (int, default 1)
	Enable the CVX8897 hardware frame-rate converter. When enabled, a
	request for roughly half the source rate through ``VIDIOC_S_PARM``
	engages it, and ``VIDIOC_ENUM_FRAMEINTERVALS`` offers the native rate
	plus that half rate when a converter table exists (for example 60/30
	or 50/25). Enabled by default while the converter is validated on
	hardware; set to 0 at load or runtime to keep it in native passthrough.

``avm_audio`` (bool, default 1)
	Register the ALSA capture PCM. Set to 0 for video-only operation.

``avm_audio_index``, ``avm_audio_id``
	ALSA card index and id.

``auto_reset`` (bool, default 0)
	Allow the STREAMON watchdog to queue a USB interface reset when the
	FPGA stops producing data after a warm module reload.

Known limitations
=================

- The FPGA captures the HDMI source raster. A resolution change triggers
  ``V4L2_EVENT_SOURCE_CHANGE``. The application can stop capture, release
  the existing buffers and negotiate the new layout. Until then the
  capture queue retains its format and carries an out-of-range message.
- The driver reports the measured frame cadence once available.
  Half-rate conversion is limited to the modes in the CVX8897 tables.
- HDCP-protected input is out of scope. The driver never authenticates or
  circumvents HDCP; only unencrypted HDMI capture is supported.
- The generated overlay and converter headers are checked in; ``tools/``
  contains the generators and their provenance.
- The parser assumes a little-endian host; the Kconfig entry reflects this.

User space reference
====================

The independent ``cv710userspace`` project documents the wire protocol and
was used as the behavioural reference for framing, mode detection and
audio handling.
