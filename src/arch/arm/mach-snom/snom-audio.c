// SPDX-License-Identifier: GPL-2.0
/*
 * Snom D375/D385 (BCM11107) APM audio codec ALSA driver.
 *
 * The phone's audio is not AC'97/HDA: the Broadcom APM block is a codec with
 * a DMA-fed FIFO. The register sequences and the sample-rate table below were
 * recovered from the stock 2.6.27 ApmHw_* code and the (GPL) halaudio_apm
 * module; see docs/re/audio-apm-i2s.md.
 *
 * Playback and capture use the BCMring CSP DMA layer
 * (arch/arm/mach-snom/dma.c) and the APM codec B device, which is the one the
 * stock software streams the speaker/microphone on (amxr port
 * halaudio.apm1).
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/interrupt.h>

#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/initval.h>

#include "dma.h"

#define APM_PHYS		0x30600000
#define APM_SIZE		0x1000
#define APM_CODEC		1	/* codec B = halaudio.apm1 */
#define APM_FIFO_ADDR		APM_PHYS	/* peripheral port selects the FIFO */
#define APM_PERIOD_MAX		4096

struct snom_rates {
	int hz;
	u32 div;
	u32 asrc;
};

static const struct snom_rates snom_rates[] = {
	{ 48000, 0xc0000000, 0x3eea209b },
	{ 44100, 0xb0666666, 0x39cd8128 },
	{ 32000, 0x80000000, 0x29f16b12 },
	{ 24000, 0x60000000, 0x1f75104d },
	{ 22050, 0x58333333, 0x1ce6c094 },
	{ 16000, 0x40000000, 0x14f8b589 },
	{ 11025, 0x2c19999a, 0x0e73604a },
	{  8000, 0x20000000, 0x0a7c5ac4 },
};

struct snom_audio {
	struct snd_card *card;
	struct snd_pcm *pcm;
	void __iomem *apm;
	struct platform_device *pdev;

	DMA_Handle_t tx, rx;
	struct snd_pcm_substream *tx_ss, *rx_ss;
	unsigned int tx_off, rx_off;
	unsigned int tx_done, rx_done;
	bool tx_running, rx_running;
	void *mono_buf;
	dma_addr_t mono_phys;
	size_t mono_size;
	spinlock_t lock;
};

static inline u32 apm_rd(struct snom_audio *sa, u32 off)
{
	return readl(sa->apm + off);
}

static inline void apm_wr(struct snom_audio *sa, u32 off, u32 v)
{
	writel(v, sa->apm + off);
}

static void apm_set(struct snom_audio *sa, u32 off, u32 mask, u32 v)
{
	apm_wr(sa, off, (apm_rd(sa, off) & ~mask) | (v & mask));
}

/* Verified init script from ApmHw_init(). */
static int snom_apm_init(struct snom_audio *sa)
{
	apm_set(sa, 0x004, 0x3f, 0x3f);
	apm_set(sa, 0x004, 0xff, 0xff);
	apm_set(sa, 0x008, 0xff, 0);
	apm_wr(sa, 0x00c, 0x00810204);
	apm_wr(sa, 0x018, 0x00000420);
	apm_wr(sa, 0x01c, 0x00000420);
	apm_wr(sa, 0x020, 0xe0000000);
	apm_wr(sa, 0x024, 0);
	apm_wr(sa, 0x028, 0x02130000);
	apm_wr(sa, 0x02c, 0x00337fff);
	apm_wr(sa, 0x03c, 0x0000031d);
	apm_wr(sa, 0x040, 0x031314f8);
	apm_wr(sa, 0x048, 0x00000010);
	apm_wr(sa, 0x04c, 0x00005000);
	apm_wr(sa, 0x080, 0x53e2d624);
	apm_wr(sa, 0x084, 0x00000006);
	apm_wr(sa, 0x088, 0);
	apm_set(sa, 0x0a0, 0x80000000, 0);
	apm_set(sa, 0x120, 1, 0);
	apm_set(sa, 0x13c, 0x180, 0);
	apm_wr(sa, 0x160, 0x80000000);
	apm_wr(sa, 0x164, 0);
	apm_wr(sa, 0x168, 0);
	apm_wr(sa, 0x218, 0x00000400);
	apm_wr(sa, 0x21c, 0x80080000);
	apm_wr(sa, 0x220, 0x00000205);
	apm_wr(sa, 0x224, 0x031314f8);
	apm_wr(sa, 0x228, 0x20000000);
	apm_wr(sa, 0x22c, 0x00000010);
	apm_wr(sa, 0x230, 2);
	apm_wr(sa, 0x234, 0);
	apm_wr(sa, 0x284, 0);
	apm_set(sa, 0x084, 0xf00, 0x700);
	return 0;
}

