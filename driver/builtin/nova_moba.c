// SPDX-License-Identifier: GPL-2.0
/*
 * nova_moba - MOBA (HOK) skill targeting helpers + HOK auto tap
 * (auto smite / ult execute). Decoupled from nova_aim.c.
 */
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/string.h>
#include <linux/jiffies.h>

#include "nova_math.h"
#include "nova_game.h"
#include "nova_target.h"
#include "nova_cfg.h"
#include "nova_moba.h"
#define __NA_DRM_VIS_MAX  NOVA_TARGET_MAX
#define __NA_HOK_TAP_COOLDOWN_MS  5000u
#define __NA_HOK_TAP_HOLD_MS      45

extern struct nova_target *__aux_gt(int *out_count);
extern struct nova_hok_mob_snap *__aux_gm(void);
extern void __inp_qscope_tap(int x, int y, int hold_ms);
extern s32 __cfg_get_val(u32 id) __attribute__((weak));
extern int __aux_tg_front;
extern u32 __aux_fb_w, __aux_fb_h;
extern u32 __aux_drm_vis_valid;
extern u32 __aux_drm_vis_n;
extern u8 __aux_drm_vis_px[];

/* ---- MOBA          (    ,        ) ----
 *   FPS   __aux_gr()          :
 *   __aux_set_moba_aim(1)    , nova_draw.c              
 *   __aux_moba_snap(&x,&y)                  (    __aux_gt()
 *       ,        / hook/       ).            
 *     ,        ,        . */
/*        (fb   ):       1400px         ,        */
#define __NA_MOB_RADIUS_PX  1400
/*   :   __aux_gt()                    (Q16   / ),
 *         lead_ms     ,        ,   . */
#define __NA_MOB_LEAD_MS    220
#define __NA_MOB_VEL_MAX    2400   /* Q16 px/s     ,   Actor      */
s32      __aux_moba_lx[NOVA_TARGET_MAX];  /*       Q16 px */
s32      __aux_moba_ly[NOVA_TARGET_MAX];
s32      __aux_moba_vx[NOVA_TARGET_MAX];  /*      Q16 px/s */
s32      __aux_moba_vy[NOVA_TARGET_MAX];
u32      __aux_moba_prev_n;
int      __aux_moba_prev_front;
unsigned long __aux_moba_prev_j;
u32 __aux_moba_aim_en;
u32 __aux_moba_vis_gate;  /* cfg152: 1 = block skills on non-real-vis targets */
u32 __aux_moba_skills = 0xf;       /* bit0..3 = 1/2/3/4       ,      */
int __aux_moba_lock = -1;          /*             */
void __aux_set_moba_aim(int enable)
{
    WRITE_ONCE(__aux_moba_aim_en, enable ? 1u : 0u);
    if (!enable) __aux_moba_lock = -1;
}
/* 1/2/3/4       : mask bit N =    N+1     ,           */
void __aux_set_moba_skills(u32 mask)
{
    WRITE_ONCE(__aux_moba_skills, mask & 0xf);
}
void __aux_set_moba_vis_gate(int enable)
{
    WRITE_ONCE(__aux_moba_vis_gate, enable ? 1u : 0u);
    if (!enable) __aux_moba_lock = -1;
}
int __aux_moba_skill_allowed(int slot)
{
    if (slot < 0 || slot > 3)
        return 0;
    if (!((READ_ONCE(__aux_moba_skills) >> slot) & 1u))
        return 0;
    /* When the real-visibility gate is on, a skill is released only if a
     * game-rendered (VISIBLE_RED) target is locked; otherwise the touch
     * gesture falls through to the game untouched. */
    if (READ_ONCE(__aux_moba_vis_gate) &&
        READ_ONCE(__aux_curgame) == __NA_GAME_HOK) {
        int cnt = 0;
        struct nova_target *tg = __aux_gt(&cnt);
        int lock = READ_ONCE(__aux_moba_lock);
        if (!tg || lock < 0 || lock >= cnt || !tg[lock].visible)
            return 0;
    }
    return 1;
}
/* Called by nova_draw.c after the VISIBLE_RED (cfg135) scan has run.
 * Pixels are the ground truth of "the game actually drew this enemy".
 * Stale results (>3 scan frames) are discarded, never treated as visible. */
