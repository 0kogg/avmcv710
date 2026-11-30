// SPDX-License-Identifier: GPL-2.0-only
/*
 * ADV7604 receiver telemetry polling and standby overlay.
 *
 * Polls the ADV7604 HDMI receiver core registers at a gentle 1 Hz cadence
 * while streaming to monitor TMDS lock, interlace flags, active geometry,
 * and AVI colorspace, and - when the input is unavailable, unsupported or
 * encrypted - synthesizes the matching AVerMedia standby overlay as a
 * captured frame.
 *
 * Overlays: the official Windows/macOS driver shows one of four 640x480
 * standby bitmaps (no-signal / out-of-range / HDCP / content-protection).
 * The vendor composites them host-side in its renderer; a bare V4L2 node has
 * no renderer, so this driver does the closest faithful thing: the bitmap is
 * decoded from its RLE form (tools/gen_bmp.py) and composited centred on a
 * limited-range black raster at the negotiated geometry, then handed to the
 * parser's normal avmcv710_deliver_frame() path so the consumer sees a correctly
 * sized "no signal" / "out of range" frame.  Real frames take over the moment
 * they arrive (the parser stamps last_real_kt on every valid frame, and the
 * overlay is only shown once the stream has been idle for a short window).
 *
 * Streaming gating:
 * Armed by avmcv710_status_start() from start_streaming() after the FPGA link
 * is running, and stopped by avmcv710_status_stop() on stop_streaming() /
 * disconnect(). It never touches the receiver I2C while the FPGA is idle.
 *
 * All I2C transactions are serialized by dev->ctrl_lock in avmcv710-hw.c.
 */
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/usb.h>
#include <linux/workqueue.h>

#include "avmcv710.h"
#include <avmcv710-bmp.h>

/* The work ticks every 33 ms (~30 Hz).  The ADV7604 poll runs every 30th
 * tick (1 Hz, the gentle cadence chosen to avoid wedging EP1); the overlay
 * pump re-delivers every 2nd tick (~15 Hz) - enough to keep a static splash
 * flowing without memcpy-ing 4.6 MB at 30 Hz.
 */
#define AVMCV710_STATUS_PERIOD_MS	33
#define AVMCV710_POLL_EVERY		30
#define AVMCV710_SPLASH_EVERY	2

/* Only show an overlay once the stream has been dead this long - short gaps
 * (mode re-lock, transient USB hiccup) must not flash the splash.
 */
#define AVMCV710_SPLASH_IDLE_MS	250

/* YUY2 limited-range black: Y=16, U=V=128 per macropixel. */
#define AVMCV710_YUY2_BLACK		0x80108010u

/* Last published audio rate, sanitised to something the sink can carry. */
static u32 avmcv710_last_audio_rate(struct avmcv710_device *dev)
{
	unsigned long flags;
	u32 rate;

	spin_lock_irqsave(&dev->sig_lock, flags);
	rate = dev->sig.audio_rate;
	spin_unlock_irqrestore(&dev->sig_lock, flags);

	return avmcv710_audio_rate_valid(rate) ? rate : AVMCV710_AUDIO_RATE_DEFAULT;
}

/*
 * HDMI audio sample rate, read from the received Audio InfoFrame on the
 * INFOFRAME page (slave 0x3e).  Never from HDMI 0x18: its low nibble is not a
 * rate (bit 0 is only "audio sample packet detected"), and decoding it as one
 * latched random 32/44.1/48 values and detuned playback (cv710userspace
 * ISSUES.md section 12).
 *
 * Layout per CEA-861 / Linux hdmi_audio_infoframe_unpack: the InfoFrame
 * header sits at 0xE3 (type 0x84 = Audio, version 1, length 0x0A).  The
 * ADV7604 register window at 0x1C starts with the InfoFrame checksum;
 * payload DB1 (channels/coding type) is at 0x1D and DB2 at 0x1E.  Linux's
 * hdmi_audio_infoframe_unpack() takes the sample-frequency code from
 * payload byte 1 bits 4:2, i.e. register 0x1E.  The previous code decoded
 * 0x1D (channel count) instead, pinning ALSA to an invented rate.
 * Codes 1..7 are 32k/44.1k/48k/88.2k/96k/176.4k/192k; 0 means
 * "refer to stream header".  Any failure keeps the last known-good rate.
 */
