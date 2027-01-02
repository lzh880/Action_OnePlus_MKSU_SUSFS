// SPDX-License-Identifier: GPL-2.0
/*
 * nova_loot_ui - loot / attach / ammo sub-page paint + touch and the
 * group (widget group) sub-page. Decoupled from nova_draw.c.
 */
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/string.h>
#include <linux/iosys-map.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_fourcc.h>

#include "nova_cfg.h"
#include "nova_cfg_access.h"
#include "nova_gfx.h"
#include "nova_menu_tables.h"
#include "nova_loot.h"
#include "nova_loot_catalog.h"
#include "nova_weapon_icons.h"
#include "nova_target.h"
#include "nova_vv_ui.h"
#include "nova_loot_ui.h"

extern int __aux_lc_att_toggle(u32 idx) __attribute__((weak));
extern int __aux_lc_att_set_mode(int per_item) __attribute__((weak));
extern int __aux_lc_ammo_set_mode(int per_item) __attribute__((weak));
extern int __aux_lc_att_mode(void) __attribute__((weak));
extern int __aux_lc_ammo_mode(void) __attribute__((weak));
extern int __aux_lc_att_selected(u32 item_id) __attribute__((weak));
extern int __aux_lc_ammo_selected(u32 item_id) __attribute__((weak));
extern void __aux_lc_att_select_all(void) __attribute__((weak));
extern void __aux_lc_ammo_select_all(void) __attribute__((weak));
extern void __aux_lc_ammo_toggle(u32 idx) __attribute__((weak));
extern void __aux_set_aim_en(int enable);
extern void __aux_set_recoil_en(int enable);
extern u32 __gfx_sub;
extern u32 __gfx_sub_scroll;
extern u32 __gfx_fb_w, __gfx_fb_h;
extern void __gfx_load_custom(int is_class);

