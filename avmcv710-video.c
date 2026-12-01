// SPDX-License-Identifier: GPL-2.0-only
/*
 * Source-paced V4L2 capture. The FPGA cannot scale, so the driver advertises
 * the detected HDMI raster and delivers it only to a matching vb2 queue.
 * When the input changes, clients can use SOURCE_CHANGE to renegotiate.
 */
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/usb.h>
#include <media/v4l2-dev.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-v4l2.h>
#include <media/videobuf2-vmalloc.h>

#include "avmcv710.h"

static inline struct avmcv710_buffer *to_avm_buffer(struct vb2_buffer *vb)
{
	return container_of(to_vb2_v4l2_buffer(vb), struct avmcv710_buffer, vb);
}

/*
 * Source-paced capture: the geometry is whatever the HDMI source locks.  The
 * FPGA passes the raster through and cannot scale, so a requested size can
 * never be honoured and every format ioctl reports the live geometry
 * (avmcv710_pixfmt()).  enum_framesizes() therefore advertises that one live size.
 *
 * The frame rate is different: the CVX8897 between the receiver and the
 * capture path can halve it in hardware (the vendor's [60p]/[30p]/[50p]/[25p]
 * "Video Input Frame Rate" selector).  enum_frameintervals() therefore offers
 * only {native, native/2} - and the half only when that converter is enabled
 * (avmcv710-cvx8897.c), which S_PARM then programs; otherwise the source paces
 * the cadence and only the measured rate is honest.
 */

/* ------------------------------------------------------------------ */
/* v4l2 ioctls                                                         */

static int avmcv710_querycap(struct file *file, void *fh,
			struct v4l2_capability *cap)
{
	struct avmcv710_device *dev = video_drvdata(file);

	strscpy(cap->driver, "avmcv710", sizeof(cap->driver));
	strscpy(cap->card, "AVerMedia ExtremeCap U3 (CV710)",
		sizeof(cap->card));
	usb_make_path(dev->udev, cap->bus_info, sizeof(cap->bus_info));
	/* NOTE: V4L2_CAP_TIMEPERFRAME must NOT appear here - it aliases
	 * V4L2_CAP_VIDEO_CAPTURE_MPLANE (both are 0x1000) and would make
	 * tools probe a Multiplanar queue we do not provide.
	 */
	cap->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING |
			   V4L2_CAP_READWRITE;
	cap->capabilities = cap->device_caps | V4L2_CAP_DEVICE_CAPS;
	return 0;
}

static int avmcv710_enum_fmt(struct file *file, void *fh,
			struct v4l2_fmtdesc *f)
{
	if (f->index != 0)
		return -EINVAL;
	f->pixelformat = V4L2_PIX_FMT_YUYV;
	return 0;
}

/* Last detected raster, retained across STREAMOFF for renegotiation. */
static void avmcv710_live_geometry(struct avmcv710_device *dev, u32 *w, u32 *h,
				  bool *interlaced)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->sig_lock, flags);
	*w = dev->source_w;
	*h = dev->source_h;
	if (interlaced)
		*interlaced = dev->source_interlaced;
	spin_unlock_irqrestore(&dev->sig_lock, flags);
}

