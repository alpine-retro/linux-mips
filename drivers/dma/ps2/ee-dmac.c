// SPDX-License-Identifier: GPL-2.0
/*
 * PlayStation 2 Emotion Engine DMA controller provider
 *
 * The ten EE DMA channels are not interchangeable memcpy engines: each
 * channel has a fixed direction and a device-specific tag protocol.  This
 * provider owns the shared controller state and serialises channel starts;
 * device drivers still build their own tags and pass the channel control
 * value, but they no longer write DMAC registers directly.
 */

#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
#include <linux/types.h>

#include <asm/mach-ps2/dmac.h>

#include <linux/ps2-dmac.h>

#define PS2_DMAC_CTRL_DMAE	BIT(0)
#define PS2_DMAC_CHCR_STR	BIT(8)

struct ps2_dmac_chan {
	spinlock_t lock;
	ps2_ee_dmac_complete_t complete;
	void *data;
};

static struct ps2_dmac_chan ps2_dmac_chans[PS2_DMAC_NR_CHANNELS];

static const u32 ps2_dmac_base[PS2_DMAC_NR_CHANNELS] = {
	0x10008000, 0x10009000, 0x1000a000, 0x1000b000, 0x1000b400,
	0x1000c000, 0x1000c400, 0x1000c800, 0x1000d000, 0x1000d400,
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
 * @complete: callback invoked from the channel interrupt, may be %NULL
 * @data: opaque callback data
 *
 * The callback runs in interrupt context.  The tag buffer must remain valid
 * until the callback has run.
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
 * ps2_ee_dmac_irq - dispatch a channel completion
 * @channel: EE DMA channel
 *
 * Called by the interrupt owner after it has acknowledged the channel.
 */
void ps2_ee_dmac_irq(enum ps2_ee_dmac_channel channel)
{
	struct ps2_dmac_chan *chan;
	ps2_ee_dmac_complete_t complete;
	void *data;
	unsigned long flags;

	if (channel >= PS2_DMAC_NR_CHANNELS)
		return;

	chan = &ps2_dmac_chans[channel];

	spin_lock_irqsave(&chan->lock, flags);
	complete = chan->complete;
	data = chan->data;
	chan->complete = NULL;
	chan->data = NULL;
	spin_unlock_irqrestore(&chan->lock, flags);

	if (complete)
		complete(data);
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

	for (i = 0; i < PS2_DMAC_NR_CHANNELS; i++)
		spin_lock_init(&ps2_dmac_chans[i].lock);

	return platform_driver_register(&ps2_ee_dmac_driver);
}
subsys_initcall(ps2_ee_dmac_init);

static void __exit ps2_ee_dmac_exit(void)
{
	platform_driver_unregister(&ps2_ee_dmac_driver);
}
module_exit(ps2_ee_dmac_exit);

MODULE_DESCRIPTION("PlayStation 2 Emotion Engine DMA controller provider");
MODULE_LICENSE("GPL");
