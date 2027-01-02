// SPDX-License-Identifier: GPL-2.0
/*
 * nova_bff_ui - BigFatFish light-glass menu (gid 2/3/4): 3-card layout,
 * rail tabs, touch hit-testing. Decoupled from nova_draw.c.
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
#include "nova_vv_ui.h"
#include "nova_menu_tables.h"
#include "nova_hok_ui.h"
#include "nova_bff_ui.h"

extern int __aux_game_alive(void);
extern int __aux_game_id(void);

#include "nova_bff_assets.h"

void __gfx_bff_blit(struct iosys_map *map,
                          const struct drm_framebuffer *fb, u32 x, u32 y,
                          const unsigned short *px, u32 w, u32 h,
                          const u32 *pal, u32 ncolors)
{
    u32 i, j;
    for (j = 0; j < h; j++) {
        for (i = 0; i < w; i++) {
            unsigned short v = px[j * w + i];
            u32 ci = v & 0x0fu, al = (v >> 4) & 0x0fu;
            if (!al) continue;
            __gfx_put_pixel(map, fb, x + i, y + j,
                           (pal[ci < ncolors ? ci : 0] & 0x00ffffffu) |
                           (al >= 3 ? 0xff000000u : al == 2 ? 0xb0000000u : 0x60000000u));
        }
    }
}

/* ------------------------------------------------------------------ */
/* BigFatFish 6.0 light-glass menu (gid 2/3/4 only; PUBG VV untouched) */
/* ------------------------------------------------------------------ */
#define __ZQ_BFF_BG      0xf2f6f8fau   /* 1380.jpg: near-white #f6f8fa panel */
#define __ZQ_BFF_RAIL    0xf6f7f9u   /* light left rail */
#define __ZQ_BFF_CARD    0xffffffffu /* pure white card */
#define __ZQ_BFF_BLUE    0xff0066dcu /* sampled 1380.jpg blue #0066dc */
#define __ZQ_BFF_EDGE    0xffe4e7ecu /* hairline */
#define __ZQ_BFF_SEP     0xffe9ecf0u /* card divider */
#define __ZQ_BFF_INK     0xff16181au /* dark label */
#define __ZQ_BFF_SUB     0xff7e838cu /* hint grey */
#define __ZQ_BFF_VAL     0xff0066dcu /* numeric blue */
#define __ZQ_BFF_SW_OFF  0xffc0c2c6u /* switch off grey pill */
#define __ZQ_BFF_SLD_BG  0xffd7d9deu /* slider rail */
#define __ZQ_BFF_SLD_FG  0xff0066dcu /* slider fill */
#define __ZQ_BFF_RAIL_W  96
#define __ZQ_BFF_TAB_H   42
#define __ZQ_BFF_ROW_H   24
#define __ZQ_BFF_CARD_GAP 6
#define __ZQ_BFF_CARD_W  ((__ZQ_PANEL_W - __ZQ_BFF_RAIL_W - 8 - 2 * __ZQ_BFF_CARD_GAP) / 3)
#define __ZQ_BFF_CARD_X(c) (__ZQ_PANEL_X + __ZQ_BFF_RAIL_W + 4 + (c) * (__ZQ_BFF_CARD_W + __ZQ_BFF_CARD_GAP))
#define __ZQ_BFF_CARD_Y   (__ZQ_PANEL_Y + __ZQ_BFF_TAB_H + 6)
#define __ZQ_BFF_ROWS     15
#define __ZQ_BFF_INFO_H   (118)


const char *const *__gfx_bff_rail_names(int gid)
{
    if (gid == 2) return __gfx_bff_tabs_hok;
    if (gid == 3) return __gfx_bff_tabs_dfm;
    return __gfx_bff_tabs_vct;
}

u32 __gfx_bff_pixel(u32 c, u32 fourcc)
{
    return __gfx_pixel(c, fourcc);
}

