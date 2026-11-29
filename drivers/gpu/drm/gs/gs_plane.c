// SPDX-License-Identifier: GPL-2.0
/*
 * PlayStation 2 Graphics Synthesizer DRM plane
 *
 * Copyright (C) 2020 Fredrik Noring
 */

#include <linux/kernel.h>

#include <asm/mach-ps2/irq.h>

#include <drm/drm_crtc.h>
#include <drm/drm_device.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_property.h>
#include <drm/drm_rect.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_vblank.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>

#include "gs_crtc.h"
#include "gs_gem.h"
#include "gs_plane.h"
#include "gs_transfer.h"

#if 0
static enum drm_mode_status gs_pipe_mode_valid(
	struct drm_crtc *crtc, const struct drm_display_mode *mode)
{
	printk("drm: %s name %s\n", __func__, mode->name);

	return MODE_OK;
}

static int gs_pipe_check(struct drm_simple_display_pipe *pipe,
	struct drm_plane_state *plane_state, struct drm_crtc_state *crtc_state)
{
	printk("drm: %s\n", __func__);

	return 0;
}

static void gs_pipe_enable(struct drm_simple_display_pipe *pipe,
	struct drm_crtc_state *crtc_state, struct drm_plane_state *plane_state)
{
	const struct drm_crtc *crtc = &pipe->crtc;
	const struct drm_plane *plane = &pipe->plane;
	const struct drm_device *drm = crtc->dev;
	const struct gs_device *gs = drm->dev_private;
	const struct drm_display_mode *mode = &crtc_state->mode;
	const struct drm_framebuffer *fb = plane->state->fb;
	const u32 format = fb->format->format;

	printk("drm: %s format %u name %s\n", __func__, format, mode->name);

	// gs_mode_set(gs, &crtc_state->mode, plane_state->fb);

#if 0
	gs_fb_blit_fullscreen(plane_state->fb);
#endif
}
#endif

/**
 * gs_fb_damage - merged damage rectangle of a plane state
 * @pstate: plane state that may carry fb_damage_clips
 * @rect: out, merged rectangle in pixels, clamped to the framebuffer
 *
 * fbcon updates the framebuffer in place and marks only the changed area
 * dirty; uploading the whole frame for a line of text is far too slow here.
 *
 * Return: %true if there is a non-empty damage rectangle
 */
static bool gs_fb_damage(const struct drm_plane_state *pstate,
			 struct drm_rect *rect)
{
	const struct drm_framebuffer *fb = pstate->fb;
	const struct drm_mode_rect *rects;
	const struct drm_property_blob *blob;
	unsigned int i, count;

	blob = pstate->fb_damage_clips;
	if (!blob)
		return false;

	count = blob->length / sizeof(*rects);
	rects = blob->data;
	if (!count)
		return false;

	rect->x1 = fb->width;
	rect->y1 = fb->height;
	rect->x2 = 0;
	rect->y2 = 0;

	for (i = 0; i < count; i++) {
		rect->x1 = min(rect->x1, (int)rects[i].x1);
		rect->y1 = min(rect->y1, (int)rects[i].y1);
		rect->x2 = max(rect->x2, (int)rects[i].x2);
		rect->y2 = max(rect->y2, (int)rects[i].y2);
	}

	rect->x1 = max(rect->x1, 0);
	rect->y1 = max(rect->y1, 0);
	rect->x2 = min(rect->x2, (int)fb->width);
	rect->y2 = min(rect->y2, (int)fb->height);

	return rect->x1 < rect->x2 && rect->y1 < rect->y2;
}

static void gs_plane_atomic_update(struct drm_plane *plane,
	struct drm_atomic_commit *state)
{
	struct gs_device *gs = container_of(plane, struct gs_device, plane);
	struct drm_plane_state *pstate;
	struct drm_rect damage;

	if (!state)
		return;

	pstate = drm_atomic_get_plane_state(state, plane);
	if (IS_ERR_OR_NULL(pstate))
		return;

