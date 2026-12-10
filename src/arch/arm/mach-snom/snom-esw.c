// SPDX-License-Identifier: GPL-2.0
/*
 * Snom D375/D385 (BCM11107) Ethernet switch driver.
 *
 * The phone's Ethernet is an internal 2-port switch (ESW) with a CPU/IMP
 * port. Packets are moved by the BCMring CSP DMA controller; the switch
 * control registers and the DMA device attributes were recovered from the
 * stock 2.6.27 bcmring_net/bcmring_eth_sla code. See docs/re/esw.md.
 *
 * This is deliberately a simple driver: one frame in flight per direction,
 * no NAPI, no L2 offloads. It is enough for DHCP/SSH/VoIP control traffic and
 * keeps the register sequences clear. The stock driver's rings can replace
 * the per-frame transfers later without changing the switch setup.
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <linux/workqueue.h>

#include "dma.h"
#include "csp/dmacHw_priv.h"

#define ESW_PHYS		0x30400000
#define ESW_SIZE		0x10000
#define ESW_RX_FIFO		0x30488000
#define ESW_TX_FIFO		0x30490000
#define ESW_MAC_CFG		0x90000		/* 0xf3490000 - base */
#define ESW_MAC_EN		0x1a030		/* 0xf341a030 - base */
#define ESW_RX_MAX		4096


#define ESW_PORT(p)	((u32)(p) * 8u)
#define ESW_G(off)	(0xa0000u + (u32)(off))

static inline u32 esw_rd(void __iomem *b, u32 off) { return readl(b + off); }
static inline void esw_wr(void __iomem *b, u32 off, u32 v) { writel(v, b + off); }
static inline void esw_set(void __iomem *b, u32 off, u32 mask, u32 v)
{
	esw_wr(b, off, (esw_rd(b, off) & ~mask) | (v & mask));
}

static void esw_hw_init(void __iomem *b)
{
	esw_set(b, ESW_G(0x58), 3, 3);
	esw_set(b, ESW_G(0x40), (1u << 2) | (1u << 3), (1u << 2) | (1u << 3));
	esw_set(b, ESW_G(0x40), 1u << 4, 0);
}

static void esw_port_enable_hw(void __iomem *b, int port, int on)
{
	esw_set(b, ESW_PORT(port), 3, on ? 0 : 3);
}

static void esw_stp_hw(void __iomem *b, int port, int state)
{
	esw_set(b, ESW_PORT(port), 7u << 5, (u32)(state + 1) << 5);
}


struct snom_esw {
	struct net_device *ndev;
	struct platform_device *pdev;
	void __iomem *base;

	DMA_Handle_t tx, rx;
	struct sk_buff_head txq;
	struct sk_buff *tx_skb;
	dma_addr_t tx_phys;
	bool tx_busy;
	struct work_struct tx_work, rx_work;

	void *rx_buf;
	dma_addr_t rx_phys;
	void *tx_dummy;
	dma_addr_t tx_dummy_phys;
	void *tx_buf;
	dma_addr_t tx_buf_phys;
	spinlock_t lock;
	bool opened;
};

static void esw_start_tx(struct snom_esw *esw);
static void esw_tx_work(struct work_struct *work);
static void esw_rx_work(struct work_struct *work);

static void esw_tx_done(DMA_Device_t dev, int reason, void *data)
{
	struct snom_esw *esw = data;

	schedule_work(&esw->tx_work);
}

static void esw_tx_work(struct work_struct *work)
{
	struct snom_esw *esw = container_of(work, struct snom_esw, tx_work);
	unsigned long flags;

	spin_lock_irqsave(&esw->lock, flags);
	if (esw->tx_skb) {
		dev_kfree_skb_any(esw->tx_skb);
		esw->tx_skb = NULL;
	}
	esw->tx_busy = false;
	spin_unlock_irqrestore(&esw->lock, flags);

	esw_start_tx(esw);
	if (netif_queue_stopped(esw->ndev) && skb_queue_empty(&esw->txq))
		netif_wake_queue(esw->ndev);
}

