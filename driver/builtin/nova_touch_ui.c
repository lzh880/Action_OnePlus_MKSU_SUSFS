// SPDX-License-Identifier: GPL-2.0
/*
 * nova_touch_ui - touch input state machine: input handler, gesture
 * tracking, region drag, quick-scope / slider / sub-page touch,
 * on-touch-up dispatch. Decoupled from nova_draw.c.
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
#endif
#include "nova_touch_ui.h"

/* shared state owned by nova_draw.c */
extern u32 __gfx_sub, __gfx_sub_scroll;
extern u32 __gfx_fb_w, __gfx_fb_h;
extern int __gfx_rl_x, __gfx_rl_y, __gfx_rl_w, __gfx_rl_h;
extern u32 __gfx_en;
extern u32 __gfx_gesture_locked;
extern u32 __gfx_rot;
extern u32 __gfx_menu_open;
extern u32 __gfx_swallow_en, __gfx_vkey_en;
extern u32 __gfx_sld_drag;
extern s32 __gfx_sld_x0, __gfx_sld_v0;
extern u32 __gfx_sld_cid, __gfx_sld_bar_w, __gfx_sld_last_x, __gfx_sld_last_j;
extern u32 __gfx_moba_skills_mask;
extern u32 __gfx_max_scroll(u32 page);
extern void __gfx_load_custom(int is_class);
DECLARE_PER_CPU(int, __inp_inj_guard);

extern int __nwk_get_peers(struct nova_net_peer *out, int max)
    __attribute__((weak));
/*    +    : "R:XXXXXX P:XXXXXXXX",       ,        */
extern int __nwk_get_room_text(char *buf, int cap)
    __attribute__((weak));
extern int __nwk_set_enabled(int enable)
    __attribute__((weak));
extern int __htp_get_url(char *buf, int cap)
    __attribute__((weak));
extern int __htp_set_enabled(int enable)
    __attribute__((weak));
/*          (nova_aim.c):          ,       */
extern int __aux_game_alive(void)
    __attribute__((weak));
/* VV-panel master switches (nova_aim.c). Weak: links if aim driver absent. */
extern void __aux_set_aim_en(int enable)
    __attribute__((weak));
extern void __aux_set_recoil_en(int enable)
    __attribute__((weak));
/* Real fire/trigger source for aim gate (nova_aim.c). */
extern void __aux_set_fire(int firing)
    __attribute__((weak));
/*      id (nova_aim.c, d_path       ). Weak: aim     "   "  . */
extern int __aux_game_id(void)
    __attribute__((weak));
/* MOBA          (nova_aim.c      + nova_inject.c        ).
 *      , aim/inject         . */
extern void __aux_set_moba_aim(int enable)
    __attribute__((weak));
extern int __aux_moba_enabled(void)
    __attribute__((weak));
extern int __aux_moba_snap(int *x, int *y)
    __attribute__((weak));
extern int __aux_moba_select_slot(int slot)
    __attribute__((weak));
extern void __aux_set_moba_skills(u32 mask)
    __attribute__((weak));
extern int __aux_moba_skill_allowed(int slot)
    __attribute__((weak));
extern void __aux_set_moba_vis_gate(int enable)
    __attribute__((weak));
extern void __aux_set_drm_vis(const u8 *px, u32 n)
    __attribute__((weak));
extern void __inp_moba_press(int sx, int sy, int ex, int ey)
    __attribute__((weak));
extern void __inp_moba_select(int slot, int vx, int vy)
    __attribute__((weak));
extern void __inp_moba_release(void)
    __attribute__((weak));
/*         :         nova_aim.c,         nova_inject.c */
extern int  __aux_is_shotgun(void) __attribute__((weak));
extern void __inp_qscope_tap(int x, int y, int hold_ms)
    __attribute__((weak));
/* VV          (nova_loot.c,    TU; weak        ) */
extern struct nova_loot_snap *__aux_get_loot_snap(void) __attribute__((weak));
extern struct nova_vehicle_snap *__aux_get_vehicle_snap(void) __attribute__((weak));
extern struct nova_zone_snap    *__aux_get_zone_snap(void) __attribute__((weak));
extern struct nova_extra_snap   *__aux_get_extra_snap(void) __attribute__((weak));
extern int  __aux_lc_should_draw(u32 item_id, u32 category) __attribute__((weak));
extern void __aux_lc_att_toggle(u32 idx) __attribute__((weak));
extern void __aux_lc_ammo_toggle(u32 idx) __attribute__((weak));
extern void __aux_lc_att_set_mode(int per_item) __attribute__((weak));
extern void __aux_lc_ammo_set_mode(int per_item) __attribute__((weak));
extern int  __aux_lc_att_mode(void) __attribute__((weak));
extern int  __aux_lc_ammo_mode(void) __attribute__((weak));
extern int  __aux_lc_att_selected(u32 item_id) __attribute__((weak));
extern int  __aux_lc_ammo_selected(u32 item_id) __attribute__((weak));
extern void __aux_lc_att_select_all(void) __attribute__((weak));
extern void __aux_lc_ammo_select_all(void) __attribute__((weak));

#define __ZQ_SLOTS 10
static int __gfx_tx[__ZQ_SLOTS], __gfx_ty[__ZQ_SLOTS];
static int __gfx_slot;
unsigned long __gfx_touch_active;   /* bit0 = a finger is down */
/* 2027-01-01 v16: real touchpanel handle + raw abs maxima (for grab + px map) */
static struct input_handle *__gfx_tp_h;
static u32 __gfx_tp_grabbed;
static int __gfx_tp_mx, __gfx_tp_my;

static int __gfx_tp_px_x(int v)
{
    u32 w = READ_ONCE(__gfx_fb_w);
    int mx = READ_ONCE(__gfx_tp_mx);
    int r;

    if (!w) w = 1272;
    if (mx <= 0) mx = 20351;
    if (v < 0) v = 0;
    if (v > mx) v = mx;
    r = (int)(((s64)v * (s64)w) / (s64)mx);
    if (r < 0) r = 0;
    if (r >= (int)w) r = (int)w - 1;
    return r;
}

static int __gfx_tp_px_y(int v)
{
    u32 h = READ_ONCE(__gfx_fb_h);
    int my = READ_ONCE(__gfx_tp_my);
    int r;

    if (!h) h = 2800;
    if (my <= 0) my = 44799;
    if (v < 0) v = 0;
    if (v > my) v = my;
    r = (int)(((s64)v * (s64)h) / (s64)my);
    if (r < 0) r = 0;
    if (r >= (int)h) r = (int)h - 1;
    return r;
}