static void avmcv710_geom_pixfmt(struct v4l2_pix_format *pix, u32 w, u32 h, u8 cs,
				  bool interlaced)
{
	pix->width = w;
	pix->height = h;
	pix->pixelformat = V4L2_PIX_FMT_YUYV;
	pix->field = interlaced ? V4L2_FIELD_INTERLACED : V4L2_FIELD_NONE;
	pix->bytesperline = w * 2;
	pix->sizeimage = w * h * 2;
	pix->colorspace = V4L2_COLORSPACE_SMPTE170M;
	/*
	 * Declare the colorimetry the FPGA passes through.  HDMI YCbCr is
	 * limited range; BT.601 for SD, BT.709 for HD.
	 * If ADV7604 reported full-range (HDMI 0x53 codes 1=RGB full,
	 * 6=YCbCr601 full, 7=YCbCr709 full), declare full range so OBS
	 * does not clip whites or crush blacks.
	 */
	if (cs == 1 || cs == 6 || cs == 7)
		pix->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	else
		pix->quantization = V4L2_QUANTIZATION_LIM_RANGE;

	if (h > 576) {
		pix->colorspace = V4L2_COLORSPACE_REC709;
		pix->ycbcr_enc = V4L2_YCBCR_ENC_709;
		pix->xfer_func = V4L2_XFER_FUNC_709;
	} else {
		pix->ycbcr_enc = V4L2_YCBCR_ENC_601;
		pix->xfer_func = V4L2_XFER_FUNC_DEFAULT;
	}
	pix->priv = 0;
}

static void avmcv710_live_format(struct avmcv710_device *dev,
				 struct v4l2_pix_format *pix)
{
	unsigned long flags;
	u32 w, h;
	u8 cs;
	bool interlaced;

	spin_lock_irqsave(&dev->sig_lock, flags);
	w = dev->source_w;
	h = dev->source_h;
	interlaced = dev->source_interlaced;
	cs = dev->sig.valid ? dev->sig.colorspace : 0xff;
	spin_unlock_irqrestore(&dev->sig_lock, flags);

	avmcv710_geom_pixfmt(pix, w, h, cs, interlaced);
}