static void esw_rx_done(DMA_Device_t dev, int reason, void *data)
{
	struct snom_esw *esw = data;

	schedule_work(&esw->rx_work);
}

static void esw_rx_work(struct work_struct *work)
{
	struct snom_esw *esw = container_of(work, struct snom_esw, rx_work);

	DMA_DescriptorRing_t ring;
	dmacHw_DESC_RING_t *dr;
	dmacHw_DESC_t *d;
	struct sk_buff *skb;
	u32 raw;
	size_t len;

	dma_get_device_descriptor_ring(DMA_DEVICE_ESW_DEV_TO_MEM, &ring);
	dr = ring.virtAddr;
	d = dr->pTail;
	raw = d->sstat;
	len = (raw >> 13) & 0xffff;

	if (len > 8 && len <= ESW_RX_MAX) {
		size_t flen = len - 8;		/* strip switch tag + FCS */
		u8 *buf = esw->rx_buf;

		skb = netdev_alloc_skb_ip_align(esw->ndev, flen);
		if (skb) {
			u8 *p = skb_put(skb, flen);

			if (flen < 12) {
				dev_kfree_skb_any(skb);
			} else {
				memcpy(p, buf, 12);
				memcpy(p + 12, buf + 16, flen - 12);
				skb->protocol = eth_type_trans(skb, esw->ndev);
				skb->dev = esw->ndev;
				netif_rx(skb);
				esw->ndev->stats.rx_packets++;
				esw->ndev->stats.rx_bytes += flen;
			}
		}
	} else if (len) {
		esw->ndev->stats.rx_dropped++;
	}

	/* Clear the receive status so the MAC accepts the next frame, then
	 * re-arm the descriptor ring. */
	dr->pTail->sstat = 0;
	dr->pTail->ctl.hi &= ~dmacHw_DESC_FREE;
	dma_transfer_from_device(esw->rx, ESW_RX_FIFO, esw->rx_phys, ESW_RX_MAX);
}

static void esw_start_tx(struct snom_esw *esw)
{
	struct sk_buff *skb;
	dma_addr_t phys;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&esw->lock, flags);
	if (esw->tx_busy || !esw->opened) {
		spin_unlock_irqrestore(&esw->lock, flags);
		return;
	}
	skb = skb_dequeue(&esw->txq);
	if (!skb) {
		spin_unlock_irqrestore(&esw->lock, flags);
		return;
	}
	esw->tx_busy = true;
	spin_unlock_irqrestore(&esw->lock, flags);

	if (skb->len > 2032) {
		dev_kfree_skb_any(skb);
		esw->tx_busy = false;
		esw->ndev->stats.tx_dropped++;
		return;
	}
	/* The IMP port expects a 4-byte switch tag between the MAC header
	 * and the EtherType (the same position as on receive). */
	memcpy(esw->tx_buf, skb->data, 12);
	memset(esw->tx_buf + 12, 0, 4);
	memcpy(esw->tx_buf + 16, skb->data + 12, skb->len - 12);
	{
		size_t total = skb->len + 4;

		if (total & 7)
			total += 8 - (total & 7);
		phys = esw->tx_buf_phys;
		ret = dma_transfer_to_device(esw->tx, phys, ESW_TX_FIFO, total);
	}
	if (ret) {
		dev_kfree_skb_any(skb);
		esw->tx_busy = false;
		esw->ndev->stats.tx_dropped++;
		return;
	}

	spin_lock_irqsave(&esw->lock, flags);
	esw->tx_skb = skb;
	esw->tx_phys = phys;
	spin_unlock_irqrestore(&esw->lock, flags);
	esw->ndev->stats.tx_packets++;
	esw->ndev->stats.tx_bytes += skb->len;
}

