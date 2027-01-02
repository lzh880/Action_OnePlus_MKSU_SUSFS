// SPDX-License-Identifier: GPL-2.0
/*
 * nova_pick - aim target pick (nearest visible) + game process
 * auto-discovery. Decoupled from nova_aim.c.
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
#include "nova_pick.h"
#include "nova_aim_ctrl.h"
#include "nova_weapon.h"

/* state owned by nova_aim.c */
extern struct nova_aim_offsets __aux_off;
extern int __aux_pid;
extern const char *const __aux_game_comms[];

/* pick nearest visible target -> feed aim branch (only RED is lockable)  */
/* Reads the immutable FRONT snapshot; no lock, no seqlock needed.        */
/* ------------------------------------------------------------------ */
/*            (         ; 0=  ,        ) */
void __aux_pick_aim_target(void)
{
    int i, cnt = 0, best = -1, best_rank = 99;
    s64 d, best_d = ((s64)1 << 60);   /* squared distance, s64 avoids overflow */
    s32 cx = 0, cy = 0, dx, dy;
    u32 sw = READ_ONCE(__aux_fb_w) ? READ_ONCE(__aux_fb_w) : __aux_off.screen_w;
    u32 sh = READ_ONCE(__aux_fb_h) ? READ_ONCE(__aux_fb_h) : __aux_off.screen_h;
    s32 swq, shq, halfw, halfh;
    struct nova_target *tg = __aux_gt(&cnt);
    struct nova_aim_profile *prof;
    int scope;
    /* auto-detect ADS/hip from current horizontal FOV: zoomed FOV -> scope profile */
    {
        s32 hfov = __aux_f2q(__aux_ldf(&__aux_off.hfov_deg));
        scope = (hfov > 0 && hfov < (70 << 16)) ? 1 : 0;
    }
    int cover_hit = __cfg_get_val(__NC_COVH) ? 1 : 0;
    int no_down = __cfg_get_val(__NC_NODN) ? 1 : 0;
    s32 range_m, fov_px, fov_px2;
    char lw[24];

    if (!sw || !sh || !tg || cnt <= 0)
        return;
    prof = __cfg_aim_prof(scope);
    /*   /          (%     )   (m) */
    range_m = scope ? __cfg_get_val(__NC_SDST) : __cfg_get_val(__NC_HDST);
    /* v15: VV per-weapon overrides (157/158 shotgun dist, 166/167 fov pct). */
    __aux_local_weapon(lw, sizeof(lw));
    if (__cfg_get_val) {
        int d157 = __cfg_get_val(157);
        int d158 = __cfg_get_val(158);
        if (__aux_weapon_is_shotgun(lw)) {
            if (scope && d158 > 0) range_m = d158;
            if (!scope && d157 > 0) range_m = d157;
        }
    }
    {
        s32 pct = scope ? __cfg_get_val(__NC_SRNG) : __cfg_get_val(__NC_HRNG);
        if (__cfg_get_val) {
            int f166 = __cfg_get_val(166);
            int f167 = __cfg_get_val(167);
            if (__aux_weapon_is_shotgun(lw) && f166 > 0) pct = f166;
            if (__aux_weapon_is_sniper(lw) && f167 > 0) pct = f167;
        }
        if (pct <= 0) pct = scope ? 70 : 50;
        fov_px = __aux_mul((s32)sw, (pct << 10)) >> 6;   /* sw * pct / 100, Q16   */
        fov_px = (s32)(((s64)sw * pct) / 100);
        fov_px2 = (s32)(((s64)fov_px * fov_px) >> 16);
    }
    swq = (s32)sw << 16; shq = (s32)sh << 16;
    halfw = __aux_mul(swq, __NA_Q_HALF);
    halfh = __aux_mul(shq, __NA_Q_HALF);
    __aux_local_weapon(lw, sizeof(lw));
    {
        int snip = __cfg_get_val(__NC_SNIP) ? 1 : 0;
        int shot = __cfg_get_val(__NC_SHOT) ? 1 : 0;
        int drag = __cfg_get_val(__NC_DRAG) ? 1 : 0;
        int clsl = __cfg_get_val(__NC_CLSL) ? 1 : 0;
        int any_lock = snip || shot || drag || clsl;
        int allow = 1;
        char a[24];
        __aux_ascii_fold(lw, a, sizeof(a));
        if (any_lock) {
            allow = 0;
            if (snip && __aux_weapon_is_sniper(lw)) allow = 1;/*  +   */
            if (shot && __aux_weapon_is_shotgun(lw)) allow = 1;/*    */
            if (drag && __aux_cstr_has(a, "dragon")) allow = 1;/*       */
            if (clsl && __cfg_custom_class_match(lw)) allow = 1;/*     */
        }
        if (!allow) { __aux_tgt_valid = 0; return; }
    }
    for (i = 0; i < cnt; i++) {
        int rank;
        if (!tg[i].visible && !cover_hit) continue;   /*     :     targets */
        if (tg[i].offscreen) continue;
        if (no_down && tg[i].is_downed) continue;
        /* v15: cfg155 skip bots (VV aim_bot). */
        if (__cfg_get_val && __cfg_get_val(155) && tg[i].is_bot)
            continue;     /*        */
        if (range_m > 0 && tg[i].dist_m > range_m) continue;
        if (prof->range_m > 0 && tg[i].dist_m > prof->range_m) continue;
        dx = __aux_f2q(__aux_ldf(&tg[i].bx)) - halfw;
        dy = __aux_f2q(__aux_ldf(&tg[i].by)) - halfh;
        d = (s64)dx * (s64)dx + (s64)dy * (s64)dy;
        if (fov_px2 > 0 && d > (s64)fov_px2) continue;
        if (prof->fov_px > 0) {
            s64 pf = (s64)prof->fov_px << 16;
            if (d > pf * pf) continue;
        }
        /*   /     :   (0)        (1),           */
        rank = tg[i].is_downed ? 1 : 0;
        /* v15: cfg165 priority mode (0=nearest crosshair, 1=lowest hp,
         * 2=nearest distance). */
        {
            int pri = __cfg_get_val ? __cfg_get_val(165) : 0;
            if (pri == 1)
                d = (s64)(tg[i].hp > 0 ? tg[i].hp : 1);
            else if (pri == 2)
                d = (s64)(tg[i].dist_m > 0 ? tg[i].dist_m : 1) << 20;
        }
        if (rank < best_rank || (rank == best_rank && d < best_d)) {
            best_rank = rank;
            best_d = d; best = i;
            cx = __aux_f2q(__aux_ldf(&tg[i].bx));
            cy = __aux_f2q(__aux_ldf(&tg[i].by));
        }
    }

    if (best >= 0) {
        s32 hfov = __aux_f2q(__aux_ldf(&__aux_off.hfov_deg));
        s32 vfov;
        if (hfov <= 0)
            hfov = __NA_DEG90_Q;
        vfov = __aux_div(__aux_mul(hfov, shq), swq);
        dx = cx - halfw;
        dy = cy - halfh;
        {
            /* aim part (cfg 164): 0=head 1=chest 2=legs 3=feet 4=nearest-center.
             * Target box h (tg[i].h) shifts the aim point down from box center. */
            s32 part = __cfg_get_val ? __cfg_get_val(164) : 4;
            s32 bh = __aux_f2q(__aux_ldf(&tg[best].h));
            s32 shift = 0;
            if (part == 0)      shift = -__aux_mul(bh, 16384); /* 1/4 up (head) */
            else if (part == 1) shift = 0;                   /* center (chest) */
            else if (part == 2) shift = __aux_mul(bh, 19661); /* 0.30 down (legs) */
            else if (part == 3) shift = __aux_mul(bh, 32768); /* 0.50 down (feet) */
            dy += shift;
        }
        __aux_new_target(__aux_mul(__aux_div(dx, swq), hfov),
                        -__aux_mul(__aux_div(dy, shq), vfov));
        /*   /       +     humanizer */
        __aux_prof_ease = prof->ease_k;
        __aux_prof_step = prof->max_step;
        __aux_prof_hit  = prof->hit_lo;
        __aux_prof_react= prof->react_ms > 0 ? (u32)prof->react_ms : 60u;
    } else {
        __aux_tgt_valid = 0;   /* no visible target -> release lock */
    }
}