static int snom_apm_set_rate(struct snom_audio *sa, int hz)
{
	unsigned int i;
	u32 reg = APM_CODEC == 0 ? 0x044 : APM_CODEC == 1 ? 0x074 : 0x228;

	for (i = 0; i < ARRAY_SIZE(snom_rates); i++) {
		if (snom_rates[i].hz != hz)
			continue;
		apm_wr(sa, reg, snom_rates[i].div);
		apm_wr(sa, 0x080, snom_rates[i].asrc);
		apm_set(sa, 0x084, 0x100, 0x100);
		apm_set(sa, 0x084, 0x100, 0);
		return 0;
	}
	return -EINVAL;
}

static int snom_apm_channel(struct snom_audio *sa, bool on)
{
	if (APM_CODEC == 0) {
		apm_set(sa, 0x00c, 0x50000000, on ? 0x50000000 : 0);
		apm_set(sa, 0x020, 0x80000000, on ? 0 : 0x80000000);
	} else if (APM_CODEC == 1) {
		apm_set(sa, 0x00c, 0xa0000000, on ? 0xa0000000 : 0);
		apm_set(sa, 0x050, 0x80000000, on ? 0 : 0x80000000);
	} else {
		apm_set(sa, 0x20c, 0x10000000, on ? 0x10000000 : 0);
		apm_set(sa, 0x21c, 0x80000000, on ? 0 : 0x80000000);
	}
	return 0;
}

static int snom_apm_amp(struct snom_audio *sa, bool on)
{
	/* DAC/amp power-down bits (dev 1 = codec B). */
	apm_set(sa, 0x13c, 0x400, on ? 0 : 0x400);
	apm_set(sa, 0x134, 0x30000, on ? 0 : 0x30000);
	/* Speaker/earpiece mode: handsfree (mode 0) for dev 0. */
	apm_set(sa, 0x138, 0x30000, on ? 2 << 16 : 0);
	return 0;
}

static int snom_audio_hw_params(struct snd_pcm_substream *ss,
				struct snd_pcm_hw_params *hw)
{
	struct snom_audio *sa = snd_pcm_substream_chip(ss);
	size_t bytes = params_buffer_bytes(hw);
	int ret;

	ret = snd_pcm_lib_malloc_pages(ss, bytes);
	if (ret < 0)
		return ret;

	ret = snom_apm_set_rate(sa, params_rate(hw));
	if (ret) {
		dev_err(&sa->pdev->dev, "unsupported rate %u\n", params_rate(hw));
		return ret;
	}

	if (ss->stream == SNDRV_PCM_STREAM_PLAYBACK && params_channels(hw) == 2) {
		size_t mono = params_period_bytes(hw) / 2;

		sa->mono_buf = dma_alloc_coherent(&sa->pdev->dev, mono,
						  &sa->mono_phys, GFP_KERNEL);
		if (!sa->mono_buf)
			return -ENOMEM;
		sa->mono_size = mono;
	}
	return 0;
}

static int snom_audio_hw_free(struct snd_pcm_substream *ss)
{
	struct snom_audio *sa = snd_pcm_substream_chip(ss);

	if (sa->mono_buf) {
		dma_free_coherent(&sa->pdev->dev, sa->mono_size,
				  sa->mono_buf, sa->mono_phys);
		sa->mono_buf = NULL;
		sa->mono_size = 0;
	}
	return snd_pcm_lib_free_pages(ss);
}