static netdev_tx_t esw_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct snom_esw *esw = netdev_priv(ndev);

	/* The switch DMA moves 8-byte blocks; pad short tails. */
	if (skb->len & 7)
		skb_put_zero(skb, 8 - (skb->len & 7));
	skb_queue_tail(&esw->txq, skb);
	if (skb_queue_len(&esw->txq) > 64)
		netif_stop_queue(ndev);
	/* Descriptor allocation and dma_map_single can sleep; run in process
	 * context (dev_queue_xmit often runs with BH disabled). */
	schedule_work(&esw->tx_work);
	return NETDEV_TX_OK;
}


static int esw_open(struct net_device *ndev)
{
	struct snom_esw *esw = netdev_priv(ndev);
	int ret;

	esw_hw_init(esw->base);
	esw_port_enable_hw(esw->base, 0, 1);
	esw_port_enable_hw(esw->base, 1, 1);
	esw_stp_hw(esw->base, 0, 3);
	esw_stp_hw(esw->base, 1, 3);

	/* IMP/CPU port MAC configuration (values from bcmring_net_open). */
	writel(0x90000013, esw->base + ESW_MAC_CFG);
	esw_set(esw->base, ESW_MAC_EN, 1, 1);

	esw->tx = dma_request_channel(DMA_DEVICE_ESW_MEM_TO_DEV);
	if (esw->tx == -ENODEV)
		return -EPROBE_DEFER;
	if (esw->tx < 0)
		return esw->tx;
	esw->rx = dma_request_channel(DMA_DEVICE_ESW_DEV_TO_MEM);
	if (esw->rx < 0) {
		dma_free_channel(esw->tx);
		return esw->rx;
	}
	dma_set_device_handler(DMA_DEVICE_ESW_MEM_TO_DEV, esw_tx_done, esw);
	dma_set_device_handler(DMA_DEVICE_ESW_DEV_TO_MEM, esw_rx_done, esw);

	/* Preallocate the TX descriptor ring for a maximum-size frame so the
	 * xmit path (often with BH disabled) never allocates descriptors. */
	esw->tx_dummy = dma_alloc_coherent(&esw->pdev->dev, 2048,
					   &esw->tx_dummy_phys, GFP_KERNEL);
	esw->tx_buf = dma_alloc_coherent(&esw->pdev->dev, 2048,
					 &esw->tx_buf_phys, GFP_KERNEL);
	if (!esw->tx_dummy || !esw->tx_buf) {
		ret = -ENOMEM;
		goto err_dma;
	}
	ret = dma_alloc_descriptors(esw->tx, dmacHw_TRANSFER_TYPE_MEM_TO_PERIPHERAL,
				    esw->tx_dummy_phys, ESW_TX_FIFO, 2048);
	if (ret)
		goto err_txdummy;

	esw->rx_buf = dma_alloc_coherent(&esw->pdev->dev, ESW_RX_MAX,
					 &esw->rx_phys, GFP_KERNEL);
	if (!esw->rx_buf) {
		ret = -ENOMEM;
		goto err_dma;
	}
	ret = dma_alloc_descriptors(esw->rx, dmacHw_TRANSFER_TYPE_PERIPHERAL_TO_MEM,
				    ESW_RX_FIFO, esw->rx_phys, ESW_RX_MAX);
	if (ret)
		goto err_buf;

	esw->opened = true;
	netif_carrier_on(ndev);
	netif_start_queue(ndev);
	{
		int rr = dma_start_transfer(esw->rx);

		if (rr)
			dev_warn(&esw->pdev->dev, "RX DMA start failed: %d\n", rr);
	}
	return 0;

err_buf:
	dma_free_coherent(&esw->pdev->dev, ESW_RX_MAX, esw->rx_buf, esw->rx_phys);
err_txdummy:
	dma_free_coherent(&esw->pdev->dev, 2048, esw->tx_dummy, esw->tx_dummy_phys);
err_dma:
	dma_free_channel(esw->rx);
	dma_free_channel(esw->tx);
	return ret;
}

