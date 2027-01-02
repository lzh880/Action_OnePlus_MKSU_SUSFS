// SPDX-License-Identifier: GPL-2.0
/*
 * nova_radar - shared radar + world-space paint helpers (rare list, island,
 * pin warn, arc, throw prediction, W2S world projection).
 * Decoupled from nova_draw.c.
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
#include "nova_hok_ui.h"
#include "nova_target.h"
#include "nova_net.h"
#include "nova_radar.h"

extern int __aux_game_id(void);
extern struct nova_target *__aux_gt(int *out_count);
extern struct nova_world_snap *__aux_get_world_snap(void);
extern struct nova_island_snap *__aux_get_island_snap(void);
extern struct nova_throw_snap *__aux_get_throw_snap(void);
extern struct nova_pin_snap *__aux_get_pin_snap(void);
extern struct nova_arc_snap *__aux_get_arc_snap(void);
extern const u32 *__aux_get_mvp(void);
extern struct nova_loot_snap *__aux_get_loot_snap(void);
extern int __htp_get_url(char *buf, int cap);
extern int __nwk_get_peers(struct nova_net_peer *out, int max);
extern void __gfx_rl_geom(struct iosys_map *map, const struct drm_framebuffer *fb);
extern int __gfx_rl_x, __gfx_rl_y, __gfx_rl_w, __gfx_rl_h;

s32 __gfx_f2q_d(const void *p)
{
    u32 bits, exp, mant;
    s32 q;
    memcpy(&bits, p, sizeof(bits));
    exp = (bits >> 23) & 0xffu;
    mant = bits & 0x7fffffu;
    if (exp == 0xffu) return 0;
    if (bits & 0x80000000u) {
        if (!exp && !mant) return 0;
        q = -((s32)((mant | 0x800000u) >> 7) << (exp ? (s32)exp - 150 : -149));
    } else {
        if (!exp) return 0;
        q = (s32)((mant | 0x800000u) >> 7) << ((s32)exp - 150);
    }
    return q;
}
s32 __gfx_qmul(s32 a, s32 b)
{
    return (s32)(((s64)a * b) >> 16);
}
s32 __gfx_qdiv(s32 a, s32 b)
{
    if (!b) return 0;
    return (s32)(((s64)a << 16) / b);
}
int __gfx_w2s_world(const u32 *m, const int wpos[3],
                          u32 sw, u32 sh, u32 *out_x, u32 *out_y)
{
    s32 mm[16], pp[3], x, y, w, half, swq, shq;
    int i;
    if (!m) return 0;
    for (i = 0; i < 16; i++) mm[i] = __gfx_f2q_d(&m[i]);
    for (i = 0; i < 3; i++) pp[i] = wpos[i] << 16;  /* cm -> Q16 (cm < 32768) */
    x = __gfx_qmul(mm[0], pp[0]) + __gfx_qmul(mm[4], pp[1]) +
        __gfx_qmul(mm[8], pp[2]) + mm[12];
    y = __gfx_qmul(mm[1], pp[0]) + __gfx_qmul(mm[5], pp[1]) +
        __gfx_qmul(mm[9], pp[2]) + mm[13];
    w = __gfx_qmul(mm[3], pp[0]) + __gfx_qmul(mm[7], pp[1]) +
        __gfx_qmul(mm[11], pp[2]) + mm[15];
    if (w <= 65) return 0;
    swq = (s32)(sw << 16); shq = (s32)(sh << 16);
    half = __gfx_qmul(__gfx_qdiv(x, w), 32768) + 32768;
    x = __gfx_qmul(half, swq);
    half = __gfx_qmul(__gfx_qdiv(y, w), 32768) + 32768;
    y = __gfx_qmul(65536 - half, shq);
    if (x < 0 || x > swq || y < 0 || y > shq) return 0;
    *out_x = (u32)(x >> 16);
    *out_y = (u32)(y >> 16);
    return 1;
}

/*     (      ):      /   +       .
 *      __aux_get_island_snap()     ;       /     unknown,
 *      .                  . */
/*           (       0..100,     alpha   ,    ).
 *       fb    ,    /      ;   =0       . */
