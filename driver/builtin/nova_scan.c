// SPDX-License-Identifier: GPL-2.0
/*
 * nova_scan - game memory scan: throwable/arc snapshots and the target
 * scan (actors -> W2S -> double-buffer publish). Decoupled from
 * nova_aim.c.
 */
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/hrtimer.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>
#include <linux/ktime.h>
#include <linux/time.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/delay.h>
#include <linux/pid.h>
#include <linux/sched/task.h>
#include <linux/mm.h>
#include <linux/mm_types.h>     /* FOLL_WRITE for RW transient data-field write */
#include <linux/seqlock.h>
#include <linux/export.h>
#include <linux/version.h>
#include <linux/slab.h>        /* kmalloc/kfree for game-id VMA path scan */
#include <linux/path.h>        /* d_path() */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
#include <linux/mmap_lock.h>
#include <linux/sched.h>       /* task_pid_nr */
#include <linux/sched/signal.h>/* for_each_process / next_task (6.12) */
#include <linux/sched/mm.h>    /* get_task_mm / mmput */
#include <linux/rcupdate.h>    /* rcu_read_lock/unlock */
#include <linux/file.h>        /* f_path / dentry access for VMA scan */
#define __NA_MMAP_RDLOCK(mm) mmap_read_lock(mm)
#define __NA_FOR_EACH_VMA(mm, vma) \
    for (vma = find_vma((mm), 0); vma; vma = find_vma((mm), vma->vm_end))
#define __NA_MMAP_UNLOCK(mm) mmap_read_unlock(mm)
#else
#define __NA_MMAP_RDLOCK(mm) down_read(&(mm)->mmap_sem)
#define __NA_FOR_EACH_VMA(mm, vma) \
    for (vma = (mm)->mmap; vma; vma = vma->vm_next)
#define __NA_MMAP_UNLOCK(mm) up_read(&(mm)->mmap_sem)
#endif

#include "nova_aim.h"
#include "nova_game.h"
#include "nova_math.h"
#include "nova_moba.h"
#include "nova_mem.h"
#include "nova_target.h"
#include "nova_cfg.h"
#include "nova_track.h"
#include "nova_loot.h"
#include "nova_loot_catalog.h"
#include "nova_weapon_icons.h"
#include "nova_snap.h"
#include "nova_aim_ctrl.h"
#include "nova_scan.h"

/* state owned by nova_aim.c */
extern struct nova_aim_offsets __aux_off;
extern u32 __aux_drm_vis_valid;
extern u32 __aux_drm_vis_n;
extern u8  __aux_drm_vis_px[];
extern u32 __aux_ray_slot;
extern u32 __aux_ray_valid;
extern u32 __aux_ray_vis;
extern u32 __aux_actor_phase;
extern int __aux_cstr_has(const char *hay, const char *needle);
extern void __aux_ascii_fold(const char *utf16, char *out, int cap);
extern u32 __aux_wicon_for(const char *weapon_ascii);

#define __NA_THROW_G_Q   98000    /* 9.8 m/s^2 = 980 cm/s^2       */
static void __aux_scan_throws(u64 actors, u32 n, const u32 *mvp,
                             u32 sw, u32 sh, int self_x, int self_y,
                             struct nova_throw_snap *ts)
{
    u32 i, j;

    for (i = 0; i < n && ts->n < NOVA_THROW_MAX; i++) {
        u64 actor = __aux_rd64((unsigned long)(actors + (u64)i * 8));
        u32 typ, age, spawned;
        u32 vbits[3], pbits[3];
        int pos[3], vel[3];
        s32 vz0, t_land, g;
        struct nova_throw_item *it;
        int k;
        s64 d2;

        if (!actor) continue;
        typ = __aux_rd32((unsigned long)(actor + __aux_off.AActor_ThrowType));
        if (typ < NOVA_THROW_GRENADE || typ > NOVA_THROW_THERMITE) continue;
        pbits[0] = __aux_rdf((unsigned long)(actor + __aux_off.AActor_ThrowVel - 12));
        pbits[1] = __aux_rdf((unsigned long)(actor + __aux_off.AActor_ThrowVel - 8));
        pbits[2] = __aux_rdf((unsigned long)(actor + __aux_off.AActor_ThrowVel - 4));
        vbits[0] = __aux_rdf((unsigned long)(actor + __aux_off.AActor_ThrowVel + 0));
        vbits[1] = __aux_rdf((unsigned long)(actor + __aux_off.AActor_ThrowVel + 4));
        vbits[2] = __aux_rdf((unsigned long)(actor + __aux_off.AActor_ThrowVel + 8));
        spawned = __aux_rd32((unsigned long)(actor + __aux_off.AActor_ThrowSpawnMs));
        /* age            (ms),        ;    30s        */
        age = (u32)jiffies_to_msecs(jiffies) - spawned;
        if (age > 30000) continue;
        for (k = 0; k < 3; k++) {
            pos[k] = __aux_f2q(pbits[k]) >> 16;    /* cm */
            vel[k] = __aux_f2q(vbits[k]) >> 16;    /* cm/s */
        }
        /*    : z(t) = z0 + vz*t - 0.5*g*t^2 (z   );       t_land (ms)
         *   20       ,    ,    . */
        g = __NA_THROW_G_Q >> 16;                  /* 980 cm/s^2 */
        vz0 = vel[2];
        t_land = 0;
        if (pos[2] > 0 || vz0 > 0) {
            s32 lo = 0, hi = 6000;                 /*    6s    */
            for (k = 0; k < 20; k++) {
                s32 mid = (lo + hi) >> 1;
                s32 tsec = mid;
                /* z = pos[2] + vz0*t - g*t^2/2 (t   1/1000   ) */
                s64 z = (s64)pos[2] * 1000000LL
                      + (s64)vz0 * tsec * 1000LL
                      - (s64)g * tsec * tsec / 2LL;
                if (z > 0) lo = mid; else hi = mid;
            }
            t_land = (lo + hi) >> 1;
        }
        it = &ts->item[ts->n];
        memset(it, 0, sizeof(*it));
        it->kind = typ;
        it->age_ms = age;
        /*     :   /  /       cfg   +         (ms) */
        if (typ == NOVA_THROW_SMOKE || typ == NOVA_THROW_FIRE ||
            typ == NOVA_THROW_THERMITE) {
            s32 dur = (typ == NOVA_THROW_SMOKE) ? __cfg_get_val(__NC_SMT)
                    : (typ == NOVA_THROW_FIRE)  ? __cfg_get_val(__NC_FIT)
                                                : __cfg_get_val(__NC_ALUT);
            s32 left = dur * 1000 - ((s32)age - t_land);
            it->ttl_ms = left > 0 ? (u32)left : 0;
        }
        for (k = 0; k < 3; k++) {
            s32 v = vel[k];
            /*      (cm): pos + v * t_land/1000 (  ); z     0 */
            it->landing[k] = (k == 2) ? 0
                : pos[k] + (int)(((s64)v * t_land) / 1000LL);
        }
        /*     :     age      ,         +     z */
        {
            s32 ntr = __cfg_get_val(__NC_THRN);
            u32 lim = (u32)(ntr > 0 ? ntr : 24);
            if (lim > NOVA_TRAIL_MAX) lim = NOVA_TRAIL_MAX;
            for (j = 0; j < lim; j++) {
                s32 tms = (s32)age + (s32)(((s64)(t_land - (s32)age) * j) /
                                           (lim > 1 ? (s32)(lim - 1) : 1));
                s32 tsec = tms;
                s64 z = (s64)pos[2] * 1000000LL
                      + (s64)vz0 * tsec * 1000LL
                      - (s64)g * tsec * tsec / 2LL;
                it->trail[j][0] = pos[0] + (int)(((s64)vel[0] * tms) / 1000LL);
                it->trail[j][1] = pos[1] + (int)(((s64)vel[1] * tms) / 1000LL);
                it->trail[j][2] = (int)(z / 1000000LL);
            }
            it->ntrail = lim;
        }
        /*     : cfg __NC_THD   ,    /0 =    */
        {
            s32 dist_lim = __cfg_get_val(__NC_THD);
            s32 dx = it->landing[0] - self_x, dy = it->landing[1] - self_y;
            d2 = (s64)dx * dx + (s64)dy * dy;
            if (dist_lim > 0 && d2 > (s64)dist_lim * dist_lim * 10000LL)
                continue;
        }
        (void)mvp; (void)sw; (void)sh;
        ts->n++;
    }
}