#define __ZQ_SUB_ROWS 14
const struct nova_loot_entry *__gfx_sub_entry(u32 sub, u32 idx)
{
    u32 i, pos = 0;
    for (i = 0; i < NOVA_LOOT_CAT_N; i++) {
        const struct nova_loot_entry *e = &__aux_loot_cat[i];
        u32 c = e->category;
        if (c != NOVA_LC_ATTACH && c != NOVA_LC_MAG && c != NOVA_LC_AMMO)
            continue;
        if (sub == __ZQ_SUB_AMMO) {
            if (c == NOVA_LC_AMMO) {
                if (pos == idx) return e;
                pos++;
            }
        } else {
            if (c != NOVA_LC_AMMO) {
                if (pos == idx) return e;
                pos++;
            }
        }
    }
    return NULL;
}
u32 __gfx_sub_count(u32 sub)
{
    return sub == __ZQ_SUB_AMMO ? NOVA_LOOT_AMMO_N : NOVA_LOOT_ATT_N;
}
u32 __gfx_sub_max_scroll(u32 sub)
{
    u32 n = __gfx_sub_count(sub);
    return n > __ZQ_SUB_ROWS ? n - __ZQ_SUB_ROWS : 0;
}
int __gfx_sub_selected(u32 sub, u32 idx)
{
    const struct nova_loot_entry *e = __gfx_sub_entry(sub, idx);
    if (!e) return 0;
    return sub == __ZQ_SUB_AMMO ? __aux_lc_ammo_selected(e->item_id)
                                : __aux_lc_att_selected(e->item_id);
}
void __maybe_unused __gfx_loot_paint_sub(struct iosys_map *map,
                                const struct drm_framebuffer *fb, u32 fourcc)
{
    u32 sub = READ_ONCE(__gfx_sub);
    u32 scroll = READ_ONCE(__gfx_sub_scroll);
    u32 edge     = __gfx_pixel(__ZQ_VV_EDGE, fourcc);
    u32 sep      = __gfx_pixel(__ZQ_VV_SEP, fourcc);
    u32 bg       = __gfx_pixel(__ZQ_VV_BG, fourcc);
    u32 head     = __gfx_pixel(__ZQ_VV_HEAD, fourcc);
    u32 txt      = __gfx_pixel(__ZQ_VV_TXT, fourcc);
    u32 sub_clr  = __gfx_pixel(__ZQ_VV_SUB, fourcc);
    u32 r, c, maxs = __gfx_sub_max_scroll(sub);
    const char *title = (sub == __ZQ_SUB_AMMO) ? "子弹单独绘制" : "配件单独绘制";
    /* VV               +         */
    u32 cols = __ZQ_COLS, cellw = __ZQ_COL_W, gridx = __ZQ_GRID_X;

    if (scroll > maxs) { scroll = maxs; WRITE_ONCE(__gfx_sub_scroll, maxs); }
    __gfx_glass_card(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                    __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg, 220, edge);
    __gfx_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                    __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, 6, head, 216, 0);
    __gfx_box(map, fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + __ZQ_TAB_H,
             __ZQ_PANEL_W - 12, 1, sep, 1);
    __gfx_draw_menu_label(map, fb, __ZQ_PANEL_X + 8, __ZQ_PANEL_Y + 5,
                         title, __gfx_pixel(__ZQ_VV_TITLE, fourcc));
    __gfx_draw_menu_label(map, fb, __ZQ_PANEL_X + __ZQ_PANEL_W - 72,
                         __ZQ_PANEL_Y + 5, "<返回", txt);

    for (r = 0; r < __ZQ_SUB_ROWS; r++) {
        for (c = 0; c < cols; c++) {
            u32 idx = (scroll + r) * cols + c;
            u32 cx = gridx + c * cellw;
            u32 cy = __ZQ_GRID_Y + r * __ZQ_ROW_H;
            const struct nova_loot_entry *e = __gfx_sub_entry(sub, idx);
            if (!e) continue;
            __gfx_vv_row(map, fb, fourcc, cx, cy, cellw,
                        e->zh ? e->zh : e->tag,
                        __gfx_sub_selected(sub, idx) ? 2 : 1, 0, 0);
        }
    }
    __gfx_draw_menu_label(map, fb, __ZQ_PANEL_X + 6,
                         __ZQ_PANEL_Y + __ZQ_PANEL_H - 14, "第", sub_clr);
    __gfx_num(map, fb, __ZQ_PANEL_X + 26,
             __ZQ_PANEL_Y + __ZQ_PANEL_H - 12, (s32)(scroll + 1), sub_clr, 1);
    __gfx_draw_menu_label(map, fb, __ZQ_PANEL_X + 38,
                         __ZQ_PANEL_Y + __ZQ_PANEL_H - 14, "页 上下滑", sub_clr);
}
bool __maybe_unused __gfx_loot_touch_sub(int x, int y, int dy)
{
    u32 sub = READ_ONCE(__gfx_sub);
    u32 scroll = READ_ONCE(__gfx_sub_scroll);
    u32 idx, c, r;
    const struct nova_loot_entry *e;

    /*   /     */
    if (dy > 24 || dy < -24) {
        if (dy < 0) {
            u32 mx = __gfx_sub_max_scroll(sub);
            WRITE_ONCE(__gfx_sub_scroll, scroll < mx ? scroll + 1 : mx);
        } else {
            WRITE_ONCE(__gfx_sub_scroll, scroll ? scroll - 1 : 0);
        }
        return true;
    }
    /*           */
    if ((u32)y < __ZQ_PANEL_Y + __ZQ_TAB_H &&
        (u32)x >= __ZQ_PANEL_X && (u32)x <= __ZQ_PANEL_X + __ZQ_PANEL_W) {
        WRITE_ONCE(__gfx_sub, __ZQ_SUB_GRP(1));
        WRITE_ONCE(__gfx_sub_scroll, 0);
        return true;
    }
    if ((u32)y < __ZQ_GRID_Y ||
        (u32)y >= __ZQ_GRID_Y + __ZQ_SUB_ROWS * __ZQ_ROW_H ||
        (u32)x < __ZQ_GRID_X ||
        (u32)x >= __ZQ_GRID_X + __ZQ_COLS * __ZQ_COL_W)
        return false;
    c = (u32)(x - __ZQ_GRID_X) / __ZQ_COL_W;
    r = (u32)(y - __ZQ_GRID_Y) / __ZQ_ROW_H;
    if (c >= 2 || r >= __ZQ_SUB_ROWS)
        return false;
    idx = (scroll + r) * 2 + c;
    e = __gfx_sub_entry(sub, idx);
    if (!e)
        return false;
    if (sub == __ZQ_SUB_AMMO) {
        __aux_lc_ammo_toggle(idx);
        __gfx_cfg_set(44, 1);
    } else {
        __aux_lc_att_toggle(idx);
        __gfx_cfg_set(43, 1);
    }
    return true;
}

