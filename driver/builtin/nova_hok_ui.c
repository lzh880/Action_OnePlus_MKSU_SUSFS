// SPDX-License-Identifier: GPL-2.0
/*
 * nova_hok_ui - HOK-specific UI: fps/temp status, visible-red gate + enemy CD
 * paint, avatar ring paint/build/move, radar scale reset.
 * Decoupled from nova_draw.c.
 */
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/string.h>
#include <linux/ktime.h>
#include <linux/jiffies.h>
#include <linux/thermal.h>
#include <linux/iosys-map.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_fourcc.h>

#include "nova_cfg.h"
#include "nova_cfg_access.h"
#include "nova_gfx.h"
#include "nova_target.h"
#include "nova_hok_ui.h"
extern int  __aux_game_alive(void);
extern struct nova_target *__aux_gt(int *out_count);
extern void __aux_set_drm_vis(const u8 *px, u32 n);
extern void __gfx_map_touch(int *x, int *y);
extern int  __gfx_moba_gesture;

void __gfx_hok_sample(void);
void __gfx_hok_status(struct iosys_map *map,
                            const struct drm_framebuffer *fb, u32 fourcc);
void __gfx_hok_cd_paint(struct iosys_map *map,
                              const struct drm_framebuffer *fb, u32 fourcc);
void __gfx_avtr_paint(struct iosys_map *map,
                            const struct drm_framebuffer *fb, u32 fourcc);
s32 __gfx_hok_radar_r;                  /* cfg 21/22      (      ) */
s32 __gfx_hok_radar_range;
s32 __gfx_hok_fps;                      /*      (     ) */
s32 __gfx_hok_temp_mc;                  /*      (milli-C,   ) */
ktime_t __gfx_hok_last;                 /* ktime     */
u32  __gfx_hok_frames;                  /*     */
u32  __gfx_hok_last_temp;               /*       jiffies */

void __gfx_hok_sample(void)
{
    ktime_t now = ktime_get();
    s64 us;
    struct thermal_zone_device *tz;
    int mc = 0;

    /*   : 1      paint    (     ,    /   sysfs) */
    if (!__gfx_hok_last) {
        __gfx_hok_last = now;
        return;
    }
    __gfx_hok_frames++;
    us = ktime_us_delta(now, __gfx_hok_last);
    if (us >= 1000000) {
        __gfx_hok_fps = (s32)((__gfx_hok_frames * 1000000LL + us / 2) / us);
        __gfx_hok_frames = 0;
        __gfx_hok_last = now;
    }
    /*   : thermal_zone_get_temp   ,         */
    if (time_after(jiffies, (unsigned long)__gfx_hok_last_temp + HZ)) {
        __gfx_hok_last_temp = (u32)jiffies;
        tz = thermal_zone_get_zone_by_name("soc");
        if (IS_ERR_OR_NULL(tz))
            tz = thermal_zone_get_zone_by_name("battery");
        if (!IS_ERR_OR_NULL(tz) && thermal_zone_get_temp(tz, &mc) == 0)
            __gfx_hok_temp_mc = mc;
    }
}

void __gfx_hok_status(struct iosys_map *map,
                            const struct drm_framebuffer *fb, u32 fourcc)
{
    u32 x = __ZQ_PANEL_X + 6;
    u32 y = 4;
    u32 fc = __gfx_pixel(0xff19f0c8, fourcc);

    if (__gfx_cfg_get(25)) {   /* FPS:        */
        __gfx_draw_text(map, fb, x, y, (const u8 *)"FPS", 3, fc, 1);
        __gfx_num(map, fb, x + 24, y, __gfx_hok_fps, fc, 1);
        x += 58;
    }
    if (__gfx_cfg_get(26)) {   /* TMP:        (44 C    ) */
        __gfx_draw_text(map, fb, x, y, (const u8 *)"T:C", 3, fc, 1);
        __gfx_num(map, fb, x + 24, y, __gfx_hok_temp_mc / 1000, fc, 1);
        x += 58;
    }
    if (__gfx_cfg_get(27)) {   /* SAVE:          (      ) */
        const char *s = __aux_game_alive && __aux_game_alive() ? "ACT" : "IDL";
        __gfx_draw_text(map, fb, x, y, (const u8 *)s, 3, fc, 1);
    }
}

