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
 * reaches through the direct-mapped segment.  Rows that actually changed are
 * copied into the GEM object's pages and uploaded to GS local memory right
 * away, so an update no longer runs a full atomic commit per line of text.
 */

#include <linux/fb.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/string.h>

#include <drm/clients/drm_fbdev_helper.h>
#include <drm/drm_client.h>
#include <drm/drm_fbdev_shmem.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_shmem_helper.h>

#include "gs_drm.h"
#include "gs_gem.h"
#include "gs_transfer.h"

void gs_prom_console_disable(void);

#define to_gs_device(drm) container_of(drm, struct gs_device, dev)

/* fb_ops of the generic shmem fbdev handler, saved so fb_destroy can chain. */
static struct fb_ops gs_shmem_fb_ops;
static struct fb_ops gs_fb_ops;

/*
 * Upload the rows [y1, y2) of the clip to GS local memory, remembering the
 * first error so a failed transfer is not hidden by a later successful one.
 */
static void gs_fbdev_upload_rows(struct gs_device *gs,
				 struct drm_framebuffer *fb,
				 const struct drm_clip_rect *clip,
				 int y1, int y2, int *err)
{
	struct drm_rect rect = {
		.x1 = clip->x1, .y1 = y1,
		.x2 = clip->x2, .y2 = y2,
	};
	int ret;

	if (!fb->obj[0] || !to_gs_gem_obj(fb->obj[0])->vram)
		return;

	ret = gs_upload_fb(gs, fb, &rect);
	if (ret && !*err)
		*err = ret;
}

static int gs_fbdev_dirty(struct drm_fb_helper *helper, struct drm_clip_rect *clip)
{
	struct gs_device *gs = to_gs_device(helper->dev);
	struct drm_framebuffer *fb = helper->fb;
	struct drm_gem_shmem_object *shmem = to_drm_gem_shmem_obj(fb->obj[0]);
	unsigned int bpp = fb->format->cpp[0];
	unsigned char *dst;
	int y, run = -1, err = 0;

	/* Call damage handlers only if necessary */
	if (!(clip->x1 < clip->x2 && clip->y1 < clip->y2))
		return 0;

	if (!gs->fbdev_shadow || !shmem->pages)
		return 0;

	/*
	 * fbcon hands over the whole screen even for a single line of text, and
	 * every uploaded row costs a GIF transfer, so compare the shadow with
	 * what the framebuffer already holds and upload only the rows that
	 * really changed. This cuts a console update from 480 transfers to the
	 * 16 rows of one text line.
	 */
	dst = page_address(shmem->pages[0]);
	for (y = clip->y1; y < clip->y2; y++) {
		unsigned long off = y * fb->pitches[0] + clip->x1 * bpp;
		size_t len = (clip->x2 - clip->x1) * bpp;
		bool same = !memcmp(dst + off,
				    (char *)gs->fbdev_shadow + off, len);

		if (same) {
			if (run >= 0) {
				gs_fbdev_upload_rows(gs, fb, clip, run, y, &err);
				run = -1;
			}
			continue;
		}

		memcpy(dst + off, (char *)gs->fbdev_shadow + off, len);
		if (run < 0)
			run = y;
	}
	if (run >= 0)
		gs_fbdev_upload_rows(gs, fb, clip, run, clip->y2, &err);

	return err;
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