/* ------------------------------------------------------------------ */
/* v10: optimal throwable ballistic arc (draw-only, zero-detection).    */
/* Self pin state is tracked independently from enemy pin warn so both  */
/* can coexist when the player and an enemy cook grenades at once.      */
/* Pure integer cm/ms math, no FP, no game-memory write, no hook.       */
/* ------------------------------------------------------------------ */
static void __aux_arc_compute(u64 actors, u32 n, int self_x, int self_y,
                             u64 cam, struct nova_arc_snap *as,
                             struct nova_pin_snap *ps)
{
    u32 now, st, item, fuse, cook, k;
    int best = -1, best_rank = 99;
    s64 best_d = ((s64)1 << 60);
    s32 dxy, dyz, dist_cm, speed_q, ang_q, fuse_q, g;
    s32 vxy_q, vz_q, t_ms, flight_ms, vxy_cm, vz_cm;
    struct nova_target *tg;
    int cnt = 0, i;
    u32 kind;

    if (!__cfg_get_val || !__cfg_get_val(__NC_ARC_EN) ||
        !__aux_off.APawn_ThrowState || !__aux_off.USceneComponent_RelativeLocation)
        return;

    /* 1) Self cooking state: bit 0 of a dedicated one-slot state machine.
     * Never touches __aux_pin_buf / __aux_pin_state_prev (enemy warn). */
    st = __aux_rd32((unsigned long)(cam + __aux_off.APawn_ThrowState)) ? 1u : 0u;
    now = (u32)jiffies_to_msecs(jiffies);
    if (st) {
        item = __aux_off.APawn_ThrowItem
             ? __aux_rd32((unsigned long)(cam + __aux_off.APawn_ThrowItem)) : 0;
        fuse = __aux_off.APawn_ThrowFuseMs
             ? __aux_rd32((unsigned long)(cam + __aux_off.APawn_ThrowFuseMs)) : 0;
        cook = __aux_off.APawn_ThrowCookMs
             ? __aux_rd32((unsigned long)(cam + __aux_off.APawn_ThrowCookMs)) : 0;
        if (!(__aux_self_pin_prev & 1u))
            __aux_self_pin_start = now;
        if (!cook || cook > 30000)
            cook = now - __aux_self_pin_start;
        if (cook > 30000) cook = 0;
        kind = (item >= NOVA_PIN_GRENADE && item <= NOVA_PIN_STUN)
             ? item : (u32)__aux_self_pin_kind;
        if (kind < NOVA_PIN_GRENADE || kind > NOVA_PIN_STUN)
            kind = NOVA_PIN_GRENADE;
        __aux_self_pin_kind = (u32)kind;
        fuse = (kind == NOVA_PIN_FLASH || kind == NOVA_PIN_STUN) ? 5000u
             : (kind == NOVA_PIN_SMOKE) ? (u32)__cfg_get_val(__NC_SMT)
             : (kind == NOVA_PIN_FIRE)  ? (u32)__cfg_get_val(__NC_FIT)
             : (kind == NOVA_PIN_THERM) ? (u32)__cfg_get_val(__NC_ALUT)
             : (u32)__cfg_get_val(__NC_ARC_FUSE); /* 7000ms (7s) default */
        __aux_self_pin_prev = 1u;
    } else {
        __aux_self_pin_prev = 0u;
        __aux_self_pin_start = 0u;
        return;  /* not cooking -> no own arc shown */
    }
    as->cook_ms = cook;
    as->fuse_ms = fuse;
    as->kind = kind;
    as->target_dx = as->target_dy = as->target_dz = 0;
    as->target_dist_m = 0;
    as->ntrail = 0;
    as->valid = 0;
    /* Real-time self world position from the front world snap (same
     * coordinate frame as enemy dx/dy), no extra actor scan needed. */
    {
        struct nova_world_snap *ws = __aux_get_world_snap();
        if (ws) {
            self_x = ws->self_x;
            self_y = ws->self_y;
        }
    }
    (void)self_x; (void)self_y;

    /* 2) Pick best enemy from the front target snapshot (read-only).
     * rank 0=non-downed, 1=downed; tie by crosshair distance or metric. */
    tg = __aux_gt(&cnt);
    if (!tg || cnt <= 0)
        return;
    {
        u32 sw = READ_ONCE(__aux_fb_w) ? READ_ONCE(__aux_fb_w) : __aux_off.screen_w;
        u32 sh = READ_ONCE(__aux_fb_h) ? READ_ONCE(__aux_fb_h) : __aux_off.screen_h;
        s32 cx = (s32)(sw / 2), cy = (s32)(sh / 2);
        int mode = __cfg_get_val(__NC_ARC_TARGET) ? 1 : 0;
        for (i = 0; i < cnt && i < NOVA_TARGET_MAX; i++) {
            const struct nova_target *t = &tg[i];
            int rank = (t->is_downed > 0) ? 1 : 0;
            s32 px = __aux_f2q(__aux_ldf(&t->bx)) >> 16;
            s32 py = __aux_f2q(__aux_ldf(&t->by)) >> 16;
            s64 d = mode
                  ? (s64)t->dist_m * t->dist_m
                  : (s64)(px - cx) * (px - cx) + (s64)(py - cy) * (py - cy);
            if (rank < best_rank || (rank == best_rank && d < best_d)) {
                best_rank = rank; best_d = d; best = i;
            }
        }
    }
    if (best < 0)
        return;

    /* 3) Enemy world position relative to self (cm), from the current actor
     * array via the same index phase used in __aux_scan_targets is not stable,
     * so use the target's dist_m + screen direction for aim, and fall back
     * to a ballistic preview around the picked target crosshair direction.
     * Exact world XYZ is read from the actor whose W2S matches t->bx/by. */
    {
        for (i = 0; i < (int)n; i++) {
            u64 actor = __aux_rd64((unsigned long)(actors + (u64)i * 8));
            u64 root;
            u32 wpos[3];
            s32 sx, sy;
            if (!actor) continue;
            root = __aux_rd64((unsigned long)(actor + __aux_off.AActor_RootComponent));
            if (!root) continue;
            wpos[0] = __aux_rdf((unsigned long)(root + __aux_off.USceneComponent_RelativeLocation + 0));
            wpos[1] = __aux_rdf((unsigned long)(root + __aux_off.USceneComponent_RelativeLocation + 4));
            wpos[2] = __aux_rdf((unsigned long)(root + __aux_off.USceneComponent_RelativeLocation + 8));
            if (!__aux_w2s(__aux_get_mvp(), wpos,
                          READ_ONCE(__aux_fb_w) ? READ_ONCE(__aux_fb_w) : __aux_off.screen_w,
                          READ_ONCE(__aux_fb_h) ? READ_ONCE(__aux_fb_h) : __aux_off.screen_h,
                          &sx, &sy))
                continue;
            {
                s32 tx = __aux_f2q(__aux_ldf(&tg[best].bx)) >> 16;
                s32 ty = __aux_f2q(__aux_ldf(&tg[best].by)) >> 16;
                s32 dxp = (__aux_f2q(sx) >> 16) - tx;
                s32 dyp = (__aux_f2q(sy) >> 16) - ty;
                if (dxp * dxp + dyp * dyp > 16 * 16) continue;
            }
            dxy = (__aux_f2q(wpos[0]) >> 16) - self_x;
            dyz = (__aux_f2q(wpos[1]) >> 16) - self_y;
            as->target_dx = dxy;
            as->target_dy = dyz;
            as->target_dz = (__aux_f2q(wpos[2]) >> 16);
            as->target_dist_m = (int)((__aux_sqrt((s32)((s64)dxy * dxy + (s64)dyz * dyz)) >> 16) / 100);
            break;
        }
    }
    if (!as->target_dist_m && !as->target_dx && !as->target_dy)
        return;
    dist_cm = (int)__aux_sqrt((s32)((s64)as->target_dx * as->target_dx +
                                   (s64)as->target_dy * as->target_dy));
    dist_cm >>= 16;  /* Q16 cm -> cm */
    if (dist_cm <= 0 || dist_cm > 30000)
        return;