	if (!pstate->fb) {
		if (gs->scanout) {
			drm_framebuffer_put(gs->scanout);
			gs->scanout = NULL;
		}
		return;
	}

	/*
	 * Buffers that the Graphics Synthesizer renders into are marked
	 * resident: their CPU mapping is stale, so uploading it would
	 * overwrite the rendered frame.
	 */
	if (!to_gs_gem_obj(pstate->fb->obj[0])->resident)
		gs_upload_fb(gs, pstate->fb,
			     gs_fb_damage(pstate, &damage) ? &damage : NULL);
	gs_set_scanout(gs, pstate->fb);

	/*
	 * Keep a reference for validated submissions: the driver binds this
	 * buffer as FRAME for every display list, so user space never has to
	 * know the framebuffer address.
	 */
	if (gs->scanout != pstate->fb) {
		drm_framebuffer_get(pstate->fb);
		if (gs->scanout)
			drm_framebuffer_put(gs->scanout);
		gs->scanout = pstate->fb;
	}
	struct drm_crtc *crtc = &gs->crtc;

	printk("drm: %s\n", __func__);

#if 0
	struct drm_plane_state *state = gs->plane.state;
	if (pipe->plane.state->fb &&
	    gs->cpp != gs_cpp(pipe->plane.state->fb))
		gs_mode_set(gs, &crtc->mode,
				pipe->plane.state->fb);
#endif

#if 0
	struct drm_rect rect;
	if (drm_atomic_helper_damage_merged(old_state, state, &rect))
		gs_fb_blit_rect(pipe->plane.state->fb, &rect);
#endif

	if (crtc->state->event) {
		spin_lock_irq(&crtc->dev->event_lock);

		drm_crtc_send_vblank_event(crtc, crtc->state->event);
		crtc->state->event = NULL;

		spin_unlock_irq(&crtc->dev->event_lock);
	}
}

static const u32 gs_pixel_formats[] = {
	DRM_FORMAT_XRGB8888,	/* RGB32, fbdev emulation, swizzled */
	DRM_FORMAT_XBGR8888,	/* RGBA32 */
	DRM_FORMAT_ABGR8888,	/* RGBA32 */
	DRM_FORMAT_ABGR1555,	/* RGBA16 */
	DRM_FORMAT_XBGR1555,	/* RGB16 */
};

static const struct drm_plane_helper_funcs gs_plane_helper_funcs = {
#if 1
	.atomic_update = gs_plane_atomic_update,
#else
	.prepare_fb = drm_simple_kms_plane_prepare_fb,
	.cleanup_fb = drm_simple_kms_plane_cleanup_fb,
	.atomic_check = drm_simple_kms_plane_atomic_check,
	.atomic_update = drm_simple_kms_plane_atomic_update,
#endif
};

static const struct drm_plane_funcs gs_plane_funcs = {
	.update_plane		= drm_atomic_helper_update_plane,
	.disable_plane		= drm_atomic_helper_disable_plane,
	.destroy		= drm_plane_cleanup,
	.atomic_create_state	= drm_atomic_helper_plane_create_state,
	.atomic_duplicate_state	= drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state	= drm_atomic_helper_plane_destroy_state,
#if 0
	.format_mod_supported   = drm_simple_kms_format_mod_supported,
#endif
};

int gs_plane_init(struct gs_device *gs)
{
	printk("drm: %s\n", __func__);

	/* FIXME: Look at tve200_display_init */

	drm_plane_helper_add(&gs->plane, &gs_plane_helper_funcs);
	drm_plane_enable_fb_damage_clips(&gs->plane);
	return drm_universal_plane_init(&gs->dev, &gs->plane,
				drm_crtc_mask(&gs->crtc), &gs_plane_funcs,
		gs_pixel_formats, ARRAY_SIZE(gs_pixel_formats),
		NULL, DRM_PLANE_TYPE_PRIMARY, NULL);
}