void __gfx_rl_fill(struct iosys_map *map, const struct drm_framebuffer *fb,
                         u32 x, u32 y, u32 w, u32 h, u32 depth, u32 fourcc)
{
    u32 j, i;
    if (depth == 0) return;
    if (depth > 100) depth = 100;
    (void)fourcc;
    for (j = y; j < y + h; j++) {
        if (j >= fb->height) break;
        for (i = x; i < x + w; i++) {
            unsigned long off;
            u32 old, r, g, b;
            if (i >= fb->width) break;
            off = (unsigned long)j * fb->pitches[0] +
                  (unsigned long)i * fb->format->cpp[0];
            if (map->is_iomem)
                old = ioread32((void __iomem *)(map->vaddr_iomem + off));
            else
                old = *(u32 *)((u8 *)map->vaddr + off);
            r = ((old >> 16) & 0xff) * (100 - depth) / 100;
            g = ((old >> 8) & 0xff) * (100 - depth) / 100;
            b = (old & 0xff) * (100 - depth) / 100;
            __gfx_put_pixel(map, fb, i, j, (r << 16) | (g << 8) | b);
        }
    }
}

/*        :    (AWM/Mk14/Groza/M249/MG3/P90/AMR/M200) +
 *     (.300/.458) +    /   /     /  /   .
 *     __aux_get_loot_snap()      (flags bit3),     ,     
 *    +   (m) +     .     /  /    /    . */
void __gfx_rare_list_paint(struct iosys_map *map,
                                 const struct drm_framebuffer *fb, u32 fourcc)
{
    struct nova_loot_snap *ls;
    int li, order[NOVA_LOOT_MAX], n = 0;
    u32 lx, ly, lw, lh;
    u32 depth, border, txt, dim;
    int row_h = 20, max_rows, r, head_h = 26;

    __gfx_rl_geom(map, fb);
    lx = (u32)__gfx_rl_x; ly = (u32)__gfx_rl_y;
    lw = (u32)__gfx_rl_w; lh = (u32)__gfx_rl_h;
    depth = (u32)__gfx_cfg_get(__NC_RLIST_BG);
    border = __gfx_pixel(0xffff40c0u, fourcc);
    txt    = __gfx_pixel(0xffffffffu, fourcc);
    dim    = __gfx_pixel(0xffb0b0b0u, fourcc);

    __gfx_rl_fill(map, fb, lx, ly, lw, lh, depth, fourcc);
    __gfx_box(map, fb, lx, ly, lw, lh, border, 0);
    __gfx_box(map, fb, lx, ly, lw, head_h, border, 0);
    __gfx_cstr(map, fb, lx + 8, ly + 5, "RARE", border);
    __gfx_cstr(map, fb, lx + 44, ly + 5, "M", dim);
    if (!__gfx_cfg_get(__NC_RLIST_FX))
        __gfx_cstr(map, fb, lx + lw - 56, ly + 5, "DRAG", dim);

    ls = __aux_get_loot_snap();
    if (!ls || ls->n <= 0)
        return;
    for (li = 0; li < ls->n && li < NOVA_LOOT_MAX; li++)
        if (ls->item[li].flags & 8u)
            order[n++] = li;
    /*          (   ,         ) */
    for (li = 1; li < n; li++) {
        int key = order[li], k = li - 1;
        while (k >= 0 && ls->item[order[k]].dist_m > ls->item[key].dist_m) {
            order[k + 1] = order[k];
            k--;
        }
        order[k + 1] = key;
    }
    max_rows = (int)(lh > head_h + 4 ? (lh - head_h - 4) / (u32)row_h : 0);
    for (r = 0; r < max_rows && r < n; r++) {
        const struct nova_loot_item *it = &ls->item[order[r]];
        u32 ry = ly + head_h + (u32)r * (u32)row_h;
        u32 col = __gfx_pixel(it->color, fourcc);
        int tx = (int)(lx + 8);
        __gfx_box(map, fb, lx + 2, ry, 4, row_h - 2, col, 1);
        __gfx_draw_text(map, fb, (u32)tx, ry + 4,
                       (const u8 *)it->name, strlen(it->name), col, 1);
        tx += 6 * (int)strlen(it->name) + 8;
        __gfx_num(map, fb, (u32)tx, ry + 4, it->dist_m, txt, 1);
        tx += 42;
        if (it->flags & 1u)
            __gfx_cstr(map, fb, (u32)tx, ry + 4, "OPEN",
                      __gfx_pixel(0xffff8020u, fourcc));
        else if (it->flags & 2u)
            __gfx_cstr(map, fb, (u32)tx, ry + 4, "GOLD",
                      __gfx_pixel(0xffffd000u, fourcc));
    }
    if (!__gfx_cfg_get(__NC_RLIST_FX))
        __gfx_box(map, fb, lx + lw - 12, ly + lh - 12, 10, 10, border, 0);
}

