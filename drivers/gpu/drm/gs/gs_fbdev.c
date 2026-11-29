// SPDX-License-Identifier: GPL-2.0
/*
 * Framebuffer console support for the PlayStation 2 GS DRM driver.
 *
 * drm_fbdev_shmem exposes a vmap() address as info->screen_buffer.  On this
 * 32-bit R5900 port vmalloc accesses from the drawing helpers are unreliable:
 * fbcon's sys_imageblit store repeatedly takes vmalloc TLB misses, so the
 * pixels never reach the framebuffer object.
 *
 * Instead hand fbcon a physically contiguous lowmem buffer, which the CPU
 * reaches through the direct-mapped segment.  The damaged rows are copied into
 * the GEM object's pages before the damage handler runs, so the upload path
 * still sees ordinary shmem pages.
 */

#include <linux/fb.h>
#include <linux/mm.h>
#include <linux/module.h>

#include <drm/clients/drm_fbdev_helper.h>
#include <drm/drm_client.h>
#include <drm/drm_fbdev_shmem.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_shmem_helper.h>

#include "gs_drm.h"

void gs_prom_console_disable(void);

#define to_gs_device(drm) container_of(drm, struct gs_device, dev)

/* fb_ops of the generic shmem fbdev handler, saved so fb_destroy can chain. */
static struct fb_ops gs_shmem_fb_ops;
static struct fb_ops gs_fb_ops;

static int gs_fbdev_dirty(struct drm_fb_helper *helper, struct drm_clip_rect *clip)
{
	struct gs_device *gs = to_gs_device(helper->dev);
	struct drm_framebuffer *fb = helper->fb;
	struct drm_gem_shmem_object *shmem = to_drm_gem_shmem_obj(fb->obj[0]);
	unsigned int bpp = fb->format->cpp[0];
	unsigned char *dst;
	int y;

	/* Call damage handlers only if necessary */
	if (!(clip->x1 < clip->x2 && clip->y1 < clip->y2))
		return 0;

	if (gs->fbdev_shadow && shmem->pages) {
		dst = page_address(shmem->pages[0]);
		for (y = clip->y1; y < clip->y2; y++) {
			unsigned long off = y * fb->pitches[0] + clip->x1 * bpp;

			memcpy(dst + off, (char *)gs->fbdev_shadow + off,
			       (clip->x2 - clip->x1) * bpp);
		}
	}

	if (fb->funcs->dirty)
		return fb->funcs->dirty(fb, NULL, 0, 0, clip, 1);

	return 0;
}

static const struct drm_fb_helper_funcs gs_fb_helper_funcs = {
	.fb_dirty = gs_fbdev_dirty,
};

static void gs_fbdev_fb_destroy(struct fb_info *info)
{
	struct drm_fb_helper *helper = info->par;
	struct gs_device *gs;

	if (helper->dev) {
		gs = to_gs_device(helper->dev);
		if (gs->fbdev_shadow) {
			free_pages((unsigned long)gs->fbdev_shadow,
				   get_order(gs->fbdev_shadow_size));
			gs->fbdev_shadow = NULL;
			gs->fbdev_shadow_size = 0;
		}
	}

	gs_shmem_fb_ops.fb_destroy(info);
}

int gs_fbdev_probe(struct drm_fb_helper *helper,
		   struct drm_fb_helper_surface_size *sizes)
{
	struct gs_device *gs = to_gs_device(helper->dev);
	struct fb_info *info;
	unsigned long size;
	unsigned int order;
	void *shadow;
	int ret;

	ret = drm_fbdev_shmem_driver_fbdev_probe(helper, sizes);
	if (ret)
		return ret;

	info = helper->info;
	size = PAGE_ALIGN(info->screen_size);
	order = get_order(size);
	shadow = (void *)__get_free_pages(GFP_KERNEL | __GFP_ZERO | __GFP_NOWARN,
					  order);
	if (!shadow) {
		pr_warn("gs: fbdev shadow (order %u) unavailable, keeping vmap\n",
			order);
		return 0;
	}

	gs->fbdev_shadow = shadow;
	gs->fbdev_shadow_size = size;
	info->screen_buffer = shadow;

	helper->funcs = &gs_fb_helper_funcs;

	gs_fb_ops = *info->fbops;
	gs_shmem_fb_ops = *info->fbops;
	gs_fb_ops.fb_destroy = gs_fbdev_fb_destroy;
	info->fbops = &gs_fb_ops;

	pr_info("gs: fbdev shadow %p, %lu bytes (order %u)\n", shadow, size, order);

	gs_prom_console_disable();
	pr_info("gs: fbcon now owns the screen\n");

	return 0;
}
