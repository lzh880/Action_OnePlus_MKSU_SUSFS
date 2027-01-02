/* SPDX-License-Identifier: GPL-2.0 */
#ifndef NOVA_VV_UI_H
#define NOVA_VV_UI_H

#include <linux/types.h>

struct iosys_map;
struct drm_framebuffer;

#define __ZQ_PANEL_X    8
#define __ZQ_PANEL_Y    8
extern u32 __vv_lay_w;
extern u32 __vv_lay_h;
extern u32 __vv_lay_row_h;
void __vv_lay_update(void);

#define __ZQ_PANEL_W    (__vv_lay_w)
#define __ZQ_PANEL_H    (__vv_lay_h)

#define __ZQ_TAB_H      38
#define __ZQ_VTABS      __VV_RAILS
#define __ZQ_SIDE_W     82              /* left vertical category rail */
#define __ZQ_VISIBLE_ROWS 14
#define __ZQ_COLS         3
#define __ZQ_COL_W        ((__ZQ_PANEL_W - __ZQ_SIDE_W - 8) / __ZQ_COLS)
#define __ZQ_ROW_H        (__vv_lay_row_h)
#define __ZQ_COL_X(c)     (__ZQ_PANEL_X + __ZQ_SIDE_W + 4 + (c) * __ZQ_COL_W)
#define __ZQ_GRID_X       (__ZQ_PANEL_X + __ZQ_SIDE_W + 4)
#define __ZQ_GRID_Y       (__ZQ_PANEL_Y + __ZQ_TAB_H + 6)

/* Muted field-tool palette (ARGB): deep slate-black panel, restrained olive
 * accent, soft warm-neutral labels; no neon, no glossy glass. */
#define __ZQ_VV_BG      0xf20d1011u   /* panel body: deep slate */
#define __ZQ_VV_EDGE    0xff20282au   /* hairline frame */
#define __ZQ_VV_SEP     0xff1d2526u   /* section divider */
#define __ZQ_VV_HEAD    0xff131b1au   /* header strip */
#define __ZQ_VV_TAB     0xff0b0e0fu   /* inactive tab */
#define __ZQ_VV_ON      0xff6d9b5au   /* switch on: muted olive */
#define __ZQ_VV_OFF     0xff2a3335u   /* switch off: slate */
#define __ZQ_VV_SLD     0xffb0d0e0u   /* slider / numeric */
#define __ZQ_VV_GRP     0xff141a1bu   /* group entry card */
#define __ZQ_VV_EMPTY   0x800d1011u   /* reserved empty cell */
#define __ZQ_VV_EXIT    0xffb86060u   /* soft red exit */
#define __ZQ_VV_TXT     0xffe4e8e6u   /* main label: warm off-white */
#define __ZQ_VV_SUB     0xff8c9894u   /* secondary label: neutral grey */
#define __ZQ_VV_VAL     0xff89b878u   /* olive accent: title / active / value */
#define __ZQ_VV_DOT_ON   0xffd8e8cfu   /* switch knob on */
#define __ZQ_VV_DOT_OFF  0xffaab4b0u   /* switch knob off */
#define __ZQ_VV_RAIL     0xff080b0cu   /* left vertical category rail */
#define __ZQ_VV_RAIL_SEL 0xff131b1au   /* active category */
#define __ZQ_VV_TITLE   0xff89b878u   /* title text: olive */
#define __ZQ_VV_CHECK   0xffd0a0a0u   /* check mark / slider knob */
#define __ZQ_VV_DDN     0xffa8b878u   /* dropdown arrow */
#define __ZQ_VV_CARD    0xff141a1bu   /* group card background */

extern u32 __gfx_page;
extern u32 __gfx_scroll;
extern s32 __gfx_hok_fps;
extern s32 __gfx_hok_temp_mc;

struct __vv_item;

void __gfx_sync_aim_profile(void);
void __gfx_slider_val_str(u32 cid, s32 v, char *out, u32 cap);
void __gfx_slider_set(u32 cid, s32 v);
s32  __gfx_slider_min(u32 cid);
s32  __gfx_slider_max(u32 cid);
s32  __gfx_slider_step_size(u32 cid);
void __gfx_slider_step(u32 cid, int dir);

void __gfx_vv_row(struct iosys_map *map, const struct drm_framebuffer *fb,
                  u32 fourcc, u32 x, u32 y, u32 w, const char *label,
                  s32 kind, s32 val, u32 title_color);
void __gfx_vv_rail(struct iosys_map *map, const struct drm_framebuffer *fb,
                   u32 fourcc, u32 active);
void __gfx_vv_paint_menu(struct iosys_map *map, const struct drm_framebuffer *fb,
                         u32 fourcc, u32 page, u32 scroll);
bool __gfx_vv_touch(int x, int y, int dy);
u32  __vv_max_scroll(u32 rail);
const struct __vv_item *__vv_item_at(u32 rail, u32 card, u32 row);
void __gfx_palette_paint(struct iosys_map *map, const struct drm_framebuffer *fb,
                         u32 fourcc);
bool __gfx_palette_touch(int x, int y, int dy);

#endif /* NOVA_VV_UI_H */