void __aux_set_drm_vis(const u8 *px, u32 n)
{
    u32 i;
    if (!px || n > __NA_DRM_VIS_MAX) {
        WRITE_ONCE(__aux_drm_vis_valid, 0);
        WRITE_ONCE(__aux_drm_vis_n, 0);
        return;
    }
    for (i = 0; i < n; i++)
        __aux_drm_vis_px[i] = px[i] ? 1u : 0u;
    WRITE_ONCE(__aux_drm_vis_n, n);
    smp_store_release(&__aux_drm_vis_valid, 1u);
}
/*      :      caller     __aux_gt()      (0..NOVA_TARGET_MAX) */
int __aux_moba_select_slot(int slot)
{
    int cnt = 0;
    struct nova_target *tg;

    if (slot < 0 || !READ_ONCE(__aux_moba_aim_en))
        return 0;
    tg = __aux_gt(&cnt);
    if (!tg || slot >= cnt || !tg[slot].visible)
        return 0;
    __aux_moba_lock = slot;
    return 1;
}
void __aux_moba_unlock(void)
{
    __aux_moba_lock = -1;
}
int __aux_moba_enabled(void)
{
    return READ_ONCE(__aux_moba_aim_en);
}
/*     :   60Hz tick      __aux_gt()        ,      
 *    .      ,        ;     /         . */
void __aux_moba_vel_tick(void)
{
    int cnt = 0, i;
    struct nova_target *tg;
    unsigned long now = jiffies;
    u32 dt_ms;
    int cur_front;

    if (!READ_ONCE(__aux_moba_aim_en))
        return;
    tg = __aux_gt(&cnt);
    if (!tg || cnt <= 0 || cnt > NOVA_TARGET_MAX) {
        __aux_moba_prev_n = 0;
        return;
    }
    cur_front = smp_load_acquire(&__aux_tg_front);
    dt_ms = jiffies_to_msecs(now - __aux_moba_prev_j);
    if (!__aux_moba_prev_n || __aux_moba_prev_n != (u32)cnt ||
        dt_ms < 8 || dt_ms > 200) {
        __aux_moba_prev_n = (u32)cnt;
        __aux_moba_prev_front = cur_front;
        __aux_moba_prev_j = now;
        for (i = 0; i < cnt; i++) {
            __aux_moba_lx[i] = __aux_f2q(__aux_ldf(&tg[i].bx));
            __aux_moba_ly[i] = __aux_f2q(__aux_ldf(&tg[i].by));
            __aux_moba_vx[i] = 0;
            __aux_moba_vy[i] = 0;
        }
        return;
    }
    /* front     =      :       ,      ;
     *     prev_j,        dt         ,     . */
    if (cur_front == __aux_moba_prev_front)
        return;
    for (i = 0; i < cnt; i++) {
        s32 bx = __aux_f2q(__aux_ldf(&tg[i].bx));
        s32 by = __aux_f2q(__aux_ldf(&tg[i].by));
        s32 dx = bx - __aux_moba_lx[i], dy = by - __aux_moba_ly[i];
        s32 vx, vy;
        /*       :      400px/    Actor   ,       */
        if (dx > (400 << 16) || dx < -(400 << 16) ||
            dy > (400 << 16) || dy < -(400 << 16)) {
            __aux_moba_vx[i] = 0; __aux_moba_vy[i] = 0;
            __aux_moba_lx[i] = bx; __aux_moba_ly[i] = by;
            continue;
        }
        vx = (s32)(((s64)dx * 1000) / dt_ms);
        vy = (s32)(((s64)dy * 1000) / dt_ms);
        if (vx >  __NA_MOB_VEL_MAX) vx =  __NA_MOB_VEL_MAX;
        if (vx < -__NA_MOB_VEL_MAX) vx = -__NA_MOB_VEL_MAX;
        if (vy >  __NA_MOB_VEL_MAX) vy =  __NA_MOB_VEL_MAX;
        if (vy < -__NA_MOB_VEL_MAX) vy = -__NA_MOB_VEL_MAX;
        /*     ,          */
        __aux_moba_vx[i] = (__aux_moba_vx[i] * 2 + vx) / 3;
        __aux_moba_vy[i] = (__aux_moba_vy[i] * 2 + vy) / 3;
        __aux_moba_lx[i] = bx;
        __aux_moba_ly[i] = by;
    }
    __aux_moba_prev_j = now;
    __aux_moba_prev_front = cur_front;
}
/* ------------------------------------------------------------------ */
/* v15 HOK touch: auto smite / auto ult-execute decision -> tap.         */
/* Reads the FRONT mob snapshot (__aux_gm), finds a living Overlord or    */
/* Tyrant below its HP threshold, and taps the summoner (smite) or       */
/* ult (skill3) button once per occurrence with a per-kind cooldown.     */
/* All taps go through __inp_qscope_tap (same evdev channel as flash-     */
/* scope tap). NO decryption, NO extra memory reads beyond the mob       */
/* snapshot already produced every scan.                                 */
/* ------------------------------------------------------------------ */
extern void __inp_qscope_tap(int x, int y, int hold_ms)
    __attribute__((weak));

