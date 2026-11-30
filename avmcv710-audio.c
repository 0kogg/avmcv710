// SPDX-License-Identifier: GPL-2.0-only
/*
 * ALSA capture PCM fed from the FX3 0x58 audio packets.
 *
 * The FPGA interleaves 0x58FFFF00-marked audio frames into the same EP 0x83
 * bulk stream as the C0/C1 video frames; the parser (avmcv710-parser.c)
 * demuxes them and hands the raw payload bytes here via avmcv710_audio_push().
 *
 * Wire format (verified against the official driver and the userspace port,
 * lgxdevice.cpp + SdlAudioOutput.cpp):
 *   - marker 0x58FFFF00, then a length word:
 *       audioBytes = ((raw >> 16) & 0xFF) << 8 | ((raw >> 24) & 0xFF)
 *     valid range 512..8192 bytes, 4-byte aligned (payload is word-sized)
 *   - the payload is packed S16LE stereo at the HDMI audio clock.  The
 *     source's real rate comes from the Audio InfoFrame (read by the status
 *     poll and published in avmcv710_signal.audio_rate); the sink advertises
 *     the seven HDMI rates from 32 to 192 kHz. avmcv710_audio_pcm_open() pins
 *     the source rate because the FPGA does not resample
 *   - payload is followed by 0xAA5555AA padding until the next marker
 *
 * Sink model (snd-usb-audio style): the parser worker copies payload bytes
 * straight into the PCM DMA buffer, and pointer() reports the write cursor.
 * Both mmap and the default RW read path therefore serve the same bytes with
 * no copy_user op of our own.  snd_pcm_period_elapsed() is emitted from the
 * (process-context) parser worker every time the write cursor crosses a
 * full period, so the PCM is marked non-atomic.
 *
 * Lifecycle: avmcv710_audio_init() runs at probe (failure is non-fatal: video
 * still works without audio).  Registration is enabled by default and can
 * be disabled with avm_audio=0.  On disconnect fini() detaches the card from
 * the device and defers freeing the card state until its files close.
 */
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>

#include "avmcv710.h"

/* the PCM device cannot register before the sound core is loaded */
MODULE_SOFTDEP("pre: snd-pcm");

#define AVMCV710_AUDIO_RATE_MAX	192000	/* full HDMI receiver sink set */
#define AVMCV710_AUDIO_CHANNELS	2	/* S16LE interleaved stereo */
#define AVMCV710_AUDIO_RING_BYTES	(1u << 20) /* PCM buffer max: ~5.5 s @ 48k */
#define AVMCV710_AUDIO_BUFFER_MIN	32768	/* ensure ring >= 4x max 8192 B packet */
#define AVMCV710_AUDIO_PERIOD_MIN	4096	/* ~21.3 ms @ 48k/2ch/S16LE */

static bool avmcv710_audio = true;	/* default 1=on: hardware-verified 2026-10-16 */
module_param_named(avm_audio, avmcv710_audio, bool, 0444);
MODULE_PARM_DESC(avm_audio, "Register the AVMCV710 ALSA capture card at probe (default 1=on; pass avm_audio=0 to disable)");
static int avmcv710_audio_index = -1;	/* snd-card index, -1 = auto */
static char *avmcv710_audio_id = "AVMCV710";
module_param_named(avm_audio_index, avmcv710_audio_index, int, 0444);
MODULE_PARM_DESC(avm_audio_index, "ALSA card index for the capture PCM (-1 = auto)");
module_param_named(avm_audio_id, avmcv710_audio_id, charp, 0444);
MODULE_PARM_DESC(avm_audio_id, "ALSA card id for the capture PCM");

/*
 * Single consumer.  base is the absolute producer byte count; the write
 * position inside the PCM buffer is base % dma_bytes, so period-crossing
 * detection survives the wrap-around.
 */
