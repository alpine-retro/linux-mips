// SPDX-License-Identifier: GPL-2.0
#ifndef GS_ACCEL_H
#define GS_ACCEL_H

struct drm_gs_accel;
struct gs_device;
struct gs_gem_object;

int gs_accel_submit(struct gs_device *gs, struct gs_gem_object *obj,
		    struct gs_gem_object *src, const struct drm_gs_accel *args);

#endif /* GS_ACCEL_H */