#define __NA_HOK_TAP_COOLDOWN_MS  5000u  /* same-button re-tap guard */
#define __NA_HOK_TAP_HOLD_MS      45     /* evdev press duration     */

/* cfg tap coordinates are stored in a reference-resolution frame
 * (TS_W x TS_H, e.g. 1400x636); rescale to the live fb size. 0 => off. */
int __aux_hok_tap_px(u32 cfg_x, u32 cfg_y, int *px, int *py)
{
    s32 x = __cfg_get_val(cfg_x);
    s32 y = __cfg_get_val(cfg_y);
    s32 tw = __cfg_get_val(__NC_HOK_TS_W);
    s32 th = __cfg_get_val(__NC_HOK_TS_H);
    u32 w = READ_ONCE(__aux_fb_w), h = READ_ONCE(__aux_fb_h);

    if (x <= 0 || y <= 0 || tw <= 0 || th <= 0 || !w || !h)
        return 0;
    x = (s32)(((s64)x * (s64)w) / tw);
    y = (s32)(((s64)y * (s64)h) / th);
    if (x < 8 || y < 8 || x >= (s32)w - 8 || y >= (s32)h - 8)
        return 0;                     /* inside-screen guard */
    *px = x; *py = y;
    return 1;
}

void __aux_hok_auto_tap(void)
{
    static unsigned long last_punish_j, last_exec_j;
    struct nova_hok_mob_snap *ms;
    u32 i;

    if (!__cfg_get_val)
        return;
    if (!__cfg_get_val(__NC_HOK_TOUCH))
        return;
    if (READ_ONCE(__aux_curgame) != __NA_GAME_HOK)
        return;
    if (!__inp_qscope_tap)             /* inject TU not built in */
        return;

    ms = __aux_gm();
    if (!ms || ms->n == 0)
        return;

    for (i = 0; i < ms->n; i++) {
        const struct nova_hok_mob *mb = &ms->m[i];
        int pct;

        if (!mb->alive || mb->hp < 0 || mb->hp_max <= 0)
            continue;
        if (mb->kind != HOK_MOB_OVERLORD && mb->kind != HOK_MOB_TYRANT)
            continue;
        pct = (mb->hp * 100) / mb->hp_max;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;

        /* auto smite: summoner-skill button (S slot), cfg 392 + threshold 394 */
        if (__cfg_get_val(__NC_HOK_PUNISH) &&
            pct <= __cfg_get_val(__NC_HOK_PUNISH_TH) &&
            time_after(jiffies, last_punish_j +
                       msecs_to_jiffies(__NA_HOK_TAP_COOLDOWN_MS))) {
            int tx, ty;
            if (__aux_hok_tap_px(__NC_HOK_TS_XS, __NC_HOK_TS_YS, &tx, &ty)) {
                __inp_qscope_tap(tx, ty, __NA_HOK_TAP_HOLD_MS);
                last_punish_j = jiffies;
            }
            /* one action per scan frame: smite wins over ult-execute */
            return;
        }

        /* auto ult-execute: skill3 (big) button, cfg 393 + threshold 395 */
        if (__cfg_get_val(__NC_HOK_EXECUTE) &&
            pct <= __cfg_get_val(__NC_HOK_EXEC_TH) &&
            time_after(jiffies, last_exec_j +
                       msecs_to_jiffies(__NA_HOK_TAP_COOLDOWN_MS))) {
            int tx, ty;
            if (__aux_hok_tap_px(__NC_HOK_TS_X3, __NC_HOK_TS_Y3, &tx, &ty)) {
                __inp_qscope_tap(tx, ty, __NA_HOK_TAP_HOLD_MS);
                last_exec_j = jiffies;
            }
            return;
        }
    }
}

