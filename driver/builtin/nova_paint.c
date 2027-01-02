// SPDX-License-Identifier: GPL-2.0
/*
 * nova_paint - framebuffer paint pass: __gfx_paint_fb (menu pages,
 * HUD text, overlay chrome, bone-edge table, paint-side mutex/state).
 * Decoupled from nova_draw.c.
 */
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/io.h>
#include <linux/dma-direction.h>
#include <linux/bitops.h>
#include <linux/workqueue.h>
#include <linux/compiler.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/percpu.h>
#include <linux/smp.h>
#include <linux/input.h>
#include <linux/input-event-codes.h>
#include <linux/hrtimer.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/time.h>
#include <linux/thermal.h>

#include <drm/drm_atomic.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_plane.h>
#include <drm/drm_crtc.h>
#include <drm/drm_device.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_fourcc.h>

#include "nova_draw.h"
#include "nova_gfx.h"
#include "nova_menu_tables.h"
#include "nova_cfg_access.h"
#include "nova_vv_ui.h"
#include "nova_hok_ui.h"
#include "nova_bff_ui.h"
#include "nova_radar.h"
#include "nova_hint.h"
#include "nova_loot_ui.h"
#include "nova_touch_ui.h"
#include "nova_cfg.h"
#include "nova_vv_layout.h"
#include "nova_vv_sub_items.h"
#include "nova_vv_style_items.h"
#include "nova_vv_custom.h"
#include "nova_loot.h"
#include "nova_loot_catalog.h"
#include "nova_weapon_icons.h"

/* ------------------------------------------------------------------ */
/* target sight interface (shared with nova_aim.c).                    */
/* nova_target.h may not be landed yet: use __has_include with a local  */
/* mirror of the agreed layout. ALIGN TO THE REAL HEADER ON MERGE.     */
/* ------------------------------------------------------------------ */
#if defined(__has_include)
#  if __has_include("nova_target.h")
#    include "nova_target.h"
#    define __ZQ_TARGET_H_PRESENT 1
#  endif
#  if __has_include("nova_net.h")
#    include "nova_net.h"     /*        peer    */
#  endif
#include "nova_paint.h"

/* shared state owned by nova_draw.c */
extern u32 __gfx_en;
extern u32 __gfx_fb_w, __gfx_fb_h;
extern u32 __gfx_menu_open;
extern u32 __gfx_sub;

/* 14-point human skeleton, 15 edges (indices into bones[]):
 * 0 head 1 neck 2 L-shoulder 3 L-elbow 4 L-wrist 5 R-shoulder
 * 6 R-elbow 7 R-wrist 8 L-hip 9 L-knee 10 L-ankle 11 R-hip
 * 12 R-knee 13 R-ankle. */
static const u8 __gfx_bone_edges[15][2] = {
    { 0, 1 },                       /* head - neck */
    { 1, 2 }, { 2, 3 }, { 3, 4 },   /* neck - L shoulder - elbow - wrist */
    { 1, 5 }, { 5, 6 }, { 6, 7 },   /* neck - R shoulder - elbow - wrist */
    { 1, 8 }, { 8, 9 }, { 9, 10 },  /* neck - L hip - knee - ankle */
    { 1, 11 }, { 11, 12 }, { 12, 13 }, /* neck - R hip - knee - ankle */
    { 2, 5 },                       /* shoulder line */
    { 8, 11 },                      /* hip line */
};

static DEFINE_MUTEX(__gfx_lk);
static u32  __gfx_color    = 0xff00ff00;     /* ARGB text/border color      */
static char __gfx_text[128];                 /* HUD text (NUL-terminated)   */
static u32  __gfx_text_len;                  /* valid bytes                 */