u32 __gfx_group_rows(u32 sub)
{
    u32 gid = sub - 1, n = 0, k;
    for (k = 0; k < __gfx_widgets_pubg_n; k++)
        if (__gfx_widgets_pubg[k].page == (u8)(16 + gid)) n++;
    return (n + __ZQ_COLS - 1) / __ZQ_COLS;
}

const struct __gfx_widget *__gfx_group_widget(u32 sub, u32 idx)
{
    u32 gid = sub - 1, pos = 0, k;
    for (k = 0; k < __gfx_widgets_pubg_n; k++) {
        if (__gfx_widgets_pubg[k].page != (u8)(16 + gid)) continue;
        if (pos == idx) return &__gfx_widgets_pubg[k];
        pos++;
    }
    return NULL;
}

void __maybe_unused __gfx_paint_group_sub(struct iosys_map *map,
                                 const struct drm_framebuffer *fb, u32 fourcc)
{
    u32 sub = READ_ONCE(__gfx_sub);
    u32 scroll = READ_ONCE(__gfx_sub_scroll);
    u32 maxs = __gfx_group_rows(sub) > __ZQ_SUB_ROWS ?
               __gfx_group_rows(sub) - __ZQ_SUB_ROWS : 0;
    u32 bg  = __gfx_pixel(__ZQ_VV_BG, fourcc);
    u32 bd  = __gfx_pixel(__ZQ_VV_EDGE, fourcc);
    u32 sep = __gfx_pixel(__ZQ_VV_SEP, fourcc);
    u32 hd  = __gfx_pixel(__ZQ_VV_HEAD, fourcc);
    u32 txt = __gfx_pixel(__ZQ_VV_TXT, fourcc);
    u32 sub2 = __gfx_pixel(__ZQ_VV_SUB, fourcc);
    u32 val = __gfx_pixel(__ZQ_VV_VAL, fourcc);
    u32 r, c, gi = sub - 1;
    const char *title = "功能";
    for (gi = 0; gi < __gfx_widgets_pubg_n; gi++)
        if (__gfx_widgets_pubg[gi].kind == __ZQ_W_GROUP &&
            __gfx_widgets_pubg[gi].cfg_id == sub - 1) {
            title = __gfx_widgets_pubg[gi].label;
            break;
        }
    if (scroll > maxs) { scroll = maxs; WRITE_ONCE(__gfx_sub_scroll, maxs); }
    __gfx_glass_card(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                    __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg, 220, bd);
    __gfx_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                    __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, 6, hd, 216, 0);
    __gfx_box(map, fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + __ZQ_TAB_H,
             __ZQ_PANEL_W - 12, 1, sep, 1);
    __gfx_draw_menu_label(map, fb, __ZQ_PANEL_X + 8, __ZQ_PANEL_Y + 5,
                         title, __gfx_pixel(__ZQ_VV_TITLE, fourcc));
    __gfx_draw_menu_label(map, fb, __ZQ_PANEL_X + __ZQ_PANEL_W - 72,
                         __ZQ_PANEL_Y + 5, "<返回", txt);
    /* VV               +       /   */
    for (r = 0; r < __ZQ_SUB_ROWS; r++) {
        for (c = 0; c < __ZQ_COLS; c++) {
            u32 idx = (scroll + r) * __ZQ_COLS + c;
            u32 cx = __ZQ_COL_X(c);
            u32 cy = __ZQ_GRID_Y + r * __ZQ_ROW_H;
            const struct __gfx_widget *w = __gfx_group_widget(sub, idx);
            s32 v = 0;
            if (!w) continue;
            v = __gfx_cfg_get(w->cfg_id);
            if (w->kind == __ZQ_W_SLIDER) {
                __gfx_vv_row(map, fb, fourcc, cx, cy, __ZQ_COL_W, w->label,
                            3, (s32)w->cfg_id, 0);
            } else if (w->kind == __ZQ_W_TOGGLE || w->kind == __ZQ_W_SUBATT ||
                       w->kind == __ZQ_W_SUBAMMO) {
                __gfx_vv_row(map, fb, fourcc, cx, cy, __ZQ_COL_W, w->label,
                            v ? 2 : 1, 0, 0);
            } else {
                __gfx_vv_row(map, fb, fourcc, cx, cy, __ZQ_COL_W, w->label,
                            -1, 0, val);
            }
        }
    }
    __gfx_draw_menu_label(map, fb, __ZQ_PANEL_X + 6,
                         __ZQ_PANEL_Y + __ZQ_PANEL_H - 14, "第", sub2);
    __gfx_num(map, fb, __ZQ_PANEL_X + 26,
             __ZQ_PANEL_Y + __ZQ_PANEL_H - 12, (s32)(scroll + 1), sub2, 1);
    __gfx_draw_menu_label(map, fb, __ZQ_PANEL_X + 38,
                         __ZQ_PANEL_Y + __ZQ_PANEL_H - 14, "页 上下滑", sub2);
}