static u32 avmcv710_poll_audio_rate(struct avmcv710_device *dev, bool ready, u8 presence,
			       bool *valid)
{
	static const u32 aif_rate[8] = {
		0, 32000, 44100, 48000, 88200, 96000, 176400, 192000
	};
	u8 head[3], pb[3];
	u32 rate = avmcv710_last_audio_rate(dev);
	u32 hz;

	*valid = false;
	/* the InfoFrame-present flag is IO 0x60 bit 1 */
	if (!ready || !(presence & 0x02))
		return rate;
	if (avmcv710_i2c_read_block(dev, 0x3e, 0xE3, head, 3) ||
	    head[0] != 0x84 || head[1] != 0x01 || head[2] != 0x0A)
		return rate;
	/* 0x1C = checksum, 0x1D = DB1, 0x1E = DB2 (sample frequency) */
	if (avmcv710_i2c_read_block(dev, 0x3e, 0x1C, pb, 3))
		return rate;

	hz = aif_rate[(pb[2] >> 2) & 0x07];
	if (!hz)
		return rate;		/* 0 = refer to the stream header */
	*valid = true;
	return hz;
}

static void avmcv710_poll_signal(struct avmcv710_device *dev)
{
	struct avmcv710_signal sig;
	u8 io_lock = 0, io_flags = 0;
	u8 wb[2] = { 0, 0 }, hb[2] = { 0, 0 };
	u8 cs = 0, aud_pll = 0, aud_pkt = 0, io_presence = 0;
	bool lock_change, rate_change, rate_valid = false;
	u32 prev_rate;
	unsigned long flags;

	/*
	 * Abort immediately if any core read fails (cv710userspace CV-13).
	 * Never hammer the control endpoint when the FX3 is busy.
	 */
	if (avmcv710_i2c_read_block(dev, 0x20, 0x6A, &io_lock, 1) ||
	    avmcv710_i2c_read_block(dev, 0x20, 0x12, &io_flags, 1) ||
	    avmcv710_i2c_read_block(dev, 0x34, 0x07, wb, 2) ||
	    avmcv710_i2c_read_block(dev, 0x34, 0x09, hb, 2)) {
		spin_lock_irqsave(&dev->sig_lock, flags);
		dev->sig.poll_failures++;
		spin_unlock_irqrestore(&dev->sig_lock, flags);
		return;
	}

	/* AVI colorspace (raw HDMI 0x53 low nibble) */
	if (avmcv710_i2c_read_block(dev, 0x34, 0x53, &cs, 1))
		cs = 0;

	/*
	 * HDMI audio: PLL lock is 0x04 bit 0 and "audio sample packet
	 * detected" is 0x18 bit 0 (per Linux adv7604.c), so a locked and
	 * detected stream needs both.  Optional reads: a failure degrades to
	 * "audio unknown" instead of failing the geometry poll.
	 */
	if (avmcv710_i2c_read_block(dev, 0x34, 0x04, &aud_pll, 1) ||
	    avmcv710_i2c_read_block(dev, 0x34, 0x18, &aud_pkt, 1) ||
	    avmcv710_i2c_read_block(dev, 0x20, 0x60, &io_presence, 1))
		aud_pll = aud_pkt = io_presence = 0;

	sig.valid = true;
	sig.tmds_locked = ((io_lock & 0xE0) == 0xE0) && (io_lock & 0x10);
	sig.interlaced = (io_flags & 0x10) != 0;
	sig.w = ((u32)(wb[0] & 0x0F) << 8) | wb[1];
	sig.h = ((u32)(hb[0] & 0x0F) << 8) | hb[1];
	sig.colorspace = cs & 0x0F;
	sig.rgb = (sig.colorspace <= 0x01);
	sig.audio_locked = (aud_pll & 0x01) && (aud_pkt & 0x01);
	sig.audio_rate = avmcv710_poll_audio_rate(dev, sig.audio_locked, io_presence,
					    &rate_valid);
	sig.audio_rate_valid = rate_valid;
	sig.poll_failures = 0;

	spin_lock_irqsave(&dev->sig_lock, flags);
	prev_rate = dev->sig.audio_rate;
	lock_change = !dev->sig.valid || (dev->sig.tmds_locked != sig.tmds_locked);
	rate_change = prev_rate != sig.audio_rate;
	dev->sig = sig;
	spin_unlock_irqrestore(&dev->sig_lock, flags);

	if (lock_change) {
		dev_info(&dev->udev->dev,
			 "[ADV7604] TMDS %s (IO 0x6A=0x%02x, 0x12=0x%02x, %ux%u%s cs=0x%02x)\n",
			 sig.tmds_locked ? "LOCKED" : "UNLOCKED",
			 io_lock, io_flags, sig.w, sig.h,
			 sig.interlaced ? "i" : "p", sig.colorspace);
	}

	if (sig.tmds_locked && sig.audio_locked && (lock_change || rate_change))
		dev_info(&dev->udev->dev,
			 "[ADV7604] HDMI audio %u Hz (0x04=0x%02x, 0x18=0x%02x, AIF=%u)\n",
			 sig.audio_rate, aud_pll, aud_pkt,
			 !!(io_presence & 0x02));
}

