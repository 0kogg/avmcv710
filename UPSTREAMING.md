# Upstream readiness

Fedora Linux 7.3.6 passed a standalone module build and an isolated DKMS
build and install. On a CV710 bench setup, ALSA-only, video-only, and dual
client sessions returned the device to idle after the last close. A 48 kHz
tone and silent capture both ran at the correct audio pace. An event-aware
V4L2 client recovered from 1080p60 to 720p60 and back, and capture resumed
after HDMI signal loss. OBS rendered 1080p60 with source buffering on and off.

## Completed in the upstream pass

1. **Namespace.** All public symbols use `avmcv710_*`/`AVMCV710_*`. The
   sysfs parameter names stay `avm_audio*` via `module_param_named()`.
2. **Makefile split.** `Makefile` is the minimal in-tree Kbuild fragment;
   out-of-tree/DKMS convenience targets live in `GNUmakefile`, which GNU
   make prefers for local builds.
3. **MAINTAINERS and docs.** Added `MAINTAINERS` and
   `Documentation/admin-guide/media/avmcv710.rst`.
4. **ALSA boundary.** Period notifications run independently of USB parsing.
   `.hw_free` drains notifications outside the PCM stream mutex, and the
   last capture client stopping releases the shared USB pipeline.
5. **Endianness.** Kconfig restricts the driver to little-endian hosts.
6. **Generated headers.** Checked in so no Python is needed at build time.

## Still required before a v4l2 patch series can be accepted

- **Generated headers.** Already carry SPDX and provenance comments; pin the
  generator tool versions when preparing the final patch series.
- **Hardware matrix.** Interlaced, 4K out-of-range and rates above 48 kHz
  still need bench verification.
- **Reviewer follow-ups.** Upstream may still ask for a single unified
  stop/start boundary instead of the double-URB-kill approach, and for
  kernel-doc on the public ops.