void __gfx_island_paint(struct iosys_map *map,
                              const struct drm_framebuffer *fb, u32 fourcc)
{
    struct nova_island_snap *is;
    u32 cap_w = 420, cap_h = 44, cx, cy;
    u32 bg, border, txt, human, bot, dim;
    s32 ci = __gfx_cfg_get(__NC_ISCOL);
    if (ci < 0 || ci >= 10) ci = 3;
    is = __aux_get_island_snap();
    if (!is) return;
    cx = fb->width  > cap_w ? (fb->width  - cap_w) / 2 : 0;
    cy = fb->height > 80 ? 6 : 0;
    bg     = __gfx_pixel(0xe8101014u, fourcc);
    border = __gfx_pixel(__cfg_palette ? __cfg_palette[ci] : 0xff00e5ffu, fourcc);
    txt    = __gfx_pixel(0xffffffffu, fourcc);
    human  = __gfx_pixel(0xffff5050u, fourcc);
    bot    = __gfx_pixel(0xff60c0ffu, fourcc);
    dim    = __gfx_pixel(0xff909090u, fourcc);
    __gfx_box(map, fb, cx, cy, cap_w, cap_h, bg, 1);
    __gfx_box(map, fb, cx, cy, cap_w, cap_h, border, 0);
    /*   1  :       /   (             ) */
    __gfx_cstr(map, fb, cx + 10, cy + 5, "视野", human);
    __gfx_num(map, fb, cx + 46, cy + 7, (s32)(is->vis_human + is->unknown), human, 1);
    __gfx_cstr(map, fb, cx + 66, cy + 5, "真人", txt);
    __gfx_num(map, fb, cx + 102, cy + 7, (s32)is->vis_human, human, 1);
    __gfx_cstr(map, fb, cx + 128, cy + 5, "人机", txt);
    __gfx_num(map, fb, cx + 164, cy + 7, (s32)is->vis_bot, bot, 1);
    /*   2  :       X    Y |     */
    __gfx_cstr(map, fb, cx + 10, cy + 25, "全图", dim);
    __gfx_cstr(map, fb, cx + 46, cy + 25, "真人", txt);
    __gfx_num(map, fb, cx + 82, cy + 27, (s32)is->total_human, human, 1);
    __gfx_cstr(map, fb, cx + 108, cy + 25, "人机", txt);
    __gfx_num(map, fb, cx + 144, cy + 27, (s32)is->total_bot, bot, 1);
    __gfx_cstr(map, fb, cx + 176, cy + 25, "总", dim);
    __gfx_num(map, fb, cx + 204, cy + 27,
             (s32)(is->total_human + is->total_bot + is->unknown), txt, 1);
    if (is->unknown)
        __gfx_cstr(map, fb, cx + 232, cy + 25, "未校准", dim);
}

/*         :   " "   +         +      .
 *     __aux_get_pin_snap() (       ,   hook/  );
 *        n=0,        .              . */