static int snom_audio_prepare(struct snd_pcm_substream *ss)
{
	struct snom_audio *sa = snd_pcm_substream_chip(ss);
	size_t period = snd_pcm_lib_period_bytes(ss);
	unsigned long flags;

	if (period > APM_PERIOD_MAX)
		return -EINVAL;

	spin_lock_irqsave(&sa->lock, flags);
	if (ss->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		sa->tx_off = 0;
		sa->tx_done = 0;
		dma_alloc_descriptors(sa->tx,
				      dmacHw_TRANSFER_TYPE_MEM_TO_PERIPHERAL,
				      ss->runtime->dma_addr,
				      APM_FIFO_ADDR, period);
	} else {
		sa->rx_off = 0;
		sa->rx_done = 0;
		dma_alloc_descriptors(sa->rx,
				      dmacHw_TRANSFER_TYPE_PERIPHERAL_TO_MEM,
				      APM_FIFO_ADDR,
				      ss->runtime->dma_addr, period);
	}
	spin_unlock_irqrestore(&sa->lock, flags);
	return 0;
}

static void snom_audio_kick(struct snom_audio *sa, struct snd_pcm_substream *ss)
{
	size_t period = snd_pcm_lib_period_bytes(ss);
	size_t buffer = snd_pcm_lib_buffer_bytes(ss);

	if (ss->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		dma_addr_t addr = ss->runtime->dma_addr + sa->tx_off;
		size_t len = period;

		if (ss->runtime->channels == 2 && sa->mono_buf) {
			const s16 *src = (const s16 *)(ss->runtime->dma_area +
						       sa->tx_off);
			s16 *dst = sa->mono_buf;
			size_t frames = period / 4;
			size_t i;

			for (i = 0; i < frames; i++)
				dst[i] = (src[2 * i] + src[2 * i + 1]) / 2;
			addr = sa->mono_phys;
			len = frames * 2;
		}
		dma_transfer_to_device(sa->tx, addr, APM_FIFO_ADDR, len);
		sa->tx_off = (sa->tx_off + period) % buffer;
	} else {
		dma_addr_t addr = ss->runtime->dma_addr + sa->rx_off;

		dma_transfer_from_device(sa->rx, APM_FIFO_ADDR, addr, period);
		sa->rx_off = (sa->rx_off + period) % buffer;
	}
}

static void snom_audio_tx_handler(DMA_Device_t dev, int reason, void *data)
{
	struct snom_audio *sa = data;
	struct snd_pcm_substream *ss = sa->tx_ss;
	unsigned long flags;
	bool kick = false;

	spin_lock_irqsave(&sa->lock, flags);
	if (ss && sa->tx_running) {
		size_t period = snd_pcm_lib_period_bytes(ss);

		sa->tx_done += period;
		kick = true;
	}
	spin_unlock_irqrestore(&sa->lock, flags);

	if (ss) {
		snd_pcm_period_elapsed(ss);
		if (kick) {
			spin_lock_irqsave(&sa->lock, flags);
			if (sa->tx_running)
				snom_audio_kick(sa, ss);
			spin_unlock_irqrestore(&sa->lock, flags);
		}
	}
}

static void snom_audio_rx_handler(DMA_Device_t dev, int reason, void *data)
{
	struct snom_audio *sa = data;
	struct snd_pcm_substream *ss = sa->rx_ss;
	unsigned long flags;
	bool kick = false;

	spin_lock_irqsave(&sa->lock, flags);
	if (ss && sa->rx_running) {
		size_t period = snd_pcm_lib_period_bytes(ss);

		sa->rx_done += period;
		kick = true;
	}
	spin_unlock_irqrestore(&sa->lock, flags);

	if (ss) {
		snd_pcm_period_elapsed(ss);
		if (kick) {
			spin_lock_irqsave(&sa->lock, flags);
			if (sa->rx_running)
				snom_audio_kick(sa, ss);
			spin_unlock_irqrestore(&sa->lock, flags);
		}
	}
}

