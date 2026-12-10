// SPDX-License-Identifier: GPL-2.0
/*
 * BCM11107 (BCMring) DMA controller platform glue.
 *
 * The descriptor engine itself is the Broadcom CSP dmacHw code (GPL-2.0,
 * originally in arch/arm/mach-bcmring). This file only supplies the 16
 * channel interrupts from the device tree and starts the DMA layer.
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/io.h>

#include "dma.h"

static int snom_dma_probe(struct platform_device *pdev)
{
	int irqs[DMA_NUM_CONTROLLERS][DMA_NUM_CHANNELS];
	int i, ret;

	for (i = 0; i < DMA_NUM_CONTROLLERS * DMA_NUM_CHANNELS; i++) {
		ret = platform_get_irq(pdev, i);
		if (ret < 0) {
			dev_err(&pdev->dev, "missing DMA IRQ %d\n", i);
			return ret;
		}
		irqs[i / DMA_NUM_CHANNELS][i % DMA_NUM_CHANNELS] = ret;
	}

	dma_set_irqs(irqs);
	dma_set_device(&pdev->dev);
	ret = dma_init();
	if (ret)
		dev_err(&pdev->dev, "dma_init failed: %d\n", ret);
	return ret;
}

static const struct of_device_id snom_dma_of_match[] = {
	{ .compatible = "snom,bcm11107-dma" },
	{ }
};
MODULE_DEVICE_TABLE(of, snom_dma_of_match);

static struct platform_driver snom_dma_driver = {
	.probe = snom_dma_probe,
	.driver = {
		.name = "snom-dma",
		.of_match_table = snom_dma_of_match,
	},
};
builtin_platform_driver(snom_dma_driver);