/* cfg23 (PEN) + menu open -> grab the real touchpanel handle so panel taps
 * never leak into the game. Menu closed (or cfg23 off) -> release. */
void __gfx_tp_grab_sync(void)
{
    struct input_handle *h = READ_ONCE(__gfx_tp_h);
    int want;

    if (!h)
        return;
    want = READ_ONCE(__gfx_menu_open) && READ_ONCE(__gfx_swallow_en);
    if (want && !READ_ONCE(__gfx_tp_grabbed)) {
        if (input_grab_device(h) == 0)
            WRITE_ONCE(__gfx_tp_grabbed, 1);
    } else if (!want && READ_ONCE(__gfx_tp_grabbed)) {
        input_release_device(h);
        WRITE_ONCE(__gfx_tp_grabbed, 0);
    }
}

/*           /      (       ,          ):
 * 0=   1=     2=      . __gfx_rl_*   cfg137..140   . */
#define __ZQ_RL_MIN_W  240
#define __ZQ_RL_MIN_H  160
#define __ZQ_RL_EDGE   48
static int __gfx_rl_drag;
static int __gfx_rl_ox, __gfx_rl_oy;

void __gfx_rl_geom(struct iosys_map *map, const struct drm_framebuffer *fb)
{
    u32 w = fb->width, h = fb->height;
    int x = __gfx_cfg_get(__NC_RLIST_X);
    int y = __gfx_cfg_get(__NC_RLIST_Y);
    int lw = __gfx_cfg_get(__NC_RLIST_W);
    int lh = __gfx_cfg_get(__NC_RLIST_H);
    (void)map;
    if (lw < __ZQ_RL_MIN_W) lw = (int)(w * 38 / 100);   /*      38%   */
    if (lw < __ZQ_RL_MIN_W) lw = __ZQ_RL_MIN_W;
    if (lw > (int)w - 16) lw = (int)w - 16;
    if (lh < __ZQ_RL_MIN_H) lh = (int)(h * 22 / 100);   /*        22%   */
    if (lh < __ZQ_RL_MIN_H) lh = __ZQ_RL_MIN_H;
    if (lh > (int)h - 60) lh = (int)h - 60;
    if (x <= 0) x = (int)w - lw - 12;                   /*      */
    if (x < 4) x = 4;
    if (x + lw > (int)w - 4) x = (int)w - lw - 4;
    if (y <= 0) y = 60;                                 /*         */
    if (y < 4) y = 4;
    if (y + lh > (int)h - 4) y = (int)h - lh - 4;
    __gfx_rl_x = x; __gfx_rl_y = y;
    __gfx_rl_w = lw; __gfx_rl_h = lh;
}

static int __gfx_rl_begin(int x, int y)
{
    int mx, my;
    __gfx_rl_drag = 0;
    if (!READ_ONCE(__gfx_menu_open)) return 0;
    if (!__gfx_cfg_get(__NC_RLIST) || __gfx_cfg_get(__NC_RLIST_FX))
        return 0;
    /*   fb                   */
    {
        u32 w = READ_ONCE(__gfx_fb_w), h = READ_ONCE(__gfx_fb_h);
        int lw = __gfx_cfg_get(__NC_RLIST_W);
        int lh = __gfx_cfg_get(__NC_RLIST_H);
        int gx = __gfx_cfg_get(__NC_RLIST_X);
        int gy = __gfx_cfg_get(__NC_RLIST_Y);
        if (w < 100 || h < 100) return 0;
        if (lw < __ZQ_RL_MIN_W) lw = (int)(w * 38 / 100);
        if (lw < __ZQ_RL_MIN_W) lw = __ZQ_RL_MIN_W;
        if (lw > (int)w - 16) lw = (int)w - 16;
        if (lh < __ZQ_RL_MIN_H) lh = (int)(h * 22 / 100);
        if (lh < __ZQ_RL_MIN_H) lh = __ZQ_RL_MIN_H;
        if (lh > (int)h - 60) lh = (int)h - 60;
        if (gx <= 0) gx = (int)w - lw - 12;
        if (gx < 4) gx = 4;
        if (gx + lw > (int)w - 4) gx = (int)w - lw - 4;
        if (gy <= 0) gy = 60;
        if (gy < 4) gy = 4;
        if (gy + lh > (int)h - 4) gy = (int)h - lh - 4;
        __gfx_rl_x = gx; __gfx_rl_y = gy;
        __gfx_rl_w = lw; __gfx_rl_h = lh;
    }
    mx = __gfx_rl_x + __gfx_rl_w;
    my = __gfx_rl_y + __gfx_rl_h;
    if (x >= mx - __ZQ_RL_EDGE && y >= my - __ZQ_RL_EDGE &&
        x <= mx + __ZQ_RL_EDGE && y <= my + __ZQ_RL_EDGE) {
        __gfx_rl_drag = 2;                    /*     ->    */
    } else if (x >= __gfx_rl_x && x <= mx &&
               y >= __gfx_rl_y && y <= my) {
        __gfx_rl_drag = 1;                    /*    ->    */
    } else {
        return 0;
    }
    __gfx_rl_ox = x - __gfx_rl_x;
    __gfx_rl_oy = y - __gfx_rl_y;
    return 1;
}

static void __gfx_rl_move(int x, int y)
{
    int w = (int)READ_ONCE(__gfx_fb_w), h = (int)READ_ONCE(__gfx_fb_h);
    if (!__gfx_rl_drag || __gfx_cfg_get(__NC_RLIST_FX))
        return;
    if (__gfx_rl_drag == 1) {
        int nx = x - __gfx_rl_ox, ny = y - __gfx_rl_oy;
        if (nx < 4) nx = 4;
        if (ny < 4) ny = 4;
        if (nx + __gfx_rl_w > w - 4) nx = w - __gfx_rl_w - 4;
        if (ny + __gfx_rl_h > h - 4) ny = h - __gfx_rl_h - 4;
        __gfx_rl_x = nx; __gfx_rl_y = ny;
    } else if (__gfx_rl_drag == 2) {
        int nw = x - __gfx_rl_x, nh = y - __gfx_rl_y;
        if (nw < __ZQ_RL_MIN_W) nw = __ZQ_RL_MIN_W;
        if (nh < __ZQ_RL_MIN_H) nh = __ZQ_RL_MIN_H;
        if (__gfx_rl_x + nw > w - 4) nw = w - 4 - __gfx_rl_x;
        if (__gfx_rl_y + nh > h - 4) nh = h - 4 - __gfx_rl_y;
        __gfx_rl_w = nw; __gfx_rl_h = nh;
    }
}