void __gfx_pin_warn_paint(struct iosys_map *map,
                                const struct drm_framebuffer *fb, u32 fourcc)
{
    struct nova_pin_snap *ps;
    int pi;
    s32 dist_lim;
    if (!__gfx_cfg_get(__NC_PINWARN)) return;
    ps = __aux_get_pin_snap();
    if (!ps || !ps->n) return;
    dist_lim = __gfx_cfg_get(__NC_PINDIST);
    {
        u32 ci = __gfx_cfg_get(__NC_PINC);
        u32 col = __gfx_pixel(__cfg_palette ? __cfg_palette[ci < 10 ? ci : 0]
                                            : 0xffff2020u, fourcc);
        u32 warn = __gfx_pixel(0xffff50f0u, fourcc);
    for (pi = 0; pi < (int)ps->n && pi < NOVA_PIN_MAX; pi++) {
        const struct nova_pin_item *it = &ps->item[pi];
        u32 x, y, left_s;
        const char *what;
        if (!it->state) continue;
        if (dist_lim > 0 && it->dist_m > dist_lim) continue;
        x = __gfx_fbits_to_px(&it->bx);
        y = __gfx_fbits_to_px(&it->by);
        /*     =       -     ; 0      */
        left_s = (it->fuse_ms > it->cook_ms)
               ? (it->fuse_ms - it->cook_ms + 999u) / 1000u : 0u;
        switch (it->kind) {
        case NOVA_PIN_SMOKE: what = "烟雾弹"; break;
        case NOVA_PIN_FIRE:  what = "燃烧瓶"; break;
        case NOVA_PIN_THERM: what = "铝热弹"; break;
        case NOVA_PIN_FLASH: what = "震爆弹"; break;
        case NOVA_PIN_STUN:  what = "闪光弹"; break;
        default:             what = "手雷";   break;
        }
        /*        :      + " "  +      +     */
        __gfx_box(map, fb, x - 30, y - 56, 132, 22, col, 1);
        __gfx_box(map, fb, x - 30, y - 56, 132, 22, warn, 0);
        __gfx_cstr(map, fb, x - 24, y - 54, "掐", warn);
        if (__gfx_cfg_get(__NC_PINTXT)) {
            __gfx_cstr(map, fb, x - 4, y - 54, what, warn);
            if (left_s) {
                __gfx_num(map, fb, x + 64, y - 54, (s32)left_s, warn, 1);
                __gfx_cstr(map, fb, x + 84, y - 54, "秒", warn);
            }
        }
        if (__gfx_cfg_get(__NC_PINCDBG)) {
            __gfx_num(map, fb, x - 24, y - 32, (s32)it->cook_ms, col, 1);
            __gfx_num(map, fb, x + 16, y - 32, (s32)it->fuse_ms, col, 1);
        }
    }
    }
}

/* v10: draw-only optimal throwable arc (zero-detection, never auto-throws).
 * Distinct cyan dashed curve + landing ring, independent of enemy pin warn. */