struct avmcv710_audio {
	/* Serializes close/trigger's device operations against fini. */
	struct mutex dev_lock;
	spinlock_t lock;		/* protects PCM state, dev and dying */
	struct avmcv710_device *dev;
	struct snd_card *card;
	struct snd_pcm *pcm;
	struct snd_pcm_substream *substream; /* sole capture client */
	u64 base;			/* absolute bytes pushed */
	u64 produced;			/* stats: total bytes into the buffer */
	u64 missed;			/* stats: bytes dropped, no consumer */
	u64 overruns;			/* stats: bytes dropped, buffer full */
	u32 probe_bytes;		/* production-rate telemetry window */
	unsigned long probe_j;		/* start of the telemetry window */
	u32 measured_bps;		/* measured production byte rate */
	u32 warned_app_rate;		/* drift warning state */
	u32 warned_src_rate;
	/* snd_pcm_period_elapsed() runs outside a->lock.  Count in-flight
	 * notifications so hw_free can wait before the runtime is detached.
	 */
	atomic_t notif_inflight;
	wait_queue_head_t notif_wait;
	bool running;			/* PCM triggered START */
	bool dying;			/* card teardown started */
};

static void avmcv710_audio_card_free(struct snd_card *card)
{
	kfree(card->private_data);
}

/* ------------------------------------------------------------------ */
/* PCM ops                                                             */

static const struct snd_pcm_hardware avmcv710_audio_hw = {
	.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER |
		SNDRV_PCM_INFO_PAUSE | SNDRV_PCM_INFO_RESUME,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_44100 |
		 SNDRV_PCM_RATE_48000 | SNDRV_PCM_RATE_88200 |
		 SNDRV_PCM_RATE_96000 | SNDRV_PCM_RATE_176400 |
		 SNDRV_PCM_RATE_192000,
	.rate_min = 32000,
	.rate_max = AVMCV710_AUDIO_RATE_MAX,
	.channels_min = AVMCV710_AUDIO_CHANNELS,
	.channels_max = AVMCV710_AUDIO_CHANNELS,
	.buffer_bytes_max = AVMCV710_AUDIO_RING_BYTES,
	.period_bytes_min = AVMCV710_AUDIO_PERIOD_MIN,
	.period_bytes_max = AVMCV710_AUDIO_RING_BYTES / 2,
	.periods_min = 2,
	.periods_max = 1024,
	.fifo_size = 0,
};

/*
 * The source's sample rate, when the status poll has seen one the sink can
 * carry.  0 = not known yet, and the application is then free to pick any
 * advertised rate (the previous fixed-48 kHz behaviour).
 *
 * The full HDMI InfoFrame set is accepted, up through 192 kHz: the FPGA
 * forwards the source's audio clock unresampled, so keeping only up to
 * 48 kHz while the source ran higher produced the reported A/V latency
 * drift: the producer streams at the source's byte rate while the consumer
 * drains at 48 kHz, the cyclic buffer overruns and capture latency steps
 * forward forever.
 */
static u32 avmcv710_audio_source_rate(struct avmcv710_device *dev)
{
	unsigned long flags;
	u32 rate;

	spin_lock_irqsave(&dev->sig_lock, flags);
	rate = dev->sig.audio_rate_valid ? dev->sig.audio_rate : 0;
	spin_unlock_irqrestore(&dev->sig_lock, flags);

	return avmcv710_audio_rate_valid(rate) ? rate : 0;
}

