// SPDX-License-Identifier: GPL-2.0
/*
 * PlayStation 2 Emotion Engine DMA controller provider
 *
 * The ten EE DMA channels are not interchangeable memcpy engines: each
 * channel has a fixed direction and a device-specific tag protocol.  This
 * provider owns the shared controller state, the channel interrupt lines and
 * the per-channel completion cookies.  Device drivers still build their own
 * tags and pass the channel control value, but they no longer program DMAC
 * registers or request DMAC interrupts directly.
 */

#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/types.h>

#include <asm/mach-ps2/dmac.h>
#include <asm/mach-ps2/irq.h>

#include <uapi/asm/gif.h>

#include <linux/ps2-dmac.h>

#define PS2_DMAC_CTRL_DMAE	BIT(0)
#define PS2_DMAC_CHCR_STR	BIT(8)
#define PS2_DMAC_MAX_CLIENTS	4

struct ps2_dmac_client {
	ps2_ee_dmac_complete_t complete;
	void *data;
};

struct ps2_dmac_chan {
	spinlock_t lock;
	unsigned int index;
	ps2_ee_dmac_complete_t complete;
	void *data;
	struct ps2_dmac_client clients[PS2_DMAC_MAX_CLIENTS];
};

static struct ps2_dmac_chan ps2_dmac_chans[PS2_DMAC_NR_CHANNELS];

static const u32 ps2_dmac_base[PS2_DMAC_NR_CHANNELS] = {
	0x10008000, 0x10009000, 0x1000a000, 0x1000b000, 0x1000b400,
	0x1000c000, 0x1000c400, 0x1000c800, 0x1000d000, 0x1000d400,
};

static const int ps2_dmac_irq[PS2_DMAC_NR_CHANNELS] = {
	IRQ_DMAC_VIF0, IRQ_DMAC_VIF1, IRQ_DMAC_GIF, IRQ_DMAC_FIPU,
	IRQ_DMAC_TIPU, IRQ_DMAC_SIF0, IRQ_DMAC_SIF1, IRQ_DMAC_SIF2,
	IRQ_DMAC_FSPR, IRQ_DMAC_TSPR,
};

static const char *const ps2_dmac_irq_name[PS2_DMAC_NR_CHANNELS] = {
	"ps2-dmac-vif0", "ps2-dmac-vif1", "ps2-dmac-gif", "ps2-dmac-fipu",
	"ps2-dmac-tipu", "ps2-dmac-sif0", "ps2-dmac-sif1", "ps2-dmac-sif2",
	"ps2-dmac-fspr", "ps2-dmac-tspr",
};

static inline u32 ps2_dmac_reg(enum ps2_ee_dmac_channel channel, u32 offset)
{
	return ps2_dmac_base[channel] + offset;
}

#define PS2_DMAC_CHCR		0x00
#define PS2_DMAC_MADR		0x10
#define PS2_DMAC_QWC		0x20

/**
 * ps2_ee_dmac_start - start one channel with a prepared tag buffer
 * @channel: EE DMA channel
 * @madr: physical address of the tag buffer
 * @qwc: number of 128-bit quadwords
 * @chcr: channel control value, including direction and interrupt enable
 * @complete: one-shot callback invoked from the channel interrupt, may be %NULL
 * @data: opaque callback data
 *
 * The one-shot callback runs in interrupt context after the channel has
 * completed.  Registered clients run after the one-shot callback, so a
 * driver can use either per-transfer state or a persistent channel cookie.
 *
 * The tag buffer must remain valid until the callback has run.
 *
 * Return: 0 on success, -EBUSY if the channel is still running
 */
int ps2_ee_dmac_start(enum ps2_ee_dmac_channel channel, dma_addr_t madr,
		      u32 qwc, u32 chcr, ps2_ee_dmac_complete_t complete,
		      void *data)
{
	struct ps2_dmac_chan *chan;
	unsigned long flags;
	int err = 0;

	if (channel >= PS2_DMAC_NR_CHANNELS)
		return -EINVAL;

	chan = &ps2_dmac_chans[channel];

	spin_lock_irqsave(&chan->lock, flags);
	if (inl(ps2_dmac_reg(channel, PS2_DMAC_CHCR)) &
	    PS2_DMAC_CHCR_STR) {
		err = -EBUSY;
		goto out;
	}

	chan->complete = complete;
	chan->data = data;

	outl(lower_32_bits(madr), ps2_dmac_reg(channel, PS2_DMAC_MADR));
	outl(qwc, ps2_dmac_reg(channel, PS2_DMAC_QWC));
	outl(chcr, ps2_dmac_reg(channel, PS2_DMAC_CHCR));
out:
	spin_unlock_irqrestore(&chan->lock, flags);

	return err;
}
EXPORT_SYMBOL_GPL(ps2_ee_dmac_start);

