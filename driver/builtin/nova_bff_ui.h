/* SPDX-License-Identifier: GPL-2.0 */
#ifndef NOVA_BFF_UI_H
#define NOVA_BFF_UI_H

#include <linux/types.h>

struct iosys_map;
struct drm_framebuffer;
struct __gfx_widget;

const char *const *__gfx_bff_rail_names(int gid);
void __gfx_bff_paint_menu(struct iosys_map *map,
                          const struct drm_framebuffer *fb, u32 fourcc,
                          int gid, u32 page, u32 scroll);
bool __gfx_bff_touch(int x, int y, int dy, int dx, int *out_idx);
struct __gfx_widget *__gfx_cur_widgets(int gid, u32 *out_n);
int __gfx_hit_at(int x, int y, u32 page, u32 scroll,
                 struct __gfx_widget *widgets, u32 wn);

#endif /* NOVA_BFF_UI_H */