static int avmcv710_audio_pcm_open(struct snd_pcm_substream *subs)
{
	struct avmcv710_audio *a = snd_pcm_substream_chip(subs);
	u32 src_rate;
	unsigned long flags;

	spin_lock_irqsave(&a->lock, flags);
	if (a->dying) {
		spin_unlock_irqrestore(&a->lock, flags);
		return -ENODEV;
	}
	if (a->substream) {	/* one capture client at a time */
		spin_unlock_irqrestore(&a->lock, flags);
		return -EBUSY;
	}
	a->substream = subs;
	src_rate = avmcv710_audio_source_rate(a->dev);
	spin_unlock_irqrestore(&a->lock, flags);

	subs->runtime->hw = avmcv710_audio_hw;
	/*
	 * Pin the sink to the source's rate when it is known.  Nothing in the
	 * path resamples, so an application opening at any other rate would
	 * play the stream at the wrong pitch (the userspace driver hit the
	 * same thing and retunes its SDL stream; ISSUES.md section 12).
	 */
	if (src_rate)
		snd_pcm_hw_constraint_single(subs->runtime,
					     SNDRV_PCM_HW_PARAM_RATE,
					     src_rate);
	snd_pcm_hw_constraint_integer(subs->runtime,
				      SNDRV_PCM_HW_PARAM_PERIODS);
	/* payload and period sizes stay frame-aligned (4 B S16LE stereo) */
	snd_pcm_hw_constraint_minmax(subs->runtime,
				      SNDRV_PCM_HW_PARAM_BUFFER_BYTES,
				      AVMCV710_AUDIO_BUFFER_MIN,
				      AVMCV710_AUDIO_RING_BYTES);
	snd_pcm_hw_constraint_step(subs->runtime, 0,
				   SNDRV_PCM_HW_PARAM_PERIOD_BYTES, 4);
	snd_pcm_hw_constraint_step(subs->runtime, 0,
				   SNDRV_PCM_HW_PARAM_BUFFER_BYTES, 4);
	return 0;
}

static int avmcv710_audio_pcm_close(struct snd_pcm_substream *subs)
{
	struct avmcv710_audio *a = snd_pcm_substream_chip(subs);
	unsigned long flags;

	/* Never take dev_lock/stream_lock or stop the pipeline here: ALSA
	 * holds the PCM stream mutex across close, while the parser can be
	 * inside snd_pcm_period_elapsed() waiting for that same mutex.  A
	 * blocking stop in this callback deadlocks the two against each
	 * other.  The pipeline is drained by vb2 STREAMOFF or disconnect,
	 * both of which run outside ALSA's lock.
	 */
	spin_lock_irqsave(&a->lock, flags);
	a->substream = NULL;
	a->running = false;
	spin_unlock_irqrestore(&a->lock, flags);
	return 0;
}

static int avmcv710_audio_pcm_hw_params(struct snd_pcm_substream *subs,
				  struct snd_pcm_hw_params *params)
{
	struct avmcv710_audio *a = snd_pcm_substream_chip(subs);
	unsigned int rate = params_rate(params);

	if (READ_ONCE(a->dying))
		return -ENODEV;
	/* the hw constraints already pin these; belt and braces */
	if (params_format(params) != SNDRV_PCM_FORMAT_S16_LE ||
	    params_channels(params) != AVMCV710_AUDIO_CHANNELS ||
	    !avmcv710_audio_rate_valid(rate))
		return -EINVAL;
	return 0;
}

static int avmcv710_audio_pcm_prepare(struct snd_pcm_substream *subs)
{
	struct avmcv710_audio *a = snd_pcm_substream_chip(subs);
	unsigned long flags;

	spin_lock_irqsave(&a->lock, flags);
	if (a->dying) {
		spin_unlock_irqrestore(&a->lock, flags);
		return -ENODEV;
	}
	a->base = 0;
	spin_unlock_irqrestore(&a->lock, flags);
	return 0;
}

static int avmcv710_audio_pcm_trigger(struct snd_pcm_substream *subs, int cmd)
{
	struct avmcv710_audio *a = snd_pcm_substream_chip(subs);
	struct avmcv710_device *dev;
	unsigned long flags;
	int ret = 0;

	mutex_lock(&a->dev_lock);
	if (a->dying) {
		ret = -ENODEV;
		goto out;
	}
	dev = a->dev;
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		mutex_lock(&dev->stream_lock);
		ret = avmcv710_pipeline_start(dev, false);
		mutex_unlock(&dev->stream_lock);
		if (ret)
			break;

		spin_lock_irqsave(&a->lock, flags);
		/* start the capture window clean: drop anything that was
		 * in flight before the app said go
		 */
		a->base = 0;
		a->running = true;
		if (subs->runtime->dma_area)
			memset(subs->runtime->dma_area, 0,
			       subs->runtime->dma_bytes);
		spin_unlock_irqrestore(&a->lock, flags);
		break;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		/* Only gate new production.  Do not flush the parser workqueue
		 * or touch dev->stream_lock from inside an ALSA trigger: the
		 * stream mutex is held here and the parser may be blocked in
		 * snd_pcm_period_elapsed() on that mutex.  Hardware is parked
		 * later by vb2 stop or disconnect, outside ALSA's lock.
		 */
		spin_lock_irqsave(&a->lock, flags);
		a->running = false;
		spin_unlock_irqrestore(&a->lock, flags);
		break;
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
	case SNDRV_PCM_TRIGGER_RESUME:
		mutex_lock(&dev->stream_lock);
		ret = avmcv710_pipeline_start(dev, false);
		mutex_unlock(&dev->stream_lock);
		if (ret)
			break;

		spin_lock_irqsave(&a->lock, flags);
		a->running = true;
		spin_unlock_irqrestore(&a->lock, flags);
		break;
	default:
		ret = -EINVAL;
	}
