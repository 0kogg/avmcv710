// SPDX-License-Identifier: GPL-2.0-only
/*
 * USB probe / disconnect and URB streaming pipeline.
 *
 * Streaming model:
 *   - STREAMON (avmcv710_start_streaming in video.c) allocates AVMCV710_NUM_URBs URBs,
 *     each with an AVMCV710_CHUNK_BYTES buffer (the FX3 FPGA DMA chunk size),
 *     anchors them, then submits all.  FPGA work mode is armed and FX3
 *     stream DMA reset before the first read so the FIFO starts clean.
 *   - the URB completion callback runs in atomic context: it only chains
 *     the completed avmcv710_urb onto dev->drain_list and schedules the parser
 *     workqueue.  Nothing else happens in interrupt context.
 *   - the workqueue (process context) drains the completed URBs into the
 *     framing parser, then resubmits them.  Resubmission is conditional on
 *     dev->streaming, so stop_streaming() can never race a resubmit.
 *   - stop_streaming() clears streaming, kills every anchored URB
 *     (usb_kill_anchored_urbs), flushes the workqueue, then frees the
 *     buffers.  disconnect() additionally unregisters the v4l2 device.
 */
#include <linux/atomic.h>
#include <linux/highmem.h>
#include <linux/slab.h>
#include <linux/usb.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <media/videobuf2-v4l2.h>

#include "avmcv710.h"

/*
 * Consecutive completion errors after which a single URB is retired from the
 * pool.  Transient bulk errors recover well before this; a persistently
 * failing endpoint stops being resubmitted instead of spinning the worker.
 */
#define AVMCV710_URB_MAX_ERRORS	8

/*
 * The FX3 occasionally answers an EP1 read short/-EAGAIN in the first
 * milliseconds after enumeration; replaying the whole (idempotent) bootstrap is
 * the userspace driver's recovery, so allow a few attempts.
 */
#define AVMCV710_BOOT_ATTEMPTS	3

/* Three extra words let the parser reassemble a split marker in place. */
#define AVMCV710_URB_BUFFER_BYTES (AVMCV710_CHUNK_BYTES + 3 * sizeof(u32))

static void avmcv710_free_urbs(struct avmcv710_device *dev);
static void avmcv710_watchdog(struct work_struct *work);

/*
 * Return every queued-but-unfilled buffer to vb2.
 *
 * The state matters: stop_streaming() and disconnect must hand buffers back
 * as VB2_BUF_STATE_ERROR, but a *failed* start_streaming() must hand them
 * back as VB2_BUF_STATE_QUEUED (see the start_streaming() contract in
 * videobuf2-core.h).  Using ERROR there puts them on q->done_list and trips
 * WARN_ON(!list_empty(&q->done_list)) in vb2_start_streaming().
 */