static int __gfx_rl_end(void)
{
    if (!__gfx_rl_drag)
        return 0;
    __gfx_cfg_set(__NC_RLIST_X, __gfx_rl_x);
    __gfx_cfg_set(__NC_RLIST_Y, __gfx_rl_y);
    __gfx_cfg_set(__NC_RLIST_W, __gfx_rl_w);
    __gfx_cfg_set(__NC_RLIST_H, __gfx_rl_h);
    __gfx_rl_drag = 0;
    return 1;
}

/* Map a raw touch coordinate into fb coordinates according to rotation.
 * Assumption: when rot==0 touch axes and fb axes coincide. Other rotations
 * are best-effort and MUST be verified on device (see design doc). */
void __gfx_map_touch(int *x, int *y)
{
    u32 w = READ_ONCE(__gfx_fb_w), h = READ_ONCE(__gfx_fb_h);
    int tx = *x, ty = *y;

    switch (READ_ONCE(__gfx_rot) & 3) {
    case 1:
        *x = ty;
        *y = (int)w - 1 - tx;
        break;
    case 2:
        *x = (int)w - 1 - tx;
        *y = (int)h - 1 - ty;
        break;
    case 3:
        *x = (int)h - 1 - ty;
        *y = tx;
        break;
    default:
        break;
    }
}

/* down coords (recorded on first finger-down) for vertical-swipe detect */
static int __gfx_dn_x, __gfx_dn_y;
u32 __gfx_dn_valid;            /* origin captured for current gesture */
/* MOBA          (    :                 ,
 *              ).      60Hz         . */
int __gfx_moba_gesture;        /* 1 =            */
static int __gfx_moba_sx, __gfx_moba_sy, __gfx_moba_ex, __gfx_moba_ey;
static int __gfx_moba_skill;          /*        1/2/3/4       (0..3) */

/*               ,              .
 *          ,        /  /    . */
/*        (Q16 px -> fb px), __aux_gt()        */
/*            (atomic   ,   sleep) */

/* ----          (          :     +    ) ----
 *   : QSB=91             QSX/QSY(92/93);
 *       QFB=95             QFX/QFY(96/97).     .
 *   :      (__aux_is_shotgun     ) + QSC=90   +         ,
 *                     (48px   )             QSD ms
 *            .              ,       /       .
 *      filter      sleep,     /    nova_inject.c       . */
static void __gfx_qs_cal_move(int x, int y)
{
    if (READ_ONCE(__gfx_menu_open) || x < 0 || y < 0)
        return;
    if (__gfx_cfg_get(91)) {
        __gfx_cfg_set(92, x);
        __gfx_cfg_set(93, y);
    }
    if (__gfx_cfg_get(95)) {
        __gfx_cfg_set(96, x);
        __gfx_cfg_set(97, y);
    }
    /* v15 HOK touch TSNAIP (cfg 391): grab the skill-2 slot coordinate from
     * ONE calibration touch (仅取坐标不tap). evdev reports live-screen
     * pixels; the tap engine rescales through TS_W/TS_H at fire time, so
     * rebase live-fb pixel -> reference frame (inverse of tap) once. */
    if (__aux_game_id() == 2 && __gfx_cfg_get(__NC_HOK_TSNAIP)) {
        u32 fw = READ_ONCE(__gfx_fb_w), fh = READ_ONCE(__gfx_fb_h);
        s32 tw = __gfx_cfg_get(__NC_HOK_TS_W);
        s32 th = __gfx_cfg_get(__NC_HOK_TS_H);
        s32 rx = x, ry = y;
        if (fw && fh && tw > 0 && th > 0 &&
            (fw != (u32)tw || fh != (u32)th)) {
            rx = (s32)(((s64)x * tw) / fw);
            ry = (s32)(((s64)y * th) / fh);
        }
        if (rx > 0 && ry > 0) {
            __gfx_cfg_set(__NC_HOK_TS_X2, rx);
            __gfx_cfg_set(__NC_HOK_TS_Y2, ry);
        }
    }
}
static void __gfx_qs_cal_done(void)
{
    if (__gfx_cfg_get(91)) __gfx_cfg_set(91, 0);   /*         */
    if (__gfx_cfg_get(95)) __gfx_cfg_set(95, 0);   /*         */
    if (__gfx_cfg_get(__NC_HOK_TSNAIP))
        __gfx_cfg_set(__NC_HOK_TSNAIP, 0);        /* v15 TSNAIP: one grab then off */
}
static void __gfx_qs_on_fire(int x, int y)
{
    s32 qx, qy, fx, fy, hold, dx, dy;

    if (!__gfx_cfg_get(90) || __gfx_cfg_get(91) || __gfx_cfg_get(95))
        return;
    if (!__aux_is_shotgun())
        return;
    qx = __gfx_cfg_get(92); qy = __gfx_cfg_get(93);
    fx = __gfx_cfg_get(96); fy = __gfx_cfg_get(97);
    if (qx <= 0 || qy <= 0 || fx <= 0 || fy <= 0)
        return;
    /*            (48px   )      */
    dx = x - fx; if (dx < 0) dx = -dx;
    dy = y - fy; if (dy < 0) dy = -dy;
    if (dx > 48 || dy > 48)
        return;
    hold = __gfx_cfg_get(94);
    if (hold < 20) hold = 20;
    if (hold > 200) hold = 200;
    __inp_qscope_tap(qx, qy, hold);
}