    /* 4) Solve optimal LOW-ARC ballistic trajectory to land at target before
     * fuse expiry: choose flight time t <= (fuse-cook)/1000, pick the lowest
     * feasible elevation angle (flatter = harder to dodge, reliable range). */
    g = __NA_THROW_G_Q >> 16;                     /* 980 cm/s^2 */
    speed_q = __cfg_get_val(__NC_ARC_SPEED);      /* cm/s integer (2000 => 20m/s) */
    ang_q   = __cfg_get_val(__NC_ARC_ANGLE);      /* deg*100 (3500 => 35.00deg) */
    fuse_q  = __cfg_get_val(__NC_ARC_FUSE);       /* ms (7000 => 7.0s) */
    if (speed_q < 500) speed_q = 2000;
    if (ang_q < 1000) ang_q = 3500;
    if (ang_q > 8000) ang_q = 8000;
    if (fuse_q < 1000) fuse_q = 7000;
    /* available flight time = fuse - cook - 200ms safety margin */
    t_ms = (s32)fuse_q - (s32)cook - 200;
    if (t_ms < 400) t_ms = 400;
    if (t_ms > (s32)fuse_q) t_ms = (s32)fuse_q;
    /* Lowest feasible elevation: t=2*v*sin(theta)/g, range=v*cos(theta)*t.
     * Raise angle toward 45deg only if low arc cannot reach the enemy. */
    for (k = 0; k < 8; k++) {
        s32 deg_q = (s32)(((s64)ang_q * 65536) / 100);
        s32 rad = __aux_mul(deg_q, __NA_RAD_Q);
        s32 vz = (int)(((s64)speed_q * __aux_sin(rad)) >> 16);
        s32 vx = (int)(((s64)speed_q * __aux_sin(__NA_HPI_Q - rad)) >> 16);
        s32 tf = (s32)(((s64)2 * vz * 1000) / g); /* ms */
        s32 rng = (int)(((s64)vx * tf) / 1000);   /* cm */
        if (rng >= dist_cm || ang_q >= 4500)
            break;
        ang_q += 500;   /* +5deg */
    }
    {
        s32 deg_q = (s32)(((s64)ang_q * 65536) / 100);
        s32 rad = __aux_mul(deg_q, __NA_RAD_Q);
        vz_q = (int)(((s64)speed_q * __aux_sin(rad)) >> 16); /* cm/s */
        vxy_q = (int)(((s64)speed_q * __aux_sin(__NA_HPI_Q - rad)) >> 16);
        flight_ms = (s32)(((s64)2 * vz_q * 1000) / g);
        if (flight_ms > t_ms) flight_ms = t_ms;
    }
    if (flight_ms <= 0)
        return;
    /* Scale horizontal speed so landing X/Y hits the enemy exactly at flight_ms. */
    vxy_cm = (int)(((s64)dist_cm * 1000) / flight_ms);
    /* Solve z(t)=target_dz from hand height 150cm:
     * (target_dz-150)*1e6 + vz*t*1000 - g*t^2/2 = 0  (t in ms) */
    {
        s64 need_vz = ((s64)(as->target_dz - 150) * 1000000LL +
                       (s64)g * flight_ms * flight_ms / 2) /
                      ((s64)flight_ms * 1000);
        if (need_vz > 4000) need_vz = 4000;
        if (need_vz < -1000) need_vz = -1000;
        vz_cm = (int)need_vz;
    }
    as->launch[0] = vxy_cm; as->launch[1] = vz_cm; as->launch[2] = flight_ms;
    as->landing[0] = as->target_dx;
    as->landing[1] = as->target_dy;
    as->landing[2] = as->target_dz;
    as->flight_ms = flight_ms;
    {
        int lim = NOVA_ARC_TRAIL_MAX;
        for (k = 0; k < (u32)lim; k++) {
            s32 ms = (s32)(((s64)flight_ms * k) / (lim - 1));
            s64 z = (s64)(as->target_dz - 150) * 1000000LL
                  + (s64)vz_cm * ms * 1000
                  - (s64)g * ms * ms / 2;
            as->trail[k][0] = (int)(((s64)as->target_dx * ms) / flight_ms);
            as->trail[k][1] = (int)(((s64)as->target_dy * ms) / flight_ms);
            as->trail[k][2] = 150 + (int)(z / 1000000LL);
        }
        as->ntrail = lim;
        as->valid = 1;
    }
    ps->local_cooking = 1;   /* informational; enemy pin warn uses item[] only */
}

