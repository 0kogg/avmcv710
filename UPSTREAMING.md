# Upstream readiness

Status as of 2026-11-30: the driver builds cleanly against Linux 7.3.6 and
`checkpatch.pl --no-tree --no-signoff -f` reports **0 errors, 0 warnings** on
all tracked C sources, `avmcv710.h`, `Kconfig` and `Makefile` (the only
remaining checkpatch notes are for the generated `avmcv710.mod.c`, which is
not tracked). A module built from this tree was loaded on real hardware and
a 3 s ALSA capture completed without wedging the kernel.

## Done

- Generated overlay/CVX headers are checked in; no Python is needed at build
  time (a hard requirement for an in-tree patch).
- SPDX headers, `MODULE_LICENSE`, `MODULE_AUTHOR`, `MODULE_DESCRIPTION`,
  `MODULE_DEVICE_TABLE`, sensible module parameter permissions.
- `Kconfig`: `depends on USB && VIDEO_DEV && SND`, `select SND_PCM`,
  `select VIDEOBUF2_VMALLOC`, proper help text.
- Kbuild rules for the generated headers, DKMS staging kept out of the
  in-tree `obj-*` logic.
- No ALSA callback blocks on the parser workqueue; vb2 deliveries are
  drained before `stop_streaming()` returns.
- Parser bounds, interlaced weave, format locking and watermark checks.

## Still required before a v4l2 patch series can be accepted

1. **Namespace.** Public symbols use `avm_*`; upstream expects an
   `avmcv710_*` prefix. Do a mechanical rename across all files.
2. **Makefile split.** The current `Makefile` mixes the minimal in-tree
   build with out-of-tree/DKMS conveniences. Submit only the minimal
   `avmcv710-y := ...` + `obj-$(CONFIG_VIDEO_AVMCV710) += avmcv710.o`
   version; keep the wrapper as a separate out-of-tree file.
3. **MAINTAINERS and docs.** Add a MAINTAINERS entry and a
   `Documentation/admin-guide/media/avmcv710.rst` (or equivalent) describing
   the device, module parameters and known limitations.
4. **Generated header provenance.** Add a short comment in each checked-in
   generated header naming the generator and input file, and regenerate
   them with the pinned tool versions before submission.
5. **Reviewer-driven ALSA/VB2 work.** The PCM stop path currently gates
   production and lets vb2/disconnect perform the blocking teardown, which
   is safe but may be asked to use `.sync_stop` with a completion-based
   boundary. Likewise, upstream may require explicit boundary handling for
   stop/start instead of the current double-URB-kill approach.
6. **Hardware matrix.** Capture results are from one 1080p60 source;
   interlaced, 720p, 4K out-of-range and >48 kHz audio remain untested here.
7. **Endianness.** Register and parser words assume little-endian; either
   restrict the Kconfig entry to little-endian architectures or convert
   with `le32_to_cpu()`.

Until items 1–4 are addressed this tree is **checkpatch-clean and
hardware-smoke-tested**, but not yet a submittable upstream patch series.