/* ---- VV numeric drag-bar: touch-down on a slider bar -> live drag ---- */
static void __gfx_sld_geom(u32 cw, u32 *bx, u32 *bw)
{
    *bx = 4;
    *bw = cw - 8;
}
static const struct __gfx_widget *__gfx_sld_hit(int x, int y, u32 *bx, u32 *bw)
{
    u32 c, r, cx, cy, ox, ow, scroll, rows;
    const struct __gfx_widget *w = NULL;
    u32 sub = READ_ONCE(__gfx_sub);
    if (!READ_ONCE(__gfx_menu_open)) return NULL;
    if ((u32)y < __ZQ_GRID_Y || (u32)x < __ZQ_GRID_X ||
        (u32)x >= __ZQ_GRID_X + __ZQ_COLS * __ZQ_COL_W) return NULL;
    c = (u32)(x - __ZQ_GRID_X) / __ZQ_COL_W;
    rows = (sub != __ZQ_SUB_NONE && __ZQ_SUB_IS_GRP(sub)) ?
           __ZQ_SUB_ROWS : __ZQ_VISIBLE_ROWS;
    if (c >= __ZQ_COLS || (u32)(y - __ZQ_GRID_Y) / __ZQ_ROW_H >= rows)
        return NULL;
    r = (u32)(y - __ZQ_GRID_Y) / __ZQ_ROW_H;
    cx = __ZQ_GRID_X + c * __ZQ_COL_W;
    cy = __ZQ_GRID_Y + r * __ZQ_ROW_H;
    __gfx_sld_geom(__ZQ_COL_W, &ox, &ow);
    if ((u32)x < cx + ox - 4 || (u32)x > cx + ox + ow + 4 ||
        (u32)y < cy + 12 || (u32)y > cy + 20) return NULL;
    if (sub != __ZQ_SUB_NONE && __ZQ_SUB_IS_GRP(sub)) {
        scroll = READ_ONCE(__gfx_sub_scroll);
        w = __gfx_group_widget(sub, (scroll + r) * __ZQ_COLS + c);
    } else if (sub == __ZQ_SUB_NONE) {
        u32 gid = __aux_game_id ? __aux_game_id() : 1;
        struct __gfx_widget *ws;
        u32 wn, k;
        scroll = READ_ONCE(__gfx_scroll);
        ws = __gfx_cur_widgets(gid, &wn);
        for (k = 0; k < wn; k++)
            if (ws[k].page == READ_ONCE(__gfx_page) % __ZQ_VTABS &&
                ws[k].row == scroll + r && ws[k].col == c) {
                w = &ws[k]; break;
            }
    }
    if (!w || w->kind != __ZQ_W_SLIDER) return NULL;
    *bx = cx + ox; *bw = ow;
    return w;
}
static bool __gfx_sld_begin(int x, int y)
{
    int rx = x, ry = y;
    u32 bx, bw, cid;
    const struct __gfx_widget *w;
    __gfx_map_touch(&rx, &ry);
    /* VV 3-card sliders use direct cfg-id geometry */
    if (__aux_game_id() == 1) {
        u32 page, card, row;
        const struct __vv_item *it;
        if (!READ_ONCE(__gfx_menu_open)) return false;
        if ((u32)ry < __VV_CARD_TOP || (u32)rx < __ZQ_GRID_X ||
            (u32)rx >= __ZQ_GRID_X + 3 * (__VV_CARD_W + __VV_CARD_GAP))
            return false;
        page = READ_ONCE(__gfx_page) % __VV_RAILS;
        card = ((u32)rx - __ZQ_GRID_X) / (__VV_CARD_W + __VV_CARD_GAP);
        if (card >= 3) return false;
        bx = __VV_CARD_X(card);
        if ((u32)rx >= bx + __VV_CARD_W) return false;
        row = ((u32)ry - __VV_CARD_TOP) / __ZQ_ROW_H;
        if (row >= __VV_ROWS) return false;
        it = __vv_item_at(page, card, READ_ONCE(__gfx_scroll) + row);
        if (!it || it->kind != 1) return false;
        if ((u32)ry < __VV_CARD_TOP + row * __ZQ_ROW_H + 12 ||
            (u32)ry > __VV_CARD_TOP + row * __ZQ_ROW_H + 20) return false;
        {
            u32 ox_loc;
            __gfx_sld_geom(__VV_CARD_W - 4, &ox_loc, &bw);
            bx = bx + 2 + ox_loc;
        }
        {
            u32 bar_x = bx;
            if ((u32)rx < bar_x - 4 || (u32)rx > bar_x + bw + 4) return false;
            cid = it->cfg_id;
        }
        __gfx_sld_drag = 1;
        {
            s32 lo = __gfx_slider_min(cid), hi = __gfx_slider_max(cid);
            s64 span = (s64)hi - (s64)lo;
            if (span > 0)
                __gfx_sld_x0 = rx - (s32)(((s64)(__gfx_cfg_get(cid) - lo) * (s64)bw) / span);
            else
                __gfx_sld_x0 = rx;
        }
        __gfx_sld_v0 = __gfx_cfg_get(cid);
        __gfx_sld_cid = cid;
        __gfx_sld_bar_w = bw;
        __gfx_sld_last_x = rx;
        __gfx_sld_last_j = jiffies;
        return true;
    }
    w = __gfx_sld_hit(rx, ry, &bx, &bw);
    if (!w) return false;
    cid = w->cfg_id;
    __gfx_sld_drag = 1;
    {
        s32 lo = __gfx_slider_min(cid), hi = __gfx_slider_max(cid);
        s64 span = (s64)hi - (s64)lo;
        if (span > 0)
            __gfx_sld_x0 = rx - (s32)(((s64)(__gfx_cfg_get(w->cfg_id) - lo) * (s64)bw) / span);
        else
            __gfx_sld_x0 = rx;
    }
    __gfx_sld_v0 = __gfx_cfg_get(cid);
    __gfx_sld_cid = cid;
    __gfx_sld_bar_w = bw;
    __gfx_sld_last_x = rx;
    __gfx_sld_last_j = jiffies;
    return true;
}
static void __gfx_sld_move(int x, int y)
{
    int rx = x, ry = y;
    s32 vmin, vmax, step, dx, v;
    u32 now, dt;
    if (!__gfx_sld_drag || !__gfx_sld_bar_w) return;
    __gfx_map_touch(&rx, &ry);
    dx = rx - (int)__gfx_sld_last_x;
    if (!dx) return;
    now = jiffies;
    dt = now - __gfx_sld_last_j;
    __gfx_sld_last_x = (u32)rx;
    __gfx_sld_last_j = now;
    vmin = __gfx_slider_min(__gfx_sld_cid);
    vmax = __gfx_slider_max(__gfx_sld_cid);
    step = __gfx_slider_step_size(__gfx_sld_cid);
    /* absolute-position drag: the knob follows the finger on the bar, so
     * every tap/drag is exact regardless of speed or event rate. */
    {
        u32 frac = 0;
        s64 target;
        if (rx <= (int)__gfx_sld_x0)
            frac = 0;
        else if (rx >= (int)(__gfx_sld_x0 + __gfx_sld_bar_w))
            frac = 1000;
        else
            frac = (u32)(((s64)(rx - (int)__gfx_sld_x0) * 1000) /
                         (s64)__gfx_sld_bar_w);
        target = (s64)vmin + ((s64)(vmax - vmin) * (s64)frac) / 1000;
        v = (s32)(target - (s64)vmin);
        v = vmin + ((v + step / 2) / step) * step;
        (void)dt;
        __gfx_slider_set(__gfx_sld_cid, v);
    }
}
static bool __gfx_sld_end(void)
{
    if (!__gfx_sld_drag) return false;
    __gfx_sld_drag = 0;
    WRITE_ONCE(__gfx_dn_valid, 0);
    test_and_clear_bit(0, &__gfx_touch_active);
    return true;
}

