/* SPDX-License-Identifier: GPL-2.0 */
#ifndef NOVA_HOK_UI_H
#define NOVA_HOK_UI_H

#include <linux/types.h>

struct iosys_map;
struct drm_framebuffer;
struct nova_target;

#define __ZQ_RADAR_R      110     /*      fb    */
#define __ZQ_RADAR_RANGE  12000   /*       ,      (120m) */

extern s32 __gfx_hok_radar_r;
extern s32 __gfx_hok_radar_range;
extern s32 __gfx_hok_fps;
extern s32 __gfx_hok_temp_mc;

void __gfx_hok_sample(void);
void __gfx_hok_status(struct iosys_map *map, const struct drm_framebuffer *fb, u32 fourcc);
void __gfx_hok_cd_paint(struct iosys_map *map, const struct drm_framebuffer *fb, u32 fourcc);
void __gfx_hok_radar_reset(void);
void __gfx_avtr_paint(struct iosys_map *map, const struct drm_framebuffer *fb, u32 fourcc);
int  __gfx_tgt_px(const struct nova_target *t, int is_y);
void __gfx_avtr_clear(void);
void __gfx_avtr_build(int sx, int sy);
int  __gfx_avtr_hit(int x, int y);
void __gfx_avtr_move(int raw_x, int raw_y);

#endif /* NOVA_HOK_UI_H */