out:
	mutex_unlock(&a->dev_lock);
	return ret;
}

static snd_pcm_uframes_t avmcv710_audio_pcm_pointer(struct snd_pcm_substream *subs)
{
	struct avmcv710_audio *a = snd_pcm_substream_chip(subs);
	struct snd_pcm_runtime *rt = subs->runtime;
	snd_pcm_uframes_t frames;
	u32 pos, bsize;

	/* frame_bits is only set once hw_params ran; nothing to report before */
	if (READ_ONCE(a->dying) || !rt->frame_bits || !rt->buffer_size)
		return 0;
	bsize = frames_to_bytes(rt, rt->buffer_size);
	if (!bsize)
		return 0;
	pos = (u32)(READ_ONCE(a->base) % bsize);
	frames = bytes_to_frames(rt, pos);
	if (frames >= rt->buffer_size)
		frames = 0;
	return frames;
}

static int avmcv710_audio_pcm_hw_free(struct snd_pcm_substream *subs)
{
	struct avmcv710_audio *a = snd_pcm_substream_chip(subs);
	unsigned long flags;

	/*
	 * Barrier for the vmalloc DMA buffer: snd_pcm_hw_free() (and the
	 * private_free path) release rt->dma_area right after this op
	 * returns, while avmcv710_audio_push() copies 0x58 payload into it
	 * holding a->lock.  Taking the lock here guarantees no packet is
	 * mid-memcpy when the application frees the buffer.
	 */
	spin_lock_irqsave(&a->lock, flags);
	a->running = false;
	spin_unlock_irqrestore(&a->lock, flags);

	/* snd_pcm_period_elapsed() may still be returning from the parser
	 * worker.  Wait for it before the core frees rt->dma_area/runtime.
	 * Do not wait in .sync_stop: ALSA calls that with the PCM stream
	 * mutex held, which is the lock period_elapsed() itself needs.
	 */
	wait_event_timeout(a->notif_wait,
			   atomic_read(&a->notif_inflight) == 0, HZ);
	return 0;
}

static int avmcv710_audio_pcm_sync_stop(struct snd_pcm_substream *subs)
{
	/* No DMA engine to quiesce: new production is gated by .trigger and
	 * outstanding notifications are drained in .hw_free, which runs
	 * without the PCM stream mutex.
	 */
	return 0;
}

static const struct snd_pcm_ops avmcv710_audio_ops = {
	.open		= avmcv710_audio_pcm_open,
	.close		= avmcv710_audio_pcm_close,
	.hw_params	= avmcv710_audio_pcm_hw_params,
	.hw_free	= avmcv710_audio_pcm_hw_free,
	.sync_stop	= avmcv710_audio_pcm_sync_stop,
	.prepare	= avmcv710_audio_pcm_prepare,
	.trigger	= avmcv710_audio_pcm_trigger,
	.pointer	= avmcv710_audio_pcm_pointer,
};

/* ------------------------------------------------------------------ */
/* Parser entry: push captured 0x58 payload bytes into the PCM buffer  */

/*
 * Immediate audio muting on signal loss / mode transition:
 * While the receiver is unlocked, clock is recovering, or valid video frames
 * have stopped arriving, the FX3 FIFO streams floating bus noise in the 0x58
 * packets (cv710userspace ISSUES.md section 4: "audio buzzing / popping").
 * The PCM must keep its timing - capture clients expect a steady pointer -
 * so the noise is replaced by silence rather than dropped.
 */