void __gfx_hok_cd_paint(struct iosys_map *map,
                              const struct drm_framebuffer *fb, u32 fourcc)
{
    u8 vis[NOVA_TARGET_MAX];
    int cnt = 0, i, n = 0;
    struct nova_target *tg;
    int gate, show_cd;
    u32 red, fc;

    if (0)
        return;
    gate = __gfx_cfg_get(__NC_VGATE) ? 1 : 0;
    show_cd = __gfx_cfg_get(__NC_HOKCD) ? 1 : 0;
    if (!gate && !show_cd)
        return;
    tg = __aux_gt(&cnt);
    if (!tg || cnt <= 0)
        return;
    if (cnt > NOVA_TARGET_MAX)
        cnt = NOVA_TARGET_MAX;
    memset(vis, 0, sizeof(vis));
    red  = __gfx_pixel(0xffff2020u, fourcc);
    fc   = __gfx_pixel(0xffffffffu, fourcc);
    for (i = 0; i < cnt; i++) {
        const struct nova_target *t = &tg[i];
        int drawn_red = 0;
        if (t->visible &&
            __gfx_cfg_get(134) &&
            __gfx_fbits_to_px(&t->bx) < fb->width &&
            __gfx_fbits_to_px(&t->by) < fb->height) {
            u32 px = __gfx_fbits_to_px(&t->bx);
            u32 py = __gfx_fbits_to_px(&t->by);
            u32 bwh = __gfx_fbits_to_px(&t->w);
            u32 bhh = __gfx_fbits_to_px(&t->h);
            if (bwh < 4) bwh = 16;
            if (bhh < 4) bhh = 24;
            s32 top = (s32)py - (s32)(bhh / 2);
            if (top < 0) top = 0;
            /* the VISIBLE_RED box writes (bx - bwh/2 - 2, top - 2) */
            if (px >= bwh / 2 + 2 && top >= 2 &&
                px - bwh / 2 - 2 < fb->width && (u32)(top - 2) < fb->height) {
                u32 c = __gfx_get_pixel(map, fb,
                            px - bwh / 2 - 2, (u32)(top - 2));
                if (c == red)
                    drawn_red = 1;
            }
        }
        vis[i] = (u8)drawn_red;
        if (drawn_red)
            n++;
        if (show_cd) {
            u32 y = 26 + (u32)i * 18;
            int cds[7];
            int k;
            if (y + 16 >= fb->height)
                break;
            cds[0] = t->cd_s1; cds[1] = t->cd_s2;
            cds[2] = t->cd_s3; cds[3] = t->cd_s4;
            cds[4] = t->cd_sum; cds[5] = t->cd_act;
            cds[6] = t->cd_pas;
            for (k = 0; k < 7; k++) {
                u32 x = 6 + (u32)k * 48;
                if (x + 40 >= fb->width)
                    break;
                __gfx_draw_text(map, fb, x, y,
                    (const u8 *)(k < 4 ? "1234" :
                                 k == 4 ? "SUM" : k == 5 ? "ACT" : "PAS"),
                    k < 4 ? 1 : 3, fc, 1);
                if (cds[k] < 0)
                    __gfx_draw_text(map, fb, x + 20, y, (const u8 *)"--", 2, fc, 1);
                else
                    __gfx_num(map, fb, x + 20, y, cds[k], fc, 1);
            }
        }
    }
    if (gate) {
        if (n > 0)
            __aux_set_drm_vis(vis, (u32)cnt);
        else
            __aux_set_drm_vis(NULL, 0);   /* nothing rendered => no skill */
    }
}

/*             (C         ,   /          ).
 *      __gfx_avtr_paint_late            ,       . */
#define __ZQ_AVTR_MAX      8
#define __ZQ_AVTR_R        86
#define __ZQ_AVTR_HIT_R    54
#define __ZQ_AVTR_ICON_R   26
int   __gfx_avtr_on;           /* 1 =       */
int   __gfx_avtr_n;            /*         */
int   __gfx_avtr_cx, __gfx_avtr_cy;
int   __gfx_avtr_slots[__ZQ_AVTR_MAX];   /*    __aux_gt()    */
int   __gfx_avtr_x[__ZQ_AVTR_MAX];       /*      fb    */
int   __gfx_avtr_y[__ZQ_AVTR_MAX];
int   __gfx_avtr_sel = -1;     /*             */

void __gfx_avtr_paint(struct iosys_map *map,
                            const struct drm_framebuffer *fb, u32 fourcc)
{
    __gfx_avtr_paint_late(map, fb, fourcc);
}

void __gfx_hok_radar_reset(void)
{
    __gfx_hok_radar_r = __ZQ_RADAR_R;
    __gfx_hok_radar_range = __ZQ_RADAR_RANGE;
}