/* Does the measured geometry produce stageable, deliverable frames? */
static bool avmcv710_signal_ok(const struct avmcv710_signal *sig)
{
	u32 fh;

	if (!sig->valid || !sig->tmds_locked)
		return false;
	if (sig->w < 320 || sig->w > 4095 || (sig->w & 1) ||
	    sig->h < 120 || sig->h > 2048)
		return false;
	/* frame must fit the staging buffers or it can never be delivered */
	fh = (sig->interlaced && sig->h <= 700) ? sig->h * 2 : sig->h;
	if ((u64)sig->w * fh / 2 > AVMCV710_MAX_FRAME_WORDS)
		return false;
	return true;
}

/* Draw an original monochrome standby message in the negotiated raster. */
static u32 avmcv710_splash_compose(struct avmcv710_device *dev, enum avmcv710_splash kind,
				  u32 w, u32 h)
{
	const char * const *rows = kind == AVMCV710_SPLASH_NO_SIGNAL ?
				  avmcv710_no_signal : avmcv710_out_of_range;
	u32 *dst = (u32 *)dev->splash_frame;
	u32 words = w / 2 * h;
	u32 width = strlen(rows[0]);
	u32 height = ARRAY_SIZE(avmcv710_no_signal);
	u32 stride = w / 2;
	u32 scale = min(2u, stride / width);
	u32 x, y, dx, dy, ox, oy;

	if (!words || words > AVMCV710_MAX_FRAME_WORDS || !scale ||
	    h < height * scale * 2)
		return 0;

	for (x = 0; x < words; x++)
		dst[x] = AVMCV710_YUY2_BLACK;

	ox = (stride - width * scale) / 2;
	oy = (h - height * scale * 2) / 2;
	for (y = 0; y < height; y++) {
		for (dy = 0; dy < scale * 2; dy++) {
			u32 *row = dst + (oy + y * scale * 2 + dy) * stride + ox;

			for (x = 0; x < width; x++) {
				if (rows[y][x] == '0')
					continue;
				for (dx = 0; dx < scale; dx++)
					row[x * scale + dx] = 0x80eb80ebu;
			}
		}
	}

	dev->splash_w = w;
	dev->splash_h = h;
	dev->splash_words = words;
	return words;
}

static void avmcv710_splash_tick(struct avmcv710_device *dev)
{
	struct avmcv710_parser *p = &dev->parser;
	struct avmcv710_signal sig;
	enum avmcv710_splash kind, previous = READ_ONCE(dev->splash);
	u32 live_w, live_h, target_w, target_h;
	u32 splash_words;
	unsigned long flags;
	ktime_t idle;

	if (!READ_ONCE(dev->streaming) || !READ_ONCE(dev->video_streaming)) {
		dev->splash = AVMCV710_SPLASH_NONE;
		return;
	}

	spin_lock_irqsave(&dev->urbs_lock, flags);
	target_w = dev->qfmt_w;
	target_h = dev->qfmt_h;
	spin_unlock_irqrestore(&dev->urbs_lock, flags);

	spin_lock_irqsave(&dev->sig_lock, flags);
	sig = dev->sig;
	live_w = dev->source_w;
	live_h = dev->source_h;
	spin_unlock_irqrestore(&dev->sig_lock, flags);

	/*
	 * Signal and lock gating:
	 * 1. Disconnected cable or unlocked TMDS is ALWAYS "No Signal",
	 *    never "Signal Out of Range", regardless of requested geometry.
	 */
	if (!sig.valid || !sig.tmds_locked) {
		kind = AVMCV710_SPLASH_NO_SIGNAL;
	} else if (target_w != live_w || target_h != live_h) {
		/*
		 * HDMI signal is locked, but the consumer negotiated a geometry
		 * the source is not providing. Show "Signal Out of Range" at the
		 * consumer's negotiated buffer size.
		 */
		kind = AVMCV710_SPLASH_OUT_OF_RANGE;
	} else if (!avmcv710_signal_ok(&sig)) {
		/* Locked signal timing outside supported hardware boundaries */
		kind = AVMCV710_SPLASH_OUT_OF_RANGE;
	} else {
		/* Signal is locked and geometry matches: check stream liveness */
		idle = ktime_sub(ktime_get(), READ_ONCE(p->last_real_kt));
		if (ktime_to_ms(idle) < AVMCV710_SPLASH_IDLE_MS) {
			if (previous != AVMCV710_SPLASH_NONE) {
				dev_info(&dev->udev->dev,
					 "video resumed; overlay cleared\n");
				dev->splash = AVMCV710_SPLASH_NONE;
			}
			return;
		}

		/* Locked and geometry matches, but frames stopped arriving (dark/idle) */
		kind = AVMCV710_SPLASH_NO_SIGNAL;
	}

	if (kind != previous || target_w != READ_ONCE(dev->splash_w) ||
	    target_h != READ_ONCE(dev->splash_h)) {
		if (!avmcv710_splash_compose(dev, kind, target_w, target_h))
			return;
	}
	if (kind != previous) {
		dev_info(&dev->udev->dev, "no video: showing %s overlay %ux%u\n",
			 kind == AVMCV710_SPLASH_NO_SIGNAL ? "no-signal"
						      : "out-of-range",
			 target_w, target_h);
		dev->splash = kind;
	}

	splash_words = READ_ONCE(dev->splash_words);
	if (splash_words)
		avmcv710_deliver_frame(dev, dev->splash_frame, splash_words,
				       target_w, target_h, V4L2_FIELD_NONE);
}