static bool avmcv710_audio_muted(struct avmcv710_device *dev)
{
	struct avmcv710_parser *p = &dev->parser;
	unsigned long flags;
	bool sig_valid, tmds_locked, audio_locked;
	ktime_t idle;

	spin_lock_irqsave(&dev->sig_lock, flags);
	sig_valid = dev->sig.valid;
	tmds_locked = dev->sig.tmds_locked;
	audio_locked = dev->sig.audio_locked;
	spin_unlock_irqrestore(&dev->sig_lock, flags);

	/* Positive TMDS unlock reported by ADV7604 */
	if (sig_valid && !tmds_locked)
		return true;

	/* A locked video source with no detected HDMI audio packets is bus
	 * noise, not capture audio.  Only apply this when telemetry is valid:
	 * during the first poll the sink has no authoritative audio state.
	 */
	if (sig_valid && tmds_locked && !audio_locked)
		return true;

	/* Stream parser has lost initial lock */
	if (!READ_ONCE(p->stream_locked))
		return true;

	/* FPGA HDMI clock/PLL recovering */
	if (READ_ONCE(p->clock_recovering))
		return true;

	/* Require at least 2 consecutive valid video frames before unmuting */
	if (READ_ONCE(p->consecutive_valid) < 2)
		return true;

	/* Watchdog: if no valid frame reached C1 for > 150 ms, mute immediately
	 * before floating bus noise pours into the PCM buffer
	 */
	idle = ktime_sub(ktime_get(), READ_ONCE(p->last_real_kt));
	if (ktime_to_ms(idle) > 150)
		return true;

	return false;
}

