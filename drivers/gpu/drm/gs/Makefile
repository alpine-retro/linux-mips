# SPDX-License-Identifier: GPL-2.0-only

# The R5900 (Emotion Engine) short-loop erratum can make a tight polling loop
# run only once or twice. Every GS/VIF1 completion wait in this driver is such
# a loop, so assemble the whole module with the GNU as workaround.
ccflags-y += -mfix-r5900

gs-y := gs_drm.o gs_gem.o gs_vram.o gs_transfer.o gs_ioctl.o gs_accel.o gs_cmd.o gs_fence.o gs_connector.o gs_mode.o gs_pipe.o gs_plane.o gs_crtc.o gs_fbdev.o

obj-$(CONFIG_DRM_GS) := gs.o