/* ------------------------------------------------------------------ */
/* target scan: GWorld->Level->Actors -> per actor pos/hp/team/visible   */
/* Every offset is a placeholder from SET_OFFSET; no hardcoded address. */
/* ------------------------------------------------------------------ */
void __aux_scan_targets(void)
{
    u64 world, level, actors, cam;
    u32 n, i, out = 0;
    u32 mvp[16];          /* raw IEEE754 bits of the 16-float MVP matrix */
    u32 sw, sh;           /* fb pixel sizes (integers) */
    u32 local_team;
    int back, front;
    int self_x = 0, self_y = 0;
    u32 wout = 0;
    struct nova_target *buf;
    struct nova_world_snap *ws;

    /* fb pixel size: prefer DRM-provided value, fall back to offset table. */
    sw = READ_ONCE(__aux_fb_w) ? READ_ONCE(__aux_fb_w) : __aux_off.screen_w;
    sh = READ_ONCE(__aux_fb_h) ? READ_ONCE(__aux_fb_h) : __aux_off.screen_h;

    /* activation gate: version must match, module base + GWorld + fb present */
    if (__aux_off.version != NOVA_OFF_VERSION ||
        !__aux_off.module_base || !__aux_off.GWorld || !sw || !sh)
        return;
    /* memory reads below may sleep -> stay outside any atomic section */
    if (__aux_rm((unsigned long)__aux_off.ViewMatrix, mvp, sizeof(mvp)) != sizeof(mvp))
        return;

    world = __aux_rd64((unsigned long)__aux_off.GWorld);
    if (!world) return;
    level = __aux_rd64((unsigned long)(world + __aux_off.UWorld_PersistentLevel));
    if (!level) return;
    actors = __aux_rd64((unsigned long)(level + __aux_off.ULevel_Actors));
    if (!actors) return;
    n = __aux_rd32((unsigned long)(level + __aux_off.ULevel_ActorsCount));
    if (!n || n > 4096) return;

    cam = __aux_rd64((unsigned long)__aux_off.CameraCachePrivate); /*     */
    WRITE_ONCE(__aux_lock_cam_addr, cam);  /* auto-recoil closed loop: real camera rotation */
    local_team = __aux_rd32((unsigned long)(cam + __aux_off.APawn_TeamID));
    /*         :       FVector Location (cam+0/4/8, IEEE754 float)
     * ->      (__aux_f2q        >>16).        ,    x/y   
     *    self   .    (cam==0)  self=0,                  
     *        ,         self               .
     * cam   Location         (UE4 FCameraCacheEntry     +4    TimeStamp). */
    if (cam) {
        self_x = (int)(__aux_f2q(__aux_rdf(cam + 0)) >> 16);
        self_y = (int)(__aux_f2q(__aux_rdf(cam + 4)) >> 16);
    }

    /* fill the BACK buffer (nobody reads it while we build) */
    front = smp_load_acquire(&__aux_tg_front);
    back = front ^ 1;
    buf = __aux_tg_buf[back];
    ws = &__aux_ws_buf[back];
    memset(ws, 0, sizeof(*ws));         /* back        ,     */
    memset(&__aux_loot_buf[back], 0, sizeof(__aux_loot_buf[back]));
    memset(&__aux_island_buf[back], 0, sizeof(__aux_island_buf[back]));
    memset(&__aux_throw_buf[back], 0, sizeof(__aux_throw_buf[back]));
    memset(&__aux_pin_buf[back], 0, sizeof(__aux_pin_buf[back]));
    memset(&__aux_arc_buf[back], 0, sizeof(__aux_arc_buf[back]));
    __aux_pin_state_prev[back] = 0;
    memset(&__aux_veh_buf[back], 0, sizeof(__aux_veh_buf[back]));
    memset(&__aux_zone_buf[back], 0, sizeof(__aux_zone_buf[back]));
    memset(&__aux_extra_buf[back], 0, sizeof(__aux_extra_buf[back]));
    memset(&__aux_mobs_buf[back], 0, sizeof(__aux_mobs_buf[back]));
    memset(&__aux_mate_buf[back], 0, sizeof(__aux_mate_buf[back]));

    /* actor     :           ,        actor[0]    .
     *   access_process_vm          actor    ,        
     * "        ".       n   actor (  ),       . */
    if (n > 1) {
        __aux_actor_phase = (__aux_actor_phase + 1 + (__aux_rand() % 7)) % n;
    } else {
        __aux_actor_phase = 0;
    }
    for (i = 0; i < n && out < NOVA_TARGET_MAX; i++) {
        u32 ai = (__aux_actor_phase + i) % n;   /*      */
        u64 actor = __aux_rd64((unsigned long)(actors + (u64)ai * 8));
        s32 hp;
        s64 sq;   /* s64: squared Q16 sum cannot overflow; unused anyway */
        u32 team, vis;
        u64 root, bonebase;
        u32 wpos[3];       /* raw IEEE754 bits */
        int k, bn = 0;
        struct nova_target *t;

        if (!actor) continue;
        hp = __aux_f2q(__aux_rdf((unsigned long)(actor + __aux_off.APawn_Health)));
        team = __aux_rd32((unsigned long)(actor + __aux_off.APawn_TeamID));
        if (team == local_team) {                       /* teammate filter */
            /* v13: downed-mate capture BEFORE the dead gate so a downed
             * teammate (hp==0-class state) is still recorded. Only
             * APawn_IsDowned matters for the rescue banner. */
            if (__aux_off.APawn_IsDowned &&
                __aux_rd32((unsigned long)(actor + __aux_off.APawn_IsDowned))) {
                struct nova_mate_snap *msp = &__aux_mate_buf[back];
                if (msp->n < NOVA_MATE_MAX) {
                    struct nova_mate *mt = &msp->m[msp->n];
                    memset(mt, 0, sizeof(*mt));
                    mt->downed = 1;
                    mt->hp = (hp > 0) ? hp : -1;
                    msp->n++;
                }
            }
            continue;
        }
        if (hp <= 0) continue;                         /* dead filter */

        root = __aux_rd64((unsigned long)(actor + __aux_off.AActor_RootComponent));
        if (!root) continue;
        wpos[0] = __aux_rdf((unsigned long)(root + __aux_off.USceneComponent_RelativeLocation + 0));
        wpos[1] = __aux_rdf((unsigned long)(root + __aux_off.USceneComponent_RelativeLocation + 4));
        wpos[2] = __aux_rdf((unsigned long)(root + __aux_off.USceneComponent_RelativeLocation + 8));

        /* visible bool field (main path);     offset */
        vis = __aux_rd32((unsigned long)(actor + __aux_off.AActor_bVisible)) ? 1u : 0u;
        /* userspace raycast fallback overrides (SET_RAY),     */
        if (__aux_ray_valid && __aux_ray_slot == out)
            vis = __aux_ray_vis;   /* value supplied by userspace raycast */
        /* HOK "real visibility" gate: only the HOK CD/visibility feeder
         * (userspace raycast or DRM-pixel scan) can clear a false bVisible.
         * It never promotes a hidden target to visible. */
        if (READ_ONCE(__aux_curgame) == __NA_GAME_HOK &&
            (__aux_ray_valid || __aux_drm_vis_valid)) {
            u32 rv = __aux_ray_valid ? __aux_ray_vis : 0u;
            u32 dv = (__aux_drm_vis_valid && out < __aux_drm_vis_n)
                     ? __aux_drm_vis_px[out] : 0u;
            vis = (vis && rv && dv) ? 1u : 0u;
        }

        /* world snap:      self      (  ,   ),        .
         *    W2S    ->    /          (         ).
         *    NOVA_WORLD_ENEMY_MAX,       N  (       ). */
        if (wout < NOVA_WORLD_ENEMY_MAX) {
            ws->e[wout].dx    = (int)(__aux_f2q(wpos[0]) >> 16) - self_x;
            ws->e[wout].dy    = (int)(__aux_f2q(wpos[1]) >> 16) - self_y;
            ws->e[wout].color = vis ? NOVA_COLOR_VISIBLE : NOVA_COLOR_COVER;
            wout++;
        }

        bonebase = __aux_rd64((unsigned long)(actor + __aux_off.BoneArray));

        t = &buf[out];
        memset(t, 0, sizeof(*t));
        t->visible = (int)vis;
        t->color = vis ? NOVA_COLOR_VISIBLE : NOVA_COLOR_COVER;
        t->hp = hp >> 16;          /* Q16 -> integer HP */
        /* HOK enemy cooldowns: read ONLY from dumped fields in __aux_off.
         * A zero/unset address yields -1 (no data) -- never a fake number. */
        t->cd_s1 = t->cd_s2 = t->cd_s3 = t->cd_s4 = -1;
        t->cd_sum = t->cd_act = t->cd_pas = -1;
        if (READ_ONCE(__aux_curgame) == __NA_GAME_HOK) {
            u64 srcs[7];
            int *dsts[7], k;
            srcs[0] = __aux_off.HOK_ECD1; dsts[0] = &t->cd_s1;
            srcs[1] = __aux_off.HOK_ECD2; dsts[1] = &t->cd_s2;
            srcs[2] = __aux_off.HOK_ECD3; dsts[2] = &t->cd_s3;
            srcs[3] = __aux_off.HOK_ECD4; dsts[3] = &t->cd_s4;
            srcs[4] = __aux_off.HOK_ESUM; dsts[4] = &t->cd_sum;
            srcs[5] = __aux_off.HOK_EITM; dsts[5] = &t->cd_act;
            srcs[6] = __aux_off.HOK_EPAS; dsts[6] = &t->cd_pas;
            for (k = 0; k < 7; k++) {
                s32 raw;
                if (!srcs[k])
                    continue;
                raw = __aux_rd32((unsigned long)(actor + srcs[k]));
                if (raw <= 0) {
                    *dsts[k] = 0;      /* ready / no cooldown */
                } else {
                    u32 sec = (__aux_off.HOK_CDScale & 1u)
                              ? (u32)raw / 1000u : (u32)raw;
                    *dsts[k] = (sec > 999) ? 999 : (int)sec;
                }
            }
        }

        /*   /       (APPENDED,     ):
         * 1) APawn_IsBot    ->   PlayerState/Actor   bIsBot   /     (   )
         * 2)       APawn_ClassPtr   ,    "Bot"/"AI"/"Puppet"      ->   
         * 3)        ->    0=  ,       unknown,           . */
        t->is_bot = -1;            /* -1 =   , 0 =   , 1 =    */
        t->is_downed = 0;
        t->is_firing = -1;         /* -1 = no data (offset not dumped) */
        if (__aux_off.APawn_IsDowned)
            t->is_downed = __aux_rd32((unsigned long)
                        (actor + __aux_off.APawn_IsDowned)) ? 1 : 0;
        if (__aux_off.APawn_IsFiring)
            t->is_firing = __aux_rd32((unsigned long)
                        (actor + __aux_off.APawn_IsFiring)) ? 1 : 0;
        if (__aux_off.APawn_IsBot) {
            u32 bv = __aux_rd32((unsigned long)(actor + __aux_off.APawn_IsBot));
            t->is_bot = bv ? 1 : 0;
        }
        if (t->is_bot < 0 && __aux_off.APawn_ClassPtr) {
            u64 np = __aux_rd64((unsigned long)(actor + __aux_off.APawn_ClassPtr));
            if (np) {
                char bot[32];
                int bi;
                for (bi = 0; bi < 30; bi++) {
                    u8 ch = (u8)__aux_rd32((unsigned long)(np + bi));
                    if (!ch) break;
                    bot[bi] = (char)ch;
                }
                bot[bi] = 0;
                if (__aux_cstr_has(bot, "Bot") || __aux_cstr_has(bot, "AI") ||
                    __aux_cstr_has(bot, "Puppet") || __aux_cstr_has(bot, "Sim"))
                    t->is_bot = 1;
            }
        }

        /* VV-style extras: same in-kernel read path, guarded by offsets so
         * an uncalibrated table yields empty/zero (never garbage). */
        t->team = (int)team;
        t->head_lv = -1; t->vest_lv = -1;
        t->kills = -1; t->deaths = -1;
        if (__aux_off.APawn_Armor)
            t->armor = (int)(__aux_f2q(__aux_rdf((unsigned long)
                        (actor + __aux_off.APawn_Armor))) >> 16);
        if (__aux_off.APawn_HeadLevel)
            t->head_lv = (int)(__aux_f2q(__aux_rdf((unsigned long)
                        (actor + __aux_off.APawn_HeadLevel))) >> 16);
        if (__aux_off.APawn_VestLevel)
            t->vest_lv = (int)(__aux_f2q(__aux_rdf((unsigned long)
                        (actor + __aux_off.APawn_VestLevel))) >> 16);
        if (__aux_off.APawn_ProfId)
            t->prof_id = __aux_rd32((unsigned long)
                        (actor + __aux_off.APawn_ProfId));
        if (__aux_off.APawn_Kills)
            t->kills = (int)(__aux_f2q(__aux_rdf((unsigned long)
                        (actor + __aux_off.APawn_Kills))) >> 16);
        if (__aux_off.APawn_Deaths)
            t->deaths = (int)(__aux_f2q(__aux_rdf((unsigned long)
                        (actor + __aux_off.APawn_Deaths))) >> 16);
        if (__aux_off.APawn_ClassPtr) {
            char cls[64];
            u64 np = __aux_rd64((unsigned long)(actor + __aux_off.APawn_ClassPtr));
            cls[0] = 0;
            if (np) {
                int ck;
                for (ck = 0; ck < 62; ck++) {
                    u8 ch = (u8)__aux_rd32((unsigned long)(np + ck));
                    if (!ch) break;
                    cls[ck] = (char)ch;
                }
                cls[ck] = 0;
            }
            if (__cfg_custom_class_match(cls))
                t->prof_id |= 0x80000000u;  /* bit31 =       */
        }
        if (__aux_off.APawn_PlayerState) {
            u64 ps = __aux_rd64((unsigned long)
                        (actor + __aux_off.APawn_PlayerState));
            if (ps && __aux_off.APlayerState_NamePtr)
                __aux_name_utf16(__aux_rd64((unsigned long)
                        (ps + __aux_off.APlayerState_NamePtr)),
                        t->name, sizeof(t->name));
        }
        if (__aux_off.APawn_WeaponNamePtr)
            __aux_name_utf16(__aux_rd64((unsigned long)
                        (actor + __aux_off.APawn_WeaponNamePtr)),
                        t->weapon, sizeof(t->weapon));
        {
            char wpn[24];
            __aux_ascii_fold(t->weapon, wpn, sizeof(wpn));
            t->wimg_id = __aux_wicon_for(wpn);
        }
        /*   ( ):        -> Q16 ->  ,    s32    ,     */
        {
            s32 sx = __aux_f2q(wpos[0]) - ((s32)self_x << 16);
            s32 sy = __aux_f2q(wpos[1]) - ((s32)self_y << 16);
            s32 sz = __aux_f2q(wpos[2]);
            s64 d2 = (s64)sx * sx + (s64)sy * sy + (s64)sz * sz;
            s32 dm = 0;
            if (d2 > 0) {
                u64 v = (u64)(d2 >> 16);   /* (cm*Q16)^2 / Q16 = cm^2 * Q16 */
                u64 r = 1ULL << 24;        /* sqrt    */
                int it;
                for (it = 0; it < 8; it++)
                    r = (r + v / r) >> 1;  /* r ~ cm * 256 */
                dm = (int)(r / 25600ULL);  /* cm*256 / (100*256) =   */
            }
            t->dist_m = dm;
        }
        /* keep a rough size hint in w/h from projected bbox below; x/y center */
    if (!__aux_w2s(mvp, wpos, (s32)sw, (s32)sh, &t->bx, &t->by)) {
            /*      :     /            (   ),
             *                 dx/dy    ,   FP. */
            s32 dx = __aux_f2q(wpos[0]) - ((s32)self_x << 16);
            s32 dy = __aux_f2q(wpos[1]) - ((s32)self_y << 16);
            s32 c0 = __aux_f2q(mvp[0]), c1 = __aux_f2q(mvp[1]);
            s32 r0 = __aux_f2q(mvp[4]), r1 = __aux_f2q(mvp[5]);
            s32 rx = __aux_mul(dx, r0) + __aux_mul(dy, r1);
            s32 fy = -(__aux_mul(dx, c0) + __aux_mul(dy, c1));
            s32 ax = rx < 0 ? -rx : rx, ay = fy < 0 ? -fy : fy;
            s32 m = ax > ay ? ax : ay;
            if (m <= 0) { rx = 0; fy = -__NA_Q_ONE; m = __NA_Q_ONE; }
            rx = __aux_div(rx, m);
            fy = __aux_div(fy, m);
            t->offscreen = 1;
            __aux_stf(&t->dir_x, (u32)rx);
            __aux_stf(&t->dir_y, (u32)fy);
            continue;                      /* behind camera / off screen */
        }

        /* per-bone W2S (indices from offset table) -> FINAL fb PIXELS */
        if (bonebase) {
            for (k = 0; k < (int)__aux_off.bone_count && bn < NOVA_BONE_MAX; k++) {
                u32 bi = __aux_off.bone_idx[k];
                u32 bp[3];                 /* raw IEEE754 bits */
                u64 bo = bonebase + (u64)bi * __aux_off.bone_stride;
                bp[0] = __aux_rdf((unsigned long)(bo + 0));
                bp[1] = __aux_rdf((unsigned long)(bo + 4));
                bp[2] = __aux_rdf((unsigned long)(bo + 8));
                if (__aux_w2s(mvp, bp, (s32)sw, (s32)sh,
                             &t->bones[bn][0], &t->bones[bn][1]))
                    bn++;
            }
        }
        t->nbones = bn;
        /* bbox w/h from bone cloud (fb pixels),     refine */
        if (bn > 0) {
            s32 xmin, xmax, ymin, ymax, q;
            xmin = xmax = __aux_f2q(__aux_ldf(&t->bones[0][0]));
            ymin = ymax = __aux_f2q(__aux_ldf(&t->bones[0][1]));
            for (k = 1; k < bn; k++) {
                q = __aux_f2q(__aux_ldf(&t->bones[k][0]));
                if (q < xmin) xmin = q;
                if (q > xmax) xmax = q;
                q = __aux_f2q(__aux_ldf(&t->bones[k][1]));
                if (q < ymin) ymin = q;
                if (q > ymax) ymax = q;
            }
            __aux_stf(&t->w, __aux_q2f(xmax - xmin));
            __aux_stf(&t->h, __aux_q2f(ymax - ymin));
        }
        /* v5          (     +       +      ):
         *         0,       .                   ,
         *     = fuse_ms - cook_ms.    t->bx/by    W2S   . */
        if (__aux_off.APawn_ThrowState && __cfg_get_val &&
            __cfg_get_val(__NC_PINWARN) &&
            __aux_pin_buf[back].n < NOVA_PIN_MAX && out < 32) {
            u32 st = __aux_rd32((unsigned long)(actor + __aux_off.APawn_ThrowState));
            u32 bit = 1u << out;
            u32 now = (u32)jiffies_to_msecs(jiffies);
            u32 was = __aux_pin_state_prev[back];
            if (st) {
                struct nova_pin_item *pi = &__aux_pin_buf[back].item[__aux_pin_buf[back].n];
                u32 item = __aux_off.APawn_ThrowItem
                         ? __aux_rd32((unsigned long)(actor + __aux_off.APawn_ThrowItem)) : 0;
                u32 fuse = __aux_off.APawn_ThrowFuseMs
                         ? __aux_rd32((unsigned long)(actor + __aux_off.APawn_ThrowFuseMs)) : 0;
                u32 cook = __aux_off.APawn_ThrowCookMs
                         ? __aux_rd32((unsigned long)(actor + __aux_off.APawn_ThrowCookMs)) : 0;
                if (!cook || cook > 30000) {
                    if (!(was & bit)) __aux_pin_start[back][out] = now;
                    cook = now - __aux_pin_start[back][out];
                    if (cook > 30000) cook = 0;
                }
                memset(pi, 0, sizeof(*pi));
                pi->state = 1;
                pi->slot = out;
                pi->dist_m = t->dist_m;
                pi->bx = t->bx; pi->by = t->by;
                /*   :          ID,    /            1..6 */
                if (item >= NOVA_PIN_GRENADE && item <= NOVA_PIN_STUN)
                    pi->kind = item;
                else
                    pi->kind = (st & 7u) ? (st & 7u) : NOVA_PIN_GRENADE;
                if (!fuse)
                    fuse = (pi->kind == NOVA_PIN_SMOKE) ? (u32)__cfg_get_val(__NC_SMT) * 1000u
                         : (pi->kind == NOVA_PIN_FIRE)  ? (u32)__cfg_get_val(__NC_FIT) * 1000u
                         : (pi->kind == NOVA_PIN_THERM) ? (u32)__cfg_get_val(__NC_ALUT) * 1000u
                         : (pi->kind == NOVA_PIN_FLASH || pi->kind == NOVA_PIN_STUN)
                  ? 5000u   /* PUBG flashbang 5s (爸爸 2026-12-30 实测口径) */
                  : 7000u;  /* PUBG frag grenade 7s (爸爸 2026-12-30 实测口径) */
                pi->cook_ms = cook;
                pi->fuse_ms = fuse;
                __aux_pin_buf[back].n++;
                __aux_pin_state_prev[back] |= bit;
            } else {
                __aux_pin_state_prev[back] &= ~bit;
            }
        }
        (void)sq;
        out++;
    }

    /* VV     :             ,    n=0 (     ).
     *       __aux_rm()    access_process_vm   ,   hook/  . */
    if (__aux_off.LootActors && __aux_off.LootActorsCount &&
        __aux_off.LootItemId && __aux_off.LootClassPtr && __aux_off.LootLocation) {
        u64 loots = __aux_rd64((unsigned long)(level + __aux_off.LootActors));
        u32 ln = __aux_rd32((unsigned long)(level + __aux_off.LootActorsCount));
        struct nova_loot_snap *ls = &__aux_loot_buf[back];
        if (loots && ln && ln <= 256) {
            u32 li;
            for (li = 0; li < ln && ls->n < NOVA_LOOT_MAX; li++) {
                u64 la = __aux_rd64((unsigned long)(loots + (u64)li * 8));
                u32 wpos[3];
                int k, rare_hit;
                char cls[64];
                const struct nova_loot_entry *e;
                struct nova_loot_item *it;
                if (!la) continue;
                cls[0] = 0;
                /* UClass       ASCII/UTF-16   ,       cls[64] */
                {
                    u64 np = __aux_rd64((unsigned long)(la + __aux_off.LootClassPtr));
                    for (k = 0; k < 62 && np; k++) {
                        u8 ch = (u8)__aux_rd32((unsigned long)(np + k));
                        if (!ch) break;
                        cls[k] = (char)ch;
                    }
                    cls[k] = 0;
                }
                /*         (   /   /   /  /   ):
                 *   __aux_lc_match   :        ,     bit3  
                 *   +      ,         /       . */
                e = __aux_lc_match(cls);
                rare_hit = 0;
                {
                    int ri;
                    for (ri = 0; ri < NOVA_LOOT_RARE_N; ri++) {
                        const char *rp = __aux_rare_cat[ri].cls;
                        const char *a = cls, *b = rp;
                        while (*a && *b) {
                            if (*a != *b) break;
                            a++; b++;
                        }
                        if (*b) continue;
                        rare_hit = 1;
                        if (!e) e = &__aux_rare_cat[ri];
                        break;
                    }
                }
                if (!e) continue;
                wpos[0] = __aux_rdf((unsigned long)(la + __aux_off.LootLocation + 0));
                wpos[1] = __aux_rdf((unsigned long)(la + __aux_off.LootLocation + 4));
                wpos[2] = __aux_rdf((unsigned long)(la + __aux_off.LootLocation + 8));
                /*      (900008):               */
                if (e->item_id == 900008 &&
                    !__cfg_custom_loot_match(cls))
                    continue;
                it = &ls->item[ls->n];
                if (__aux_w2s(mvp, wpos, (s32)sw, (s32)sh,
                             &it->bx, &it->by)) {
                    s32 lx = __aux_f2q(wpos[0]) - ((s32)self_x << 16);
                    s32 ly = __aux_f2q(wpos[1]) - ((s32)self_y << 16);
                    s32 lz = __aux_f2q(wpos[2]);
                    s64 l2 = (s64)lx * lx + (s64)ly * ly + (s64)lz * lz;
                    u64 r = 1ULL << 24;
                    int it2;
                    for (it2 = 0; it2 < 8 && l2 > 0; it2++)
                        r = (r + (u64)(l2 >> 16) / r) >> 1;
                    it->dist_m = l2 > 0 ? (int)(r / 25600ULL) : 0;
                    /*         (LCOL    9 =        , 0..8 =    ) */
                    it->color = (__cfg_get_val(__NC_LCOL) == 9)
                                ? e->text_color
                                : __cfg_get()->color_loot;
                    it->item_id = e->item_id;
                    it->category = e->category;
                    it->flags = 0;
                    /*      bit3:         +   (AWM/Mk14/Groza...
                     *        ,     bit3;            ). */
                    if (rare_hit) {
                        int ri;
                        it->flags |= 8u;
                        for (ri = 0; ri < NOVA_LOOT_RARE_N; ri++) {
                            const char *rp = __aux_rare_cat[ri].cls;
                            const char *a = cls, *b = rp;
                            while (*a && *b) {
                                if (*a != *b) break;
                                a++; b++;
                            }
                            if (*b) continue;
                            strncpy(it->name, __aux_rare_cat[ri].tag,
                                    sizeof(it->name) - 1);
                            it->name[sizeof(it->name) - 1] = 0;
                            break;
                        }
                    }
                    /*        /        (    , 0=   ) */
                    if (e->category == NOVA_LC_AIRDROP &&
                        __aux_off.AActor_OpenState)
                        it->flags |= __aux_rd32((unsigned long)
                                    (la + __aux_off.AActor_OpenState)) ? 1u : 0u;
                    if ((e->category == NOVA_LC_GOLD ||
                         e->item_id == 901017) &&
                        __aux_off.AActor_GoldCross)
                        it->flags |= __aux_rd32((unsigned long)
                                    (la + __aux_off.AActor_GoldCross)) ? 2u : 0u;
                    /*   /          :   <=100m,      */
                    if (e->category == NOVA_LC_BOX && it->dist_m <= 100)
                        it->flags |= 4u;
                    else if (e->category == NOVA_LC_AIRDROP)
                        it->flags |= 4u;
                    strncpy(it->name, e->tag, sizeof(it->name) - 1);
                    it->name[sizeof(it->name) - 1] = 0;
                    ls->n++;
                }
            }
        }
    }

    /* v3     :    /     /         (        0) */
    {
        struct nova_extra_snap *ex = &__aux_extra_buf[back];
        struct nova_loot_snap *ls = &__aux_loot_buf[back];
        int li;
        for (li = 0; li < ls->n; li++) {
            if (ls->item[li].category == NOVA_LC_AIRDROP &&
                (ls->item[li].flags & 1u)) ex->airdrop_open = 1;
            if (ls->item[li].flags & 2u) ex->gold_cross = 1;
            if (ls->item[li].flags & 4u) ex->box_preview_n++;
        }
        if (__aux_off.VehicleActors && __aux_off.VehicleActorsCount &&
            __aux_off.VehicleLocation) {
            u64 va = __aux_rd64((unsigned long)(level + __aux_off.VehicleActors));
            u32 vn = __aux_rd32((unsigned long)(level + __aux_off.VehicleActorsCount));
            struct nova_vehicle_snap *vs = &__aux_veh_buf[back];
            if (va && vn && vn <= 64) {
                u32 vi;
                for (vi = 0; vi < vn && vs->n < NOVA_VEHICLE_MAX; vi++) {
                    u64 a = __aux_rd64((unsigned long)(va + (u64)vi * 8));
                    u32 wpos[3];
                    struct nova_vehicle_item *v;
                    if (!a) continue;
                    wpos[0] = __aux_rdf((unsigned long)(a + __aux_off.VehicleLocation + 0));
                    wpos[1] = __aux_rdf((unsigned long)(a + __aux_off.VehicleLocation + 4));
                    wpos[2] = __aux_rdf((unsigned long)(a + __aux_off.VehicleLocation + 8));
                    v = &vs->item[vs->n];
                    memset(v, 0, sizeof(*v));
                    v->hp = -1; v->fuel = -1;
                    if (__aux_off.VehicleHealth)
                        v->hp = (int)(__aux_f2q(__aux_rdf((unsigned long)
                                    (a + __aux_off.VehicleHealth))) >> 16);
                    if (__aux_off.VehicleFuel)
                        v->fuel = (int)(__aux_f2q(__aux_rdf((unsigned long)
                                    (a + __aux_off.VehicleFuel))) >> 16);
                    {
                        s32 dx = __aux_f2q(wpos[0]) - ((s32)self_x << 16);
                        s32 dy = __aux_f2q(wpos[1]) - ((s32)self_y << 16);
                        s32 dz = __aux_f2q(wpos[2]);
                        s64 d2 = (s64)dx * dx + (s64)dy * dy + (s64)dz * dz;
                        u64 r = 1ULL << 24;
                        int it2;
                        for (it2 = 0; it2 < 8 && d2 > 0; it2++)
                            r = (r + (u64)(d2 >> 16) / r) >> 1;
                        v->dist_m = d2 > 0 ? (int)(r / 25600ULL) : 0;
                    }
                    if (__aux_w2s(mvp, wpos, (s32)sw, (s32)sh,
                                 &v->bx, &v->by)) {
                        if (__aux_off.VehicleClassPtr) {
                            u64 np = __aux_rd64((unsigned long)
                                        (a + __aux_off.VehicleClassPtr));
                            int ck;
                            if (np) {
                                for (ck = 0; ck < 22; ck++) {
                                    u8 ch = (u8)__aux_rd32((unsigned long)(np + ck));
                                    if (!ch) break;
                                    v->name[ck] = (char)ch;
                                }
                                v->name[ck] = 0;
                            }
                        }
                        vs->n++;
                    }
                }
            }
        }
        if (__aux_off.ZoneCircles && __aux_off.ZoneCircleCount) {
            u64 zc = __aux_rd64((unsigned long)(world + __aux_off.ZoneCircles));
            u32 zn = __aux_rd32((unsigned long)(world + __aux_off.ZoneCircleCount));
            struct nova_zone_snap *zs = &__aux_zone_buf[back];
            if (zc && zn && zn <= NOVA_ZONE_MAX) {
                u32 zi;
                for (zi = 0; zi < zn; zi++) {
                    u64 z = zc + (u64)zi * 24; /* 3 x int32: x,y,r (cm) */
                    struct nova_zone_circle *cc = &zs->c[zs->n];
                    cc->x = (int)__aux_rd32((unsigned long)(z + 0));
                    cc->y = (int)__aux_rd32((unsigned long)(z + 4));
                    cc->r = (int)__aux_rd32((unsigned long)(z + 8));
                    cc->phase = zi ? 1 : 0;
                    zs->n++;
                }
            }
        }
    }

    /* v15 HOK jungle/monster snapshot (APPENDED):
     * reads ONLY dumped fields; any zero address => skip, mob snap stays
     * empty (never fabricated). Same access_read_vm channel as enemies. */
    if (READ_ONCE(__aux_curgame) == __NA_GAME_HOK &&
        __aux_off.HOK_MonActors && __aux_off.HOK_MonActorsCount) {
        struct nova_hok_mob_snap *ms = &__aux_mobs_buf[back];
        u64 marr = __aux_rd64((unsigned long)__aux_off.HOK_MonActors);
        u32 mn   = __aux_rd32((unsigned long)__aux_off.HOK_MonActorsCount);
        u32 mi;
        if (marr && mn && mn <= NOVA_HOK_MOB_MAX * 4) {
            for (mi = 0; mi < mn && ms->n < NOVA_HOK_MOB_MAX; mi++) {
                u64 ma = __aux_rd64((unsigned long)(marr + (u64)mi * 8));
                u32 rhp, rmx, rrs;
                s32 kq;
                int kind = HOK_MOB_CREEP;
                struct nova_hok_mob *mb;
                if (!ma) continue;
                /* kind: class-ptr string match (Tyrant/Overlord names from
                 * dump) else creep; unknown class => creep (benign). */
                if (__aux_off.HOK_MonKind) {
                    u64 np = __aux_rd64((unsigned long)(ma + __aux_off.HOK_MonKind));
                    if (np) {
                        char kn[32];
                        int kk;
                        for (kk = 0; kk < 30; kk++) {
                            u8 ch = (u8)__aux_rd32((unsigned long)(np + kk));
                            if (!ch) break;
                            kn[kk] = (char)ch;
                        }
                        kn[kk] = 0;
                        if (__aux_cstr_has(kn, "Overlord") ||
                            __aux_cstr_has(kn, "ZhuZai"))
                            kind = HOK_MOB_OVERLORD;
                        else if (__aux_cstr_has(kn, "Tyrant") ||
                                 __aux_cstr_has(kn, "BaoJun"))
                            kind = HOK_MOB_TYRANT;
                    }
                }
                mb = &ms->m[ms->n];
                memset(mb, 0, sizeof(*mb));
                mb->kind = kind;
                mb->hp = mb->hp_max = mb->respawn_s = -1;
                rhp = __aux_off.HOK_MonHp
                      ? __aux_rd32((unsigned long)(ma + __aux_off.HOK_MonHp)) : 0;
                rmx = __aux_off.HOK_MonHpMax
                      ? __aux_rd32((unsigned long)(ma + __aux_off.HOK_MonHpMax)) : 0;
                rrs = __aux_off.HOK_MonRespawn
                      ? __aux_rd32((unsigned long)(ma + __aux_off.HOK_MonRespawn)) : 0;
                mb->hp  = rhp ? (int)rhp : -1;
                mb->hp_max = rmx ? (int)rmx : -1;
                mb->alive = (rhp > 0) ? 1 : 0;
                if (!mb->alive && rrs) {
                    u32 sec = (__aux_off.HOK_CDScale & 1u)
                              ? rrs / 1000u : rrs;
                    mb->respawn_s = (sec > 999) ? 999 : (int)sec;
                } else if (!mb->alive) {
                    mb->respawn_s = -1;
                }
                kq = __aux_off.HOK_MonLocX
                     ? (s32)__aux_f2q(__aux_rdf((unsigned long)
                                (ma + __aux_off.HOK_MonLocX))) : 0;
                mb->wx = kq >> 16;   /* cm */
                kq = __aux_off.HOK_MonLocY
                     ? (s32)__aux_f2q(__aux_rdf((unsigned long)
                                (ma + __aux_off.HOK_MonLocY))) : 0;
                mb->wy = kq >> 16;
                /* W2S mob world pos -> fb pixels for screen overlay.
                 * z (height) is unknown: use 0; mobs sit on the ground,
                 * error is a few px vertically, acceptable for an icon. */
                {
                    u32 mw[3];
                    int wxv = mb->wx;   /* cm */
                    int wyv = mb->wy;
                    mw[0] = (u32)((s32)wxv << 16);
                    mw[1] = (u32)((s32)wyv << 16);
                    mw[2] = 0;
                    mb->offscreen = __aux_w2s(mvp, mw, (s32)sw, (s32)sh,
                                             &mb->bx, &mb->by) ? 0 : 1;
                }
                ms->n++;
            }
        }
    }

    /*    :         kills     (kills>=0       ) */
    if (__aux_off.APawn_Kills) {
        int j, kbest = -1, kmax = -1;
        for (j = 0; j < out; j++)
            if (buf[j].kills > kmax) { kmax = buf[j].kills; kbest = j; }
        if (kbest >= 0) buf[kbest].is_king = 1;
    }

    /*        :     buf[0..out)   ,       /     unknown,
     *           (fail-closed). */
    {
        struct nova_island_snap *is = &__aux_island_buf[back];
        int j;
        for (j = 0; j < out; j++) {
            int b = buf[j].is_bot;
            if (buf[j].visible) is->vis_n++;
            if (b == 0) {
                if (buf[j].visible) is->vis_human++;
                is->total_human++;
            } else if (b == 1) {
                if (buf[j].visible) is->vis_bot++;
                is->total_bot++;
            } else {
                is->unknown++;
            }
        }
    }
    /*        :          actor     ;       
     * __NC_THSRC    1(    ),     + cfg   /  /       
     *     Q16       (        , HUD     PREVIEW). */
    if (__aux_off.AActor_ThrowVel && __aux_off.AActor_ThrowType &&
        __aux_off.AActor_ThrowSpawnMs && actors && n) {
        __aux_scan_throws(actors, n, mvp, sw, sh, self_x, self_y,
                         &__aux_throw_buf[back]);
    } else if (__cfg_get_val && __cfg_get_val(__NC_THSRC) &&
               __cfg_get_val(__NC_THROW)) {
        struct nova_throw_snap *ts = &__aux_throw_buf[back];
        struct nova_throw_item *it = &ts->item[0];
        s32 vq = __cfg_get_val(__NC_THANG); /* cm/s Q16 = 100*Q16 m/s */
        s32 angq = __cfg_get_val(__NC_THP); /* deg Q16 */
        s32 durq = __cfg_get_val(__NC_THS); /* s Q16 */
        s32 radq = __aux_mul(angq, __NA_RAD_Q);
        s32 vx = __aux_mul(vq, __aux_sin(__NA_HPI_Q - radq));
        s32 vz = __aux_mul(vq, __aux_sin(radq));
        s32 tms = (s32)(((s64)durq * 1000) >> 16); /* Q16   ->    ms */
        s32 g = __NA_THROW_G_Q >> 16;
        int k;
        u32 lim = (u32)__cfg_get_val(__NC_THRN);
        if (lim < 6) lim = 24;
        if (lim > NOVA_TRAIL_MAX) lim = NOVA_TRAIL_MAX;
        memset(it, 0, sizeof(*it));
        it->kind = NOVA_THROW_GRENADE;
        it->age_ms = 0;
        it->ttl_ms = (u32)tms;
        it->ntrail = lim;
        for (k = 0; k < (int)lim; k++) {
            s32 ms = (s32)(((s64)tms * k) / (lim > 1 ? (int)(lim - 1) : 1));
            s32 sec = ms;
            s64 z = (s64)vz * sec * 1000LL - (s64)g * sec * sec / 2LL;
            it->trail[k][0] = (int)(((s64)vx * ms) >> 16);
            it->trail[k][1] = 0;
            it->trail[k][2] = (int)(z >> 16);
        }
        it->landing[0] = it->trail[lim - 1][0];
        it->landing[1] = 0;
        it->landing[2] = 0;
        ts->n = 1;
    }

    /* v10: optimal throwable ballistic arc (draw-only, zero-detection).
     * Reads local own-pin state through the SAME __aux_rm() read-only channel
     * but keeps its own state machine + separate snapshot from enemy pin warn,
     * so cooking my own grenade while an enemy cooks theirs never collides. */
    __aux_arc_compute(actors, n, self_x, self_y, cam,
                     &__aux_arc_buf[back], &__aux_pin_buf[back]);

    memcpy(__aux_mvp_buf[back], mvp, sizeof(mvp));

    /* publish: count first, then release-store the front index. nova_draw's
     * smp_load_acquire(front) pairs with this barrier -> consistent frame. */
    /* world snap   target    front:      ,     .
     *    n   store_release;     load_acquire        . */
    WRITE_ONCE(ws->self_x, self_x);
    WRITE_ONCE(ws->self_y, self_y);
    WRITE_ONCE(ws->n, wout);
    WRITE_ONCE(__aux_tg_n[back], (int)out);
    smp_store_release(&__aux_tg_front, back);
}