static int snom_audio_trigger(struct snd_pcm_substream *ss, int cmd)
{
	struct snom_audio *sa = snd_pcm_substream_chip(ss);
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&sa->lock, flags);
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		if (ss->stream == SNDRV_PCM_STREAM_PLAYBACK) {
			sa->tx_ss = ss;
			sa->tx_running = true;
			dma_start_transfer(sa->tx);
		} else {
			sa->rx_ss = ss;
			sa->rx_running = true;
			dma_start_transfer(sa->rx);
		}
		break;
	case SNDRV_PCM_TRIGGER_STOP:
		if (ss->stream == SNDRV_PCM_STREAM_PLAYBACK) {
			sa->tx_running = false;
			dma_stop_transfer(sa->tx);
		} else {
			sa->rx_running = false;
			dma_stop_transfer(sa->rx);
		}
		break;
	default:
		ret = -EINVAL;
	}
	spin_unlock_irqrestore(&sa->lock, flags);
	return ret;
}

static snd_pcm_uframes_t snom_audio_pointer(struct snd_pcm_substream *ss)
{
	struct snom_audio *sa = snd_pcm_substream_chip(ss);
	unsigned int done = ss->stream == SNDRV_PCM_STREAM_PLAYBACK ?
		sa->tx_done : sa->rx_done;
	unsigned int size = snd_pcm_lib_buffer_bytes(ss);

	return bytes_to_frames(ss->runtime, size ? done % size : done);
}


static const unsigned int snom_rates_list[] = {
	8000, 11025, 16000, 22050, 24000, 32000, 44100, 48000,
};

static const struct snd_pcm_hardware snom_audio_hw = {
	.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_INTERLEAVED |
		SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_KNOT,
	.rate_min = 8000,
	.rate_max = 48000,
	.channels_min = 1,
	.channels_max = 2,
	.buffer_bytes_max = 64 * 1024,
	.period_bytes_min = 160,
	.period_bytes_max = APM_PERIOD_MAX,
	.periods_min = 2,
	.periods_max = 16,
};

static const struct snd_pcm_hw_constraint_list snom_rate_constraint = {
	.count = ARRAY_SIZE(snom_rates_list),
	.list = snom_rates_list,
};

static int snom_audio_open(struct snd_pcm_substream *ss)
{
	struct snom_audio *sa = snd_pcm_substream_chip(ss);
	struct snd_pcm_runtime *runtime = ss->runtime;
	unsigned long flags;

	runtime->hw = snom_audio_hw;
	if (ss->stream == SNDRV_PCM_STREAM_CAPTURE)
		runtime->hw.channels_max = 1;
	snd_pcm_hw_constraint_list(runtime, 0, SNDRV_PCM_HW_PARAM_RATE,
				   &snom_rate_constraint);

	spin_lock_irqsave(&sa->lock, flags);
	if (ss->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		sa->tx_ss = ss;
		sa->tx_running = false;
	} else {
		sa->rx_ss = ss;
		sa->rx_running = false;
	}
	spin_unlock_irqrestore(&sa->lock, flags);
	return 0;
}

static int snom_audio_close(struct snd_pcm_substream *ss)
{
	struct snom_audio *sa = snd_pcm_substream_chip(ss);
	struct snd_pcm_runtime *runtime = ss->runtime;
	unsigned long flags;

	runtime->hw = snom_audio_hw;
	if (ss->stream == SNDRV_PCM_STREAM_CAPTURE)
		runtime->hw.channels_max = 1;
	snd_pcm_hw_constraint_list(runtime, 0, SNDRV_PCM_HW_PARAM_RATE,
				   &snom_rate_constraint);

	spin_lock_irqsave(&sa->lock, flags);
	if (ss->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		sa->tx_running = false;
		sa->tx_ss = NULL;
	} else {
		sa->rx_running = false;
		sa->rx_ss = NULL;
	}
	spin_unlock_irqrestore(&sa->lock, flags);
	return 0;
}

static const struct snd_pcm_ops snom_audio_ops = {
	.open = snom_audio_open,
	.close = snom_audio_close,
	.ioctl = snd_pcm_lib_ioctl,
	.hw_params = snom_audio_hw_params,
	.hw_free = snom_audio_hw_free,
	.prepare = snom_audio_prepare,
	.trigger = snom_audio_trigger,
	.pointer = snom_audio_pointer,
};

