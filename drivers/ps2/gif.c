// SPDX-License-Identifier: GPL-2.0
/*
 * PlayStation 2 Graphics Synthesizer interface (GIF)
 *
 * Copyright (C) 2019 Fredrik Noring
 */

#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/time.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>

#include <asm/cacheflush.h>
#include <asm/io.h>
#include <asm/page.h>
#include <asm/uaccess.h>

#include <asm/mach-ps2/dmac.h>
#include <asm/mach-ps2/gif.h>
#include <asm/mach-ps2/gs.h>

#if IS_ENABLED(CONFIG_PS2_EE_DMAC)
#include <linux/ps2-dmac.h>
#endif

#include <uapi/asm/gif.h>
#include <uapi/asm/gs.h>

void gif_writel_ctrl(u32 value)
{
	outl(value, GIF_CTRL);
}
EXPORT_SYMBOL_GPL(gif_writel_ctrl);

void gif_write_ctrl(struct gif_ctrl value)
{
	u32 v;
	memcpy(&v, &value, sizeof(v));
	gif_writel_ctrl(v);
}
EXPORT_SYMBOL_GPL(gif_write_ctrl);

void gif_reset(void)
{
	gif_write_ctrl((struct gif_ctrl) { .rst = 1 });

	udelay(100);		/* 100 us */
}
EXPORT_SYMBOL_GPL(gif_reset);

bool gif_busy(void)
{
#if IS_ENABLED(CONFIG_PS2_EE_DMAC)
	return ps2_ee_dmac_busy(PS2_DMAC_GIF);
#else
	return (inl(DMAC_GIF_CHCR) & DMAC_CHCR_BUSY) != 0;
#endif
}
EXPORT_SYMBOL_GPL(gif_busy);

static DEFINE_MUTEX(gif_submit_mutex);
static atomic_t gif_inflight = ATOMIC_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(gif_completion_wq);

bool gif_wait(void)
{
	const unsigned long timeout = jiffies + msecs_to_jiffies(1000);

	while (gif_busy() && time_before(jiffies, timeout))
		cpu_relax();

	return !gif_busy();
}
EXPORT_SYMBOL_GPL(gif_wait);

/**
 * gif_dma_pending - are GIF DMA transfers still in flight?
 *
 * Return: %true if at least one asynchronous transfer has not completed
 */
bool gif_dma_pending(void)
{
	return atomic_read(&gif_inflight) > 0;
}
EXPORT_SYMBOL_GPL(gif_dma_pending);

/**
 * gif_wait_idle - wait for all asynchronous GIF transfers to complete
 * @timeout_ms: timeout in milliseconds
 *
 * Return: 0 when idle, -ETIMEDOUT on timeout
 */
int gif_wait_idle(unsigned int timeout_ms)
{
	if (!gif_dma_pending())
		return 0;

	if (!wait_event_timeout(gif_completion_wq, !gif_dma_pending(),
				msecs_to_jiffies(timeout_ms)))
		return -ETIMEDOUT;

	return 0;
}
EXPORT_SYMBOL_GPL(gif_wait_idle);

/**
 * gif_irq_complete - account for a completed GIF DMA transfer
 *
 * Called from the DMA channel 2 interrupt handler. One interrupt is raised
 * for each transfer submitted with the tag interrupt enable bit set.
 */
void gif_irq_complete(void)
{
	if (atomic_read(&gif_inflight) > 0)
		atomic_dec(&gif_inflight);

	wake_up_all(&gif_completion_wq);
}
EXPORT_SYMBOL_GPL(gif_irq_complete);

#if IS_ENABLED(CONFIG_PS2_EE_DMAC)
static void gif_dma_complete(void *data)
{
	gif_irq_complete();
}
#endif

/**
 * gif_submit_async - start a GIF DMA transfer and return without waiting
 * @base_package: physically contiguous packet buffer
 * @package_count: number of 128-bit quadwords
 *
 * The buffer must remain untouched until the transfer completes, which the
 * completion interrupt reports. Use gif_wait_idle() or gif_dma_pending() to
 * observe completion.
 *
 * Return: 0 on success, otherwise a negative error number
 */
int gif_submit_async(union gif_data *base_package, size_t package_count)
{
	const size_t size = package_count * sizeof(*base_package);
	dma_addr_t madr;
	int err = 0;

	if (!package_count)
		return 0;

	mutex_lock(&gif_submit_mutex);

	/* Wait for the previous transfer with a real time-based timeout. */
	if (!gif_wait()) {
		gif_reset();
		err = -ETIMEDOUT;
		goto out;
	}

	madr = virt_to_phys(base_package);
	dma_cache_wback((unsigned long)base_package, size);

	atomic_inc(&gif_inflight);

#if IS_ENABLED(CONFIG_PS2_EE_DMAC)
	err = ps2_ee_dmac_start(PS2_DMAC_GIF, madr, package_count,
				DMAC_CHCR_SENDN_TIE, NULL, NULL);
	if (err)
		atomic_dec(&gif_inflight);
#else
	outl(madr, DMAC_GIF_MADR);
	outl(package_count, DMAC_GIF_QWC);
	outl(DMAC_CHCR_SENDN_TIE, DMAC_GIF_CHCR);
#endif

out:
	mutex_unlock(&gif_submit_mutex);
	return err;
}
EXPORT_SYMBOL_GPL(gif_submit_async);

static int __init gif_init(void)
{
#if IS_ENABLED(CONFIG_PS2_EE_DMAC)
	int err;

	err = ps2_ee_dmac_register_complete(PS2_DMAC_GIF, gif_dma_complete,
					    NULL);
	if (err)
		return err;
#endif
	return 0;
}

static void __exit gif_exit(void)
{
#if IS_ENABLED(CONFIG_PS2_EE_DMAC)
	ps2_ee_dmac_unregister_complete(PS2_DMAC_GIF, gif_dma_complete, NULL);
#endif
}

module_init(gif_init);
module_exit(gif_exit);

MODULE_DESCRIPTION("PlayStation 2 Graphics Synthesizer interface (GIF)");
MODULE_AUTHOR("Fredrik Noring");
MODULE_LICENSE("GPL");
