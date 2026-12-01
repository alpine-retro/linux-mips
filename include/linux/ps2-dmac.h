/* SPDX-License-Identifier: GPL-2.0 */
/*
 * PlayStation 2 Emotion Engine DMA controller provider
 *
 * Copyright (C) 2026
 */
#ifndef __LINUX_PS2_DMAC_H
#define __LINUX_PS2_DMAC_H

#include <linux/types.h>

enum ps2_ee_dmac_channel {
	PS2_DMAC_VIF0 = 0,
	PS2_DMAC_VIF1,
	PS2_DMAC_GIF,
	PS2_DMAC_FIPU,
	PS2_DMAC_TIPU,
	PS2_DMAC_SIF0,
	PS2_DMAC_SIF1,
	PS2_DMAC_SIF2,
	PS2_DMAC_FSPR,
	PS2_DMAC_TSPR,
	PS2_DMAC_NR_CHANNELS,
};

typedef void (*ps2_ee_dmac_complete_t)(void *data);

int ps2_ee_dmac_start(enum ps2_ee_dmac_channel channel, dma_addr_t madr,
		      u32 qwc, u32 chcr, ps2_ee_dmac_complete_t complete,
		      void *data);
int ps2_ee_dmac_register_complete(enum ps2_ee_dmac_channel channel,
				  ps2_ee_dmac_complete_t complete, void *data);
void ps2_ee_dmac_unregister_complete(enum ps2_ee_dmac_channel channel,
				     ps2_ee_dmac_complete_t complete, void *data);
bool ps2_ee_dmac_busy(enum ps2_ee_dmac_channel channel);
void ps2_ee_dmac_irq(enum ps2_ee_dmac_channel channel);

#endif /* __LINUX_PS2_DMAC_H */
