/* SPDX-License-Identifier: GPL-2.0 */
#ifndef NOVA_GFX_H
#define NOVA_GFX_H

#include <linux/types.h>

struct iosys_map;
struct drm_framebuffer;

u32  __gfx_tone_rot(u32 c, s32 tone);
u32  __gfx_pixel(u32 argb, u32 fourcc);
void __gfx_put_pixel(struct iosys_map *map, const struct drm_framebuffer *fb,
                     u32 x, u32 y, u32 word);
u32  __gfx_isqrt(u32 v);
void __gfx_circle(struct iosys_map *map, const struct drm_framebuffer *fb,
                  u32 cx, u32 cy, u32 r, u32 word);
void __gfx_box(struct iosys_map *map, const struct drm_framebuffer *fb,
               u32 x, u32 y, u32 w, u32 h, u32 word, u32 fill);
u32  __gfx_get_pixel(struct iosys_map *map, const struct drm_framebuffer *fb,
                     u32 x, u32 y);
void __gfx_glass_card(struct iosys_map *map, const struct drm_framebuffer *fb,
                      u32 x, u32 y, u32 w, u32 h, u32 rad,
                      u32 fill, u32 alpha, u32 edge);
u32  __gfx_fbits_to_px(const void *p);
void __gfx_line(struct iosys_map *map, const struct drm_framebuffer *fb,
                u32 x0, u32 y0, u32 x1, u32 y1, u32 word, u32 t);
void __gfx_draw_text(struct iosys_map *map, const struct drm_framebuffer *fb,
                     u32 x, u32 y, const u8 *s, u32 n, u32 word, u32 scale);
void __gfx_draw_cjk(struct iosys_map *map, const struct drm_framebuffer *fb,
                    u32 x, u32 y, u16 cp, u32 word);
void __gfx_draw_menu_label(struct iosys_map *map, const struct drm_framebuffer *fb,
                           u32 x, u32 y, const char *s, u32 word);
void __gfx_draw_menu_small(struct iosys_map *map, const struct drm_framebuffer *fb,
                           u32 x, u32 y, const char *s, u32 word);
void __gfx_draw_utf16(struct iosys_map *map, const struct drm_framebuffer *fb,
                      u32 x, u32 y, const char *s, int bytes, u32 word,
                      u32 scale);
void __gfx_num(struct iosys_map *map, const struct drm_framebuffer *fb,
               u32 x, u32 y, s32 v, u32 word, u32 scale);
void __gfx_q16(struct iosys_map *map, const struct drm_framebuffer *fb,
               u32 x, u32 y, s32 q, u32 word, u32 scale);
void __gfx_cstr(struct iosys_map *map, const struct drm_framebuffer *fb,
                u32 x, u32 y, const char *s, u32 word);
void __gfx_radar_ring(struct iosys_map *map, const struct drm_framebuffer *fb,
                      u32 cx, u32 cy, u32 r, u32 word);

#endif /* NOVA_GFX_H */