void __gfx_avtr_paint_late(struct iosys_map *map,
                                 const struct drm_framebuffer *fb, u32 fourcc)
{
    struct nova_target *tg;
    int i;
    u32 ring = __gfx_pixel(0xff40a0ff, fourcc);
    u32 sel  = __gfx_pixel(0xffffff20, fourcc);
    u32 head = __gfx_pixel(0xffe8e8e8, fourcc);
    u32 body = __gfx_pixel(0xff909090, fourcc);

    if (!__gfx_avtr_on)
        return;
    tg = __aux_gt(NULL);
    if (!tg)
        return;
    /*            */
    __gfx_radar_ring(map, fb, __gfx_avtr_cx, __gfx_avtr_cy, 18, ring);
    for (i = 0; i < __gfx_avtr_n; i++) {
        int slot = __gfx_avtr_slots[i];
        int ax = __gfx_avtr_x[i], ay = __gfx_avtr_y[i];
        u32 col = (i == __gfx_avtr_sel) ? sel : ring;
        const struct nova_target *t = &tg[slot];

        /*      +        */
        __gfx_circle(map, fb, ax, ay, __ZQ_AVTR_ICON_R, col);
        __gfx_circle(map, fb, ax, ay, __ZQ_AVTR_ICON_R - 2,
                    __gfx_pixel(0xff181818, fourcc));
        /*     :   +   (   ,         ) */
        __gfx_circle(map, fb, ax, ay - 7, 6, head);
        __gfx_box(map, fb, ax - 12, ay + 2, 24, 10, body, 1);
        /*         (  ) */
        if (t->name[0])
            __gfx_draw_text(map, fb, ax - 3, ay + 13,
                           (const u8 *)&t->name[0], 1, col, 1);
        /*    */
        if (t->hp > 0) {
            u32 full = 36, hpfill = (t->hp >= 100) ? full : (full * (u32)t->hp) / 100;
            __gfx_box(map, fb, ax - 18, ay + __ZQ_AVTR_ICON_R + 3,
                     full, 3, __gfx_pixel(0xff404040, fourcc), 1);
            __gfx_box(map, fb, ax - 18, ay + __ZQ_AVTR_ICON_R + 3,
                     hpfill, 3, __gfx_pixel(0xff00c000, fourcc), 1);
        }
        /*             */
        __gfx_line(map, fb, ax, ay,
                  __gfx_tgt_px(t, 0), __gfx_tgt_px(t, 1), col, 1);
    }
}

int __gfx_tgt_px(const struct nova_target *t, int is_y)
{
    return __gfx_fbits_to_px(is_y ? &t->by : &t->bx);
}

void __gfx_avtr_clear(void)
{
    __gfx_avtr_on = 0;
    __gfx_avtr_n = 0;
    __gfx_avtr_sel = -1;
}
void __gfx_avtr_build(int sx, int sy)
{
    struct nova_target *tg;
    int cnt = 0, i, n = 0;

    __gfx_avtr_clear();
    if (!__gfx_cfg_get(35))
        return;
    tg = __aux_gt(&cnt);
    if (!tg || cnt <= 0)
        return;
    __gfx_avtr_cx = sx;
    __gfx_avtr_cy = sy;
    /*       ,           (   idx     ) */
    for (i = 0; i < cnt && n < __ZQ_AVTR_MAX; i++)
        if (tg[i].visible) n++;
    if (!n)
        return;
    {
        static const s32 cs[16][2] = {
            { 0, -65536 }, { 25179, -60508 }, { 46281, -46281 },
            { 60508, -25179 }, { 65536, 0 }, { 60508, 25179 },
            { 46281, 46281 }, { 25179, 60508 }, { 0, 65536 },
            { -25179, 60508 }, { -46281, 46281 }, { -60508, 25179 },
            { -65536, 0 }, { -60508, -25179 }, { -46281, -46281 },
            { -25179, -60508 }
        };
        int k = 0;
        for (i = 0; i < cnt && k < n; i++) {
            int dir = (k * 16) / n;
            if (!tg[i].visible)
                continue;
            __gfx_avtr_slots[k] = i;
            __gfx_avtr_x[k] = sx + (int)(((s64)cs[dir][0] * __ZQ_AVTR_R) >> 16);
            __gfx_avtr_y[k] = sy + (int)(((s64)cs[dir][1] * __ZQ_AVTR_R) >> 16);
            k++;
        }
    }
    __gfx_avtr_n = n;
    __gfx_avtr_on = (n > 0);
}
/*          :       __aux_gt()   , -1 =     */
int __gfx_avtr_hit(int x, int y)
{
    int i, best = -1;
    s64 bd = (s64)__ZQ_AVTR_HIT_R * __ZQ_AVTR_HIT_R;
    if (!__gfx_avtr_on)
        return -1;
    for (i = 0; i < __gfx_avtr_n; i++) {
        s64 dx = x - __gfx_avtr_x[i], dy = y - __gfx_avtr_y[i];
        s64 d = dx * dx + dy * dy;
        if (d <= bd) { bd = d; best = __gfx_avtr_slots[i]; __gfx_avtr_sel = i; }
    }
    return best;
}
/*        :                ,           */
void __gfx_avtr_move(int raw_x, int raw_y)
{
    struct nova_target *tg;
    int x = raw_x, y = raw_y, slot;

    if (!__gfx_avtr_on)
        return;
    __gfx_map_touch(&x, &y);
    slot = __gfx_avtr_hit(x, y);
    if (slot < 0)
        return;
    tg = __aux_gt(NULL);
    if (!tg || !tg[slot].visible)
        return;
    __gfx_moba_gesture = 1;         /*                  */
    __inp_moba_select(slot, __gfx_tgt_px(&tg[slot], 0),
                     __gfx_tgt_px(&tg[slot], 1));
}