/**
 * ps2_ee_dmac_stop - stop a channel and clear its address/count registers
 * @channel: EE DMA channel
 */
void ps2_ee_dmac_stop(enum ps2_ee_dmac_channel channel)
{
	struct ps2_dmac_chan *chan;
	unsigned long flags;

	if (channel >= PS2_DMAC_NR_CHANNELS)
		return;

	chan = &ps2_dmac_chans[channel];

	spin_lock_irqsave(&chan->lock, flags);
	chan->complete = NULL;
	chan->data = NULL;
	outl(0, ps2_dmac_reg(channel, PS2_DMAC_CHCR));
	outl(0, ps2_dmac_reg(channel, PS2_DMAC_MADR));
	outl(0, ps2_dmac_reg(channel, PS2_DMAC_QWC));
	spin_unlock_irqrestore(&chan->lock, flags);
}
EXPORT_SYMBOL_GPL(ps2_ee_dmac_stop);

/**
 * ps2_ee_dmac_restart - reprogram a channel that may still be running
 * @channel: EE DMA channel
 * @madr: physical address of the tag buffer
 * @qwc: number of 128-bit quadwords
 * @chcr: channel control value
 *
 * Unlike ps2_ee_dmac_start(), this does not reject a busy channel: it stops
 * the old transfer first.  SIF0 uses it to arm the next receive descriptor.
 *
 * Return: 0
 */
int ps2_ee_dmac_restart(enum ps2_ee_dmac_channel channel, dma_addr_t madr,
			u32 qwc, u32 chcr)
{
	struct ps2_dmac_chan *chan;
	unsigned long flags;

	if (channel >= PS2_DMAC_NR_CHANNELS)
		return -EINVAL;

	chan = &ps2_dmac_chans[channel];

	spin_lock_irqsave(&chan->lock, flags);
	chan->complete = NULL;
	chan->data = NULL;
	outl(0, ps2_dmac_reg(channel, PS2_DMAC_CHCR));
	outl(lower_32_bits(madr), ps2_dmac_reg(channel, PS2_DMAC_MADR));
	outl(qwc, ps2_dmac_reg(channel, PS2_DMAC_QWC));
	outl(chcr, ps2_dmac_reg(channel, PS2_DMAC_CHCR));
	spin_unlock_irqrestore(&chan->lock, flags);

	return 0;
}
EXPORT_SYMBOL_GPL(ps2_ee_dmac_restart);

/**
 * ps2_ee_dma_prep_tag - encode a GIF tag in the first quadword of a packet
 * @tag: destination quadword
 * @nloop: number of loops
 * @eop: end-of-packet flag
 * @flg: GIF format
 * @nreg: number of registers
 * @reg0: register field for packed A+D mode
 */
void ps2_ee_dma_prep_tag(u64 *tag, u32 nloop, u32 eop, u32 flg, u32 nreg,
			 u32 reg0)
{
	const struct gif_tag value = {
		.nloop = nloop,
		.eop = eop,
		.flg = flg,
		.nreg = nreg,
		.reg0 = reg0,
	};

	memcpy(tag, &value, sizeof(value));
}
EXPORT_SYMBOL_GPL(ps2_ee_dma_prep_tag);

/**
 * ps2_ee_dmac_register_complete - register a persistent channel completion
 * @channel: EE DMA channel
 * @complete: callback invoked from the channel interrupt
 * @data: opaque callback data
 *
 * A client is called for every channel interrupt, including transfers started
 * before it registered.  This is what drivers use for their interrupt-side
 * bookkeeping; per-transfer state belongs in ps2_ee_dmac_start().
 *
 * Return: 0 on success, -ENOSPC if the channel already has too many clients
 */
int ps2_ee_dmac_register_complete(enum ps2_ee_dmac_channel channel,
				  ps2_ee_dmac_complete_t complete, void *data)
{
	struct ps2_dmac_chan *chan;
	unsigned long flags;
	int err = -ENOSPC;
	int i;

	if (channel >= PS2_DMAC_NR_CHANNELS || !complete)
		return -EINVAL;

	chan = &ps2_dmac_chans[channel];

	spin_lock_irqsave(&chan->lock, flags);
	for (i = 0; i < PS2_DMAC_MAX_CLIENTS; i++) {
		if (!chan->clients[i].complete) {
			chan->clients[i].complete = complete;
			chan->clients[i].data = data;
			err = 0;
			break;
		}
	}
	spin_unlock_irqrestore(&chan->lock, flags);

	return err;
}
EXPORT_SYMBOL_GPL(ps2_ee_dmac_register_complete);

/**
 * ps2_ee_dmac_unregister_complete - remove a persistent channel completion
 * @channel: EE DMA channel
 * @complete: callback passed to ps2_ee_dmac_register_complete()
 * @data: opaque callback data passed to ps2_ee_dmac_register_complete()
 */