/* called on the FIRST complete X+Y pair of a gesture; atomic, no sleep.
 * Independent of touch_active (BTN_TOUCH may set that earlier). */
static void __gfx_touch_down_mark(void)
{
    int x, y;
    if (READ_ONCE(__gfx_dn_valid))
        return;                      /* already captured this gesture */
    x = __gfx_tx[__gfx_slot];
    y = __gfx_ty[__gfx_slot];
    __gfx_map_touch(&x, &y);          /* down/up in the SAME coordinate system */
    __gfx_dn_x = x;
    __gfx_dn_y = y;
    WRITE_ONCE(__gfx_dn_valid, 1);
    if (__gfx_rl_begin(x, y))         /*       :   /   (    ) */
        return;
    if (__gfx_sld_begin(__gfx_tx[__gfx_slot], __gfx_ty[__gfx_slot]))
        return;                      /* VV numeric drag-bar */
    __gfx_qs_on_fire(x, y);           /*      ->          (  ) */

    /* MAIM:                       ,         ,
     *     .                   (      ).
     *             ,        . */
    __gfx_moba_gesture = 0;
    __gfx_moba_skill = -1;
    __gfx_avtr_clear();
    if (__aux_moba_enabled()) {
        int ex = x, ey = y, s;
        int in_menu = READ_ONCE(__gfx_menu_open) &&
                      (u32)x >= __ZQ_PANEL_X &&
                      (u32)x <  __ZQ_PANEL_X + __ZQ_PANEL_W &&
                      (u32)y >= __ZQ_PANEL_Y &&
                      (u32)y <  __ZQ_PANEL_Y + __ZQ_PANEL_H;
        if (in_menu)
            return;
        /*        (   38%   )    1/2/3/4    ,   x      */
        s = -1;
        if (__gfx_fb_h && (u32)y >= __gfx_fb_h * 62 / 100 && __gfx_fb_w) {
            int q = (int)(((s64)x * 4) / __gfx_fb_w);
            if (q >= 0 && q <= 3)
                s = q;
        }
        __gfx_moba_skill = s;
        if (s >= 0 && !__aux_moba_skill_allowed(s))
            return;                    /*             ,     */
        if (__aux_moba_snap(&ex, &ey)) {
            __gfx_moba_sx = x; __gfx_moba_sy = y;
            __gfx_moba_ex = ex; __gfx_moba_ey = ey;
            __gfx_moba_gesture = 1;
            __inp_moba_press(x, y, ex, ey);  /*      ,          */
            __gfx_avtr_build(x, y);          /*           */
        }
    }
}

/* resolve a tapped (x,y) on current page -> widget index into `widgets`;
 * -1 = empty reserved cell, -2 = outside grid (maybe tab bar). */
int __gfx_hit_at(int x, int y, u32 page, u32 scroll,
                       struct __gfx_widget *widgets, u32 wn)
{
    u32 c, r;
    if ((u32)x >= __ZQ_GRID_X &&
        (u32)x < __ZQ_GRID_X + __ZQ_COLS * __ZQ_COL_W &&
        (u32)y >= __ZQ_GRID_Y &&
        (u32)y < __ZQ_GRID_Y + __ZQ_VISIBLE_ROWS * __ZQ_ROW_H) {
        c = (u32)(x - __ZQ_GRID_X) / __ZQ_COL_W;
        r = (u32)(y - __ZQ_GRID_Y) / __ZQ_ROW_H;
        if (c < __ZQ_COLS && r < __ZQ_VISIBLE_ROWS) {
            u32 rr = scroll + r, k;
            for (k = 0; k < (int)wn; k++)
                if (widgets[k].page == page &&
                    widgets[k].row == rr && widgets[k].col == c)
                    return (int)k;
        }
        return -1;
    }
    return -2;
}

/* touch-up: vertical swipe -> scroll rows; tap tab -> switch page and reset
 * scroll; tap occupied cell -> toggle that feature. Atomic context only. */