void __gfx_arc_paint(struct iosys_map *map,
                           const struct drm_framebuffer *fb, u32 fourcc)
{
    struct nova_arc_snap *as;
    const u32 *mvp;
    u32 k, col, lx, ly;
    int style, ci;
    if (!__gfx_cfg_get(__NC_ARC_EN)) return;
    as = __aux_get_arc_snap();
    if (!as || !as->valid || as->ntrail < 2) return;
    mvp = __aux_get_mvp();
    if (!mvp) return;
    ci = __gfx_cfg_get(__NC_ARC_COL);
    if (ci >= 10) ci = 3;
    col = __gfx_pixel(__cfg_palette ? __cfg_palette[ci] : 0xff00e5ffu, fourcc);
    style = __gfx_cfg_get(__NC_ARC_STYLE);
    /* trail points are relative to self hand/ground (cm); add self world
     * x/y from the front world snap so the curve lands on the enemy. */
    {
        struct nova_world_snap *ws = __aux_get_world_snap();
        int self_x = ws ? ws->self_x : 0;
        int self_y = ws ? ws->self_y : 0;
        int wpos[3];
        for (k = 1; k < (u32)as->ntrail; k++) {
            u32 x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            if (style == 2 && (k & 1)) continue;  /* dotted */
            if (style == 0 && (k & 3) != 1) continue; /* dashed */
            wpos[0] = self_x + as->trail[k - 1][0];
            wpos[1] = self_y + as->trail[k - 1][1];
            wpos[2] = as->trail[k - 1][2];
            if (!__gfx_w2s_world(mvp, wpos, fb->width, fb->height, &x0, &y0)) continue;
            wpos[0] = self_x + as->trail[k][0];
            wpos[1] = self_y + as->trail[k][1];
            wpos[2] = as->trail[k][2];
            if (!__gfx_w2s_world(mvp, wpos, fb->width, fb->height, &x1, &y1)) continue;
            __gfx_line(map, fb, x0, y0, x1, y1, col, 1);
        }
        if (__gfx_cfg_get(__NC_ARC_LAND)) {
            wpos[0] = self_x + as->landing[0];
            wpos[1] = self_y + as->landing[1];
            wpos[2] = as->landing[2];
            if (__gfx_w2s_world(mvp, wpos, fb->width, fb->height, &lx, &ly) &&
                lx >= 16 && ly >= 16 && lx + 64 < fb->width && ly + 16 < fb->height) {
                __gfx_radar_ring(map, fb, lx, ly, 12, col);
                __gfx_line(map, fb, lx - 14, ly, lx + 14, ly, col, 1);
                __gfx_line(map, fb, lx, ly - 14, lx, ly + 14, col, 1);
                __gfx_num(map, fb, lx + 16, ly - 8, as->flight_ms / 100, col, 1);
            }
        }
    }
}

/*      :      +      +     +        .
 *     __aux_get_throw_snap() (           ),      . */
