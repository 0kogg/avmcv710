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
 * no copy_user op of our own. Period notifications run in separate work.
 * Without usable HDMI audio, silence is paced by the PCM sample clock.
 *
 * Lifecycle: avmcv710_audio_init() runs at probe (failure is non-fatal: video
 * still works without audio).  Registration is enabled by default and can
 * be disabled with avm_audio=0.  On disconnect fini() detaches the card from
 * the device and defers freeing the card state until its files close.
 */
#include <linux/math64.h>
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

#define AVMCV710_AUDIO_SILENCE_MS	10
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
	/* Serializes hardware start/stop against fini. */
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
	struct work_struct period_work;
	struct delayed_work silence_work;
	u64 sample_time_ns;
	struct work_struct stop_work;
	bool running;			/* PCM triggered START */
	bool dying;			/* card teardown started */
};

static void avmcv710_audio_card_free(struct snd_card *card)
{
	kfree(card->private_data);
}

static void avmcv710_audio_period_work(struct work_struct *work)
{
	struct avmcv710_audio *a = container_of(work, struct avmcv710_audio,
					      period_work);
	struct snd_pcm_substream *subs = NULL;
	unsigned long flags;

	spin_lock_irqsave(&a->lock, flags);
	if (a->running)
		subs = a->substream;
	spin_unlock_irqrestore(&a->lock, flags);

	if (subs)
		snd_pcm_period_elapsed(subs);
}

static void avmcv710_audio_stop_work(struct work_struct *work)
{
	struct avmcv710_audio *a = container_of(work, struct avmcv710_audio,
					      stop_work);
	struct avmcv710_device *dev;

	mutex_lock(&a->dev_lock);
	dev = a->dev;
	/* A newer START may have resumed capture before this work ran. */
	if (dev && !READ_ONCE(a->running)) {
		mutex_lock(&dev->stream_lock);
		avmcv710_pipeline_stop(dev, false);
		mutex_unlock(&dev->stream_lock);
	}
	mutex_unlock(&a->dev_lock);
}

static void avmcv710_audio_stop(struct avmcv710_audio *a)
{
	unsigned long flags;

	spin_lock_irqsave(&a->lock, flags);
	a->running = false;
	if (!a->dying)
		queue_work(system_dfl_wq, &a->stop_work);
	spin_unlock_irqrestore(&a->lock, flags);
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

	avmcv710_audio_stop(a);
	spin_lock_irqsave(&a->lock, flags);
	a->substream = NULL;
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
	int ret;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		avmcv710_audio_stop(a);
		return 0;
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
	case SNDRV_PCM_TRIGGER_RESUME:
		break;
	default:
		return -EINVAL;
	}

	mutex_lock(&a->dev_lock);
	if (a->dying) {
		ret = -ENODEV;
		goto out;
	}
	dev = a->dev;
	mutex_lock(&dev->stream_lock);
	ret = avmcv710_pipeline_start(dev, false);
	mutex_unlock(&dev->stream_lock);
	if (ret)
		goto out;

	spin_lock_irqsave(&a->lock, flags);
	if (cmd == SNDRV_PCM_TRIGGER_START) {
		a->base = 0;
		a->probe_j = 0;
		a->measured_bps = 0;
		if (subs->runtime->dma_area)
			memset(subs->runtime->dma_area, 0,
			       subs->runtime->dma_bytes);
	}
	a->sample_time_ns = ktime_get_ns();
	a->running = true;
	queue_delayed_work(system_highpri_wq, &a->silence_work,
			   msecs_to_jiffies(AVMCV710_AUDIO_SILENCE_MS));
	spin_unlock_irqrestore(&a->lock, flags);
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

	/*
	 * Gate and synchronize buffer copies, then drain notifications before
	 * ALSA releases the DMA area. This callback runs without the PCM lock.
	 */
	avmcv710_audio_stop(a);
	cancel_delayed_work_sync(&a->silence_work);
	cancel_work_sync(&a->period_work);
	return 0;
}