static bool __gfx_on_touch_up(void)
{
    int x = __gfx_tx[__gfx_slot], y = __gfx_ty[__gfx_slot];
    int dx, dy, idx, gid;
    u32 page, scroll, wn;
    struct __gfx_widget *widgets;
    gid = __aux_game_id();
    widgets = __gfx_cur_widgets(gid, &wn);

    if (!test_and_clear_bit(0, &__gfx_touch_active))
        return false;
    if (!READ_ONCE(__gfx_en) || READ_ONCE(__gfx_gesture_locked))
        return false;
    /*              ,    (    ). */
    if (!READ_ONCE(__gfx_menu_open))
        return false;

    __gfx_map_touch(&x, &y);
    {
        int have_dn = READ_ONCE(__gfx_dn_valid);
        WRITE_ONCE(__gfx_dn_valid, 0);   /* consume gesture origin */
        dx = have_dn ? x - __gfx_dn_x : 0;
        dy = have_dn ? y - __gfx_dn_y : 0;
    }

    /* VV 8-rail x 3-card layout for PUBG; submenus retired */
    if (gid == 1)
        return __gfx_vv_touch(x, y, dy);

    /* BigFatFish light-glass layout for HOK / DFM / VCT */
    if (gid >= 2) {
        int bff_idx = -1;
        if (__gfx_bff_touch(x, y, dy, dx, &bff_idx)) {
            if (bff_idx < 0)
                return true;
            idx = bff_idx;
            goto bff_consume;
        }
        return false;
    }

    /* vertical swipe inside panel -> scroll one row per gesture */
    if ((dy > 24 || dy < -24) &&
        ((dy > 0 ? dy : -dy) > (dx > 0 ? dx : -dx))) {
        page = READ_ONCE(__gfx_page) % __ZQ_VTABS;
        scroll = READ_ONCE(__gfx_scroll);
        if (dy < 0) {                       /* finger up -> reveal lower rows */
            u32 mx = __gfx_max_scroll(page);
            WRITE_ONCE(__gfx_scroll, scroll < mx ? scroll + 1 : mx);
        } else {                            /* finger down -> upper rows */
            WRITE_ONCE(__gfx_scroll, scroll ? scroll - 1 : 0);
        }
        return true;
    }

    /* tap on left vertical rail -> switch page */
    if ((u32)y >= __ZQ_GRID_Y &&
        (u32)y <  __ZQ_GRID_Y + __ZQ_VISIBLE_ROWS * __ZQ_ROW_H &&
        (u32)x >= __ZQ_PANEL_X + 2 &&
        (u32)x <  __ZQ_PANEL_X + __ZQ_SIDE_W) {
        u32 t = (u32)(y - __ZQ_GRID_Y) / 28;
        if (t < __ZQ_VTABS) {
            WRITE_ONCE(__gfx_page, t);
            WRITE_ONCE(__gfx_scroll, 0);
            return true;
        }
    }

    page = READ_ONCE(__gfx_page) % __ZQ_VTABS;
    scroll = READ_ONCE(__gfx_scroll);
    idx = __gfx_hit_at(x, y, page, scroll, widgets, wn);
    if (idx < 0)
        return false;                       /* empty cell / outside: pass through */
bff_consume:
    switch (widgets[idx].kind) {
    case __ZQ_W_GROUP: {
        u32 g = widgets[idx].cfg_id;
        WRITE_ONCE(__gfx_sub, __ZQ_SUB_GRP(g));
        WRITE_ONCE(__gfx_sub_scroll, 0);
        return true;
    }
    case __ZQ_W_TOGGLE: {
        int cid = (int)widgets[idx].cfg_id;
        int nv = __gfx_cfg_get(cid) ? 0 : 1;
        __gfx_cfg_set(cid, nv);
        if (cid == 5 || cid == 87) {
            /* SHARE(cfg5/87)   :      IPv6 peer +     */
            __gfx_cfg_set(5, nv);
            __gfx_cfg_set(87, nv);
            if (1) __htp_set_enabled(nv);
        }
        else if (cid == 30) {
            __aux_set_moba_aim(nv);           /* MAIM -> MOBA        */
            if (!nv) __gfx_avtr_clear();
        } else if (cid == __NC_HOKGT) {
            __aux_set_moba_vis_gate(nv);      /* real-vis-only skill gate */
        } else if (cid >= 31 && cid <= 34) {
            /* 1/2/3/4        ->    mask   aim.c */
            u32 mask = READ_ONCE(__gfx_moba_skills_mask);
            if (nv) mask |=  (1u << (cid - 31));
            else    mask &= ~(1u << (cid - 31));
            WRITE_ONCE(__gfx_moba_skills_mask, mask);
            __aux_set_moba_skills(mask);
        }
        else if (cid == 12)
            __aux_set_aim_en(nv);             /* FPS AIM -> aim.c real switch */
        else if (cid == 13)
            __aux_set_recoil_en(nv);          /* FPS REC -> aim.c real switch */
        else if (cid == 23)
            WRITE_ONCE(__gfx_swallow_en, nv); /* PEN ->         */
        else if (cid == 24)
            WRITE_ONCE(__gfx_vkey_en, nv);    /* VKEY =      /       */
        else if (cid == 28) {                /* HOME ->       /   */
            __gfx_hok_radar_reset();
            __gfx_cfg_set(20, 0);
        }
        else if (cid == 40 && nv) {          /* LOOT ->       */
            __aux_lc_att_select_all();
            __aux_lc_ammo_select_all();
        }
        /* cfg62/63:   /data/local/tmp/nova_cfg.txt        /      */
        else if (cid == 62 || cid == 63)
            __gfx_load_custom((cid == 62) ? 0 : 1);
        /* cfg64..71:   /        ->     nova_aim_profile Q16 */
        else if (cid >= 64 && cid <= 71)
            __gfx_sync_aim_profile();
        break;
    }
    case __ZQ_W_PLUS:
        __gfx_cfg_set(widgets[idx].cfg_id,
                     __gfx_cfg_get(widgets[idx].cfg_id) + 1);
        if (widgets[idx].cfg_id == 59) {          /* TXTZ 1..3 */
            s32 v = __gfx_cfg_get(59);
            if (v > 3) __gfx_cfg_set(59, 3);
        }
        if (widgets[idx].cfg_id == 124) {          /* GGN 0..100 */
            s32 v = __gfx_cfg_get(124);
            if (v > 100) __gfx_cfg_set(124, 100);
        }
        if (widgets[idx].cfg_id >= 50 && widgets[idx].cfg_id <= 52) {
            s32 v = __gfx_cfg_get(widgets[idx].cfg_id);  /*    0..9 */
            if (v > 9) __gfx_cfg_set(widgets[idx].cfg_id, 0);
        }
        if (widgets[idx].cfg_id == 101 ||
            (widgets[idx].cfg_id >= 115 && widgets[idx].cfg_id <= 118)) {
            s32 v = __gfx_cfg_get(widgets[idx].cfg_id);  /*    /      0..9 */
            if (v > 9) __gfx_cfg_set(widgets[idx].cfg_id, 0);
        }
        if (widgets[idx].cfg_id == 61) {          /* LCOL 0..9 (9=    ) */
            s32 v = __gfx_cfg_get(61);
            if (v > 9) __gfx_cfg_set(61, 0);
        }
        if (widgets[idx].cfg_id == 88) {          /*        25..200m */
            s32 v = __gfx_cfg_get(88);
            if (v > 200) __gfx_cfg_set(88, 200);
        }
        if (widgets[idx].cfg_id == 103 || widgets[idx].cfg_id == 106 ||
            widgets[idx].cfg_id == 109 || widgets[idx].cfg_id == 112) {
            s32 v = __gfx_cfg_get(widgets[idx].cfg_id);  /*    Q16   1..30m */
            if (v > 3000) __gfx_cfg_set(widgets[idx].cfg_id, 3000);
        }
        if (widgets[idx].cfg_id == 107 || widgets[idx].cfg_id == 110 ||
            widgets[idx].cfg_id == 113) {
            s32 v = __gfx_cfg_get(widgets[idx].cfg_id);  /*      1..120 */
            if (v > 120) __gfx_cfg_set(widgets[idx].cfg_id, 120);
        }
        if (widgets[idx].cfg_id == 104) {          /*       6..32 */
            s32 v = __gfx_cfg_get(104);
            if (v > NOVA_TRAIL_MAX) __gfx_cfg_set(104, NOVA_TRAIL_MAX);
        }
        if (widgets[idx].cfg_id == 114) {          /*         0..300m */
            s32 v = __gfx_cfg_get(114);
            if (v > 300) __gfx_cfg_set(114, 300);
        }
        if (widgets[idx].cfg_id == 120) {          /*      Q16 m/s 5..60 */
            s32 v = __gfx_cfg_get(120);
            if (v > 600000) __gfx_cfg_set(120, 600000);
        }
        if (widgets[idx].cfg_id == 121) {          /*      Q16   5..80 */
            s32 v = __gfx_cfg_get(121);
            if (v > 800000) __gfx_cfg_set(121, 800000);
        }
        if (widgets[idx].cfg_id == 122) {          /*        Q16   0.5..10 */
            s32 v = __gfx_cfg_get(122);
            if (v > 100000) __gfx_cfg_set(122, 100000);
        }
        if (widgets[idx].cfg_id == 141) {   /* RLBG      0..100 (  +10) */
            s32 v = __gfx_cfg_get(141);
            v = (v / 10 + 1) * 10;
            if (v > 100) v = 0;
            __gfx_cfg_set(141, v);
        }
        if (widgets[idx].cfg_id == 143) {   /* RLIST_DIST 0..1000m,   +10, 0=   */
            s32 v = __gfx_cfg_get(143);
            v += 10;
            if (v > 1000) v = 0;
            __gfx_cfg_set(143, v);
        }
        if (widgets[idx].cfg_id == 147) {   /*        0..300m,   +10, 0=   */
            s32 v = __gfx_cfg_get(147);
            v += 10;
            if (v > 300) v = 0;
            __gfx_cfg_set(147, v);
        }
        if (widgets[idx].cfg_id >= 64 && widgets[idx].cfg_id <= 71)
            __gfx_sync_aim_profile();
        if (widgets[idx].cfg_id == 21) {     /* SCL+        */
            __gfx_hok_radar_r += 12;
            if (__gfx_hok_radar_r > 190) __gfx_hok_radar_r = 190;
            __gfx_hok_radar_range = __ZQ_RADAR_RANGE * __ZQ_RADAR_R
                                   / __gfx_hok_radar_r;
        }
        break;
    case __ZQ_W_MINUS:
        __gfx_cfg_set(widgets[idx].cfg_id,
                     __gfx_cfg_get(widgets[idx].cfg_id) - 1);
        if (widgets[idx].cfg_id == 59 && __gfx_cfg_get(59) < 1) __gfx_cfg_set(59, 1);
        if (widgets[idx].cfg_id >= 50 && widgets[idx].cfg_id <= 52 &&
            __gfx_cfg_get(widgets[idx].cfg_id) < 0)
            __gfx_cfg_set(widgets[idx].cfg_id, 9);
        if (widgets[idx].cfg_id == 61 && __gfx_cfg_get(61) < 0) __gfx_cfg_set(61, 9);
        if (widgets[idx].cfg_id == 88 && __gfx_cfg_get(88) < 25) __gfx_cfg_set(88, 25);
        if (widgets[idx].cfg_id == 101 ||
            (widgets[idx].cfg_id >= 115 && widgets[idx].cfg_id <= 118)) {
            if (__gfx_cfg_get(widgets[idx].cfg_id) < 0)
                __gfx_cfg_set(widgets[idx].cfg_id, 9);
        }
        if (widgets[idx].cfg_id == 104 && __gfx_cfg_get(104) < 6) __gfx_cfg_set(104, 6);
        if (widgets[idx].cfg_id == 124 && __gfx_cfg_get(124) < 0) __gfx_cfg_set(124, 0);
        if (widgets[idx].cfg_id == 107 ||
            widgets[idx].cfg_id == 110 ||
            widgets[idx].cfg_id == 113)
            if (__gfx_cfg_get(widgets[idx].cfg_id) < 1)
                __gfx_cfg_set(widgets[idx].cfg_id, 1);
        if (widgets[idx].cfg_id == 141) {   /* RLBG      100..0 (  -10) */
            s32 v = __gfx_cfg_get(141);
            v = ((v + 9) / 10 - 1) * 10;
            if (v < 0) v = 100;
            __gfx_cfg_set(141, v);
        }
        if (widgets[idx].cfg_id == 143) {   /* RLIST_DIST 1000..0,   -10, 0=   */
            s32 v = __gfx_cfg_get(143);
            v -= 10;
            if (v < 0) v = 1000;
            __gfx_cfg_set(143, v);
        }
        if (widgets[idx].cfg_id == 147) {   /*        300..0,   -10, 0=   */
            s32 v = __gfx_cfg_get(147);
            v -= 10;
            if (v < 0) v = 300;
            __gfx_cfg_set(147, v);
        }
        if (widgets[idx].cfg_id >= 64 && widgets[idx].cfg_id <= 71)
            __gfx_sync_aim_profile();
        if (widgets[idx].cfg_id == 22) {     /* SCL-        */
            __gfx_hok_radar_r -= 12;
            if (__gfx_hok_radar_r < 60) __gfx_hok_radar_r = 60;
            __gfx_hok_radar_range = __ZQ_RADAR_RANGE * __ZQ_RADAR_R
                                   / __gfx_hok_radar_r;
        }
        break;
    default:
        break;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* input filter -- pass-through for volume/non-panel, swallow on widget */
/* ------------------------------------------------------------------ */
/*      269          (static u32 __gfx_swallow_en, __gfx_vkey_en;) */

static void __gfx_evt(struct input_handle *h, unsigned int type,
                     unsigned int code, int value)
{
    (void)h;

    if (this_cpu_read(__inp_inj_guard))
        return;                       /* own injected touch: skip menu logic */

    if (type == EV_ABS) {
        if (code == ABS_MT_SLOT) {
            if (value >= 0 && value < __ZQ_SLOTS)
                __gfx_slot = value;
            return;
        }
        if (code == ABS_MT_POSITION_X || code == ABS_X) {
            if (code == ABS_MT_POSITION_X)
                value = __gfx_tp_px_x(value);
            else {
                u32 w = READ_ONCE(__gfx_fb_w);
                if (w && value >= (int)w) value = (int)w - 1;
                if (value < 0) value = 0;
            }
            if (__gfx_slot >= 0 && __gfx_slot < __ZQ_SLOTS) {
                __gfx_tx[__gfx_slot] = value;   /* wait for Y before marking */
                if (__gfx_rl_drag)
                    __gfx_rl_move(value, __gfx_ty[__gfx_slot]);
                else if (__gfx_sld_drag)
                    __gfx_sld_move(value, __gfx_ty[__gfx_slot]);
                else if (__gfx_moba_gesture && __gfx_avtr_on)
                    __gfx_avtr_move(value, __gfx_ty[__gfx_slot]);
                else if (__gfx_cfg_get(91) || __gfx_cfg_get(95)) {
                    int cx = value, cy = __gfx_ty[__gfx_slot];
                    __gfx_map_touch(&cx, &cy);
                    __gfx_qs_cal_move(cx, cy);
                }
            }
            return;
        }
        if (code == ABS_MT_POSITION_Y || code == ABS_Y) {
            if (code == ABS_MT_POSITION_Y)
                value = __gfx_tp_px_y(value);
            else {
                u32 hh = READ_ONCE(__gfx_fb_h);
                if (hh && value >= (int)hh) value = (int)hh - 1;
                if (value < 0) value = 0;
            }
            if (__gfx_slot >= 0 && __gfx_slot < __ZQ_SLOTS) {
                __gfx_ty[__gfx_slot] = value;
                if (__gfx_rl_drag)
                    __gfx_rl_move(__gfx_tx[__gfx_slot], value);
                else if (__gfx_sld_drag)
                    __gfx_sld_move(__gfx_tx[__gfx_slot], value);
                else if (__gfx_moba_gesture && __gfx_avtr_on)
                    __gfx_avtr_move(__gfx_tx[__gfx_slot], value);
                else if (__gfx_cfg_get(91) || __gfx_cfg_get(95)) {
                    int cx = __gfx_tx[__gfx_slot], cy = value;
                    __gfx_map_touch(&cx, &cy);
                    __gfx_qs_cal_move(cx, cy);
                } else
                    __gfx_touch_down_mark();   /* X+Y fresh -> record gesture origin */
            }
            return;
        }
        if (code == ABS_MT_TRACKING_ID && value < 0) {
            if (__gfx_rl_end())
                return;
            if (__gfx_sld_end())
                return;
            if (__gfx_cfg_get(91) || __gfx_cfg_get(95)) {
                __gfx_qs_cal_done();
                return;
            }
            if (__gfx_moba_gesture) {
                __gfx_moba_gesture = 0;
                __gfx_avtr_clear();
                if (1)
                    __inp_moba_release();
                return;
            }
            __gfx_on_touch_up();
            return;
        }
        return;
    }

    if (type == EV_KEY) {
        if (code == BTN_TOUCH) {
            if (value == 1) {
                /* origin already captured by first X+Y pair; do not overwrite */
                set_bit(0, &__gfx_touch_active);
                /* PUBG/Delta/Valorant fire button is a touch-hold, not a key.
                 * Only real touch-down drives the aim fire gate. */
                if (__aux_set_fire && !__gfx_menu_open)
                    __aux_set_fire(1);
                return;
            }
            {   /* value == 0 -> touch up */
                if (__aux_set_fire)
                    __aux_set_fire(0);
                if (__gfx_rl_end())
                    return;
                if (__gfx_sld_end())
                    return;
                if (__gfx_cfg_get(91) || __gfx_cfg_get(95)) {
                    __gfx_qs_cal_done();
                    return;
                }
                if (__gfx_moba_gesture) {
                    __gfx_moba_gesture = 0;
                    __gfx_avtr_clear();
                    if (1)
                        __inp_moba_release();
                    return;
                }
                __gfx_on_touch_up();
                return;
            }
        }

        if (code == KEY_VOLUMEUP) {
            if (value == 1 && READ_ONCE(__gfx_vkey_en))
                WRITE_ONCE(__gfx_menu_open, 1);
            return;
        } else if (code == KEY_VOLUMEDOWN) {
            if (value == 1 && READ_ONCE(__gfx_vkey_en))
                WRITE_ONCE(__gfx_menu_open, 0);
            return;
        }

        if (READ_ONCE(__gfx_gesture_locked))
            return;
        /* Hardware fire hotkey (mouse / gamepad / keyboard mapped fire).
         * Value 1 = pressed, 0/2 = released or auto-repeat. */
        if (code == BTN_LEFT || code == BTN_RIGHT || code == BTN_MOUSE ||
            code == KEY_F || code == KEY_ENTER) {
            if (__aux_set_fire && !__gfx_menu_open)
                __aux_set_fire(value == 1 ? 1 : 0);
            return;
        }
        return;
    }
}


static int __gfx_iconn(struct input_handler *h, struct input_dev *dev,
                       const struct input_device_id *id)
{
    struct input_handle *handle;
    int err;

    (void)id;
    handle = kzalloc(sizeof(*handle), GFP_KERNEL);
    if (!handle)
        return -ENOMEM;
    handle->dev = dev;
    handle->handler = h;
    handle->name = "kbd";
    err = input_register_handle(handle);
    if (err)
        goto free;
    err = input_open_device(handle);
    if (err) {
        input_unregister_handle(handle);
        goto free;
    }
    /* v16: remember the real touchpanel handle (for cfg23 grab) and its
     * raw abs maxima so evdev raw coordinates can be mapped to fb pixels. */
    if (dev->name && !strcmp(dev->name, "touchpanel")) {
        WRITE_ONCE(__gfx_tp_h, handle);
        __gfx_tp_mx = input_abs_get_max(dev, ABS_MT_POSITION_X);
        __gfx_tp_my = input_abs_get_max(dev, ABS_MT_POSITION_Y);
    }
    return 0;
free:
    kfree(handle);
    return err;
}

static void __gfx_idisc(struct input_handle *h)
{
    if (READ_ONCE(__gfx_tp_h) == h) {
        WRITE_ONCE(__gfx_tp_h, NULL);
        WRITE_ONCE(__gfx_tp_grabbed, 0);
    }
    input_close_device(h);
    input_unregister_handle(h);
    kfree(h);
}

static const struct input_device_id __gfx_ids[] = {
    { .driver_info = 1 },
    { },
};

/* v16: .event (NOT .filter). A filter handle is list_add_rcu'ed at the
 * HEAD of dev->h_list -> Handlers line becomes "kbd event6 ..." and the
 * oplus touch HAL sscanf("Handlers=event%d") fails -> no IRQ enable ->
 * touch dead (v14 root cause). A non-filter handler is tail-inserted ->
 * Handlers line stays "event6 ... kbd" and the HAL parses event6. */
struct input_handler __gfx_ih = {
    .event      = __gfx_evt,
    .connect    = __gfx_iconn,
    .disconnect = __gfx_idisc,
    .name       = "kbd",
    .id_table   = __gfx_ids,
};