void __gfx_throw_paint(struct iosys_map *map,
                             const struct drm_framebuffer *fb, u32 fourcc)
{
    struct nova_throw_snap *ts;
    const u32 *mvp;
    int ti, k;
    u32 sw, sh;
    if (0) return;
    ts = __aux_get_throw_snap();
    if (!ts || !ts->n) return;
    mvp = __aux_get_mvp();
    sw = fb->width; sh = fb->height;
    for (ti = 0; ti < (int)ts->n && ti < NOVA_THROW_MAX; ti++) {
        const struct nova_throw_item *it = &ts->item[ti];
        u32 col, lx, ly, ci;
        s32 rad_q = 0, dur_s = 0;
        char tag[8];
        int tag_n = 0;
        switch (it->kind) {
        case NOVA_THROW_GRENADE:
            if (!__gfx_cfg_get(__NC_THROW)) continue;
            ci = __gfx_cfg_get(__NC_THRCOL); if (ci >= 10) ci = 0;
            col = __gfx_pixel(__cfg_palette ? __cfg_palette[ci] : 0xffff2020u, fourcc);
            rad_q = __gfx_cfg_get(__NC_GRNR);
            tag[0] = 'G'; tag[1] = 'R'; tag_n = 2;
            break;
        case NOVA_THROW_SMOKE:
            if (!__gfx_cfg_get(__NC_SMOKE)) continue;
            ci = __gfx_cfg_get(__NC_SMKCOL); if (ci >= 10) ci = 7;
            col = __gfx_pixel(__cfg_palette ? __cfg_palette[ci] : 0xffffffffu, fourcc);
            rad_q = __gfx_cfg_get(__NC_SMR);
            dur_s = (s32)(it->ttl_ms / 1000);
            tag[0] = 'S'; tag[1] = 'M'; tag_n = 2;
            break;
        case NOVA_THROW_FIRE:
            if (!__gfx_cfg_get(__NC_FIRE)) continue;
            ci = __gfx_cfg_get(__NC_FIRCOL); if (ci >= 10) ci = 5;
            col = __gfx_pixel(__cfg_palette ? __cfg_palette[ci] : 0xffff9020u, fourcc);
            rad_q = __gfx_cfg_get(__NC_FIR);
            dur_s = (s32)(it->ttl_ms / 1000);
            tag[0] = 'F'; tag[1] = 'I'; tag_n = 2;
            break;
        case NOVA_THROW_THERMITE:
            if (!__gfx_cfg_get(__NC_THERM)) continue;
            ci = __gfx_cfg_get(__NC_ALUCOL); if (ci >= 10) ci = 4;
            col = __gfx_pixel(__cfg_palette ? __cfg_palette[ci] : 0xffff40c0u, fourcc);
            rad_q = __gfx_cfg_get(__NC_ALUR);
            dur_s = (s32)(it->ttl_ms / 1000);
            tag[0] = 'A'; tag[1] = 'L'; tag_n = 2;
            break;
        default: continue;
        }
        /*   :           ,    ,        */
        for (k = 1; k < (int)it->ntrail; k += 2) {
            u32 x0, y0, x1, y1;
            if (it->trail[k][0] == 0 && it->trail[k][1] == 0 &&
                __gfx_cfg_get(__NC_THSRC))
                continue;   /*     : trail[].y   0,          */
            if (__gfx_w2s_world(mvp, it->trail[k - 1], sw, sh, &x0, &y0) &&
                __gfx_w2s_world(mvp, it->trail[k], sw, sh, &x1, &y1))
                __gfx_line(map, fb, x0, y0, x1, y1, col, 1);
        }
        if (__gfx_w2s_world(mvp, it->landing, sw, sh, &lx, &ly)) {
            /*      +     */
            __gfx_line(map, fb, lx - 10, ly, lx + 10, ly, col, 1);
            __gfx_line(map, fb, lx, ly - 10, lx, ly + 10, col, 1);
            __gfx_circle(map, fb, lx, ly, 4, col);
            /*    :    Q16   -> cm ->               */
            if (rad_q > 0) {
                int edge[3] = { it->landing[0] + (int)(rad_q / 65536) * 100,
                                it->landing[1], it->landing[2] };
                u32 ex, ey, rpx;
                if (__gfx_w2s_world(mvp, edge, sw, sh, &ex, &ey)) {
                    s32 dx = (s32)ex - (s32)lx, dy = (s32)ey - (s32)ly;
                    rpx = (u32)__gfx_isqrt((u32)(dx * dx + dy * dy));
                } else {
                    rpx = (u32)(rad_q >> 16) * 3; /*     : 3px/m      */
                }
                if (rpx > 900) rpx = 900;
                if (rpx >= 4)
                    __gfx_radar_ring(map, fb, lx, ly, rpx, col);
                __gfx_q16(map, fb, lx + rpx + 4, ly - 8, rad_q, col, 1);
            }
            __gfx_draw_text(map, fb, lx - 16, ly - 24,
                           (const u8 *)tag, tag_n, col, 1);
            if (dur_s > 0) {
                __gfx_num(map, fb, lx + 16, ly - 24, dur_s, col, 1);
                __gfx_cstr(map, fb, lx + 36, ly - 24, "秒", col);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* shared radar (      ) -- cfg id=5.                           */
/*          :   =    (  ),    peer            */
/*       ;  =    =  (     ).          .     */
/*   : peer.enemy.dx/dy      -  peer        ;            */
/*         self   __aux_get_world_snap()  ;       peer     */
/*   peer.self - local_self              .               */
/*        (arm64 GKI -mgeneral-regs-only,    ).                */
/* ------------------------------------------------------------------ */

#define __ZQ_RADAR_MARGIN 24


void __gfx_radar(struct iosys_map *map, const struct drm_framebuffer *fb,
                        u32 fourcc)
{
    u32 cx, cy, ring, self_dot, enemy_v, enemy_c;
    u32 rr = __ZQ_RADAR_R;
    s32 rng = __ZQ_RADAR_RANGE;
    int radar_dx = 0, radar_dy = 0;
    struct nova_net_peer peers[NOVA_NET_PEER_MAX];
    struct nova_world_snap *local;
    int n, i, j, lsx = 0, lsy = 0;

    /* cfg88          (25..200m),               */
    if (__cfg_get_val) {
        s32 m = __cfg_get_val(__NC_SHRNG);
        if (m >= 25 && m <= 200) {
            rng = m * 100;
            rr = (u32)((__ZQ_RADAR_R * m) / 120);
            if (rr < 48) rr = 48;
        }
    }
    /* v12: cfg304 雷达缩放(%), cfg305/306 雷达X/Y px 偏移.
     * cfg303 内圈缩放: shared radar has no inner ring yet -> stored. */
    {
        int sv304 = __gfx_cfg_get(304);
        int sv305 = __gfx_cfg_get(305);
        int sv306 = __gfx_cfg_get(306);
        if (sv304 >= 50 && sv304 <= 200)
            rr = (u32)((rr * sv304) / 100);
        if (rr < 32) rr = 32;
        radar_dx = (sv305 >= -128 && sv305 <= 128) ? sv305 : 0;
        radar_dy = (sv306 >= -128 && sv306 <= 128) ? sv306 : 0;
    }
    cx = __ZQ_RADAR_MARGIN + rr;
    cy = fb->height - __ZQ_RADAR_MARGIN - rr;
    /* v12: cfg305/306 radar X/Y px offset */
    cx = (u32)((s32)cx + radar_dx);
    cy = (u32)((s32)cy + radar_dy);
    if (cx + rr >= fb->width || cy < rr)
        return;                        /* fb   ,    */
    ring     = __gfx_pixel(0xff808080, fourcc);
    self_dot = __gfx_pixel(0xffffffff, fourcc);
    enemy_v  = __gfx_pixel(NOVA_COLOR_VISIBLE, fourcc);  /*     */
    enemy_c  = __gfx_pixel(NOVA_COLOR_COVER, fourcc);    /*     */

    /*   +  +     */
    __gfx_circle(map, fb, cx, cy, rr, __gfx_pixel(0xff101010, fourcc));
    __gfx_radar_ring(map, fb, cx, cy, rr, ring);
    {
        int sv303 = __gfx_cfg_get(303);
        u32 ir = rr / 2;
        if (sv303 >= 10 && sv303 <= 200)
            ir = (rr * (u32)sv303) / 100;
        if (ir < 4) ir = 4;
        __gfx_radar_ring(map, fb, cx, cy, ir, __gfx_pixel(0xff303030, fourcc));
    }
    __gfx_line(map, fb, cx - rr, cy, cx + rr, cy, ring, 1);
    __gfx_line(map, fb, cx, cy - rr, cx, cy + rr, ring, 1);

    /*     :      */
    __gfx_circle(map, fb, cx, cy, 3, self_dot);

    /*     :      (cfg 15) +         (cfg 16) +   /    
     * (cfg 19) +       (cfg 20) +      (21/22) +      (cfg 18).
     *     __aux_get_world_snap()   nova_aim.c    access_process_vm   ,
     *    /   /hook. */
    if (__gfx_cfg_get(15) && __aux_game_id() == 2) {
        struct nova_world_snap *w;
        s32 r = __gfx_hok_radar_r;
        s32 rng = __gfx_hok_radar_range;
        /* LOCK (20):      =    ;   =       */
        u32 cx2 = __gfx_cfg_get(20)
                  ? __ZQ_RADAR_MARGIN + (u32)r
                  : fb->width - __ZQ_RADAR_MARGIN - (u32)r;
        u32 cy2 = __gfx_cfg_get(20)
                  ? fb->height - __ZQ_RADAR_MARGIN - (u32)r
                  : __ZQ_RADAR_MARGIN + (u32)r + __ZQ_PANEL_H;
        if (r > 0 && cx2 + (u32)r < fb->width && cy2 >= (u32)r) {
            __gfx_radar_ring(map, fb, cx2, cy2, (u32)r,
                            __gfx_pixel(0xff19f0c8, fourcc));
            __gfx_circle(map, fb, cx2, cy2, 3, self_dot);
            w = __aux_get_world_snap();
            if (w && __gfx_cfg_get(16)) {
                u32 ei, ne = READ_ONCE(w->n);
                u32 faction_on = __gfx_cfg_get(17);
                if (ne > NOVA_WORLD_ENEMY_MAX) ne = NOVA_WORLD_ENEMY_MAX;
                for (ei = 0; ei < ne; ei++) {
                    int ex = READ_ONCE(w->e[ei].dx);
                    int ey = READ_ONCE(w->e[ei].dy);
                    s32 px, py;
                    u32 col;
                    /* FACTION (17):     /     (      ) */
                    if (faction_on) { ex = -ex; ey = -ey; }
                    px = (s32)cx2 + ((s64)ex * r) / rng;
                    py = (s32)cy2 - ((s64)ey * r) / rng;
                    col = __gfx_pixel(
                        (__gfx_cfg_get(19) &&
                         w->e[ei].color == NOVA_COLOR_COVER)
                        ? NOVA_COLOR_COVER : NOVA_COLOR_VISIBLE, fourcc);
                    if (px >= 0 && py >= 0 &&
                        (u32)px < fb->width && (u32)py < fb->height)
                        __gfx_circle(map, fb, (u32)px, (u32)py, 3, col);
                }
            }
            /* STAT (18):              /      +      HP,
             *      __aux_gt()     ,    CD       CD   . */
            if (__gfx_cfg_get(18)) {
                int nt = 0, ti, nv = 0, nc = 0, hp = 0;
                struct nova_target *tg = __aux_gt(&nt);
                u32 sc = __gfx_pixel(0xff19f0c8, fourcc);
                if (tg) {
                    for (ti = 0; ti < nt; ti++) {
                        if (tg[ti].visible) nv++;
                        else nc++;
                        if (!hp && tg[ti].hp > 0) hp = tg[ti].hp;
                    }
                }
                __gfx_draw_text(map, fb, cx2 - (u32)r,
                               cy2 - (u32)r - 22, (const u8 *)"V/C", 3, sc, 1);
                __gfx_num(map, fb, cx2 - (u32)r + 24,
                         cy2 - (u32)r - 22, nv, sc, 1);
                __gfx_num(map, fb, cx2 - (u32)r + 42,
                         cy2 - (u32)r - 22, nc, sc, 1);
                if (hp) {
                    __gfx_draw_text(map, fb, cx2 - (u32)r,
                                   cy2 - (u32)r - 12, (const u8 *)"HP", 2, sc, 1);
                    __gfx_num(map, fb, cx2 - (u32)r + 18,
                             cy2 - (u32)r - 12, hp, sc, 1);
                }
            }
        }
    }

    /* IPv6     :       ,             .
     *          http://[IPv6]:8080/        ,    /   . */
    {
        char url[96];
        int ulen = 0;
        if (1)
            ulen = __htp_get_url(url, sizeof(url));
        if (ulen > 0) {
            u32 uc = __gfx_pixel(0xff19f0c8, fourcc);
            __gfx_draw_text(map, fb, cx - rr,
                           cy - rr - 10, (const u8 *)url, ulen, uc, 1);
        }
    }

    /*    self      (             ) */
    if (1) {
        local = __aux_get_world_snap();
        if (local) { lsx = READ_ONCE(local->self_x); lsy = READ_ONCE(local->self_y); }
    }

    n = __nwk_get_peers(peers, NOVA_NET_PEER_MAX);
    if (n <= 0)
        return;
    for (i = 0; i < n; i++) {
        const struct nova_net_peer *p = &peers[i];
        int ox = p->self_x - lsx, oy = p->self_y - lsy;  /*          */
        int ne = (int)READ_ONCE(p->n_enemy);
        if (ne > NOVA_NET_PEER_ENEMY_MAX) ne = NOVA_NET_PEER_ENEMY_MAX;
        for (j = 0; j < ne; j++) {
            /*          = peer.self   +     peer   */
            int ex = ox + p->enemies[j].dx;
            int ey = oy + p->enemies[j].dy;
            /*      ->     : x   , y   (   y  ) */
            s32 px = (s32)cx + ((s64)ex * rr) / rng;
            s32 py = (s32)cy - ((s64)ey * rr) / rng;
            u32 col = (p->enemies[j].color == NOVA_COLOR_COVER) ? enemy_c : enemy_v;
            if (px < 0 || py < 0 || (u32)px >= fb->width || (u32)py >= fb->height)
                continue;
            __gfx_circle(map, fb, (u32)px, (u32)py, 3, col);
        }
    }
}
