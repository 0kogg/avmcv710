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

``cvx8897`` (int, default 0)
	Enable the CVX8897 hardware frame-rate converter. When enabled, a
	request for roughly half the source rate through ``VIDIOC_S_PARM``
	engages it. Off by default so the full source rate is always available.

``avm_audio`` (bool, default 1)
	Register the ALSA capture PCM. Set to 0 for video-only operation.

``avm_audio_index``, ``avm_audio_id``
	ALSA card index and id.

``auto_reset`` (bool, default 0)
	Allow the STREAMON watchdog to queue a USB interface reset when the
	FPGA stops producing data after a warm module reload.

Known limitations
=================

- The FPGA cannot scale. When the consumer requests a geometry other than
  the live raster, the driver shows the vendor's "out of range" overlay
  instead of scaling frames.
- Frame-rate conversion relies on pre-generated CVX8897 tables; only the
  modes in those tables are available.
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