static const struct snd_pcm_ops avmcv710_audio_ops = {
	.open		= avmcv710_audio_pcm_open,
	.close		= avmcv710_audio_pcm_close,
	.hw_params	= avmcv710_audio_pcm_hw_params,
	.hw_free	= avmcv710_audio_pcm_hw_free,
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
 * Discard the noise and let the silence worker maintain PCM timing.
 */
static bool avmcv710_audio_muted(struct avmcv710_device *dev)
{
	struct avmcv710_parser *p = &dev->parser;
	unsigned long flags;
	bool audio_locked;
	ktime_t idle;

	spin_lock_irqsave(&dev->sig_lock, flags);
	audio_locked = dev->sig.valid && dev->sig.tmds_locked &&
		       dev->sig.audio_locked;
	spin_unlock_irqrestore(&dev->sig_lock, flags);

	if (!audio_locked)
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

/* Write HDMI PCM or generated silence while holding a->lock. */
static void avmcv710_audio_write(struct avmcv710_audio *a,
				  struct snd_pcm_runtime *rt,
				  const u8 *src, u32 bytes)
{
	u32 size = frames_to_bytes(rt, rt->buffer_size);
	u32 period, pos, first;
	u64 before = a->base;

	if (!size || size > rt->dma_bytes)
		size = rt->dma_bytes;
	if (!size)
		return;

	if (bytes > size) {
		u32 skip = bytes - size;

		a->overruns += skip;
		a->base += skip;
		if (src)
			src += skip;
		bytes = size;
	}

	pos = a->base % size;
	first = min(bytes, size - pos);
	if (src) {
		memcpy(rt->dma_area + pos, src, first);
		if (bytes > first)
			memcpy(rt->dma_area, src + first, bytes - first);
	} else {
		memset(rt->dma_area + pos, 0, first);
		if (bytes > first)
			memset(rt->dma_area, 0, bytes - first);
	}

	a->base += bytes;
	a->produced += bytes;

	/* One notification is enough to publish the latest position. */
	period = frames_to_bytes(rt, rt->period_size);
	if (period && a->base / period != before / period)
		queue_work(system_highpri_wq, &a->period_work);
}

static void avmcv710_audio_silence_work(struct work_struct *work)
{
	struct avmcv710_audio *a = container_of(to_delayed_work(work),
					      struct avmcv710_audio, silence_work);
	struct snd_pcm_runtime *rt;
	unsigned long flags;
	u64 elapsed;
	u32 frames;

	spin_lock_irqsave(&a->lock, flags);
	if (!a->running)
		goto out;

	rt = a->substream->runtime;
	if (avmcv710_audio_muted(a->dev)) {
		elapsed = min_t(u64, ktime_get_ns() - a->sample_time_ns,
				NSEC_PER_SEC);
		frames = mul_u64_u32_div(elapsed, rt->rate, NSEC_PER_SEC);
		a->sample_time_ns += div_u64((u64)frames * NSEC_PER_SEC, rt->rate);
		avmcv710_audio_write(a, rt, NULL, frames_to_bytes(rt, frames));
		a->probe_j = 0;
		a->measured_bps = 0;
	}

	queue_delayed_work(system_highpri_wq, &a->silence_work,
			   msecs_to_jiffies(AVMCV710_AUDIO_SILENCE_MS));
out:
	spin_unlock_irqrestore(&a->lock, flags);
}

void avmcv710_audio_push(struct avmcv710_device *dev, const u8 *src, u32 bytes)
{
	/* Pairs with the release in avmcv710_audio_init(). */
	struct avmcv710_audio *a = smp_load_acquire(&dev->audio);
	struct snd_pcm_runtime *rt;
	unsigned long flags;
	bool warn_drift = false;
	u32 src_rate, app_rate = 0;

	if (!a || !bytes)
		return;

	src_rate = avmcv710_audio_source_rate(dev);

	spin_lock_irqsave(&a->lock, flags);
	if (!a->running || avmcv710_audio_muted(dev)) {
		a->missed += bytes;
		spin_unlock_irqrestore(&a->lock, flags);
		return;
	}
	rt = a->substream->runtime;
	avmcv710_audio_write(a, rt, src, bytes);
	a->sample_time_ns = ktime_get_ns();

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

	spin_unlock_irqrestore(&a->lock, flags);

	if (warn_drift)
		dev_warn_ratelimited(&dev->udev->dev,
			"audio: capture negotiated %u Hz but the source sends %u Hz; "
			"producer/consumer rates differ so capture latency will drift (close and reopen the capture to resync)\n",
			app_rate, src_rate);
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
	INIT_WORK(&a->period_work, avmcv710_audio_period_work);
	INIT_DELAYED_WORK(&a->silence_work, avmcv710_audio_silence_work);
	INIT_WORK(&a->stop_work, avmcv710_audio_stop_work);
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
	/* USB control operations in the PCM start path may sleep. */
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

	cancel_work_sync(&a->stop_work);
	cancel_delayed_work_sync(&a->silence_work);
	cancel_work_sync(&a->period_work);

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