bool __maybe_unused __gfx_touch_group_sub(int x, int y, int dy)
{
    u32 sub = READ_ONCE(__gfx_sub);
    u32 scroll = READ_ONCE(__gfx_sub_scroll);
    u32 idx, r, c, maxs;
    const struct __gfx_widget *w;
    /*      */
    if ((u32)y < __ZQ_PANEL_Y + __ZQ_TAB_H &&
        (u32)x >= __ZQ_PANEL_X && (u32)x <= __ZQ_PANEL_X + __ZQ_PANEL_W) {
        WRITE_ONCE(__gfx_sub, __ZQ_SUB_NONE);
        WRITE_ONCE(__gfx_sub_scroll, 0);
        return true;
    }
    maxs = __gfx_group_rows(sub) > __ZQ_SUB_ROWS ?
           __gfx_group_rows(sub) - __ZQ_SUB_ROWS : 0;
    if (dy > 24 || dy < -24) {
        if (dy < 0) WRITE_ONCE(__gfx_sub_scroll, scroll < maxs ? scroll + 1 : maxs);
        else        WRITE_ONCE(__gfx_sub_scroll, scroll ? scroll - 1 : 0);
        return true;
    }
    if ((u32)y < __ZQ_GRID_Y ||
        (u32)y >= __ZQ_GRID_Y + __ZQ_SUB_ROWS * __ZQ_ROW_H ||
        (u32)x < __ZQ_GRID_X ||
        (u32)x >= __ZQ_GRID_X + __ZQ_COLS * __ZQ_COL_W) return false;
    c = (u32)(x - __ZQ_GRID_X) / __ZQ_COL_W;
    r = (u32)(y - __ZQ_GRID_Y) / __ZQ_ROW_H;
    if (c >= __ZQ_COLS || r >= __ZQ_SUB_ROWS) return false;
    idx = (scroll + r) * __ZQ_COLS + c;
    w = __gfx_group_widget(sub, idx);
    if (!w) return false;
    if (w->kind == __ZQ_W_SLIDER) {
        /*                           */
        int half = (int)((u32)(x - __ZQ_GRID_X) % __ZQ_COL_W);
        __gfx_slider_step(w->cfg_id, half >= __ZQ_COL_W / 2 ? 1 : -1);
        return true;
    }
    if (w->kind == __ZQ_W_SUBATT || w->kind == __ZQ_W_SUBAMMO) {
        int cid = (int)w->cfg_id;
        int nv = __gfx_cfg_get(cid) ? 0 : 1;
        __gfx_cfg_set(cid, nv);
        if (nv) {
            if (cid == 41) {
                if (!__aux_lc_att_mode())
                    __aux_lc_att_set_mode(1);
                WRITE_ONCE(__gfx_sub, __ZQ_SUB_ATT);
            } else {
                if (!__aux_lc_ammo_mode())
                    __aux_lc_ammo_set_mode(1);
                WRITE_ONCE(__gfx_sub, __ZQ_SUB_AMMO);
            }
            WRITE_ONCE(__gfx_sub_scroll, 0);
            if (!__gfx_cfg_get(40)) __gfx_cfg_set(40, 1);
        } else {
            WRITE_ONCE(__gfx_sub, __ZQ_SUB_NONE);
            if (cid == 41) {
                if (1) __aux_lc_att_set_mode(0);
                if (1) __aux_lc_att_select_all();
            } else {
                if (1) __aux_lc_ammo_set_mode(0);
                if (1) __aux_lc_ammo_select_all();
            }
        }
        return true;
    }
    /*     :             (   aim/  /    /    ) */
    {
        int cid = (int)w->cfg_id;
        int nv = __gfx_cfg_get(cid) ? 0 : 1;
        __gfx_cfg_set(cid, nv);
        if (cid == 5 || cid == 87) {
            __gfx_cfg_set(5, nv); __gfx_cfg_set(87, nv);
            if (1) __htp_set_enabled(nv);
        } else if (cid == 12) __aux_set_aim_en(nv);
        else if (cid == 13) __aux_set_recoil_en(nv);
        else if (cid == 40 && nv) {
            __aux_lc_att_select_all(); __aux_lc_ammo_select_all();
        } else if (cid == 62 || cid == 63)
            __gfx_load_custom((cid == 62) ? 0 : 1);
        else if (cid >= 64 && cid <= 71)
            __gfx_sync_aim_profile();
    }
    return true;
}