static int esw_stop(struct net_device *ndev)
{
	struct snom_esw *esw = netdev_priv(ndev);
	struct sk_buff *skb;

	esw->opened = false;
	cancel_work_sync(&esw->rx_work);
	cancel_work_sync(&esw->tx_work);
	netif_stop_queue(ndev);
	netif_carrier_off(ndev);
	dma_stop_transfer(esw->rx);
	dma_stop_transfer(esw->tx);
	dma_free_coherent(&esw->pdev->dev, ESW_RX_MAX, esw->rx_buf, esw->rx_phys);
	dma_free_coherent(&esw->pdev->dev, 2048, esw->tx_dummy, esw->tx_dummy_phys);
	dma_free_coherent(&esw->pdev->dev, 2048, esw->tx_buf, esw->tx_buf_phys);
	dma_free_channel(esw->rx);
	dma_free_channel(esw->tx);
	while ((skb = skb_dequeue(&esw->txq)))
		dev_kfree_skb(skb);
	return 0;
}

static const struct net_device_ops esw_netdev_ops = {
	.ndo_open = esw_open,
	.ndo_stop = esw_stop,
	.ndo_start_xmit = esw_xmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

static int esw_probe(struct platform_device *pdev)
{
	struct snom_esw *esw;
	struct net_device *ndev;
	struct resource *res;
	int ret;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -ENODEV;

	ndev = alloc_etherdev(sizeof(*esw));
	if (!ndev)
		return -ENOMEM;
	SET_NETDEV_DEV(ndev, &pdev->dev);
	esw = netdev_priv(ndev);
	esw->ndev = ndev;
	esw->pdev = pdev;
	spin_lock_init(&esw->lock);
	skb_queue_head_init(&esw->txq);
	INIT_WORK(&esw->tx_work, esw_tx_work);
	INIT_WORK(&esw->rx_work, esw_rx_work);

	esw->base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(esw->base)) {
		ret = PTR_ERR(esw->base);
		goto err_free;
	}

	{
		u8 mac[ETH_ALEN];
		const char *p;
		bool have = false;

		ret = of_get_mac_address(pdev->dev.of_node, mac);
		if (!ret)
			have = true;
		else {
			/* The stock U-Boot passes ethaddr=... on the cmdline. */
			p = strstr(saved_command_line, "ethaddr=");
			if (p) {
				unsigned int m[6];

				p += 8;
				if (sscanf(p, "%x:%x:%x:%x:%x:%x",
					   &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) == 6) {
					int i;

					for (i = 0; i < 6; i++)
						mac[i] = m[i];
					have = true;
				}
			}
		}
		if (have && is_valid_ether_addr(mac))
			eth_hw_addr_set(ndev, mac);
		else
			eth_hw_addr_random(ndev);
	}

	ndev->netdev_ops = &esw_netdev_ops;
	ndev->flags &= ~IFF_MULTICAST;

	platform_set_drvdata(pdev, esw);
	ret = register_netdev(ndev);
	if (ret)
		goto err_free;

	dev_info(&pdev->dev, "ESW %s, MAC %pM\n", ndev->name, ndev->dev_addr);
	return 0;

err_free:
	free_netdev(ndev);
	return ret;
}

static void esw_remove(struct platform_device *pdev)
{
	struct snom_esw *esw = platform_get_drvdata(pdev);

	unregister_netdev(esw->ndev);
	free_netdev(esw->ndev);
}

static const struct of_device_id esw_of_match[] = {
	{ .compatible = "snom,bcm11107-esw" },
	{ }
};
MODULE_DEVICE_TABLE(of, esw_of_match);

static struct platform_driver esw_driver = {
	.probe = esw_probe,
	.remove = esw_remove,
	.driver = {
		.name = "snom-esw",
		.of_match_table = esw_of_match,
	},
};
module_platform_driver(esw_driver);

MODULE_DESCRIPTION("Snom D375 BCM11107 Ethernet switch");
MODULE_LICENSE("GPL");