void avmcv710_return_buffers(struct avmcv710_device *dev, enum vb2_buffer_state state)
{
	struct avmcv710_buffer *buf, *tmp;
	unsigned long flags;
	LIST_HEAD(bufq);

	spin_lock_irqsave(&dev->urbs_lock, flags);
	list_splice_init(&dev->vb_bufs, &bufq);
	dev->pending_bufs = 0;
	spin_unlock_irqrestore(&dev->urbs_lock, flags);

	list_for_each_entry_safe(buf, tmp, &bufq, list) {
		list_del_init(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
}

/* Final teardown - called from the vdev release callback, i.e. only after
 * every open file handle on the video node has been closed.
 */
void avmcv710_usb_release(struct avmcv710_device *dev)
{
	cancel_delayed_work_sync(&dev->watch_work);
	avmcv710_status_fini(dev);
	avmcv710_cvx8897_fini(dev);
	destroy_workqueue(dev->wq);
	avmcv710_free_urbs(dev);
}

/* ------------------------------------------------------------------ */
/* Parser workqueue                                                    */

static void avmcv710_parse_work(struct work_struct *work)
{
	struct avmcv710_device *dev = container_of(work, struct avmcv710_device,
					      parse_work);
	unsigned long flags;
	struct avmcv710_urb *u, *tmp;
	LIST_HEAD(batch);

	spin_lock_irqsave(&dev->urbs_lock, flags);
	list_splice_init(&dev->drain_list, &batch);
	spin_unlock_irqrestore(&dev->urbs_lock, flags);

	if (list_empty(&batch))
		return;

	/*
	 * Feed every completed chunk into the parser while streaming.
	 * No stream_lock here: stop_streaming() (which is called with
	 * q->lock held) flushes this workqueue, so taking the mutex here
	 * would self-deadlock.  Parser state is only written by this
	 * worker and reset by start_streaming() after stop_streaming()
	 * has flushed it - the vb2 queue serializes those transitions.
	 */
	if (READ_ONCE(dev->streaming)) {
		list_for_each_entry(u, &batch, done) {
			u32 words;

			/* an errored URB holds no valid chunk */
			if (u->err)
				continue;
			words = u->urb->actual_length / 4;
			if (words > AVMCV710_CHUNK_WORDS)
				words = AVMCV710_CHUNK_WORDS;
			if (u->sgt.sgl)
				invalidate_kernel_vmap_range(u->parse_buf, words * sizeof(u32));
			avmcv710_parser_feed(dev, (u32 *)u->parse_buf, words);
			/* The parser may move data to prepend a split marker. */
			if (u->sgt.sgl)
				flush_kernel_vmap_range(u->parse_buf, AVMCV710_URB_BUFFER_BYTES);
		}
	}

	/* Resubmit (only while streaming).  Dead URBs just drop here; the
	 * stop path kills whatever is anchored and frees the rest.
	 */
	list_for_each_entry_safe(u, tmp, &batch, done) {
		int ret;

		list_del_init(&u->done);
		if (!READ_ONCE(dev->streaming))
			continue;

		/*
		 * A transient bulk error (overflow, babble, timeout) must not
		 * permanently retire one of the few URBs, but a persistently
		 * failing endpoint must not spin either: keep resubmitting up
		 * to the per-URB retry cap, then leave it out of the pool.
		 */
		if (u->err) {
			if (u->urb->status == -EPIPE) {
				dev_warn_ratelimited(&dev->udev->dev,
					"video endpoint stalled (EPIPE); clearing halt\n");
				usb_clear_halt(dev->udev,
					       usb_rcvbulkpipe(dev->udev, AVMCV710_EP_VIDEO_IN));
			} else if (u->errors < 3) {
				dev_warn_ratelimited(&dev->udev->dev,
					"video URB status %d (error %u)\n",
					u->urb->status, u->errors + 1);
			}
			if (++u->errors > AVMCV710_URB_MAX_ERRORS) {
				dev_warn_ratelimited(&dev->udev->dev,
					"bulk URB failing repeatedly; retiring one URB\n");
				continue;
			}
		} else {
			u->errors = 0;
		}
		u->err = false;

		usb_anchor_urb(u->urb, &dev->urb_anchor);
		ret = usb_submit_urb(u->urb, GFP_KERNEL);
		if (ret == -EPIPE) {
			usb_clear_halt(dev->udev,
				       usb_rcvbulkpipe(dev->udev, AVMCV710_EP_VIDEO_IN));
			ret = usb_submit_urb(u->urb, GFP_KERNEL);
		}
		if (ret) {
			/* endpoint halted / disconnect: leave it unanchored
			 * and unarmed; the pipeline simply goes quiet and
			 * stop_streaming() reclaims the buffer.
			 */
			usb_unanchor_urb(u->urb);
		}
	}
}

/* URB completion - atomic context only: chain + kick the worker.  Every
 * completion is chained, errors included: the worker decides whether to
 * parse (clean chunks only) and to resubmit (while streaming, up to a retry
 * cap).  A single transient bulk error must not silently shrink the URB
 * pool until the stream dies.
 */
static void avmcv710_urb_complete(struct urb *urb)
{
	struct avmcv710_urb *u = urb->context;
	struct avmcv710_device *dev = u->dev;
	unsigned long flags;

	/* A completed EP 0x83 chunk means the FPGA produced data (even an
	 * errored completion broke the silence - the watchdog keys off
	 * completions, not successful payloads).
	 */
	atomic64_inc(&dev->urb_chunks);

	u->err = urb->status != 0;

	spin_lock_irqsave(&dev->urbs_lock, flags);
	list_add_tail(&u->done, &dev->drain_list);
	spin_unlock_irqrestore(&dev->urbs_lock, flags);
	queue_work(dev->wq, &dev->parse_work);
}

/* ------------------------------------------------------------------ */
/* probe / disconnect                                                  */

static int avmcv710_init_sg(struct avmcv710_urb *u, unsigned int nents)
{
	struct scatterlist *sg;
	unsigned int i;
	int ret;

	u->parse_buf = vmalloc(AVMCV710_URB_BUFFER_BYTES);
	if (!u->parse_buf)
		return -ENOMEM;

	ret = sg_alloc_table(&u->sgt, nents, GFP_KERNEL);
	if (ret) {
		vfree(u->parse_buf);
		u->parse_buf = NULL;
		return ret;
	}

	for_each_sg(u->sgt.sgl, sg, nents, i) {
		unsigned int offset = i * PAGE_SIZE;
		unsigned int len = min_t(unsigned int, PAGE_SIZE,
					 AVMCV710_CHUNK_BYTES - offset);

		sg_set_page(sg, vmalloc_to_page(u->parse_buf + offset), len, 0);
	}
	flush_kernel_vmap_range(u->parse_buf, AVMCV710_URB_BUFFER_BYTES);
	u->urb->sg = u->sgt.sgl;
	u->urb->num_sgs = nents;
	return 0;
}

static int avmcv710_init_urbs(struct avmcv710_device *dev)
{
	unsigned int pipe = usb_rcvbulkpipe(dev->udev, AVMCV710_EP_VIDEO_IN);
	unsigned int nents = DIV_ROUND_UP(AVMCV710_CHUNK_BYTES, PAGE_SIZE);
	unsigned int maxpacket = usb_maxpacket(dev->udev, pipe);
	bool use_sg = dev->udev->bus->sg_tablesize >= nents &&
		      (usb_device_no_sg_constraint(dev->udev) ||
		       (maxpacket && PAGE_SIZE % maxpacket == 0));
	int i, ret = -ENOMEM;

	for (i = 0; i < AVMCV710_NUM_URBS; i++) {
		struct avmcv710_urb *u = &dev->urbs[i];

		u->dev = dev;
		INIT_LIST_HEAD(&u->done);
		u->urb = usb_alloc_urb(0, GFP_KERNEL);
		if (!u->urb) {
			ret = -ENOMEM;
			goto fail;
		}

		if (use_sg) {
			/* DMA maps the page list while the parser uses the
			 * contiguous virtual view of the same data.
			 */
			ret = avmcv710_init_sg(u, nents);
			if (ret)
				goto fail;
		} else {
			u->parse_buf = usb_alloc_coherent(dev->udev,
						AVMCV710_URB_BUFFER_BYTES, GFP_KERNEL,
						&u->urb->transfer_dma);
			if (!u->parse_buf)
				goto fail;
			u->urb->transfer_flags |= URB_NO_TRANSFER_DMA_MAP;
		}

		usb_fill_bulk_urb(u->urb, dev->udev, pipe,
				  use_sg ? NULL : u->parse_buf, AVMCV710_CHUNK_BYTES,
				  avmcv710_urb_complete, u);
	}
	return 0;

fail:
	avmcv710_free_urbs(dev);
	return ret;
}

static void avmcv710_free_urbs(struct avmcv710_device *dev)
{
	int i;

	for (i = 0; i < AVMCV710_NUM_URBS; i++) {
		struct avmcv710_urb *u = &dev->urbs[i];

		if (u->sgt.sgl) {
			sg_free_table(&u->sgt);
			vfree(u->parse_buf);
		} else if (u->parse_buf) {
			usb_free_coherent(dev->udev, AVMCV710_URB_BUFFER_BYTES,
					  u->parse_buf, u->urb->transfer_dma);
		}
		usb_free_urb(u->urb);
	}
}

static int avmcv710_usb_probe(struct usb_interface *intf,
			 const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(intf);
	struct avmcv710_device *dev;
	unsigned int attempt;
	int ret;

	if (intf->cur_altsetting->desc.bInterfaceNumber != 0)
		return -ENODEV;

	dev = kzalloc_obj(*dev, GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	dev->udev = usb_get_dev(udev);
	dev->intf = intf;
	mutex_init(&dev->stream_lock);
	mutex_init(&dev->ctrl_lock);
	spin_lock_init(&dev->urbs_lock);
	INIT_LIST_HEAD(&dev->drain_list);
	INIT_LIST_HEAD(&dev->vb_bufs);
	init_usb_anchor(&dev->urb_anchor);

	dev->parser.frame = kvzalloc(AVMCV710_FRAME_BPF, GFP_KERNEL);
	dev->parser.weave = kvzalloc(AVMCV710_FRAME_BPF, GFP_KERNEL);
	if (!dev->parser.frame || !dev->parser.weave) {
		ret = -ENOMEM;
		goto err_free;
	}

	ret = avmcv710_init_urbs(dev);
	if (ret)
		goto err_free;

	/* Single-threaded, unbounded: parser runs are serialized and never
	 * block a CPU-bound worker pool; explicit flags keep newer kernels
	 * from warning about an ambiguous per-cpu/unbound workqueue.
	 */
	dev->wq = alloc_ordered_workqueue("avmcv710", WQ_MEM_RECLAIM);
	if (!dev->wq) {
		ret = -ENOMEM;
		goto err_urbs;
	}
	INIT_WORK(&dev->parse_work, avmcv710_parse_work);

	ret = avmcv710_cvx8897_init(dev);
	if (ret)
		goto err_wq;

	/*
	 * Replay the 871-command FX3/ADV7604 bring-up (bulk EP1).
	 *
	 * A soft rmmod/modprobe leaves the FX3 powered, so its EP1 data toggle
	 * and any unread reply byte survive into the next probe; the first
	 * bootstrap read then returns a short packet and the whole sequence
	 * desyncs into -EOVERFLOW and a wedged endpoint.  Drain the FIFO, reset
	 * both EP1 toggles, and park the FPGA + reset the stream DMA (the
	 * setFpgaIdle + resetStreamDMA pair the userspace driver brackets the
	 * command list with) before every attempt.  Retry the idempotent
	 * sequence a few times, as the first EP1 transaction after enumeration
	 * can transiently fail.
	 */
	msleep(100);

	for (attempt = 0; attempt < AVMCV710_BOOT_ATTEMPTS; attempt++) {
		/*
		 * Every attempt first drains any unread EP1 reply byte left by
		 * the previous session (a cheap 20 ms read).  Only the recovery
		 * attempts additionally reset the endpoint toggles; CLEAR_FEATURE
		 * costs ~5 s per call on this device, so keep it off the normal
		 * path and drain again after it.
		 */
		if (attempt) {
			avmcv710_ep1_drain(dev);
			usb_clear_halt(udev, usb_rcvbulkpipe(udev, AVMCV710_EP_CTRL_IN));
			usb_clear_halt(udev, usb_sndbulkpipe(udev, AVMCV710_EP_CTRL_OUT));
		}
		avmcv710_ep1_drain(dev);

		avmcv710_fpga_work_mode(dev, false);
		avmcv710_reset_stream_dma(dev);

		ret = avmcv710_bootstrap(dev);
		if (!ret)
			break;
		dev_warn(&udev->dev, "bootstrap attempt %u/%u failed: %d\n",
			 attempt + 1, AVMCV710_BOOT_ATTEMPTS, ret);
		msleep(100);
	}
	if (ret) {
		dev_err(&udev->dev, "bootstrap failed: %d\n", ret);
		goto err_wq;
	}
	avmcv710_fpga_work_mode(dev, false);
	avmcv710_reset_stream_dma(dev);
	avmcv710_parser_reset(dev);

	/*
	 * ADV7604 status snapshot.  This only initializes the receiver
	 * telemetry worker; the work is armed later from start_streaming(),
	 * so no receiver I2C is issued until frames are actually being
	 * captured.
	 */
	ret = avmcv710_status_init(dev);
	if (ret)
		goto err_wq;

	/* STREAMON watchdog: armed before registration (queue_work only
	 * below, once all failure paths are gone), cancelled on disconnect.
	 */
	atomic64_set(&dev->urb_chunks, 0);
	INIT_DELAYED_WORK(&dev->watch_work, avmcv710_watchdog);

	ret = avmcv710_video_register(dev);
	if (ret)
		goto err_wq;

	ret = avmcv710_audio_init(dev);
	if (ret)
		dev_warn(&udev->dev,
			 "ALSA capture unavailable, video-only (%d)\n", ret);

	/* Set intfdata only once every fallible step passed: a probe that
	 * fails after this point must not leave intfdata pointing at a
	 * freed dev (disconnect would dereference a dangling pointer).
	 */
	usb_set_intfdata(intf, dev);

	dev_info(&udev->dev,
		 "AVerMedia ExtremeCap U3 (CV710) ready, %u x %u byte URBs\n",
		 AVMCV710_NUM_URBS, AVMCV710_CHUNK_BYTES);
	queue_delayed_work(system_dfl_wq, &dev->watch_work, 5 * HZ);
	return 0;

err_wq:
	avmcv710_status_fini(dev);
	avmcv710_cvx8897_fini(dev);
	destroy_workqueue(dev->wq);
err_urbs:
	avmcv710_free_urbs(dev);
err_free:
	kvfree(dev->parser.frame);
	kvfree(dev->parser.weave);
	usb_put_dev(dev->udev);
	kfree(dev);
	return ret;
}

static bool auto_reset;
module_param(auto_reset, bool, 0644);
MODULE_PARM_DESC(auto_reset,
	"Auto-reset USB device via usb_reset_device() when watchdog detects silent stream (default 0=off)");

/*
 * STREAMON watchdog: every 5 s, if streaming is up but no EP 0x83 chunk has
 * completed since the last sample, the pipe is silently idle.  This is the
 * soft-reload no-output signature - a replug reboots the FX3 firmware, a
 * module reload does not, so URBs just sit unfulfilled with no error logged
 * and no endpoint halt to report.  One warn when the silence starts, one
 * info when data resumes.
 */
static void avmcv710_watchdog(struct work_struct *work)
{
	struct avmcv710_device *dev = container_of(work, struct avmcv710_device,
					      watch_work.work);
	u64 chunks;

	mutex_lock(&dev->stream_lock);
	chunks = atomic64_read(&dev->urb_chunks);
	/* The timer runs from probe; a stream that started <5 s ago has not
	 * had a full sample window yet.
	 */
	if (dev->streaming &&
	    time_before(jiffies, dev->watch_started_j + 5 * HZ)) {
		dev->watch_last_chunks = chunks;
		mutex_unlock(&dev->stream_lock);
		queue_delayed_work(system_dfl_wq, &dev->watch_work, 5 * HZ);
		return;
	}
	if (dev->streaming) {
		if (chunks == dev->watch_last_chunks) {
			if (!dev->watch_silent) {
				dev->watch_silent = true;
				dev->watch_silent_at = ktime_get_seconds();
				dev_warn(&dev->udev->dev,
					 "watchdog: STREAMON with no data for 5s; replug the device\n");
				if (auto_reset) {
					dev_info(&dev->udev->dev,
						 "watchdog: auto_reset enabled; queueing USB interface reset\n");
					usb_queue_reset_device(dev->intf);
				}
			}
		} else if (dev->watch_silent) {
			dev->watch_silent = false;
			dev_info(&dev->udev->dev,
				 "watchdog: EP0x83 data resumed after %llu s\n",
				 (u64)(ktime_get_seconds() -
				       dev->watch_silent_at));
		}
	}
	dev->watch_last_chunks = chunks;
	mutex_unlock(&dev->stream_lock);
	/* system_wq is deprecated; system_dfl_wq is the unbound default. */
	queue_delayed_work(system_dfl_wq, &dev->watch_work, 5 * HZ);
}

static void avmcv710_usb_disconnect(struct usb_interface *intf)
{
	struct avmcv710_device *dev = usb_get_intfdata(intf);
	bool was_streaming;

	if (!dev)
		return;
	usb_set_intfdata(intf, NULL);

	/*
	 * Stop all I/O immediately.  The vdev release callback (fired once
	 * every open file handle is closed) performs the final teardown -
	 * workqueue destroy / URB free / device free must outlive any user
	 * that is still holding the video node.
	 */
	mutex_lock(&dev->stream_lock);
	was_streaming = dev->streaming;
	dev->disconnected = true;
	WRITE_ONCE(dev->video_streaming, false);
	dev->audio_streaming = false;
	WRITE_ONCE(dev->streaming, false);
	mutex_unlock(&dev->stream_lock);

	/* Drain the converter and receiver before parking the FPGA. */
	avmcv710_cvx8897_stop(dev);
	avmcv710_status_stop(dev);

	/*
	 * If a consumer was actively streaming across a soft unbind, park the
	 * FPGA (stop producing frames) and reset FX3 stream DMA *before*
	 * killing the EP 0x83 video URBs, mirroring UsbStream::shutdownStream.
	 * Killing URBs while the FPGA is actively transmitting leaves the FX3
	 * mid-DMA with nowhere to drain, wedging EP1 and causing all future
	 * bootstrap/control commands to timeout (-110) on subsequent probes.
	 * When not streaming, avmcv710_stop_streaming() (or probe()) already parked
	 * the pipeline; when physically unplugged, endpoints are already gone.
	 */
	if (was_streaming && dev->udev->state != USB_STATE_NOTATTACHED) {
		avmcv710_fpga_work_mode(dev, false);
		avmcv710_reset_stream_dma(dev);
	}

	usb_kill_anchored_urbs(&dev->urb_anchor);
	cancel_delayed_work_sync(&dev->watch_work);
	flush_workqueue(dev->wq);
	/* Catch any URB the parser re-submitted during the first kill. */
	usb_kill_anchored_urbs(&dev->urb_anchor);

	/*
	 * Drop the ALSA module pin now, not from the vdev release callback:
	 * a registered sound card holds a reference on its driver module, so
	 * an unbind that merely unregisters the video node used to leave the
	 * module "in use" with no way to rmmod it (the OBS freeze saga).  The
	 * parser flush above drains audio pushes.  A still-open PCM defers
	 * the card free and holds the module until the client closes it.
	 */
	avmcv710_audio_fini(dev);

	/*
	 * Unregistering the video device does not stop the vb2 queue, so a
	 * consumer blocked in read()/poll() would otherwise hang until it
	 * times out.  Flag the queue as errored to wake it (poll() reports
	 * POLLERR, read()/DQBUF return -EIO); the queued buffers are then
	 * returned when the file is closed (vb2 cancel -> stop_streaming).
	 * Guarded to streaming so the sticky error flag cannot leak into a
	 * later stream on the same queue.
	 */
	if (vb2_is_streaming(&dev->q))
		vb2_queue_error(&dev->q);

	video_unregister_device(&dev->vdev);
}

static const struct usb_device_id avmcv710_usb_ids[] = {
	{ USB_DEVICE(AVMCV710_USB_VID, AVMCV710_USB_PID) },
	{ },
};
MODULE_DEVICE_TABLE(usb, avmcv710_usb_ids);

static struct usb_driver avmcv710_usb_driver = {
	.name		= "avmcv710",
	.probe		= avmcv710_usb_probe,
	.disconnect	= avmcv710_usb_disconnect,
	.id_table	= avmcv710_usb_ids,
	.soft_unbind	= 1,
};

module_usb_driver(avmcv710_usb_driver);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("merkalev <merkalev@users.noreply.github.com>");
MODULE_DESCRIPTION("AVerMedia ExtremeCap U3 (CV710) capture - FX3 + ADV7604 + ECP3");
MODULE_VERSION("0.1.0");
