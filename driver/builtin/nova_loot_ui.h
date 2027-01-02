/* SPDX-License-Identifier: GPL-2.0 */
#ifndef NOVA_LOOT_UI_H
#define NOVA_LOOT_UI_H

#include <linux/types.h>

struct iosys_map;
struct drm_framebuffer;
struct nova_target;

#define __ZQ_SUB_NONE  0     /*     */
/* 1..11 =       (group id + 1); 100 =       ; 101 =        */
#define __ZQ_SUB_ATT   100
#define __ZQ_SUB_AMMO  101
#define __ZQ_SUB_GRP(n) ((n) + 1)
#define __ZQ_SUB_IS_GRP(n) ((n) >= 1 && (n) <= 11)

#define __ZQ_SUB_ROWS 14

void __gfx_loot_paint_sub(struct iosys_map *map, const struct drm_framebuffer *fb, u32 fourcc);
bool __gfx_loot_touch_sub(int x, int y, int dy);
void __gfx_paint_group_sub(struct iosys_map *map, const struct drm_framebuffer *fb, u32 fourcc);
bool __gfx_touch_group_sub(int x, int y, int dy);
void __gfx_wicon(struct iosys_map *map, const struct drm_framebuffer *fb,
                 u32 x, u32 y, u32 id, u32 word, u32 scale);
void __gfx_back_arrows(struct iosys_map *map, const struct drm_framebuffer *fb,
                       u32 fourcc, const struct nova_target *tg, int nt);

#endif /* NOVA_LOOT_UI_H */