static int snom_audio_probe(struct platform_device *pdev)
{
	struct snom_audio *sa;
	struct snd_card *card;
	struct snd_pcm *pcm;
	int ret;

	sa = devm_kzalloc(&pdev->dev, sizeof(*sa), GFP_KERNEL);
	if (!sa)
		return -ENOMEM;
	sa->pdev = pdev;
	spin_lock_init(&sa->lock);

	sa->apm = devm_ioremap_resource(&pdev->dev,
			platform_get_resource(pdev, IORESOURCE_MEM, 0));
	if (IS_ERR(sa->apm))
		return PTR_ERR(sa->apm);

	ret = snom_apm_init(sa);
	if (ret)
		return ret;
	ret = snom_apm_channel(sa, true);
	if (ret)
		return ret;

	sa->tx = dma_request_channel(DMA_DEVICE_APM_CODEC_B_MEM_TO_DEV);
	if (sa->tx == -ENODEV)
		return -EPROBE_DEFER;
	if (sa->tx < 0)
		return sa->tx;
	sa->rx = dma_request_channel(DMA_DEVICE_APM_CODEC_B_DEV_TO_MEM);
	if (sa->rx == -ENODEV) {
		dma_free_channel(sa->tx);
		return -EPROBE_DEFER;
	}
	if (sa->rx < 0) {
		dma_free_channel(sa->tx);
		return sa->rx;
	}
	dma_set_device_handler(DMA_DEVICE_APM_CODEC_B_MEM_TO_DEV,
			       snom_audio_tx_handler, sa);
	dma_set_device_handler(DMA_DEVICE_APM_CODEC_B_DEV_TO_MEM,
			       snom_audio_rx_handler, sa);

	ret = snd_card_new(&pdev->dev, -1, "snom", THIS_MODULE, 0, &card);
	if (ret)
		goto err_dma;
	sa->card = card;
	strscpy(card->driver, "snom-apm", sizeof(card->driver));
	strscpy(card->shortname, "snom D375 APM", sizeof(card->shortname));
	snprintf(card->longname, sizeof(card->longname),
		 "snom D375/D385 APM audio (%s)", dev_name(&pdev->dev));

	ret = snd_pcm_new(card, "snom-apm", 0, 1, 1, &pcm);
	if (ret)
		goto err_card;
	sa->pcm = pcm;
	pcm->private_data = sa;
	strscpy(pcm->name, "snom D375 APM", sizeof(pcm->name));
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_PLAYBACK, &snom_audio_ops);
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_CAPTURE, &snom_audio_ops);

	snd_pcm_lib_preallocate_pages_for_all(pcm, SNDRV_DMA_TYPE_DEV,
					      &pdev->dev, 64 * 1024, 64 * 1024);

	ret = snd_card_register(card);
	if (ret)
		goto err_card;

	platform_set_drvdata(pdev, sa);
	snom_apm_amp(sa, true);
	dev_info(&pdev->dev, "APM audio ready (codec %d)\n", APM_CODEC);
	return 0;

err_card:
	snd_card_free(card);
err_dma:
	dma_free_channel(sa->rx);
	dma_free_channel(sa->tx);
	return ret;
}

static void snom_audio_remove(struct platform_device *pdev)
{
	struct snom_audio *sa = platform_get_drvdata(pdev);

	snom_apm_amp(sa, false);
	snom_apm_channel(sa, false);
	snd_card_free(sa->card);
	dma_free_channel(sa->rx);
	dma_free_channel(sa->tx);
}

static const struct of_device_id snom_audio_of_match[] = {
	{ .compatible = "snom,bcm11107-apm" },
	{ }
};
MODULE_DEVICE_TABLE(of, snom_audio_of_match);

static struct platform_driver snom_audio_driver = {
	.probe = snom_audio_probe,
	.remove = snom_audio_remove,
	.driver = {
		.name = "snom-apm",
		.of_match_table = snom_audio_of_match,
	},
};
module_platform_driver(snom_audio_driver);

MODULE_DESCRIPTION("Snom D375 APM audio codec");
MODULE_LICENSE("GPL");