/* ------------------------------------------------------------------ */
/* Kernel-only auto discovery: find game pid + its .so load base.         */
/* No APK, no ioctl, no ptrace/fd/syscall. Called from the 60Hz workloop. */
/* ------------------------------------------------------------------ */
void __aux_autodiscover(void)
{
    struct task_struct *p;
    int found_pid = 0;
    const char *const *cc;
    unsigned long base;

    if (READ_ONCE(__aux_pid) && READ_ONCE(__aux_off.module_base))
        return;                       /* already bound */

    rcu_read_lock();
    for_each_process(p) {
        for (cc = __aux_game_comms; *cc; cc++) {
            if (!strncmp(p->comm, *cc, strlen(*cc))) {
                found_pid = task_pid_nr(p);
                break;
            }
        }
        if (found_pid)
            break;
    }
    rcu_read_unlock();
    if (!found_pid)
        return;
    WRITE_ONCE(__aux_pid, found_pid);

    /* identify WHICH game by full package name (comm is truncated), so
     * nova_draw can load that game's   menu. */
    __aux_detect_game(__aux_pid);

    /* engine .so differs per game; pick by id, fall back to compile-time
     * default. Real-machine package/so names are placeholders to calibrate. */
    {
        const char *so = __NA_AUTO_SO;
        switch (READ_ONCE(__aux_curgame)) {
        case __NA_GAME_HOK:  so = "libil2cpp.so"; break;  /* Unity/IL2CPP */
        case __NA_GAME_DFM:  so = "libUE5.so";    break;  /* UE5 */
        case __NA_GAME_VCT:  so = "libUE4.so";    break;  /*       */
        default:             so = __NA_AUTO_SO;   break;  /* PUBG: libUE4.so */
        }
        base = __aux_auto_base(so);
    }
    if (base)
        WRITE_ONCE(__aux_off.module_base, base);
}