/* One widget per compact card row. */
void __gfx_bff_row(struct iosys_map *map, const struct drm_framebuffer *fb,
                         u32 fourcc, u32 x, u32 y, u32 w, const char *label,
                         int kind, s32 val, u32 cid)
{
    u32 sw = 32, sx = x + w - sw - 4, sy = y + 4;
    __gfx_draw_menu_small(map, fb, x + 4, y + 4, label,
                         __gfx_bff_pixel(__ZQ_BFF_INK, fourcc));
    if (kind == 2 || kind == 1) {
        u32 pal_on[2] = { 0xffe6e6e6u, 0xff0066dcu };
        u32 pal_off[2] = { 0xffc0c2c6u, 0xff9a9da4u };
        if (kind == 2)
            __gfx_bff_blit(map, fb, sx, sy, __gfx_bff_switch_on,
                          __ZQ_BFF_SWITCH_ON_W, __ZQ_BFF_SWITCH_ON_H, pal_on, 2);
        else
            __gfx_bff_blit(map, fb, sx, sy, __gfx_bff_switch_off,
                          __ZQ_BFF_SWITCH_OFF_W, __ZQ_BFF_SWITCH_OFF_H, pal_off, 2);
    } else if (kind == 3) {
        u32 bx = x + 4, by = y + 17, bw = w - 8, bh = 3;
        s32 vmin = __gfx_slider_min(cid), vmax = __gfx_slider_max(cid);
        u32 pct = 0, kx;
        s32 cv = __gfx_cfg_get(cid);
        char vs[16];
        if (vmax > vmin)
            pct = (u32)(((s64)(cv - vmin) * 100) / (vmax - vmin));
        if (pct > 100) pct = 100;
        kx = bx + (bw * pct / 100);
        if (kx > bx + bw - 4) kx = bx + bw - 4;
        __gfx_slider_val_str(cid, cv, vs, sizeof(vs));
        __gfx_draw_text(map, fb, x + w - 6 - (u32)(strlen(vs) * 6), y + 4,
                       (const u8 *)vs, (int)strlen(vs),
                       __gfx_bff_pixel(__ZQ_BFF_VAL, fourcc), 1);
        __gfx_glass_card(map, fb, bx, by, bw, bh, 1,
                        __gfx_bff_pixel(__ZQ_BFF_SLD_BG, fourcc), 240, 0);
        if (pct)
            __gfx_glass_card(map, fb, bx, by, kx - bx, bh, 1,
                            __gfx_bff_pixel(__ZQ_BFF_SLD_FG, fourcc), 245, 0);
        __gfx_glass_card(map, fb, kx - 3, by - 2, 7, 7, 3,
                        __gfx_bff_pixel(__ZQ_BFF_CARD, fourcc), 250, 0);
    }
}

