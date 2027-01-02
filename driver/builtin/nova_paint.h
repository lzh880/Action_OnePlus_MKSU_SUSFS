/* SPDX-License-Identifier: GPL-2.0 */
/*
 * nova_paint.h - framebuffer paint entry (__gfx_paint_fb) export.
 * Decoupled from nova_draw.c.
 */
#ifndef NOVA_PAINT_H
#define NOVA_PAINT_H

#include <linux/types.h>

struct drm_framebuffer;

void __gfx_paint_fb(struct drm_framebuffer *fb);

#endif /* NOVA_PAINT_H */