static void __gfx_paint_fb(struct drm_framebuffer *fb)
{
    struct iosys_map map[4] = {};
    char text[128];
    u32 text_len, fg, bg, border, on, off, btn;
    u32 fourcc;
    int ret, nplanes;

    if (!fb)
        return;
    WRITE_ONCE(__gfx_fb_w, fb->width);
    WRITE_ONCE(__gfx_fb_h, fb->height);
    if (fb->modifier && drm_is_afbc(fb->modifier))
        return;                     /* AFBC is compressed, no linear pixels */
    if (!drm_gem_fb_get_obj(fb, 0))
        return;
    nplanes = fb->format->num_planes;
    if (nplanes < 1 || nplanes > 4 || fb->format->cpp[0] != 4)
        return;

    ret = drm_gem_fb_vmap(fb, map, NULL);
    if (ret)
        return;
    ret = drm_gem_fb_begin_cpu_access(fb, DMA_BIDIRECTIONAL);
    if (ret) {
        drm_gem_fb_vunmap(fb, map);
        return;
    }

    mutex_lock(&__gfx_lk);
    if (!READ_ONCE(__gfx_en)) {
        mutex_unlock(&__gfx_lk);
        goto done;
    }
    memcpy(text, __gfx_text, sizeof(text));
    text_len = __gfx_text_len;
    fg = __gfx_color;
    mutex_unlock(&__gfx_lk);

    if (text_len > sizeof(text))
        text_len = sizeof(text);
    text[sizeof(text) - 1] = '\0';

    fourcc = fb->format->format;
    bg     = __gfx_pixel(__ZQ_VV_BG, fourcc);
    border = __gfx_pixel(__ZQ_VV_EDGE, fourcc);
    on     = __gfx_pixel(__ZQ_VV_ON, fourcc);
    off    = __gfx_pixel(__ZQ_VV_OFF, fourcc);
    btn    = __gfx_pixel(__ZQ_VV_EXIT, fourcc);

    if (READ_ONCE(__gfx_menu_open)) {
        /*       :    ATT/AMMO            */
        if (READ_ONCE(__gfx_sub) == __ZQ_SUB_ATT && !__gfx_cfg_get(41))
            WRITE_ONCE(__gfx_sub, __ZQ_SUB_GRP(1));
        if (READ_ONCE(__gfx_sub) == __ZQ_SUB_AMMO && !__gfx_cfg_get(42))
            WRITE_ONCE(__gfx_sub, __ZQ_SUB_GRP(1));
    }
    if (READ_ONCE(__gfx_menu_open)) {
        u32 page = READ_ONCE(__gfx_page) % __VV_RAILS;
        u32 scroll = READ_ONCE(__gfx_scroll), mx;
        int gid = __aux_game_id();
        /* gid==1: VV 8-rail x 3-card; gid 2/3/4: BigFatFish light-glass */
        if (gid == 1) {
            mx = __vv_max_scroll(page);
            if (scroll > mx) {
                scroll = mx;
                WRITE_ONCE(__gfx_scroll, mx);
            }
            __gfx_vv_paint_menu(&map[0], fb, fourcc, page, scroll);
            goto after_menu;
        }
        if (gid >= 2) {
            __gfx_bff_paint_menu(&map[0], fb, fourcc, gid, page % 6, scroll);
            goto after_menu;
        }
        {
            u32 c, r, rr, wn;
            struct __gfx_widget *widgets = __gfx_cur_widgets(gid, &wn);
            __gfx_glass_card(&map[0], fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                            __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg, 220, border);
            __gfx_glass_card(&map[0], fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                            __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, 6,
                            __gfx_pixel(__ZQ_VV_HEAD, fourcc), 216, 0);
            __gfx_box(&map[0], fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + __ZQ_TAB_H,
                     __ZQ_PANEL_W - 12, 1, __gfx_pixel(__ZQ_VV_SEP, fourcc), 1);
            __gfx_draw_menu_small(&map[0], fb, __ZQ_PANEL_X + __ZQ_SIDE_W + 8,
                                 __ZQ_PANEL_Y + 11, __gfx_tabs_pubg[page],
                                 __gfx_pixel(__ZQ_VV_TXT, fourcc));
            __gfx_vv_rail(&map[0], fb, fourcc, page);
            for (r = 0; r < __ZQ_VISIBLE_ROWS; r++) {
                rr = scroll + r;
                for (c = 0; c < __ZQ_COLS; c++) {
                    u32 cx = __ZQ_COL_X(c);
                    u32 cy = __ZQ_GRID_Y + r * __ZQ_ROW_H;
                    int wi = -1, k;
                    for (k = 0; k < (int)wn; k++)
                        if (widgets[k].page == page &&
                            widgets[k].row == rr &&
                            widgets[k].col == c) { wi = k; break; }
                    if (wi < 0) continue;
                    {
                        const struct __gfx_widget *w = &widgets[wi];
                        s32 v = __gfx_cfg_get(w->cfg_id);
                        s32 kind = -1;
                        u32 hc = 0;
                        if (w->kind == __ZQ_W_TOGGLE) kind = v ? 2 : 1;
                        else if (w->kind == __ZQ_W_GROUP) {
                            hc = __gfx_pixel(__ZQ_VV_VAL, fourcc);
                            kind = 2;
                        } else if (w->kind == __ZQ_W_SLIDER ||
                                   w->kind == __ZQ_W_PLUS ||
                                   w->kind == __ZQ_W_MINUS) {
                            kind = 3;
                        }
                        __gfx_vv_row(&map[0], fb, fourcc, cx, cy, __ZQ_COL_W,
                                    w->label, kind,
                                    (kind == 3) ? (s32)w->cfg_id : v, hc);
                    }
                }
            }
            if (gid == 2) {
                __gfx_hok_status(&map[0], fb, fourcc);
                __gfx_hok_cd_paint(&map[0], fb, fourcc);
            }
        }
    } /* __gfx_menu_open */
after_menu:

    /* ---- ESP features: each gated by its OWN cfg id (no duds) ---- */
    {
        int nt = 0;
        struct nova_target *tg = __aux_gt(&nt);
        /* v12 VV-menu wiring (cfg 153..329 batch 1: colors).
         * Convention: cfg stores ARGB as s32; 0 = "unset" -> keep legacy
         * hardcoded color (fail-closed). Read once per frame. */
        u32 cv_bone_vis, cv_bone_cov, cv_name, cv_dist, cv_info,
            cv_range;
        u32 ccov_custom = 0;          /* cfg237 掩体颜色 (0=legacy) */
        int sv_bone_w, sv_line_w, sv_dist_s, sv_info_s;
        int sv_hp_off, sv_hp_sc, sv_info_x, sv_info_y;
        {
            u32 c172 = (u32)__gfx_cfg_get(172);  /* 可见骨骼配色 */
            u32 c171 = (u32)__gfx_cfg_get(171);  /* 掩体骨骼配色 */
            u32 c226 = (u32)__gfx_cfg_get(226);  /* 敌人名字配色 */
            u32 c209 = (u32)__gfx_cfg_get(209);  /* 距离配色 */
            u32 c160 = (u32)__gfx_cfg_get(160);  /* 信息配色 */
            u32 c156 = (u32)__gfx_cfg_get(156);  /* 范围配色 */
            u32 c237 = (u32)__gfx_cfg_get(237);  /* 掩体颜色 */
            cv_bone_vis = c172 ? c172 : 0;
            cv_bone_cov = c171 ? c171 : 0;
            cv_name     = c226 ? c226 : 0;
            cv_dist     = c209 ? c209 : 0;
            cv_info     = c160 ? c160 : 0;
            cv_range    = c156 ? c156 : 0;
            ccov_custom = c237;
        }
        /* v12 batch 2: size/offset/scale cfgs (0 = legacy default).
         * All fail-closed: unset keeps the hardcoded behavior. */
        {
            int sv213 = __gfx_cfg_get(213);  /* 骨骼粗细 (1..4) */
            int sv218 = __gfx_cfg_get(218);  /* 连线粗细 (VISR, 1..4) */
            int sv210 = __gfx_cfg_get(210);  /* 距离文字大小 (1..3) */
            int sv212 = __gfx_cfg_get(212);  /* 自瞄信息大小 (1..3) */
            int sv249 = __gfx_cfg_get(249);  /* 血量偏移 px (0..64) */
            int sv250 = __gfx_cfg_get(250);  /* 血量缩放 % (50..200) */
            int sv161 = __gfx_cfg_get(161);  /* 信息左右 px */
            int sv162 = __gfx_cfg_get(162);  /* 信息上下 px */
            int sv254 = __gfx_cfg_get(254);  /* v15: VV info_lr fallback */
            sv_bone_w = (sv213 >= 1 && sv213 <= 4) ? sv213 : 1;
            sv_line_w = (sv218 >= 1 && sv218 <= 4) ? sv218 : 2;
            sv_dist_s = (sv210 >= 1 && sv210 <= 3) ? sv210 : 1;
            sv_info_s = (sv212 >= 1 && sv212 <= 3) ? sv212 : 1;
            sv_hp_off = (sv249 >= 0 && sv249 <= 64) ? sv249 : 0;
            sv_hp_sc  = (sv250 >= 50 && sv250 <= 200) ? sv250 : 100;
            sv_info_x = (sv161 >= -64 && sv161 <= 64) ? sv161 : 0;
            sv_info_y = (sv162 >= -64 && sv162 <= 64) ? sv162 : 0;
            if (!sv_info_x && sv254 >= -64 && sv254 <= 64)
                sv_info_x = sv254;
        }
        if (tg && nt > 0) {
            int ti, ei;
            for (ti = 0; ti < nt; ti++) {
                const struct nova_target *t = &tg[ti];
                u32 bw = __gfx_pixel(t->color, fourcc);
                int nb = t->nbones;
                u32 bx = __gfx_fbits_to_px(&t->bx);
                u32 by = __gfx_fbits_to_px(&t->by);
                u32 bwpx = __gfx_fbits_to_px(&t->w);
                u32 bhpx = __gfx_fbits_to_px(&t->h);
                u32 top;

                if (nb > 14) nb = 14;
                top = (by > bhpx / 2) ? by - bhpx / 2 : by;

                /*      (cfg45 + VCOL/CCOL):   /       */
                if (__cfg_get_val && __cfg_get && __cfg_get_val(__NC_COVC)) {
                    u32 argb = t->visible ? __cfg_get()->color_visible
                                          : __cfg_get()->color_cover;
                    /* v12 cfg237 掩体颜色: overrides legacy cover color */
                    if (!t->visible && ccov_custom)
                        argb = ccov_custom;
                    if (__cfg_get_val(__NC_VCOL) == 9 && t->visible)
                        argb = t->color;
                    bw = __gfx_pixel(argb, fourcc);
                }

                /*           (cfg134):     ,        +
                 *                     (         ). */
                if (__cfg_get_val && __cfg_get_val(__NC_VISR) && t->visible) {
                    u32 red = cv_range ? __gfx_pixel(cv_range, fourcc)
                                       : __gfx_pixel(0xffff2020, fourcc);
                    u32 hx = bx, hy = (nb > 0) ? __gfx_fbits_to_px(&t->bones[0][1]) : top;
                    u32 bwh = bwpx >= 4 ? bwpx : 16;
                    u32 bhh = bhpx >= 4 ? bhpx : 24;
                    __gfx_box(&map[0], fb, bx - bwh / 2, top, bwh, bhh, red, 1);
                    __gfx_box(&map[0], fb, bx - bwh / 2 - 2, top - 2,
                             bwh + 4, bhh + 4, red, 0);
                    /* v12: cfg218 连线粗细 (legacy 2) */
                    __gfx_line(&map[0], fb, fb->width / 2, 0, hx, hy, red,
                              (u32)sv_line_w);
                }

                /* v15: cfg217 line (top-center -> target head), width cfg218. */
                if (__gfx_cfg_get(217)) {
                    u32 lhx = bx;
                    u32 lhy = (nb > 0) ? __gfx_fbits_to_px(&t->bones[0][1]) : top;
                    __gfx_line(&map[0], fb, fb->width / 2, 0, lhx, lhy, bw,
                              (u32)sv_line_w);
                }

                /* BOX (id=2) : ##draw_box (VISR               )
                 * v12: cfg198 方框配色 (only when COVC has not taken over
                 * the color chain; 0 = legacy target color). */
                if (__gfx_cfg_get(2) && bwpx >= 4 && bhpx >= 4 &&
                    !(__cfg_get_val && __cfg_get_val(__NC_VISR) && t->visible)) {
                    u32 box_c = bw;
                    if (!(__cfg_get_val && __cfg_get_val(__NC_COVC))) {
                        u32 c198 = (u32)__gfx_cfg_get(198);
                        if (c198)
                            box_c = __gfx_pixel(c198, fourcc);
                    }
                    __gfx_box(&map[0], fb, bx - bwpx / 2, top, bwpx, bhpx,
                             box_c, 0);
                }

                /* SKELETON (id=1) : ##draw_bone (        )
                 * v12: cfg172 visible-bone color / cfg171 cover-bone color;
                 * unset (0) -> legacy bw (target color). */
                if (__gfx_cfg_get(1) && nb >= 2 &&
                    !(__cfg_get_val && __cfg_get_val(__NC_VISR) && t->visible)) {
                    u32 bone_c = bw;
                    if (cv_bone_vis || cv_bone_cov) {
                        u32 pick = t->visible ? cv_bone_vis : cv_bone_cov;
                        bone_c = pick ? __gfx_pixel(pick, fourcc) : bw;
                    }
                    for (ei = 0; ei < 15; ei++) {
                        u8 a = __gfx_bone_edges[ei][0];
                        u8 b = __gfx_bone_edges[ei][1];
                        u32 x0, y0, x1, y1;
                        if (a >= nb || b >= nb)
                            continue;
                        x0 = __gfx_fbits_to_px(&t->bones[a][0]);
                        y0 = __gfx_fbits_to_px(&t->bones[a][1]);
                        x1 = __gfx_fbits_to_px(&t->bones[b][0]);
                        y1 = __gfx_fbits_to_px(&t->bones[b][1]);
                        /* v12: cfg213 骨骼粗细 (legacy 1) */
                        __gfx_line(&map[0], fb, x0, y0, x1, y1, bone_c,
                                  (u32)sv_bone_w);
                    }
                }

                /* v13 真人标记 (cfg 309/310): is_bot==0 的敌人画 ▲ 角标,
                 * cfg310 缩放(1..3), cfg309 左右偏移 px(-64..64).
                 * unset/0 = 不画 (VV菜单"真人左右/真人大小"均默认0). */
                if (t->is_bot == 0) {
                    int sv309 = __gfx_cfg_get(309);
                    int sv310 = __gfx_cfg_get(310);
                    int sv311 = __gfx_cfg_get(311);
                    u32 hsc = (sv310 >= 1 && sv310 <= 3) ? (u32)sv310 : 1u;
                    s32 hxo = (sv309 >= -64 && sv309 <= 64) ? sv309 : 0;
                    s32 hyo = (sv311 >= -64 && sv311 <= 64) ? sv311 : 0;
                    s32 hx = (s32)bx + hxo;
                    s32 hy = (s32)((top > 12) ? top - 12 : top) + hyo;
                    if (hsc >= 1) {
                        /* filled triangle ▲: 3 stacked rows, width shrinks */
                        u32 hc = __gfx_pixel(0xffffe040, fourcc);
                        s32 w = (s32)(4 * hsc);
                        s32 r;
                        for (r = 0; r < w; r++)
                            __gfx_line(&map[0], fb, hx - (w - r), hy + r,
                                      hx + (w - r), hy + r, hc, 1);
                    }
                }

                /* v13 淘汰提示 (cfg 223): hp 1-><=0 transition on same
                 * slot => "K.O. <idx>" banner, 3s, drawn top-center in
                 * the hint stack below. State kept per-slot here. */
                {
                    static int __prev_hp[NOVA_TARGET_MAX];
                    static int __hint_init;
                    if (!__hint_init) {
                        for (u32 q = 0; q < NOVA_TARGET_MAX; q++)
                            __prev_hp[q] = -1;
                        __hint_init = 1;
                    }
                    if (ti < NOVA_TARGET_MAX) {
                        if (__prev_hp[ti] > 0 && t->hp <= 0)
                            __gfx_ko_push(ti);
                        __prev_hp[ti] = t->hp;
                    }
                }

                /* v13 fire hint (cfg 214): enemy is_firing==1 => banner.
                 * Push at most once per target per paint frame. */
                if (t->is_firing == 1 && __gfx_cfg_get(214))
                    __gfx_hint_push(2u, ti);

                /* HP (id=3) : ##draw_hp, bar above box, green fill
                 * v12: cfg249 血量偏移(上下px), cfg250 血量缩放(宽度%). */
                if (__gfx_cfg_get(3) && t->hp > 0) {
                    u32 full = bwpx ? bwpx : 40;
                    u32 hpfull = (full * (u32)sv_hp_sc) / 100;
                    u32 hpfill = (t->hp >= 100) ? hpfull
                                 : (hpfull * (u32)t->hp) / 100;
                    u32 hy = (top > 8 + (u32)sv_hp_off)
                             ? top - 8 - (u32)sv_hp_off : top;
                    __gfx_box(&map[0], fb, bx - hpfull / 2, hy, hpfull, 4,
                             __gfx_pixel(0xff404040, fourcc), 1);
                    __gfx_box(&map[0], fb, bx - hpfull / 2, hy, hpfill, 4,
                             __gfx_pixel(0xff00c000, fourcc), 1);
                }

                /* NAME (id=6) : ##draw_name (ASCII-folded FString)
                 * v12: cfg226 名字配色 + cfg292 名字大小(scale 1..3)
                 *      + cfg293 名字上下(px offset). */
                if (__gfx_cfg_get(6) && t->name[0]) {
                    int sv292 = __gfx_cfg_get(292);
                    int sv293 = __gfx_cfg_get(293);
                    int sv319 = __gfx_cfg_get(319);
                    int sv320 = __gfx_cfg_get(320);
                    int sv321 = __gfx_cfg_get(321);
                    u32 nsc = (sv292 >= 1 && sv292 <= 3) ? (u32)sv292 : 1u;
                    s32 nyo = (sv293 >= -64 && sv293 <= 64) ? sv293 : 0;
                    s32 nxo = (sv319 >= -64 && sv319 <= 64) ? sv319 : 0;
                    s32 nx = (s32)bx - 20 + nxo;
                    u32 ny;
                    /* v15: cfg319/320/321 text lr/size/ud (fallback when 292/293 unset). */
                    if ((sv292 < 1 || sv292 > 3) && sv320 >= 1 && sv320 <= 3)
                        nsc = (u32)sv320;
                    if (!nyo && sv321 >= -64 && sv321 <= 64)
                        nyo = sv321;
                    if (nx < 0)
                        nx = 0;
                    ny = (u32)((s32)((top > 20) ? top - 20 : top) + nyo);
                    __gfx_draw_utf16(&map[0], fb, (u32)nx, ny,
                                t->name, 24,
                                cv_name ? __gfx_pixel(cv_name, fourcc)
                                        : __gfx_pixel(0xffffffff, fourcc),
                                nsc);
                }

                /* DIST (id=7) : ##draw_dis, rough metres from box height
                 * (near = big box). ref: 40px ~ 100m -> m = 4000/px.
                 * v12: cfg209 距离配色 + cfg210 距离文字大小. */
                if (__gfx_cfg_get(7) && bhpx > 0)
                    __gfx_num(&map[0], fb, bx - 8, by + bhpx / 2 + 2,
                             (s32)(4000u / bhpx),
                             cv_dist ? __gfx_pixel(cv_dist, fourcc)
                                     : __gfx_pixel(0xffffff00, fourcc),
                             (u32)sv_dist_s);

                /* ARMOR (id=8) : ##draw_armor */
                if (__gfx_cfg_get(8) && t->armor > 0)
                    __gfx_num(&map[0], fb, bx + 6,
                             (top > 18) ? top - 18 : top, t->armor,
                             __gfx_pixel(0xff00c0ff, fourcc), 1);

                /* WEAPON (id=9) :        (16x9   )  ,      .
                 *     id     ;          ,        . */
                if (__gfx_cfg_get(9) && t->wimg_id)
                    __gfx_wicon(&map[0], fb, bx - 8, by + bhpx / 2 + 12,
                               t->wimg_id, __gfx_pixel(0xffffc000, fourcc), 1);

                /* v12: cfg225 武器文字 — draws t->weapon ASCII text under
                 * the box when cfg_on (VV menu "武器文字"); unset = off. */
                if (__gfx_cfg_get(225) && t->weapon[0])
                    __gfx_draw_text(&map[0], fb, bx - 16,
                                   by + bhpx / 2 + 26,
                                   (const u8 *)t->weapon,
                                   strnlen(t->weapon, sizeof(t->weapon)),
                                   __gfx_pixel(0xffe0c060, fourcc), 1);

                /* TEAM (id=10) : ##draw_team, small color dot above head
                 * v12: cfg317 队伍配色(统一色) + cfg318 队伍统一色开关. */
                if (__gfx_cfg_get(10)) {
                    u32 t317 = (u32)__gfx_cfg_get(317);
                    int unif318 = __gfx_cfg_get(318) ? 1 : 0;
                    u32 tc;
                    if (t317 && unif318)
                        tc = __gfx_pixel(t317, fourcc);
                    else
                        tc = (t->team & 1) ? __gfx_pixel(0xffff00ff, fourcc)
                                           : __gfx_pixel(0xff00ffff, fourcc);
                    __gfx_circle(&map[0], fb, bx, (by > 6) ? by - 6 : by, 3, tc);
                }

                /*     :    /      /        /      / KD /     */
                /* v12: cfg160 信息配色 + cfg212 自瞄信息大小
                 *      + cfg161/162 信息左右/上下 px 偏移. */
                if (__cfg_get_val && __cfg_get && __cfg_palette) {
                u32 info_c = cv_info ? __gfx_pixel(cv_info, fourcc) : 0;
                s32 iox = sv_info_x, ioy = sv_info_y;
                if (__cfg_get_val(__NC_HHEAD) && t->head_lv >= 0)
                    __gfx_num(&map[0], fb,
                             (s32)bx - 14 + iox,
                             (s32)top + (s32)(top > 28 ? -28 : 0) + ioy,
                             t->head_lv,
                             info_c ? info_c : __gfx_pixel(0xffffff40, fourcc),
                             (u32)sv_info_s);
                if (__cfg_get_val(__NC_HVEST) && t->vest_lv >= 0)
                    __gfx_num(&map[0], fb,
                             (s32)bx + 8 + iox,
                             (s32)top + (s32)(top > 28 ? -28 : 0) + ioy,
                             t->vest_lv,
                             info_c ? info_c : __gfx_pixel(0xff40c0ff, fourcc),
                             (u32)sv_info_s);
                if (__cfg_get_val(__NC_PROF) && t->prof_id) {
                    int sv280 = __gfx_cfg_get(280);
                    int sv282 = __gfx_cfg_get(282);
                    int sv281 = __gfx_cfg_get(281);
                    s32 jox = (sv280 >= -64 && sv280 <= 64) ? sv280 : 0;
                    s32 joy = (sv282 >= -64 && sv282 <= 64) ? sv282 : 0;
                    u32 jsc = (sv281 >= 1 && sv281 <= 3) ? (u32)sv281
                                                         : (u32)sv_info_s;
                    u32 pc = (t->prof_id & 0x7f) % 10;
                    __gfx_num(&map[0], fb,
                             (s32)bx - 22 + iox + jox,
                             (s32)top + (s32)(top > 34 ? -34 : 0) + ioy + joy,
                             (s32)(t->prof_id & 0x7f),
                             info_c ? info_c : __cfg_palette[pc],
                             jsc);
                }
                if ((__cfg_get_val(__NC_WIMG) || __gfx_cfg_get(224)) && t->wimg_id) {
                    /* v12: cfg252 图片大小, cfg251 图片左右, cfg253 图片上下
                     * (__gfx_wicon 以 16px 基准缩放; 偏移 ±64px). */
                    int sv252 = __gfx_cfg_get(252);
                    int sv251 = __gfx_cfg_get(251);
                    int sv253 = __gfx_cfg_get(253);
                    u32 wsc = (sv252 >= 1 && sv252 <= 4) ? (u32)sv252 : 1u;
                    s32 wxo = (sv251 >= -64 && sv251 <= 64) ? sv251 : 0;
                    s32 wyo = (sv253 >= -64 && sv253 <= 64) ? sv253 : 0;
                    __gfx_wicon(&map[0], fb,
                               (s32)bx - 8 + wxo,
                               (s32)by + (s32)bhpx / 2 + 20 + wyo,
                               t->wimg_id, __gfx_pixel(0xff00ffff, fourcc),
                               wsc);
                }
                if (__cfg_get_val(__NC_TEAMG)) {
                    u32 pid = (u32)(t->team & 0x7f) % 10;
                    __gfx_circle(&map[0], fb, bx - bwpx / 2 - 6, top, 4,
                                __cfg_palette[pid]);
                    __gfx_num(&map[0], fb, bx - bwpx / 2 - 14, top,
                             (s32)(t->team & 0x7f), __cfg_palette[pid], 1);
                }
                if (__cfg_get_val(__NC_KD) && t->kills >= 0 && t->deaths >= 0) {
                    char kd[12];
                    s32 k = t->deaths > 0 ? ((t->kills * 100) / t->deaths) : (t->kills * 100);
                    kd[0] = 'K'; kd[1] = 'D';
                    kd[2] = (char)('0' + (k / 100) % 10);
                    kd[3] = '.';
                    kd[4] = (char)('0' + (k / 10) % 10);
                    kd[5] = (char)('0' + k % 10);
                    kd[6] = 0;
                    __gfx_draw_text(&map[0], fb, bx - 16, top > 42 ? top - 42 : top,
                                   (const u8 *)kd, 6,
                                   __gfx_pixel(0xff80ff80, fourcc), 1);
                }
                if (__cfg_get_val(__NC_KING) && t->is_king)
                    __gfx_draw_text(&map[0], fb, bx - 12, top > 50 ? top - 50 : top,
                                   (const u8 *)"KING", 4,
                                   __gfx_pixel(0xffffd000, fourcc), 1);
                } /* __cfg_get_val && __cfg_get */
            }
            /*    360     (      ,    ,   ) */
            if (__cfg_get_val && __cfg_get && __cfg_get_val(__NC_BACK))
                __gfx_back_arrows(&map[0], fb, fourcc, tg, nt);
        }
        /* CROSS (id=11) : ##aim_circle, pure draw at screen center
         * v12: cfg199 准星控件大小 (radius 4..64, legacy 12). */
        if (__gfx_cfg_get(11)) {
            int sv199 = __gfx_cfg_get(199);
            u32 cr = (sv199 >= 4 && sv199 <= 64) ? (u32)sv199 : 12u;
            __gfx_radar_ring(&map[0], fb, READ_ONCE(__gfx_fb_w) / 2,
                        READ_ONCE(__gfx_fb_h) / 2, cr,
                        __gfx_pixel(0xff00ff00, fourcc));
        }
    }

    /* ---- VV      (cfg40    ; cfg41/42 +       ) ---- */
    if (__gfx_cfg_get(40)) {
        struct nova_loot_snap *ls = __aux_get_loot_snap();
        if (ls && ls->n > 0) {
            int li, pass;
            /*     : pass0     , pass1     .
             *       ,         ,            . */
            for (pass = 0; pass < 2; pass++)
            for (li = 0; li < ls->n && li < NOVA_LOOT_MAX; li++) {
                const struct nova_loot_item *it = &ls->item[li];
                u32 lx, ly;
                if (!!(it->flags & 8u) != pass)
                    continue;
                lx = __gfx_fbits_to_px(&it->bx);
                ly = __gfx_fbits_to_px(&it->by);
                if (!__aux_lc_should_draw(it->item_id, it->category))
                    continue;
                /*            (cfg143, 0=  );      */
                if (it->flags & 8u) {
                    s32 rmax = __gfx_cfg_get(__NC_RLIST_DIST);
                    if (rmax > 0 && it->dist_m > rmax) continue;
                }
                /*      100m,      ;        LSTD */
                if (it->category == NOVA_LC_BOX) {
                    if (it->dist_m > 100) continue;
                } else if (it->category != NOVA_LC_AIRDROP &&
                           !(it->flags & 8u) &&
                           __cfg_get_val(__NC_LSTD) > 0 &&
                           it->dist_m > __cfg_get_val(__NC_LSTD)) {
                    continue;
                }
                /*   /         (cfg129, bit2) */
                if (__cfg_get_val && __cfg_get_val(__NC_BPREV) &&
                    (it->flags & 4u)) {
                    u32 pc = __gfx_pixel(0xffffd000, fourcc);
                    __gfx_box(&map[0], fb, lx - 4, ly - 4, 10, 10, pc, 0);
                    if (it->name[0])
                        __gfx_draw_text(&map[0], fb, lx + 8, ly - 10,
                                       (const u8 *)it->name, strlen(it->name),
                                       pc, 1);
                }
                __gfx_box(&map[0], fb, lx - 2, ly - 2, 6, 6,
                         __gfx_pixel(it->color, fourcc), 1);
                if (it->name[0])
                    __gfx_draw_text(&map[0], fb, lx + 6, ly - 6,
                                   (const u8 *)it->name,
                                   strlen(it->name),
                                   __gfx_pixel(it->color, fourcc),
                                   (u32)__cfg_get_val(__NC_TXTZ));
                /*           :    +   (m) (cfg142,    ) */
                if ((it->flags & 8u) && __gfx_cfg_get(__NC_RLIST_MK)) {
                    u32 mc = __gfx_pixel(it->color, fourcc);
                    __gfx_box(&map[0], fb, lx - 5, ly - 5, 12, 12, mc, 0);
                    __gfx_num(&map[0], fb, lx + 6 + 6 * (u32)strlen(it->name) + 4,
                             ly - 6, it->dist_m, mc, 1);
                    if (__gfx_cfg_get(__NC_RLIST_DBG)) {
                        __gfx_cstr(&map[0], fb, lx + 6, ly + 12, "DIST", mc);
                        __gfx_num(&map[0], fb, lx + 36, ly + 12,
                                 __gfx_cfg_get(__NC_RLIST_DIST), mc, 1);
                    }
                }
                /*        /           (cfg130/131),       NO */
                if (__cfg_get_val(__NC_AOPEN) &&
                    it->category == NOVA_LC_AIRDROP)
                    __gfx_cstr(&map[0], fb, lx + 6, ly + 8,
                              (it->flags & 1u) ? "OPEN" : "NO",
                              __gfx_pixel((it->flags & 1u) ? 0xffff8020 : 0xff80ff80,
                                         fourcc));
                if (__cfg_get_val(__NC_GCROSS) &&
                    it->category == NOVA_LC_GOLD)
                    __gfx_cstr(&map[0], fb, lx + 6, ly + 8,
                              (it->flags & 2u) ? "GOLD-OPEN" : "GOLD-NO",
                              __gfx_pixel((it->flags & 2u) ? 0xffffd000 : 0xff80ff80,
                                         fourcc));
            }
        }
    }

    /* v4         (   /   /   /  /   ,        ) */
    if (__gfx_cfg_get(__NC_RLIST))
        __gfx_rare_list_paint(&map[0], fb, fourcc);

    /* v5         :     ,       /    ,      */
    __gfx_pin_warn_paint(&map[0], fb, fourcc);

    /* v10: own-cooking optimal arc (draw-only, independent of enemy pin warn). */
    __gfx_arc_paint(&map[0], fb, fourcc);

    /*                 (QSV=98    , QSB/QFB        ):
     *    =      (QSX/QSY),     =      (QFX/QFY);
     *      +    +     ,     fb  ,     . */
    if (__gfx_cfg_get(98) || __gfx_cfg_get(91) || __gfx_cfg_get(95)) {
        s32 qx = __gfx_cfg_get(92), qy = __gfx_cfg_get(93);
        s32 fx = __gfx_cfg_get(96), fy = __gfx_cfg_get(97);
        u32 sc = __gfx_pixel(0xff00e5ff, fourcc);   /*   :   */
        u32 fc = __gfx_pixel(0xffff5020, fourcc);   /*   :    */
        u32 dim = __gfx_pixel(0xff202020, fourcc);
        if (qx > 0 && qy > 0) {
            u32 cx = (u32)qx, cy = (u32)qy;
            if (cx >= 32 && cx + 80 < __gfx_fb_w && cy >= 32 && cy + 32 < __gfx_fb_h) {
                __gfx_box(&map[0], fb, cx - 24, cy - 24, 48, 48, sc, 0);
                __gfx_line(&map[0], fb, cx - 32, cy, cx + 32, cy, sc, 1);
                __gfx_line(&map[0], fb, cx, cy - 32, cx, cy + 32, sc, 1);
                __gfx_circle(&map[0], fb, cx, cy, 6, dim);
                __gfx_circle(&map[0], fb, cx, cy, 3, sc);
                __gfx_num(&map[0], fb, cx + 28, cy - 28, qx, sc, 1);
                __gfx_num(&map[0], fb, cx + 28, cy - 18, qy, sc, 1);
            }
        }
        if (fx > 0 && fy > 0) {
            u32 cx = (u32)fx, cy = (u32)fy;
            if (cx >= 32 && cx + 80 < __gfx_fb_w && cy >= 32 && cy + 32 < __gfx_fb_h) {
                __gfx_box(&map[0], fb, cx - 24, cy - 24, 48, 48, fc, 0);
                __gfx_line(&map[0], fb, cx - 32, cy, cx + 32, cy, fc, 1);
                __gfx_line(&map[0], fb, cx, cy - 32, cx, cy + 32, fc, 1);
                __gfx_circle(&map[0], fb, cx, cy, 6, dim);
                __gfx_circle(&map[0], fb, cx, cy, 3, fc);
                __gfx_num(&map[0], fb, cx + 28, cy - 28, fx, fc, 1);
                __gfx_num(&map[0], fb, cx + 28, cy - 18, fy, fc, 1);
            }
        }
    }

    /* LOCAL radar (id=14) : this device only, ring + self dot, no peers */
    if (__gfx_cfg_get(14)) {
        /* v12: cfg316 自身控件大小(%), legacy 100% -> __ZQ_RADAR_R */
        int sv316 = __gfx_cfg_get(316);
        u32 lr = __ZQ_RADAR_R;
        if (sv316 >= 50 && sv316 <= 200)
            lr = (u32)((__ZQ_RADAR_R * sv316) / 100);
        if (lr < 24) lr = 24;
        u32 lcx = __ZQ_RADAR_MARGIN + lr;
        u32 lcy = fb->height - __ZQ_RADAR_MARGIN - lr;
        if (lcx + lr < fb->width && lcy >= lr) {
            __gfx_circle(&map[0], fb, lcx, lcy, lr,
                        __gfx_pixel(0xff101010, fourcc));
            __gfx_radar_ring(&map[0], fb, lcx, lcy, lr,
                        __gfx_pixel(0xff808080, fourcc));
            __gfx_circle(&map[0], fb, lcx, lcy, 3,
                        __gfx_pixel(0xffffffff, fourcc));
        }
    }

    /* SHARE radar (id=5 / cfg87) :        + IPv6 peer dots */
    if (__gfx_cfg_get(5))
        __gfx_radar(&map[0], fb, fourcc);

    /*     +       (      gid=1) */
    {
        int gid = __aux_game_id();
        if (gid == 1) {
            if (__cfg_get_val && __cfg_get_val(__NC_ISLAND))
                __gfx_island_paint(&map[0], fb, fourcc);
            if (__cfg_get_val && __cfg_get_val(__NC_THROW))
                __gfx_throw_paint(&map[0], fb, fourcc);
        }
    }

    /* v3   :    /     /         (    cfg   ,      ) */
    if (__cfg_get_val && __cfg_get_val(__NC_VEH)) {
        struct nova_vehicle_snap *vs = __aux_get_vehicle_snap();
        if (vs && vs->n > 0) {
            s32 cx = (s32)(fb->width / 2), cy = (s32)(fb->height / 2);
            int vi;
            for (vi = 0; vi < vs->n && vi < NOVA_VEHICLE_MAX; vi++) {
                const struct nova_vehicle_item *v = &vs->item[vi];
                u32 vx = __gfx_fbits_to_px(&v->bx), vy = __gfx_fbits_to_px(&v->by);
                s32 dd = cx - (s32)vx, ee = cy - (s32)vy;
                u32 near = (s32)(dd * dd + ee * ee) < 360000 ? 1u : 0u; /*   600px    */
                /* v12: cfg326 载具文字配色 + cfg322 左右/327 上下/325 大小
                 *      + cfg328 控件大小 + cfg215 隐藏载具名. */
                {
                    u32 c326 = (u32)__gfx_cfg_get(326);
                    u32 col = c326 ? __gfx_pixel(c326, fourcc)
                                   : __gfx_pixel(0xff40e0ff, fourcc);
                    int sv325 = __gfx_cfg_get(325);   /* box size +px */
                    int sv328 = __gfx_cfg_get(328);   /* text scale */
                    int sv322 = __gfx_cfg_get(322);   /* x offset px */
                    int sv327 = __gfx_cfg_get(327);   /* y offset px */
                    int sv215 = __gfx_cfg_get(215);   /* hide vehicle name */
                    u32 box = near ? 26u : 12u;
                    if (sv325 > 0 && sv325 <= 48)
                        box += (u32)sv325;
                    u32 tx = vx + box / 2 + 4, sc = near ? 2u : 1u;
                    s32 vxo = (sv322 >= -96 && sv322 <= 96) ? sv322 : 0;
                    s32 vyo = (sv327 >= -96 && sv327 <= 96) ? sv327 : 0;
                    if (sv328 >= 1 && sv328 <= 3)
                        sc = (u32)sv328;
                    vx = (u32)((s32)vx + vxo);
                    vy = (u32)((s32)vy + vyo);
                    __gfx_box(&map[0], fb, vx - box / 2, vy - box / 2, box, box, col, 0);
                    if (!sv215 && v->name[0])
                        __gfx_draw_text(&map[0], fb, tx, vy - 14,
                                       (const u8 *)v->name, strlen(v->name), col, sc);
                    __gfx_num(&map[0], fb, tx, vy - 2, v->dist_m, col, sc);
                    __gfx_cstr(&map[0], fb, tx, vy + 10, "HP", col);
                    __gfx_num(&map[0], fb, tx + 16, vy + 10, v->hp, col, 1);
                    __gfx_cstr(&map[0], fb, tx, vy + 22, "FUEL", col);
                    __gfx_num(&map[0], fb, tx + 32, vy + 22, v->fuel, col, 1);
                }
            }
        }
    }
    if (__cfg_get_val && __cfg_get_val(__NC_ZONE)) {
        struct nova_zone_snap *zs = __aux_get_zone_snap();
        if (zs && zs->n > 0) {
            int zi;
            for (zi = 0; zi < zs->n && zi < NOVA_ZONE_MAX; zi++) {
                const struct nova_zone_circle *c = &zs->c[zi];
                u32 col = __gfx_pixel(c->phase ? 0xff00a0ff : 0xff2060ff, fourcc);
                /*            (   cm ->     ,        n=0) */
                u32 rpx = (u32)(c->r / 200);
                if (rpx > 4 && rpx < 400)
                    __gfx_radar_ring(&map[0], fb, fb->width / 2, fb->height / 2,
                                    rpx, col);
            }
        }
    }
    if (__cfg_get_val) {
        struct nova_extra_snap *ex = __aux_get_extra_snap();
        if (ex && (__cfg_get_val(__NC_AOPEN) || __cfg_get_val(__NC_GCROSS))) {
            u32 ty = 34;
            if ((__cfg_get_val(__NC_AOPEN) ||
                 __cfg_get_val(__NC_VV_AIROPEN)) && ex->airdrop_open)
                __gfx_cstr(&map[0], fb, 16, ty, "AIRDROP OPEN",
                          __gfx_pixel(0xffff8020, fourcc));
            if (__cfg_get_val(__NC_GCROSS) && ex->gold_cross)
                __gfx_cstr(&map[0], fb, 16, ty + 16, "GOLD OPEN",
                          __gfx_pixel(0xffffd000, fourcc));
        }
    }

    /*      (cfg86):      ,       ,     */
    if (__cfg_get_val && __cfg_get_val(__NC_PATROL) && __aux_patrol_alert)
        __gfx_draw_text(&map[0], fb, 16, 8, (const u8 *)"PATROL!", 7,
                       __gfx_pixel(0xffff2020, fourcc), 2);

    /* v13 hint banners (KO 223 / rescue 221 / fire 214): VV switches gate
     * each class; all-off => no paint. 1=KO 2=rescue 3=fire kinds. */
    if (__gfx_cfg_get(223) || __gfx_cfg_get(221) || __gfx_cfg_get(214)) {
        /* rescue source: aim teammate snapshot (downed mates only) */
        if (__gfx_cfg_get(221) && __aux_get_mates) {
            struct nova_mate_snap *msp = __aux_get_mates();
            if (msp && msp->n > 0)
                __gfx_hint_push(1u, (int)msp->n);
        }
        /* gate per kind at push time is hard (aim pushes blindly), so
         * prune here by kind when its switch is off. */
        int i2;
        for (i2 = 0; i2 < __ZQ_HINT_N; i2++) {
            struct __gfx_hint_ent *e2 = &__gfx_hints[i2];
            if (!e2->exp) continue;
            if (e2->kind == 0 && !__gfx_cfg_get(223)) e2->exp = 0;
            if (e2->kind == 1 && !__gfx_cfg_get(221)) e2->exp = 0;
            if (e2->kind == 2 && !__gfx_cfg_get(214)) e2->exp = 0;
        }
        __gfx_hint_paint(&map[0], fb, fourcc);
    }

    /* v15 HOK jungle/monster overlay (cfg 386..389):
     * screen W2S icons + minimap dots + respawn countdown. Data from
     * __aux_gm() only; empty snap / zero offsets => paints nothing. */
    if (__aux_game_id() == 2 && __cfg_get_val && __cfg_get_val(__NC_HOK_MOB)) {
        struct nova_hok_mob_snap *ms = __aux_gm();
        if (ms && ms->n > 0) {
            int mi;
            int show_scr = __cfg_get_val(__NC_HOK_MOB_SCREEN) ? 1 : 0;
            int show_map = __cfg_get_val(__NC_HOK_MOB_MAP) ? 1 : 0;
            int show_rt  = __cfg_get_val(__NC_HOK_MOB_RT) ? 1 : 0;
            /* minimap corner estimate: game HUD minimap sits top-left,
             * ~ (60,60)..(430,430) px on 1080-class fb; dot coords are
             * derived from mob world meters mapped into that box. Real
             * corners come from a later one-shot HUD calibration. */
            u32 mmx0 = 60, mmy0 = 60, mmw = 370, mmh = 370;
            for (mi = 0; mi < ms->n && mi < NOVA_HOK_MOB_MAX; mi++) {
                const struct nova_hok_mob *mb = &ms->m[mi];
                u32 col = (mb->kind == HOK_MOB_OVERLORD)
                          ? __gfx_pixel(0xff8020ff, fourcc)
                          : (mb->kind == HOK_MOB_TYRANT)
                          ? __gfx_pixel(0xffff8000, fourcc)
                          : __gfx_pixel(0xff30d060, fourcc);
                if (mb->alive) {
                    /* screen: true W2S coords from aim (bx/by), icon + hp */
                    if (show_scr && !mb->offscreen &&
                        mb->bx > 0 && mb->by > 0) {
                        u32 sx = (u32)mb->bx, sy = (u32)mb->by;
                        __gfx_circle(&map[0], fb, sx, sy, 5, col);
                        if (mb->hp > 0)
                            __gfx_num(&map[0], fb, sx + 8, sy - 8,
                                     mb->hp, col, 1);
                    }
                    if (show_map) {
                        /* integer mapping: wx/wy in cm, 1500000 cm span (was 15000 m float) */
                        u32 dx = (u32)((s32)mmx0 + (s32)((s64)mb->wx * (s64)mmw / 1500000));
                        u32 dy = (u32)((s32)mmy0 + (s32)((s64)mb->wy * (s64)mmh / 1500000));
                        __gfx_circle(&map[0], fb, dx, dy,
                                    (mb->kind != HOK_MOB_CREEP) ? 4u : 2u, col);
                    }
                } else if (show_rt && mb->respawn_s > 0) {
                    /* respawn countdown banner: fixed stack top-left */
                    u32 ty = 52 + (u32)(mi * 16);
                    if (mb->kind != HOK_MOB_CREEP) {
                        __gfx_cstr(&map[0], fb, 16, ty,
                                  (mb->kind == HOK_MOB_OVERLORD)
                                  ? "ZHUZAI " : "BAOJUN ", col);
                        __gfx_num(&map[0], fb, 76, ty, mb->respawn_s, col, 1);
                    }
                }
            }
        }
    }

    /* v15 HOK touch page overlay (cfg 390..407): draw tap-markers on the
     * live frame at the calibrated skill/atk/summoner button centers.
     * Pure draw -- the tap engine lives in the inject thread; this block
     * only visualizes the stored ratios so calibration can be verified. */
    if (__aux_game_id() == 2 && __cfg_get_val && __cfg_get_val(__NC_HOK_TOUCH)) {
        static const struct { s32 cx, cy; const char *tag; } tmarks[] = {
            { __NC_HOK_TS_X1, __NC_HOK_TS_Y1, "1" },
            { __NC_HOK_TS_X2, __NC_HOK_TS_Y2, "2" },
            { __NC_HOK_TS_X3, __NC_HOK_TS_Y3, "3" },
            { __NC_HOK_TS_XA, __NC_HOK_TS_YA, "A" },
            { __NC_HOK_TS_XS, __NC_HOK_TS_YS, "S" },
        };
        s32 tw = __cfg_get_val(__NC_HOK_TS_W);
        s32 th = __cfg_get_val(__NC_HOK_TS_H);
        if (tw > 0 && th > 0) {
            u32 mi2;
            for (mi2 = 0; mi2 < 5; mi2++) {
                s32 px = __cfg_get_val((u32)tmarks[mi2].cx);
                s32 py = __cfg_get_val((u32)tmarks[mi2].cy);
                if (px <= 0 || py <= 0) continue;
                px = (s32)((s64)px * (s64)fb->width  / tw);
                py = (s32)((s64)py * (s64)fb->height / th);
                if (px <= 0 || py <= 0 ||
                    px >= (s32)fb->width || py >= (s32)fb->height)
                    continue;
                __gfx_circle(&map[0], fb, (u32)px, (u32)py, 14,
                            __gfx_pixel(0xff30e0ff, fourcc));
                __gfx_cstr(&map[0], fb, px + 16, py - 8,
                          tmarks[mi2].tag,
                          __gfx_pixel(0xff30e0ff, fourcc));
            }
        }
    }

    /*                (      ) */
    if (__gfx_avtr_on)
        __gfx_avtr_paint(&map[0], fb, fourcc);

done:
    drm_gem_fb_end_cpu_access(fb, DMA_BIDIRECTIONAL);
    drm_gem_fb_vunmap(fb, map);
}