static void avmcv710_status_work_fn(struct work_struct *work)
{
	struct avmcv710_device *dev = container_of(work, struct avmcv710_device,
					      status_work.work);
	unsigned long flags;
	u32 failures, poll_every, tick;

	if (!READ_ONCE(dev->streaming))
		return;

	spin_lock_irqsave(&dev->sig_lock, flags);
	failures = dev->sig.poll_failures;
	spin_unlock_irqrestore(&dev->sig_lock, flags);

	/* Back off the I2C poll cadence (~1 Hz -> ~0.33 Hz) when EP1 fails
	 * repeatedly, while keeping the 33 ms tick so the 15 Hz standby
	 * overlay pump never stutters.
	 */
	poll_every = (failures >= 3) ? (AVMCV710_POLL_EVERY * 3) : AVMCV710_POLL_EVERY;

	tick = READ_ONCE(dev->status_tick);
	if ((tick % poll_every) == 0) {
		avmcv710_poll_signal(dev);
		if (!avmcv710_cvx8897_enabled() && READ_ONCE(dev->cvx_needs_restore))
			avmcv710_cvx8897_kick(dev);
	}

	if ((tick % AVMCV710_SPLASH_EVERY) == 0)
		avmcv710_splash_tick(dev);

	WRITE_ONCE(dev->status_tick, tick + 1);

	if (READ_ONCE(dev->streaming))
		queue_delayed_work(system_dfl_wq, &dev->status_work,
				   msecs_to_jiffies(AVMCV710_STATUS_PERIOD_MS));
}

int avmcv710_status_init(struct avmcv710_device *dev)
{
	spin_lock_init(&dev->sig_lock);
	memset(&dev->sig, 0, sizeof(dev->sig));
	dev->splash = AVMCV710_SPLASH_NONE;
	dev->splash_w = 0;
	dev->splash_h = 0;
	dev->splash_words = 0;
	dev->status_tick = 0;
	INIT_DELAYED_WORK(&dev->status_work, avmcv710_status_work_fn);
	dev->status_inited = true;

	dev->splash_frame = kvzalloc(AVMCV710_FRAME_BPF, GFP_KERNEL);
	return dev->splash_frame ? 0 : -ENOMEM;
}

void avmcv710_status_fini(struct avmcv710_device *dev)
{
	if (!dev->status_inited)
		return;
	cancel_delayed_work_sync(&dev->status_work);
	dev->status_inited = false;
	kvfree(dev->splash_frame);
	dev->splash_frame = NULL;
}

void avmcv710_status_start(struct avmcv710_device *dev)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->sig_lock, flags);
	dev->sig.audio_locked = false;
	spin_unlock_irqrestore(&dev->sig_lock, flags);
	dev->status_tick = 0;
	dev->splash = AVMCV710_SPLASH_NONE;
	/* Delay initial poll by 1000 ms to let video DMA stabilize */
	queue_delayed_work(system_dfl_wq, &dev->status_work,
			   msecs_to_jiffies(1000));
}

void avmcv710_status_resume(struct avmcv710_device *dev)
{
	queue_delayed_work(system_dfl_wq, &dev->status_work,
			   msecs_to_jiffies(AVMCV710_STATUS_PERIOD_MS));
}

void avmcv710_status_stop(struct avmcv710_device *dev)
{
	cancel_delayed_work_sync(&dev->status_work);
}
