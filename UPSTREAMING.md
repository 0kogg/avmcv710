# Upstream readiness

Status as of 2026-11-30: the driver builds cleanly against Linux 7.3.6,
`checkpatch.pl --no-tree --no-signoff -f` reports **0 errors, 0 warnings** on
all tracked C sources, `avmcv710.h`, `Kconfig` and `Makefile`, and both
in-tree and out-of-tree builds succeed. A module built from this tree was
loaded on real hardware and a 3 s ALSA capture completed without wedging
the kernel.

## Completed in the upstream pass

1. **Namespace.** All public symbols use `avmcv710_*`/`AVMCV710_*`. The
   sysfs parameter names stay `avm_audio*` via `module_param_named()`.
2. **Makefile split.** `Makefile` is the minimal in-tree Kbuild fragment;
   out-of-tree/DKMS convenience targets live in `GNUmakefile`, which GNU
   make prefers for local builds.
3. **MAINTAINERS and docs.** Added `MAINTAINERS` and
   `Documentation/admin-guide/media/avmcv710.rst`.
4. **ALSA boundary.** Added `.sync_stop` and an in-flight notification
   counter drained in `.hw_free`, outside the PCM stream mutex.
5. **Endianness.** Kconfig restricts the driver to little-endian hosts.
6. **Generated headers.** Checked in so no Python is needed at build time.

## Still required before a v4l2 patch series can be accepted

- **Generated headers.** Already carry SPDX and provenance comments; pin the
  generator tool versions when preparing the final patch series.
- **Hardware matrix.** Results are from one 1080p60 source; interlaced,
  720p, 4K out-of-range and >48 kHz audio remain untested here.
- **Reviewer follow-ups.** Upstream may still ask for a single unified
  stop/start boundary instead of the double-URB-kill approach, and for
  kernel-doc on the public ops.

This tree is checkpatch-clean, builds both in-tree and out-of-tree, and was
smoke-tested on real hardware.