void avmcv710_audio_push(struct avmcv710_device *dev, const u8 *src, u32 bytes)
{
	/* Pairs with the release in avmcv710_audio_init(): do not observe a
	 * partially initialised card from a concurrent parser push.
	 */
	struct avmcv710_audio *a = smp_load_acquire(&dev->audio);
	struct snd_pcm_runtime *rt;
	struct snd_pcm_substream *subs;
	unsigned long flags;
	u32 size, pos, first;
	u64 before;
	unsigned int periods = 0;
	bool mute, warn_drift = false;
	u32 src_rate, app_rate = 0;

	if (!a || !bytes)
		return;

	mute = avmcv710_audio_muted(dev);
	src_rate = avmcv710_audio_source_rate(dev);

	spin_lock_irqsave(&a->lock, flags);
	/* no consumer (never opened / stopped / dying): drop on the floor */
	if (a->dying || !a->running || !a->substream) {
		a->missed += bytes;
		spin_unlock_irqrestore(&a->lock, flags);
		return;
	}
	subs = a->substream;
	rt = subs->runtime;
	if (!rt || !rt->dma_area || !rt->buffer_size) {
		a->missed += bytes;
		spin_unlock_irqrestore(&a->lock, flags);
		return;
	}
	/* Use negotiated cyclic buffer size in bytes */
	size = frames_to_bytes(rt, rt->buffer_size);
	if (!size || (rt->dma_bytes && size > rt->dma_bytes))
		size = rt->dma_bytes;
	if (!size) {
		a->missed += bytes;
		spin_unlock_irqrestore(&a->lock, flags);
		return;
	}
	/*
	 * A packet can be larger than a small negotiated ring (period_bytes_min
	 * is 1920, a packet up to 8192).  The old code dropped the whole packet
	 * and the application never heard anything.  Keep the newest `size`
	 * bytes instead: the ring is cyclic, so everything older would be
	 * overwritten anyway; the pointer still advances by the full amount.
	 */
	before = a->base;
	if (bytes > size) {
		u32 skip = bytes - size;

		a->overruns += skip;
		a->base += skip;
		src += skip;
		bytes = size;
	}

	pos = (u32)(a->base % size);
	first = size - pos;
	if (first > bytes)
		first = bytes;
	if (mute) {
		memset(rt->dma_area + pos, 0, first);
		if (bytes > first)
			memset(rt->dma_area, 0, bytes - first);
	} else {
		memcpy(rt->dma_area + pos, src, first);
		if (bytes > first)
			memcpy(rt->dma_area, src + first, bytes - first);
	}

	a->base += bytes;
	a->produced += bytes;

	/*
	 * Production-rate telemetry: measure the byte rate the source is
	 * actually streaming into the buffer (the FPGA forwards the HDMI
	 * audio clock unresampled, so this is the ground truth about the
	 * source rate, independent of the Audio InfoFrame).  Nominal rate
	 * for S16LE stereo is samples_per_sec * 4 bytes.
	 */
	a->probe_bytes += bytes;
	if (a->probe_j) {
		u32 dt_ms = jiffies_to_msecs(jiffies - a->probe_j);

		if (dt_ms >= 1000) {
			u32 bps = a->probe_bytes * 1000UL / dt_ms;

			if (bps)
				a->measured_bps = bps;
			a->probe_bytes = 0;
			a->probe_j = jiffies;
		}
	} else {
		a->probe_j = jiffies;
		a->probe_bytes = 0;
	}

	/*
	 * A/V drift guard: when the application negotiated a rate other
	 * than what the source is sending, the producer/consumer byte
	 * rates differ, the cyclic buffer overruns and capture latency
	 * steps forward forever (the reported "latency shifts" symptom).
	 * Happens when the app opened before the Audio InfoFrame arrived
	 * and therefore negotiated with no rate pin in place.
	 */
	if (rt->rate && src_rate && rt->rate != src_rate &&
	    (a->warned_app_rate != rt->rate || a->warned_src_rate != src_rate)) {
		a->warned_app_rate = rt->rate;
		a->warned_src_rate = src_rate;
		warn_drift = true;
		app_rate = rt->rate;
	}

	/* ALSA expects one notification per pointer update.  A single packet
	 * may cross several period boundaries, but calling period_elapsed()
	 * repeatedly with the same final pointer is wrong and can wake the
	 * reader multiple times for one buffer write.
	 */
	if (rt->frame_bits && rt->period_size) {
		u32 pbytes = frames_to_bytes(rt, rt->period_size);

		if (pbytes && a->base / pbytes != before / pbytes)
			periods = 1;
	}
	spin_unlock_irqrestore(&a->lock, flags);

	if (warn_drift)
		dev_warn_ratelimited(&dev->udev->dev,
			"audio: capture negotiated %u Hz but the source sends %u Hz; "
			"producer/consumer rates differ so capture latency will drift (close and reopen the capture to resync)\n",
			app_rate, src_rate);

	/*
	 * The substream object outlives the PCM runtime: a concurrent close
	 * only frees runtime and clears subs->runtime (period_elapsed checks
	 * PCM_RUNTIME_CHECK), and the substream itself is freed only with the
	 * card - which cannot run concurrently with a push because fini()
	 * happens after the parser is stopped and flushed on disconnect.
	 */
	if (periods) {
		atomic_inc(&a->notif_inflight);
		snd_pcm_period_elapsed(subs);
		atomic_dec(&a->notif_inflight);
		wake_up(&a->notif_wait);
	}
}

/* ------------------------------------------------------------------ */
/* init / fini                                                         */