/* 3-column cards split from __gfx_cur_widgets(gid) by page. */
void __gfx_bff_paint_menu(struct iosys_map *map,
                                const struct drm_framebuffer *fb, u32 fourcc,
                                int gid, u32 page, u32 scroll)
{
    u32 c, wn, k, row, card_idx;
    struct __gfx_widget *widgets = __gfx_cur_widgets(gid, &wn);
    const char *const *rn = __gfx_bff_rail_names(gid);
    u32 bg = __gfx_bff_pixel(__ZQ_BFF_BG, fourcc);
    u32 rail = __gfx_bff_pixel(__ZQ_BFF_RAIL, fourcc);
    u32 card = __gfx_bff_pixel(__ZQ_BFF_CARD, fourcc);
    u32 blue = __gfx_bff_pixel(__ZQ_BFF_BLUE, fourcc);
    u32 ink = __gfx_bff_pixel(__ZQ_BFF_INK, fourcc);
    u32 sub = __gfx_bff_pixel(__ZQ_BFF_SUB, fourcc);
    u32 sep = __gfx_bff_pixel(__ZQ_BFF_SEP, fourcc);

    __gfx_glass_card(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                    __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg, 236,
                    __gfx_bff_pixel(__ZQ_BFF_EDGE, fourcc));
    __gfx_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                    __ZQ_BFF_RAIL_W - 2, __ZQ_PANEL_H - 4, 8, rail, 250, 0);

    __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + 8, __ZQ_PANEL_Y + 8,
                         "BIGFATFISH", ink);
    for (k = 0; k < 6; k++) {
        u32 cy = __ZQ_PANEL_Y + 36 + k * 26;
        if (k == page) {
            __gfx_glass_card(map, fb, __ZQ_PANEL_X + 6, cy - 2,
                            __ZQ_BFF_RAIL_W - 12, 24, 5, blue, 250, 0);
            __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + 14, cy + 3,
                                 rn[k], card);
        } else {
            __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + 14, cy + 3,
                                 rn[k], sub);
        }
    }
    /* v11: rail-bottom status readout (FPS/temp/alive), same as VV rail */
    {
        char l1[16], l2[16], l3[4];
        s32 f = __gfx_hok_fps;
        s32 t = __gfx_hok_temp_mc / 1000;
        u32 n1 = 0, n2 = 0;
        u32 sy = __ZQ_PANEL_Y + __ZQ_PANEL_H - 56;
        if (f < 0) f = 0;
        if (f > 999) f = 999;
        memcpy(l1, "FPS ", 4); n1 = 4;
        if (f >= 100) { l1[n1++] = (char)('0' + f / 100); f %= 100; }
        if (f >= 10 || n1 > 4) { l1[n1++] = (char)('0' + f / 10); f %= 10; }
        l1[n1++] = (char)('0' + f);
        l1[n1] = 0;
        if (t < 0) t = 0;
        if (t > 999) t = 999;
        memcpy(l2, "TMP ", 4); n2 = 4;
        if (t >= 100) { l2[n2++] = (char)('0' + t / 100); t %= 100; }
        if (t >= 10 || n2 > 4) { l2[n2++] = (char)('0' + t / 10); t %= 10; }
        l2[n2++] = (char)('0' + t);
        l2[n2++] = 'C';
        l2[n2] = 0;
        memcpy(l3, __aux_game_alive && __aux_game_alive() ? "ACT" : "IDL", 3);
        l3[3] = 0;
        __gfx_draw_text(map, fb, __ZQ_PANEL_X + 8, sy,
                       (const u8 *)l1, (int)n1,
                       __gfx_bff_pixel(__ZQ_BFF_VAL, fourcc), 1);
        __gfx_draw_text(map, fb, __ZQ_PANEL_X + 8, sy + 13,
                       (const u8 *)l2, (int)n2,
                       __gfx_bff_pixel(__ZQ_BFF_VAL, fourcc), 1);
        __gfx_draw_text(map, fb, __ZQ_PANEL_X + 8, sy + 26,
                       (const u8 *)l3, 3,
                       __aux_game_alive && __aux_game_alive() ?
                           __gfx_bff_pixel(0xff19f0c8, fourcc) :
                           __gfx_bff_pixel(0xffff5050, fourcc), 1);
    }

    __gfx_draw_menu_label(map, fb, __ZQ_PANEL_X + __ZQ_BFF_RAIL_W + 10,
                         __ZQ_PANEL_Y + 10, rn[page], ink);
    __gfx_glass_card(map, fb, __ZQ_PANEL_X + __ZQ_PANEL_W - 52,
                    __ZQ_PANEL_Y + 8, 44, 22, 5, card, 245, 0);
    __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + __ZQ_PANEL_W - 42,
                         __ZQ_PANEL_Y + 14, "退出", sub);

    for (c = 0; c < 3; c++) {
        u32 cx = __ZQ_BFF_CARD_X(c);
        u32 n = 0, vis;
        /* v11: decrypt rail gets its own card titles */
        const char *ctitle = (page == 5) ?
                             ((c == 0) ? "解密开关" :
                              (c == 1) ? "解密状态" : "状态信息") :
                             (c == 0) ? "功能开关" :
                              (c == 1) ? (gid == 2 ? "雷达与系统" : "功能开关 2") : "状态信息";
        /* count widgets in this card column for this page */
        for (k = 0; k < wn; k++) {
            if (widgets[k].page != (page + 1)) continue;
            card_idx = (widgets[k].col >= 2) ? 1 : 0;
            if (card_idx == c) n++;
        }
        if (c == 2) n = 3;
        vis = n > scroll ? n - scroll : 0;
        if (vis > __ZQ_BFF_ROWS) vis = __ZQ_BFF_ROWS;
        __gfx_glass_card(map, fb, cx, __ZQ_BFF_CARD_Y,
                        __ZQ_BFF_CARD_W,
                        (c == 2 ? __ZQ_BFF_INFO_H : 20 + vis * __ZQ_BFF_ROW_H + 4),
                        8, card, 248, 0);
        __gfx_draw_menu_small(map, fb, cx + 6, __ZQ_BFF_CARD_Y + 4,
                             ctitle, sub);
        __gfx_box(map, fb, cx + 4, __ZQ_BFF_CARD_Y + 18,
                 __ZQ_BFF_CARD_W - 8, 1, sep, 1);
        if (c == 2) {
            char sb[32];
            __gfx_draw_menu_small(map, fb, cx + 6,
                                 __ZQ_BFF_CARD_Y + 24, "游戏识别", sub);
            __gfx_draw_menu_small(map, fb, cx + 6,
                                 __ZQ_BFF_CARD_Y + 52, "状态", sub);
            __gfx_draw_menu_small(map, fb, cx + 6,
                                 __ZQ_BFF_CARD_Y + 80, "模式", sub);
            sb[0] = 0;
            if (gid == 2) strcpy(sb, "王者荣耀");
            else if (gid == 3) strcpy(sb, "三角洲行动");
            else strcpy(sb, "无畏契约");
            __gfx_draw_menu_small(map, fb, cx + 6,
                                 __ZQ_BFF_CARD_Y + 38, sb, ink);
            __gfx_draw_menu_small(map, fb, cx + 6,
                                 __ZQ_BFF_CARD_Y + 66, "已连接", blue);
            /* v11: decrypt rail shows engine-pending placeholder */
            if (page == 5)
                __gfx_draw_menu_small(map, fb, cx + 6,
                                     __ZQ_BFF_CARD_Y + 94, "引擎待接入", sub);
            else
                __gfx_draw_menu_small(map, fb, cx + 6,
                                     __ZQ_BFF_CARD_Y + 94, "安全模式", ink);
            /* keep HOK vision gate + enemy CD HUD status on screen */
            if (gid == 2) {
                __gfx_hok_status(map, fb, fourcc);
                __gfx_hok_cd_paint(map, fb, fourcc);
            }
            continue;
        }
        row = 0;
        for (k = 0; k < wn; k++) {
            const struct __gfx_widget *w = &widgets[k];
            s32 v;
            int kind;
            if (w->page != (page + 1)) continue;
            card_idx = (w->col >= 2) ? 1 : 0;
            if (card_idx != c) continue;
            if (row < scroll) { row++; continue; }
            if (row >= scroll + __ZQ_BFF_ROWS) break;
            v = __gfx_cfg_get(w->cfg_id);
            kind = -1;
            if (w->kind == __ZQ_W_TOGGLE || w->kind == __ZQ_W_GROUP)
                kind = v ? 2 : 1;
            else if (w->kind == __ZQ_W_SLIDER ||
                     w->kind == __ZQ_W_PLUS || w->kind == __ZQ_W_MINUS)
                kind = 3;
            __gfx_bff_row(map, fb, fourcc, cx + 2,
                         __ZQ_BFF_CARD_Y + 20 + (row - scroll) * __ZQ_BFF_ROW_H,
                         __ZQ_BFF_CARD_W - 4, w->label, kind,
                         (kind == 3) ? (s32)w->cfg_id : v, (u32)w->cfg_id);
            row++;
        }
    }
    /* gid 2 keeps the existing HOK vision gate + enemy CD status widgets. */
}