/*    1      (x,y)          (   ); 0 =     */
int __aux_moba_snap(int *x, int *y)
{
    int cnt = 0, i, found = 0;
    s64 best = ((s64)1 << 60);
    struct nova_target *tg;
    s32 bx, by, dx, dy, best_x = 0, best_y = 0;
    int best_i = -1;

    if (!x || !y || !READ_ONCE(__aux_moba_aim_en))
        return 0;
    tg = __aux_gt(&cnt);
    if (!tg || cnt <= 0)
        return 0;
    for (i = 0; i < cnt; i++) {
        s64 d;
        if (!tg[i].visible)      /*        ,   FPS        */
            continue;
        bx = __aux_f2q(__aux_ldf(&tg[i].bx));
        by = __aux_f2q(__aux_ldf(&tg[i].by));
        dx = bx - ((s32)*x << 16);
        dy = by - ((s32)*y << 16);
        d = (s64)dx * dx + (s64)dy * dy;
        if (d < best) {
            best = d; found = 1; best_i = i;
            best_x = bx; best_y = by;
        }
    }
    if (found && best <= ((s64)__NA_MOB_RADIUS_PX << 16) *
                        ((s64)__NA_MOB_RADIUS_PX << 16)) {
        __aux_moba_lock = best_i;
        /*          (     __aux_moba_track   ) */
        {
            s32 lx = (s32)(((s64)__aux_moba_vx[best_i] * __NA_MOB_LEAD_MS) / 1000);
            s32 ly = (s32)(((s64)__aux_moba_vy[best_i] * __NA_MOB_LEAD_MS) / 1000);
            s32 px = (best_x + lx) >> 16;
            s32 py = (best_y + ly) >> 16;
            u32 w = READ_ONCE(__aux_fb_w), h = READ_ONCE(__aux_fb_h);
            if (px < 0) px = 0;
            if (py < 0) py = 0;
            if (w && (u32)px >= w) px = (s32)w - 1;
            if (h && (u32)py >= h) py = (s32)h - 1;
            *x = px; *y = py;
        }
        return 1;
    }
    return 0;
}
/*     :         ,       +         .
 *    1        , 0 =     /   ->          . */
int __aux_moba_track(int *x, int *y)
{
    int cnt = 0;
    struct nova_target *tg;
    s32 lx, ly, px, py;
    u32 w, h;

    if (!x || !y || !READ_ONCE(__aux_moba_aim_en) ||
        __aux_moba_lock < 0 || __aux_moba_lock >= NOVA_TARGET_MAX)
        return 0;
    tg = __aux_gt(&cnt);
    if (!tg || __aux_moba_lock >= cnt || !tg[__aux_moba_lock].visible)
        return 0;
    /*      (vx/vy   Q16 px/s) */
    lx = (s32)(((s64)__aux_moba_vx[__aux_moba_lock] * __NA_MOB_LEAD_MS) / 1000);
    ly = (s32)(((s64)__aux_moba_vy[__aux_moba_lock] * __NA_MOB_LEAD_MS) / 1000);
    px = (__aux_f2q(__aux_ldf(&tg[__aux_moba_lock].bx)) + lx) >> 16;
    py = (__aux_f2q(__aux_ldf(&tg[__aux_moba_lock].by)) + ly) >> 16;
    w = READ_ONCE(__aux_fb_w); h = READ_ONCE(__aux_fb_h);
    if (px < 0) px = 0;
    if (py < 0) py = 0;
    if (w && (u32)px >= w) px = (s32)w - 1;
    if (h && (u32)py >= h) py = (s32)h - 1;
    *x = px;
    *y = py;
    return 1;
}