int avmcv710_audio_init(struct avmcv710_device *dev)
{
	struct snd_card *card;
	struct snd_pcm *pcm;
	struct avmcv710_audio *a;
	int ret;

	if (!avmcv710_audio) {
		dev_info(&dev->udev->dev,
			 "ALSA capture PCM disabled (avm_audio=0)\n");
		return 0;
	}

	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	mutex_init(&a->dev_lock);
	spin_lock_init(&a->lock);
	atomic_set(&a->notif_inflight, 0);
	init_waitqueue_head(&a->notif_wait);
	a->dev = dev;

	ret = snd_card_new(&dev->udev->dev, avmcv710_audio_index, avmcv710_audio_id,
			   THIS_MODULE, 0, &card);
	if (ret < 0) {
		dev_warn(&dev->udev->dev, "snd_card_new failed: %d\n", ret);
		kfree(a);
		return ret;
	}
	a->card = card;
	card->private_data = a;
	card->private_free = avmcv710_audio_card_free;

	strscpy(card->driver, "AVMCV710", sizeof(card->driver));
	strscpy(card->shortname, "AVerMedia ExtremeCap U3",
		sizeof(card->shortname));
	snprintf(card->longname, sizeof(card->longname),
		 "AVerMedia ExtremeCap U3 (CV710) HDMI audio capture");
	strscpy(card->mixername, "AVMCV710", sizeof(card->mixername));

	ret = snd_pcm_new(card, "AVMCV710", 0, 0, 1, &pcm);
	if (ret < 0)
		goto err_card;
	a->pcm = pcm;
	pcm->private_data = a;
	/* the parser worker (process context) calls period_elapsed() */
	pcm->nonatomic = 1;
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_CAPTURE, &avmcv710_audio_ops);
	snd_pcm_set_managed_buffer_all(pcm, SNDRV_DMA_TYPE_VMALLOC, NULL, 0,
				       AVMCV710_AUDIO_RING_BYTES);
	strscpy(pcm->name, "HDMI audio capture", sizeof(pcm->name));

	ret = snd_card_register(card);
	if (ret < 0)
		goto err_card;

	/* Publish only after the card is fully registered; paired with the
	 * acquire loads in push/log_status and the teardown in fini().
	 */
	smp_store_release(&dev->audio, a);
	dev_info(&dev->udev->dev,
		 "ALSA capture PCM registered (S16LE stereo, source-paced 32 to 192 kHz)\n");
	return 0;

err_card:
	snd_card_free(card);	/* also runs card->private_free -> kfree(a) */
	return ret;
}

void avmcv710_audio_fini(struct avmcv710_device *dev)
{
	struct avmcv710_audio *a;
	unsigned long flags;

	/* The parser has stopped. Exclude VIDIOC_LOG_STATUS from card free. */
	mutex_lock(&dev->stream_lock);
	a = dev->audio;
	WRITE_ONCE(dev->audio, NULL);
	mutex_unlock(&dev->stream_lock);
	if (!a)
		return;

	/* Wait out any PCM callback using dev before clearing its pointer. */
	mutex_lock(&a->dev_lock);
	spin_lock_irqsave(&a->lock, flags);
	WRITE_ONCE(a->dying, true);
	a->running = false;
	a->dev = NULL;
	spin_unlock_irqrestore(&a->lock, flags);
	mutex_unlock(&a->dev_lock);

	/* never block disconnect on a running arecord: free when closed */
	snd_card_free_when_closed(a->card);
}

/* VIDIOC_LOG_STATUS telemetry: the drift and overrun numbers live here. */
void avmcv710_audio_log_status(struct avmcv710_device *dev)
{
	/* Pairs with the store-release in avmcv710_audio_init(). */
	struct avmcv710_audio *a = smp_load_acquire(&dev->audio);
	unsigned long flags;
	u64 produced, missed, overruns;
	u32 measured_bps, app_rate = 0, src_rate;
	bool running = false;

	lockdep_assert_held(&dev->stream_lock);
	if (!a) {
		dev_info(&dev->udev->dev,
			 "  Audio: not registered\n");
		return;
	}

	src_rate = avmcv710_audio_source_rate(dev);
	spin_lock_irqsave(&a->lock, flags);
	produced = a->produced;
	missed = a->missed;
	overruns = a->overruns;
	measured_bps = a->measured_bps;
	running = a->running && a->substream && a->substream->runtime;
	if (running)
		app_rate = a->substream->runtime->rate;
	spin_unlock_irqrestore(&a->lock, flags);

	dev_info(&dev->udev->dev,
		 "  Audio: %s app=%u Hz source=%u Hz cadence=%u B/s (%u Hz equiv) produced=%llu missed=%llu overruns=%llu\n",
		 running ? "RUNNING" : "idle", app_rate, src_rate,
		 measured_bps, measured_bps / 4, (u64)produced, (u64)missed,
		 (u64)overruns);
}