static int avmcv710_g_fmt(struct file *file, void *fh, struct v4l2_format *f)
{
	struct avmcv710_device *dev = video_drvdata(file);

	if (f->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	/* Keep the negotiated layout unchanged until all buffers are freed. */
	if (!vb2_is_busy(&dev->q))
		avmcv710_live_format(dev, &dev->fmt);
	f->fmt.pix = dev->fmt;
	return 0;
}

static int avmcv710_try_fmt(struct file *file, void *fh, struct v4l2_format *f)
{
	struct avmcv710_device *dev = video_drvdata(file);

	if (f->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	avmcv710_live_format(dev, &f->fmt.pix);
	return 0;
}

static int avmcv710_s_fmt(struct file *file, void *fh, struct v4l2_format *f)
{
	struct avmcv710_device *dev = video_drvdata(file);
	int ret;

	if (vb2_is_busy(&dev->q))
		return -EBUSY;

	ret = avmcv710_try_fmt(file, fh, f);
	if (!ret)
		dev->fmt = f->fmt.pix;
	return ret;
}

/* Single HDMI input. */
static int avmcv710_enum_input(struct file *file, void *fh,
			  struct v4l2_input *inp)
{
	if (inp->index != 0)
		return -EINVAL;
	memset(inp, 0, sizeof(*inp));
	strscpy(inp->name, "HDMI", sizeof(inp->name));
	inp->type = V4L2_INPUT_TYPE_CAMERA;
	return 0;
}

static int avmcv710_g_input(struct file *file, void *fh, unsigned int *index)
{
	*index = 0;
	return 0;
}

static int avmcv710_s_input(struct file *file, void *fh, unsigned int index)
{
	return index == 0 ? 0 : -EINVAL;
}

static int avmcv710_enum_framesizes(struct file *file, void *fh,
			       struct v4l2_frmsizeenum *fsize)
{
	struct avmcv710_device *dev = video_drvdata(file);
	u32 live_w, live_h;

	if (fsize->pixel_format != V4L2_PIX_FMT_YUYV)
		return -EINVAL;

	/* The FPGA cannot scale.  Advertising other resolutions invites the
	 * consumer to negotiate a buffer geometry the parser can never fill,
	 * which used to leave OBS showing only the standby overlay.
	 */
	if (fsize->index != 0)
		return -EINVAL;

	avmcv710_live_geometry(dev, &live_w, &live_h, NULL);
	fsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	fsize->discrete.width = live_w;
	fsize->discrete.height = live_h;
	return 0;
}

/*
 * Native source cadence.  measured_fps is the *delivered* rate, so while the
 * CVX8897 is halving, the input rate is twice that.  Before the parser locks
 * (or before a first measurement) assume the 1080p60 nominal used elsewhere.
 */
static u32 avmcv710_native_fps(struct avmcv710_device *dev)
{
	u32 fps = READ_ONCE(dev->parser.measured_fps);

	if (!fps || fps > 240)
		return 60;	/* default nominal rate: 60 fps (1080p60) */
	if (READ_ONCE(dev->cvx_prog_half))
		fps *= 2;	/* measured is the half rate; recover the input */
	return fps;
}

/* Measured delivered frame rate once the stream is locked, else nominal 60. */
static void avmcv710_current_interval(struct avmcv710_device *dev,
				 struct v4l2_fract *tpf)
{
	u32 fps = READ_ONCE(dev->parser.measured_fps);

	if (!fps || fps > 240)
		fps = 60;	/* default nominal rate: 60 fps (1080p60) */
	tpf->numerator = 1;
	tpf->denominator = fps;
}

/*
 * Frame-interval menu: only what the hardware can deliver for the live
 * source geometry.  Entry 0 is the native input rate (measured, or the
 * 60 fps nominal before the first lock); entry 1 is that rate halved and
 * is offered only when the CVX8897 has a half-rate table for this mode.
 * The converter covers nothing else (its tables convert 60->30 and
 * 50->25, progressive only), and asking for anything between the two
 * rates (50 on a 60 Hz input, 24 on anything) produced mislabeled
 * cadences or the vendor's 24 fps black screen, so the impossible rates
 * are simply not offered.  A true 24p or 50p input still captures
 * natively: entry 0 follows the source.
 */
static int avmcv710_enum_frameintervals(struct file *file, void *fh,
				   struct v4l2_frmivalenum *fiv)
{
	struct avmcv710_device *dev = video_drvdata(file);
	u32 live_w, live_h, native, half;
	const u8 *table;
	bool interlaced, rgb = false;
	unsigned long flags;

	if (fiv->pixel_format != V4L2_PIX_FMT_YUYV)
		return -EINVAL;

	avmcv710_live_geometry(dev, &live_w, &live_h, &interlaced);
	if (fiv->width != live_w || fiv->height != live_h)
		return -EINVAL;

	native = avmcv710_native_fps(dev);
	half = native / 2;

	spin_lock_irqsave(&dev->sig_lock, flags);
	if (dev->sig.valid)
		rgb = dev->sig.rgb;
	spin_unlock_irqrestore(&dev->sig_lock, flags);

	if (fiv->index == 0) {
		fiv->type = V4L2_FRMIVAL_TYPE_DISCRETE;
		fiv->discrete.numerator = 1;
		fiv->discrete.denominator = native;
		return 0;
	}

	table = avmcv710_cvx8897_enabled() ?
		avmcv710_cvx8897_half_rate(live_w, live_h, native, rgb,
				      interlaced) : NULL;
	if (fiv->index == 1 && table && half) {
		fiv->type = V4L2_FRMIVAL_TYPE_DISCRETE;
		fiv->discrete.numerator = 1;
		fiv->discrete.denominator = half;
		return 0;
	}

	return -EINVAL;
}

static int avmcv710_g_parm(struct file *file, void *fh, struct v4l2_streamparm *p)
{
	struct avmcv710_device *dev = video_drvdata(file);

	if (p->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	p->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	p->parm.capture.readbuffers = 4;
	avmcv710_current_interval(dev, &p->parm.capture.timeperframe);
	return 0;
}

/* A request may schedule conversion; return the currently delivered rate. */
static int avmcv710_s_parm(struct file *file, void *fh, struct v4l2_streamparm *p)
{
	struct avmcv710_device *dev = video_drvdata(file);
	struct v4l2_fract *tpf = &p->parm.capture.timeperframe;
	u32 req_fps = 0;

	if (p->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	if (tpf->numerator && tpf->denominator)
		req_fps = DIV_ROUND_CLOSEST_ULL((u64)tpf->denominator,
					       tpf->numerator);

	avmcv710_cvx8897_request_fps(dev, req_fps);
	return avmcv710_g_parm(file, fh, p);
}

static int avmcv710_log_status(struct file *file, void *fh)
{
	struct avmcv710_device *dev = video_drvdata(file);
	struct avmcv710_parser *p = &dev->parser;
	struct avmcv710_signal sig;
	unsigned long flags;
	u32 live_w, live_h;
	bool interlaced;

	spin_lock_irqsave(&dev->sig_lock, flags);
	sig = dev->sig;
	spin_unlock_irqrestore(&dev->sig_lock, flags);

	avmcv710_live_geometry(dev, &live_w, &live_h, &interlaced);

	dev_info(&dev->udev->dev, "=== avmcv710 status ===\n");
	dev_info(&dev->udev->dev,
		 "  Stream: %s, live=%ux%u%s, qfmt=%ux%u, fps=%u (native=%u)\n",
		 READ_ONCE(dev->streaming) ? "ACTIVE" : "IDLE",
		 live_w, live_h,
		 interlaced ? "i" : "p",
		 READ_ONCE(dev->qfmt_w), READ_ONCE(dev->qfmt_h),
		 READ_ONCE(p->measured_fps), avmcv710_native_fps(dev));
	dev_info(&dev->udev->dev,
		 "  ADV7604: valid=%u tmds=%s %ux%u%s cs=0x%02x (%s) aud_lock=%u rate=%u Hz poll_err=%u\n",
		 sig.valid, sig.tmds_locked ? "LOCKED" : "UNLOCKED",
		 sig.w, sig.h, sig.interlaced ? "i" : "p",
		 sig.colorspace, sig.rgb ? "RGB" : "YCbCr",
		 sig.audio_locked, sig.audio_rate, sig.poll_failures);
	dev_info(&dev->udev->dev,
		 "  CVX8897: enabled=%s half_active=%u req_fps=%u\n",
		 avmcv710_cvx8897_enabled() ? "yes" : "no",
		 READ_ONCE(dev->cvx_prog_half),
		 READ_ONCE(dev->cvx_req_fps));
	dev_info(&dev->udev->dev,
		 "  Parser: valid=%d dropped=%d corrupt=%d padded=%d resync=%d chunks=%lld\n",
		 atomic_read(&p->valid_frames),
		 atomic_read(&p->dropped_frames),
		 atomic_read(&p->corrupt_frames),
		 atomic_read(&p->padded_frames),
		 atomic_read(&p->resync_count),
		 (long long)atomic64_read(&dev->urb_chunks));
	avmcv710_audio_log_status(dev);
	return 0;
}

/* Publish the source raster before notifying clients to renegotiate. */
void avmcv710_source_change(struct avmcv710_device *dev,
			   const struct avmcv710_mode *mode)
{
	static const struct v4l2_event ev = {
		.type = V4L2_EVENT_SOURCE_CHANGE,
		.u.src_change.changes = V4L2_EVENT_SRC_CH_RESOLUTION,
	};
	unsigned long flags;
	bool changed;

	spin_lock_irqsave(&dev->sig_lock, flags);
	changed = dev->source_w != mode->w || dev->source_h != mode->h ||
		  dev->source_interlaced != mode->interlaced;
	dev->source_w = mode->w;
	dev->source_h = mode->h;
	dev->source_interlaced = mode->interlaced;
	if (changed)
		WRITE_ONCE(dev->parser.measured_fps, 0);
	spin_unlock_irqrestore(&dev->sig_lock, flags);

	if (changed)
		v4l2_event_queue(&dev->vdev, &ev);
	avmcv710_cvx8897_kick(dev);
}

static const struct v4l2_file_operations avmcv710_fops = {
	.owner		= THIS_MODULE,
	.open		= v4l2_fh_open,
	/*
	 * vb2_fop_release, NOT v4l2_fh_release: the latter only drops the
	 * event-queue handle, leaving the vb2 queue allocated (q->num_buffers
	 * != 0) and any active stream uncancelled.  The next REQBUFS/S_FMT on
	 * the re-opened node then failed with -EBUSY, so OBS froze on every
	 * resolution/fps change until the device was replugged; a crashed or
	 * killed consumer also kept the FPGA DMA running forever (system-wide
	 * load).  vb2_fop_release frees the buffers and cancels streaming.
	 */
	.release	= vb2_fop_release,
	.read		= vb2_fop_read,
	.poll		= vb2_fop_poll,
	.mmap		= vb2_fop_mmap,
	.unlocked_ioctl	= video_ioctl2,
};

static const struct v4l2_ioctl_ops avmcv710_ioctl_ops = {
	.vidioc_querycap	= avmcv710_querycap,
	.vidioc_enum_fmt_vid_cap = avmcv710_enum_fmt,
	.vidioc_g_fmt_vid_cap	= avmcv710_g_fmt,
	.vidioc_try_fmt_vid_cap = avmcv710_try_fmt,
	.vidioc_s_fmt_vid_cap	= avmcv710_s_fmt,
	.vidioc_enum_input	= avmcv710_enum_input,
	.vidioc_g_input		= avmcv710_g_input,
	.vidioc_s_input		= avmcv710_s_input,
	.vidioc_enum_framesizes	= avmcv710_enum_framesizes,
	.vidioc_enum_frameintervals = avmcv710_enum_frameintervals,
	.vidioc_g_parm		= avmcv710_g_parm,
	.vidioc_s_parm		= avmcv710_s_parm,
	.vidioc_reqbufs		= vb2_ioctl_reqbufs,
	.vidioc_create_bufs	= vb2_ioctl_create_bufs,
	.vidioc_querybuf	= vb2_ioctl_querybuf,
	.vidioc_qbuf		= vb2_ioctl_qbuf,
	.vidioc_dqbuf		= vb2_ioctl_dqbuf,
	.vidioc_streamon	= vb2_ioctl_streamon,
	.vidioc_streamoff	= vb2_ioctl_streamoff,
	.vidioc_log_status	= avmcv710_log_status,
	.vidioc_subscribe_event	= v4l2_src_change_event_subscribe,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

/* ------------------------------------------------------------------ */
/* vb2 queue ops                                                       */

static int avmcv710_queue_setup(struct vb2_queue *q, unsigned int *num_buffers,
			   unsigned int *num_planes, unsigned int sizes[],
			   struct device *alloc_devs[])
{
	if (!*num_buffers)
		*num_buffers = 4;
	if (*num_buffers < 2)
		*num_buffers = 2;
	if (*num_buffers > 32)
		*num_buffers = 32;

	*num_planes = 1;
	sizes[0] = AVMCV710_FRAME_BPF;	/* always max-sized, never overflows */
	return 0;
}

static void avmcv710_buf_queue(struct vb2_buffer *vb)
{
	struct avmcv710_device *dev = vb2_get_drv_priv(vb->vb2_queue);
	struct avmcv710_buffer *buf = to_avm_buffer(vb);
	unsigned long flags;

	spin_lock_irqsave(&dev->urbs_lock, flags);
	list_add_tail(&buf->list, &dev->vb_bufs);
	dev->pending_bufs++;
	spin_unlock_irqrestore(&dev->urbs_lock, flags);
}

int avmcv710_pipeline_start(struct avmcv710_device *dev, bool is_video)
{
	int ret, i = 0;

	/* dev->stream_lock is held by the caller */
	if (dev->disconnected) {
		if (is_video)
			avmcv710_return_buffers(dev, VB2_BUF_STATE_QUEUED);
		return -ENODEV;
	}
	if (is_video)
		WRITE_ONCE(dev->video_streaming, true);
	else
		dev->audio_streaming = true;

	if (dev->streaming)
		return 0;

	avmcv710_parser_reset(dev);

	/*
	 * Publish streaming BEFORE submitting URBs: a URB can complete
	 * before the last submit returns, and the worker must already see
	 * streaming=true or it will skip resubmitting that URB.
	 */
	WRITE_ONCE(dev->streaming, true);

	/* Watchdog baseline: measure a new stream from its start. */
	dev->watch_last_chunks = atomic64_read(&dev->urb_chunks);
	dev->watch_started_j = jiffies;
	dev->watch_silent = false;
	dev_info(&dev->udev->dev,
		 "STREAMON: %ux%u YUYV, cvx=%s req_fps=%u (trigger=%s)\n",
		 dev->fmt.width, dev->fmt.height,
		 avmcv710_cvx8897_enabled() ? "on" : "off",
		 READ_ONCE(dev->cvx_req_fps),
		 is_video ? "video" : "audio");

	/* Drop any error state left from a previous stream. */
	for (i = 0; i < AVMCV710_NUM_URBS; i++) {
		dev->urbs[i].err = false;
		dev->urbs[i].errors = 0;
	}

	/*
	 * Submit the EP 0x83 video URBs *first*, then clean the FX3 DMA
	 * pointer and enable FPGA work mode - the exact order the userspace
	 * start path uses (UsbStream::queueFrameRead: queueAllFrameReads ->
	 * sendResetStreamDma -> setFpgaWork).  Enabling work mode with no
	 * video reader queued leaves the FX3 DMA with nowhere to drain.
	 */
	ret = 0;
	for (i = 0; i < AVMCV710_NUM_URBS; i++) {
		struct urb *urb = dev->urbs[i].urb;

		usb_anchor_urb(urb, &dev->urb_anchor);
		ret = usb_submit_urb(urb, GFP_KERNEL);
		if (ret) {
			usb_unanchor_urb(urb);
			break;
		}
	}
	if (ret)
		goto err;

	/*
	 * Clean the FX3 DMA pointer, then enable FPGA work mode.
	 *
	 * These are EP1 *control* commands, independent of the EP 0x83 video
	 * pipe.  The userspace driver issues the same pair and ignores a
	 * failure - a bulk timeout here is almost always a synchronisation
	 * artifact (the FX3 finishes the command but the completion is lost),
	 * not a dead endpoint.  Retry once, then warn and stream anyway:
	 * aborting the whole STREAMON on a transient control timeout only
	 * produced a black preview plus a vb2 buffer-state warning.
	 */
	ret = avmcv710_reset_stream_dma(dev);
	if (!ret)
		ret = avmcv710_fpga_work_mode(dev, true);
	if (ret) {
		msleep(50);
		ret = avmcv710_reset_stream_dma(dev);
		if (!ret)
			ret = avmcv710_fpga_work_mode(dev, true);
	}
	if (ret)
		dev_warn(&dev->udev->dev,
			 "FPGA/DMA start command failed: %d (streaming anyway)\n",
			 ret);

	/* Now that the FPGA is producing, arm the receiver telemetry poll
	 * (avmcv710-status.c).  Arming here, not in probe, is what keeps
	 * the ADV7604 I2C off the idle link (polling an idle FX3 wedged EP1).
	 */
	avmcv710_status_start(dev);

	dev_dbg(&dev->udev->dev, "streaming: %u URBs submitted\n",
		AVMCV710_NUM_URBS);
	return 0;

err:
	dev_err(&dev->udev->dev, "pipeline start failed: %d (URB %d)\n",
		ret, i);
	/* Symmetric with stop_streaming: no URBs may outlive this fail. */
	WRITE_ONCE(dev->streaming, false);
	avmcv710_cvx8897_stop(dev);
	usb_kill_anchored_urbs(&dev->urb_anchor);
	flush_workqueue(dev->wq);
	/* A worker that had already passed its resubmit check can anchor a
	 * URB after the first kill; disarm that straggler too.
	 */
	usb_kill_anchored_urbs(&dev->urb_anchor);
	if (is_video)
		avmcv710_return_buffers(dev, VB2_BUF_STATE_QUEUED);
	avmcv710_fpga_work_mode(dev, false);
	if (is_video)
		WRITE_ONCE(dev->video_streaming, false);
	else
		dev->audio_streaming = false;
	return ret;
}

void avmcv710_pipeline_stop(struct avmcv710_device *dev, bool is_video)
{
	unsigned long flags;

	/* dev->stream_lock is held by the caller */
	if (is_video) {
		WRITE_ONCE(dev->video_streaming, false);
		avmcv710_return_buffers(dev, VB2_BUF_STATE_ERROR);
	} else {
		dev->audio_streaming = false;
	}

	/* A vb2 buffer can be popped from vb_bufs and then copied by a
	 * parser/status worker for several milliseconds.  Wait for those
	 * deliveries before returning, even when audio keeps the hardware
	 * running: vb2 reclaims still-active buffers after stop_streaming()
	 * returns and could otherwise free memory under the memcpy.
	 */
	if (is_video)
		flush_workqueue(dev->wq);

	/* Keep hardware pipeline streaming if another consumer is still active */
	if (dev->video_streaming || dev->audio_streaming) {
		/* The standby pump can also hold a video buffer during teardown. */
		if (is_video) {
			avmcv710_status_stop(dev);
			avmcv710_status_resume(dev);
		}
		return;
	}

	if (!dev->streaming)
		return;

	WRITE_ONCE(dev->streaming, false);

	/* Cancel the receiver telemetry poll and CVX8897 worker first: both
	 * stop as soon as streaming clears, and this waits out any in-flight
	 * EP1 I2C transaction before we park the FPGA below.
	 */
	avmcv710_status_stop(dev);
	avmcv710_cvx8897_stop(dev);

	/*
	 * Park the FPGA (stop it producing frames) and reset the FX3 DMA
	 * *before* cancelling the EP 0x83 video URBs, mirroring the userspace
	 * shutdown (UsbStream::shutdownStream performs setFpgaIdle +
	 * sendResetStreamDma while the frame transfers are still active, and
	 * only then cancels them).
	 */
	if (avmcv710_fpga_work_mode(dev, false))
		avmcv710_fpga_work_mode(dev, false);
	avmcv710_reset_stream_dma(dev);

	/* Kill in-flight URBs, then wait for parser work to finish.  ALSA
	 * callbacks no longer call into this function, so the workqueue is
	 * never flushed from one of its own workers.
	 */
	usb_kill_anchored_urbs(&dev->urb_anchor);
	flush_workqueue(dev->wq);

	/*
	 * A worker that passed the streaming check just before the kill can
	 * have re-anchored + resubmitted an URB while usb_kill_anchored_urbs
	 * was draining the anchor, so it escaped the kill.  flush_workqueue
	 * guarantees no further resubmits are possible now, so kill once
	 * more to disarm any straggler - otherwise the next STREAMON would
	 * fail with "URB already submitted" and the stream never starts
	 * again (OBS shows a frozen device after a format/resolution switch).
	 */
	usb_kill_anchored_urbs(&dev->urb_anchor);

	/* Drop any chunks the worker queued after the last splice. */
	spin_lock_irqsave(&dev->urbs_lock, flags);
	INIT_LIST_HEAD(&dev->drain_list);
	spin_unlock_irqrestore(&dev->urbs_lock, flags);

	dev_dbg(&dev->udev->dev,
		"stop: valid %d dropped %d corrupt %d padded %d resync %d\n",
		atomic_read(&dev->parser.valid_frames),
		atomic_read(&dev->parser.dropped_frames),
		atomic_read(&dev->parser.corrupt_frames),
		atomic_read(&dev->parser.padded_frames),
		atomic_read(&dev->parser.resync_count));
}

static int avmcv710_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct avmcv710_device *dev = vb2_get_drv_priv(q);
	unsigned long flags;

	spin_lock_irqsave(&dev->urbs_lock, flags);
	dev->qfmt_w = dev->fmt.width;
	dev->qfmt_h = dev->fmt.height;
	spin_unlock_irqrestore(&dev->urbs_lock, flags);

	return avmcv710_pipeline_start(dev, true);
}

static void avmcv710_stop_streaming(struct vb2_queue *q)
{
	struct avmcv710_device *dev = vb2_get_drv_priv(q);

	avmcv710_pipeline_stop(dev, true);
}

static const struct vb2_ops avmcv710_vb2_ops = {
	.queue_setup		= avmcv710_queue_setup,
	.buf_queue		= avmcv710_buf_queue,
	.start_streaming	= avmcv710_start_streaming,
	.stop_streaming		= avmcv710_stop_streaming,
};

/* ------------------------------------------------------------------ */
/* v4l2 device registration                                            */

static void avmcv710_vdev_release(struct video_device *vdev)
{
	struct avmcv710_device *dev = video_get_drvdata(vdev);

	/* Last file handle closed: safe to tear down the whole pipeline. */
	avmcv710_usb_release(dev);
	v4l2_device_unregister(&dev->v4l2_dev);
	kvfree(dev->parser.frame);
	kvfree(dev->parser.weave);
	usb_put_dev(dev->udev);
	kfree(dev);
}

int avmcv710_video_register(struct avmcv710_device *dev)
{
	struct v4l2_device *v4l2_dev = &dev->v4l2_dev;
	struct video_device *vdev = &dev->vdev;
	int ret;

	/* Set the default before publishing either capture node. */
	avmcv710_geom_pixfmt(&dev->fmt, 1920, 1080, 0xFF, false);
	dev->source_w = dev->fmt.width;
	dev->source_h = dev->fmt.height;

	ret = v4l2_device_register(&dev->udev->dev, v4l2_dev);
	if (ret) {
		dev_err(&dev->udev->dev, "v4l2_device_register failed: %d\n",
			ret);
		return ret;
	}

	dev->q.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	dev->q.io_modes = VB2_MMAP | VB2_USERPTR | VB2_READ;
	dev->q.mem_ops = &vb2_vmalloc_memops;
	dev->q.ops = &avmcv710_vb2_ops;
	dev->q.buf_struct_size = sizeof(struct avmcv710_buffer);
	dev->q.drv_priv = dev;
	dev->q.timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	dev->q.lock = &dev->stream_lock;
	ret = vb2_queue_init(&dev->q);
	if (ret) {
		dev_err(&dev->udev->dev, "vb2_queue_init failed: %d\n", ret);
		v4l2_device_unregister(v4l2_dev);
		return ret;
	}

	vdev->release = avmcv710_vdev_release;
	vdev->fops = &avmcv710_fops;
	vdev->ioctl_ops = &avmcv710_ioctl_ops;
	vdev->v4l2_dev = v4l2_dev;
	vdev->queue = &dev->q;
	vdev->lock = &dev->stream_lock;
	vdev->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING |
			    V4L2_CAP_READWRITE;
	strscpy(vdev->name, "AVerMedia ExtremeCap U3 (CV710)",
		sizeof(vdev->name));
	video_set_drvdata(vdev, dev);

	ret = video_register_device(vdev, VFL_TYPE_VIDEO, -1);
	if (ret) {
		dev_err(&dev->udev->dev, "video_register_device failed: %d\n",
			ret);
		vb2_queue_release(&dev->q);
		v4l2_device_unregister(v4l2_dev);
		return ret;
	}
	dev_info(&dev->udev->dev, "registered %s\n",
		 video_device_node_name(vdev));
	return 0;
}