/* Touch: rail tap switches page; scroll by swipe; widget tap uses __gfx_hit_at
 * on the same page/scroll grid with 3 columns mapped from the two card columns. */
bool __gfx_bff_touch(int x, int y, int dy, int dx, int *out_idx)
{
    u32 wn, page = (READ_ONCE(__gfx_page) % 6) + 1, scroll = READ_ONCE(__gfx_scroll);
    int gid = __aux_game_id();
    struct __gfx_widget *widgets = __gfx_cur_widgets(gid, &wn);
    int i, idx;
    *out_idx = -1;

    if ((u32)y >= __ZQ_PANEL_Y + 34 &&
        (u32)y <  __ZQ_PANEL_Y + 34 + 6 * 26 &&
        (u32)x >= __ZQ_PANEL_X + 4 &&
        (u32)x <  __ZQ_PANEL_X + __ZQ_BFF_RAIL_W - 4) {
        u32 t = ((u32)y - (__ZQ_PANEL_Y + 34)) / 26;
        if (t < 6) {
            WRITE_ONCE(__gfx_page, t);
            WRITE_ONCE(__gfx_scroll, 0);
            return true;
        }
    }
    if ((dy > 24 || dy < -24) &&
        ((dy > 0 ? dy : -dy) > (dx > 0 ? dx : -dx))) {
        if (dy < 0) WRITE_ONCE(__gfx_scroll, scroll + 1);
        else WRITE_ONCE(__gfx_scroll, scroll ? scroll - 1 : 0);
        return true;
    }
    /* map drawn (card,row) -> (col,row) in the original 4-col widget grid */
    if ((u32)y >= __ZQ_BFF_CARD_Y + 20 &&
        (u32)x >= __ZQ_PANEL_X + __ZQ_BFF_RAIL_W + 4) {
        int card = -1;
        u32 row;
        for (i = 0; i < 2; i++)
            if ((u32)x >= __ZQ_BFF_CARD_X(i) &&
                (u32)x <  __ZQ_BFF_CARD_X(i) + __ZQ_BFF_CARD_W) card = i;
        if (card >= 0) {
            row = scroll + ((u32)y - (__ZQ_BFF_CARD_Y + 20)) / __ZQ_BFF_ROW_H;
            idx = -1;
            for (i = 0; i < (int)wn; i++) {
                if (widgets[i].page != page) continue;
                if (card == 0 && widgets[i].col < 2 && widgets[i].row == row) { idx = i; break; }
                if (card == 1 && widgets[i].col >= 2 && widgets[i].row == row) { idx = i; break; }
            }
            if (idx >= 0) {
                /* reuse the existing toggle/slider consumption switch below */
                *out_idx = idx;
                return true;
            }
        }
    }
    return false;
}