void __gfx_wicon(struct iosys_map *map, const struct drm_framebuffer *fb,
                       u32 x, u32 y, u32 id, u32 word, u32 scale)
{
    int i, j;
    if (id < 1 || id > NOVA_WICON_N) return;
    if (scale < 1) scale = 1;
    for (i = 0; i < NOVA_WICON_H; i++) {
        u8 hi = __aux_wicons[id - 1].bits[i][0];
        u8 lo = __aux_wicons[id - 1].bits[i][1];
        for (j = 0; j < 8; j++) {
            if (hi & (0x80u >> j))
                __gfx_put_pixel(map, fb, x + (u32)j * scale,
                               y + (u32)i * scale, word);
            if (lo & (0x80u >> j))
                __gfx_put_pixel(map, fb, x + (8 + (u32)j) * scale,
                               y + (u32)i * scale, word);
        }
    }
}
/*       ,   Q16           (     ,    ) */
void __gfx_back_arrows(struct iosys_map *map,
                             const struct drm_framebuffer *fb, u32 fourcc,
                             const struct nova_target *tg, int nt)
{
    s32 cx = (s32)(READ_ONCE(__gfx_fb_w) / 2) << 16;
    s32 cy = (s32)(READ_ONCE(__gfx_fb_h) / 2) << 16;
    s32 rad = (s32)(__cfg_get_val(__NC_BKSZ) * 24 + 50) << 16;
    s32 maxd = __cfg_get_val(__NC_BKDS);
    {
        /* v12: cfg170 背敌大小(+%), cfg169 背敌左右(px). */
        int sv170 = __gfx_cfg_get(170);
        int sv169 = __gfx_cfg_get(169);
        if (sv170 >= 50 && sv170 <= 200)
            rad = (rad * sv170) / 100;
        (void)sv169;
    }
    if (maxd <= 0) maxd = 150;
    {
        int i;
        for (i = 0; i < nt; i++) {
            const struct nova_target *t = &tg[i];
            s32 ux, uy, ax, ay, px, py, tx, ty, dist;
            u32 col;
            if (!t->offscreen) continue;
            if (t->dist_m > maxd) continue;
            memcpy(&ux, &t->dir_x, sizeof(ux));
            memcpy(&uy, &t->dir_y, sizeof(uy));
            ax = cx + (s32)(((s64)rad * ux) >> 16);
            ay = cy + (s32)(((s64)rad * uy) >> 16);
            px = ax >> 16; py = ay >> 16;
            col = __gfx_pixel(__cfg_get()->color_back, fourcc);
            __gfx_circle(map, fb, px, py, 3, col);
            /*     :          ,      (        ) */
            tx = -(ux * 8);
            ty = -(uy * 8);
            __gfx_line(map, fb, px, py,
                      (u32)((s32)px + tx - (s32)ty / 3),
                      (u32)((s32)py + ty + (s32)tx / 3), col, 1);
            __gfx_line(map, fb, px, py,
                      (u32)((s32)px + tx + (s32)ty / 3),
                      (u32)((s32)py + ty - (s32)tx / 3), col, 1);
            dist = t->dist_m;
            __gfx_num(map, fb, px + 4, py + 4, dist, col, 1);
        }
    }
}
