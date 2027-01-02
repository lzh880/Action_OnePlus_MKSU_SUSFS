/* SPDX-License-Identifier: GPL-2.0 */
/*
 * nova_touch_ui.h - touch input state machine + input handler exports.
 * Decoupled from nova_draw.c.
 */
#ifndef NOVA_TOUCH_UI_H
#define NOVA_TOUCH_UI_H

#include <linux/types.h>
#include <linux/input.h>

struct iosys_map;
struct drm_framebuffer;

extern unsigned long __gfx_touch_active;
extern u32 __gfx_dn_valid;
extern struct input_handler __gfx_ih;
void __gfx_tp_grab_sync(void);
void __gfx_rl_geom(struct iosys_map *map, const struct drm_framebuffer *fb);
void __gfx_map_touch(int *x, int *y);

#endif /* NOVA_TOUCH_UI_H */