void ps2_ee_dmac_unregister_complete(enum ps2_ee_dmac_channel channel,
				     ps2_ee_dmac_complete_t complete, void *data)
{
	struct ps2_dmac_chan *chan;
	unsigned long flags;
	int i;

	if (channel >= PS2_DMAC_NR_CHANNELS)
		return;

	chan = &ps2_dmac_chans[channel];

	spin_lock_irqsave(&chan->lock, flags);
	for (i = 0; i < PS2_DMAC_MAX_CLIENTS; i++) {
		if (chan->clients[i].complete == complete &&
		    chan->clients[i].data == data) {
			chan->clients[i].complete = NULL;
			chan->clients[i].data = NULL;
			break;
		}
	}
	spin_unlock_irqrestore(&chan->lock, flags);
}
EXPORT_SYMBOL_GPL(ps2_ee_dmac_unregister_complete);

/**
 * ps2_ee_dmac_irq - dispatch a channel completion
 * @channel: EE DMA channel
 *
 * Called by the provider's own interrupt handler after the channel interrupt
 * has been acknowledged.  The one-shot callback runs first, then the persistent
 * clients in registration order.
 */
void ps2_ee_dmac_irq(enum ps2_ee_dmac_channel channel)
{
	struct ps2_dmac_chan *chan;
	struct ps2_dmac_client clients[PS2_DMAC_MAX_CLIENTS];
	ps2_ee_dmac_complete_t complete;
	void *data;
	unsigned long flags;
	int i;

	if (channel >= PS2_DMAC_NR_CHANNELS)
		return;

	chan = &ps2_dmac_chans[channel];

	spin_lock_irqsave(&chan->lock, flags);
	complete = chan->complete;
	data = chan->data;
	chan->complete = NULL;
	chan->data = NULL;
	memcpy(clients, chan->clients, sizeof(clients));
	spin_unlock_irqrestore(&chan->lock, flags);

	if (complete)
		complete(data);

	for (i = 0; i < PS2_DMAC_MAX_CLIENTS; i++)
		if (clients[i].complete)
			clients[i].complete(clients[i].data);
}
EXPORT_SYMBOL_GPL(ps2_ee_dmac_irq);

bool ps2_ee_dmac_busy(enum ps2_ee_dmac_channel channel)
{
	if (channel >= PS2_DMAC_NR_CHANNELS)
		return false;

	return (inl(ps2_dmac_reg(channel, PS2_DMAC_CHCR)) &
		PS2_DMAC_CHCR_STR) != 0;
}
EXPORT_SYMBOL_GPL(ps2_ee_dmac_busy);

static irqreturn_t ps2_ee_dmac_irq_handler(int irq, void *dev_id)
{
	struct ps2_dmac_chan *chan = dev_id;

	ps2_ee_dmac_irq(chan->index);

	return IRQ_HANDLED;
}

static int ps2_ee_dmac_probe(struct platform_device *pdev)
{
	/*
	 * The loader leaves DMAE set on this port, but a cold kernel start
	 * must enable the controller itself before any channel can run.
	 */
	outl(inl(DMAC_CTRL) | PS2_DMAC_CTRL_DMAE, DMAC_CTRL);

	dev_info(&pdev->dev, "EE DMAC provider ready\n");

	return 0;
}

static struct platform_driver ps2_ee_dmac_driver = {
	.probe = ps2_ee_dmac_probe,
	.driver = {
		.name = "ps2-ee-dmac",
	},
};

static int __init ps2_ee_dmac_init(void)
{
	unsigned int i;
	int err;

	for (i = 0; i < PS2_DMAC_NR_CHANNELS; i++) {
		spin_lock_init(&ps2_dmac_chans[i].lock);
		ps2_dmac_chans[i].index = i;
	}

	for (i = 0; i < PS2_DMAC_NR_CHANNELS; i++) {
		err = request_irq(ps2_dmac_irq[i], ps2_ee_dmac_irq_handler, 0,
				  ps2_dmac_irq_name[i], &ps2_dmac_chans[i]);
		if (err) {
			pr_err("ps2-dmac: failed to request IRQ %d (%d)\n",
			       ps2_dmac_irq[i], err);
			while (i--)
				free_irq(ps2_dmac_irq[i], &ps2_dmac_chans[i]);
			return err;
		}
	}

	return platform_driver_register(&ps2_ee_dmac_driver);
}
subsys_initcall(ps2_ee_dmac_init);

static void __exit ps2_ee_dmac_exit(void)
{
	unsigned int i;

	platform_driver_unregister(&ps2_ee_dmac_driver);
	for (i = 0; i < PS2_DMAC_NR_CHANNELS; i++)
		free_irq(ps2_dmac_irq[i], &ps2_dmac_chans[i]);
}
module_exit(ps2_ee_dmac_exit);

MODULE_DESCRIPTION("PlayStation 2 Emotion Engine DMA controller provider");
MODULE_LICENSE("GPL");
