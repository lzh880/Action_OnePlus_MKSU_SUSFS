// SPDX-License-Identifier: GPL-2.0
/*
 * nova_aim_ctrl - aim control: recoil curves, lock PID, humanizer,
 * gyro adapt, target state machine, emit. Decoupled from nova_aim.c.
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
#include "nova_aim_ctrl.h"

/* humanizer timing + axis map (integers, no FP) */
#define __NA_REACT_MS_LO    120
#define __NA_REACT_MS_HI    270
#define __NA_YAW_AXIS       2
#define __NA_PITCH_AXIS     1
/* lock PID constants */
#define __NA_LOCK_DOTS        3       /* target residual (screen dots) */
#define __NA_LOCK_KP          16384   /* 0.25 Q16 */
#define __NA_LOCK_KI          2048    /* 0.03125 Q16 */
#define __NA_LOCK_GAIN_MIN    16384   /* 0.25 Q16 */
#define __NA_LOCK_GAIN_MAX    262144  /* 4.00 Q16 */
#define __NA_LOCK_SLOTS       64
#define __NA_LOCK_MANUAL_Q    (327680) /* 5.0 deg Q16: > = player flick, rebase */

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

/* recoil curve descriptor (INTERNAL struct, Q16 s32 coefficients) */
struct __aux_curve {
    u32   weapon_id;
    s32   a, b;
    s32   c, w, p;
    s32   k_up, k_side;
    int   shots_max;
};

/* state owned by nova_aim.c */
extern s32 __aux_rate_x, __aux_rate_y, __aux_rate_z;
extern u32 __aux_seq;
extern s32 __aux_tgt_yaw, __aux_tgt_pitch;
extern u32 __aux_tgt_valid;
extern u32 __aux_hit_ok;
extern unsigned long __aux_react_at;
extern s32 __aux_cur_yaw, __aux_cur_pitch;
extern s32 __aux_aim_t;
extern s32 __aux_prof_ease, __aux_prof_step;
extern s32 __aux_prof_hit;
extern u32 __aux_prof_react;
extern struct __aux_curve __aux_auto_curve;
extern u32 __aux_auto_curve_ok;
extern u32 __aux_auto_wpn_sig;
extern s32 __aux_gyro_gain_q;
extern struct nova_aim_offsets __aux_off;

static const struct __aux_curve __aux_curves[] = {
    /* a=0.12 b=0.0008 c=0.35 w=0.7 p=0 k_up=0.8 k_side=0.8 */
    { 0, 7864, 52, 22938, 45875, 0, 52429, 52429, 30 }, /* M416 placeholder */
    /* a=0.22 b=0.0015 c=0.55 w=0.9 p=0 k_up=0.8 k_side=0.8 */
    { 1, 14418, 98, 36045, 58982, 0, 52429, 52429, 30 }, /* AKM  placeholder */
    { 2, 6554, 39, 16384, 39322, 0, 52429, 52429, 30 }, /* 5.56      */
    { 3, 13107, 79, 32768, 52429, 0, 52429, 52429, 35 }, /* 7.62     */
    { 4, 4588, 26, 13107, 32768, 0, 52429, 52429, 40 }, /* SMG */
    { 5, 19661, 131, 49152, 65536, 0, 52429, 52429, 10 }, /*  /   */
    { 6, 26214, 196, 58982, 65536, 0, 52429, 52429, 8 },  /*    */
};
const struct __aux_curve *__aux_curve_get(u32 id)
{
    int i;
    for (i = 0; i < (int)(sizeof(__aux_curves) / sizeof(__aux_curves[0])); i++)
        if (__aux_curves[i].weapon_id == id)
            return &__aux_curves[i];
    return &__aux_curves[0];
}
static void __aux_recoil_step(const struct __aux_curve *r, int n,
                             s32 *dy, s32 *dx)
{
    s32 k = (s32)((n < 1) ? 1 : (n > r->shots_max ? r->shots_max : n)) << 16;
    *dy = __aux_mul(r->a, k) + __aux_mul(__aux_mul(r->b, k), k);
    *dx = __aux_mul(r->c, __aux_sin(__aux_mul(r->w, k) + r->p));
}
void __aux_recoil_comp(const struct __aux_curve *r, int shot,
                             s32 *d_pitch, s32 *d_yaw)
{
    s32 dy = 0, dx = 0;
    __aux_recoil_step(r, shot < 1 ? 1 : shot, &dy, &dx);
    *d_pitch = -__aux_mul(dy, r->k_up);   /* sign_pitch=+1,     */
    *d_yaw   = -__aux_mul(dx, r->k_side);
}

/*      (        /           ) */
extern void __aux_name_utf16(u64 strptr, char *out, int cap);
extern int __aux_weapon_is_sniper(const char *w);
extern int __aux_weapon_is_shotgun(const char *w);

/*                 :   /  /  /       ,
 *                 .       Q16   . */
s32 __aux_att_recoil_scale(void)
{
    u64 arr, cnt_addr;
    u32 cnt, i;
    s32 scale = __NA_Q_ONE;   /* 1.0   ,         0.04..0.09 */
    if (!__aux_off.LocalAttachList || !__aux_off.LocalAttachCount)
        return scale;
    arr = __aux_off.LocalAttachList;
    cnt_addr = __aux_off.LocalAttachCount;
    cnt = __aux_rd32((unsigned long)cnt_addr);
    if (!arr || !cnt || cnt > 16)
        return scale;
    for (i = 0; i < cnt; i++) {
        u64 ap = __aux_rd64((unsigned long)(arr + (u64)i * 8));
        char nm[32];
        u64 np;
        int k;
        if (!ap) continue;
        np = __aux_rd64((unsigned long)(ap + __aux_off.LocalAttachList));
        /*      :         ,      ,      */
        if (!np) np = ap;
        nm[0] = 0;
        for (k = 0; k < 30; k++) {
            u8 ch = (u8)__aux_rd32((unsigned long)(np + k));
            if (!ch) break;
            nm[k] = (char)ch;
        }
        nm[k] = 0;
        {
            char a[32];
            __aux_ascii_fold(nm, a, sizeof(a));
            if (__aux_cstr_has(a, "COMP") || __aux_cstr_has(a, "SUPP") ||
                __aux_cstr_has(a, "GRIP") || __aux_cstr_has(a, "STOCK") ||
                __aux_cstr_has(a, "MUZZLE") || __aux_cstr_has(a, "VERT") ||
                __aux_cstr_has(a, "ANGLED") || __aux_cstr_has(a, "HALF") ||
                __aux_cstr_has(a, "TACTICAL")) {
                s32 step = __aux_cstr_has(a, "COMP") ? 5898 : 3932; /* 0.09 / 0.06 */
                scale -= step;
            }
        }
    }
    if (scale < 39322) scale = 39322; /*    0.60,              */
    return scale;
}
void __aux_auto_select_curve(const char *w)
{
    u32 id;
    s32 scale;
    struct __aux_curve c;
    if (!w || !w[0]) {
        __aux_auto_curve_ok = 0;
        return;
    }
    if (__aux_weapon_is_shotgun(w))      id = 6;
    else if (__aux_weapon_is_sniper(w))  id = 5;
    else if (__aux_cstr_has(w, "SMG") || __aux_cstr_has(w, "MP5") ||
             __aux_cstr_has(w, "UMP") || __aux_cstr_has(w, "Vector") ||
             __aux_cstr_has(w, "P90"))   id = 4;
    else if (__aux_cstr_has(w, "AK") || __aux_cstr_has(w, "7.62") ||
             __aux_cstr_has(w, "Groza") || __aux_cstr_has(w, "M762"))
                                        id = 3;
    else if (__aux_cstr_has(w, "M416") || __aux_cstr_has(w, "556") ||
             __aux_cstr_has(w, "5.56") || __aux_cstr_has(w, "SCAR") ||
             __aux_cstr_has(w, "QBZ"))   id = 2;
    else                                id = (__aux_hash_str(w) % 5);
    c = *__aux_curve_get(id);
    scale = __aux_att_recoil_scale();
    /*          ,           */
    c.a = __aux_mul(c.a, scale);
    c.b = __aux_mul(c.b, scale);
    c.c = __aux_mul(c.c, scale);
    c.k_up   = __aux_mul(c.k_up, scale);
    c.k_side = __aux_mul(c.k_side, scale);
    __aux_auto_curve = c;
    __aux_auto_curve_ok = 1;
}

/* ==================================================================
 * Auto weapon+attachment recoil lock (Dad 2026-12-27 m01265):
 * "every weapon converges to one point (<=3 dots) regardless of recoil"
 * Closed-loop on the REAL camera rotation (UE4 FCameraCacheEntry):
 *   +0..+8  FVector Location, +12 TimeStamp, +16 Pitch, +20 Yaw, +24 Roll
 * read via kernel access_process_vm (__aux_rm), zero game-memory decrypt.
 * PI controller drives the residual angle back to <= 3 screen dots,
 * with per-weapon learned gain so every gun converges to the same point.
 * ================================================================== */
#define __NA_LOCK_DOTS        3       /* target residual (screen dots) */
#define __NA_LOCK_KP          16384   /* 0.25 Q16 */
#define __NA_LOCK_KI          2048    /* 0.03125 Q16 */
#define __NA_LOCK_GAIN_MIN    16384   /* 0.25 Q16 */
#define __NA_LOCK_GAIN_MAX    262144  /* 4.00 Q16 */
#define __NA_LOCK_SLOTS       64
#define __NA_LOCK_MANUAL_Q    (327680) /* 5.0 deg Q16: > = player flick, rebase */

static s32  __aux_lock_base_p, __aux_lock_base_y;
u32  __aux_lock_has_base;
s32  __aux_lock_int_p, __aux_lock_int_y;
static s32  __aux_lock_gain = 65536;   /* 1.0 Q16 */
static u32  __aux_lock_wpn_sig;
static s32  __aux_lock_gains[__NA_LOCK_SLOTS];
static u32  __aux_lock_learned[__NA_LOCK_SLOTS];
u64  __aux_lock_cam_addr;
u32  __aux_lock_idle;

/* tolerance in Q16 degrees = 3 screen dots at current horizontal FOV */
static s32 __aux_lock_tol(void)
{
    s32 hfov = __aux_f2q(__aux_ldf(&__aux_off.hfov_deg));
    u32 w = __aux_off.screen_w ? __aux_off.screen_w : 1272u;
    s32 t;
    if (hfov <= 0 || hfov > (90 << 16))
        hfov = 90 << 16;              /* 90 deg fallback */
    t = (__NA_LOCK_DOTS * hfov) / (s32)w;
    if (t < 4096) t = 4096;           /* >= 0.0625 deg */
    if (t > 65536) t = 65536;
    return t;
}

static int __aux_lock_cam_rot(s32 *pitch, s32 *yaw)
{
    u64 cam = READ_ONCE(__aux_lock_cam_addr);
    if (!cam || !__aux_off.CameraCachePrivate)
        return 0;
    *pitch = __aux_f2q(__aux_rdf((unsigned long)(cam + 16)));
    *yaw   = __aux_f2q(__aux_rdf((unsigned long)(cam + 20)));
    return 1;
}

static void __aux_lock_reset(u32 sig)
{
    __aux_lock_has_base = 0;
    __aux_lock_int_p = 0;
    __aux_lock_int_y = 0;
    __aux_lock_idle = 0;
    if (sig && sig != __aux_lock_wpn_sig) {
        u32 slot = sig & (__NA_LOCK_SLOTS - 1);
        if (__aux_lock_learned[slot])
            __aux_lock_gain = __aux_lock_gains[slot];
        else
            __aux_lock_gain = 65536;
        __aux_lock_wpn_sig = sig;
    }
}

/* feed-forward curve scaled by learned gain + PI closed-loop correction.
 * rp/ry are Q16 degrees, same unit as __aux_recoil_comp output. */
void __aux_lock_apply(const struct __aux_curve *curve, s32 *rp, s32 *ry)
{
    s32 cp, cy, ep, ey, tol, ip_max, ff_p = 0, ff_y = 0;
    u32 sig = __aux_auto_wpn_sig ? __aux_auto_wpn_sig
            : (__aux_hash_str(__aux_auto_curve_ok ? "AUTO" : "BASE") ^
               __aux_att_recoil_scale());
    if (!__aux_lock_cam_rot(&cp, &cy)) {
        __aux_lock_has_base = 0;
        return;
    }
    tol = __aux_lock_tol();
    ip_max = tol * 8;
    /* player deliberately flicked / switched weapon -> rebase, no fight */
    if (!__aux_lock_has_base || __aux_lock_wpn_sig != sig) {
        __aux_lock_reset(sig);
        __aux_lock_base_p = cp;
        __aux_lock_base_y = cy;
        __aux_lock_has_base = 1;
        return;
    }
    ep = cp - __aux_lock_base_p;
    ey = cy - __aux_lock_base_y;
    if (ep > __NA_LOCK_MANUAL_Q || ep < -__NA_LOCK_MANUAL_Q ||
        ey > __NA_LOCK_MANUAL_Q || ey < -__NA_LOCK_MANUAL_Q) {
        __aux_lock_reset(sig);
        __aux_lock_base_p = cp;
        __aux_lock_base_y = cy;
        __aux_lock_has_base = 1;
        return;
    }
    /* idle detection: camera steady for 8 ticks -> release, store gain */
    if (ep > -tol && ep < tol && ey > -tol && ey < tol) {
        if (++__aux_lock_idle >= 8) {
            u32 slot = __aux_lock_wpn_sig & (__NA_LOCK_SLOTS - 1);
            __aux_lock_gains[slot] = __aux_lock_gain;
            __aux_lock_learned[slot] = 1;
            __aux_lock_reset(0);
            return;
        }
    } else {
        __aux_lock_idle = 0;
    }
    /* anti-windup integral */
    __aux_lock_int_p += ep;
    __aux_lock_int_y += ey;
    if (__aux_lock_int_p > ip_max) __aux_lock_int_p = ip_max;
    if (__aux_lock_int_p < -ip_max) __aux_lock_int_p = -ip_max;
    if (__aux_lock_int_y > ip_max) __aux_lock_int_y = ip_max;
    if (__aux_lock_int_y < -ip_max) __aux_lock_int_y = -ip_max;

    /* learn gain from real recoil magnitude: strong recoil -> more feed-forward */
    if (ep > tol) {
        __aux_lock_gain += __aux_mul(ep, 4096);
    } else if (ep < -tol) {
        __aux_lock_gain -= __aux_mul(-ep, 4096);
    }
    if (__aux_lock_gain < __NA_LOCK_GAIN_MIN) __aux_lock_gain = __NA_LOCK_GAIN_MIN;
    if (__aux_lock_gain > __NA_LOCK_GAIN_MAX) __aux_lock_gain = __NA_LOCK_GAIN_MAX;

    __aux_recoil_comp(curve, 1, &ff_p, &ff_y);
    *rp = __aux_mul(ff_p, __aux_lock_gain)
          - __aux_mul(ep, __NA_LOCK_KP)
          - __aux_mul(__aux_lock_int_p, __NA_LOCK_KI);
    *ry = __aux_mul(ff_y, __aux_lock_gain)
          - __aux_mul(ey, __NA_LOCK_KP)
          - __aux_mul(__aux_lock_int_y, __NA_LOCK_KI);
}

/*       :                    (   , 0.15..0.85 Q16) */
void __aux_gyro_adapt(s32 err_yaw, s32 err_pitch)
{
    s32 e = err_yaw < 0 ? -err_yaw : err_yaw;
    s32 p = err_pitch < 0 ? -err_pitch : err_pitch;
    s32 gain = __aux_gyro_gain_q;
    if (!__cfg_get_val || !__cfg_get_val(__NC_GYRO_ADAPT))
        return;
    if (e + p > __NA_Q_ONE / 4)       /*     ->      */
        gain += 655;                 /* +0.01 Q16 / tick */
    else if (e + p < __NA_Q_ONE / 40) /*    ->        */
        gain -= 328;
    if (gain < 9830) gain = 9830;     /* 0.15 */
    if (gain > 55706) gain = 55706;   /* 0.85 */
    __aux_gyro_gain_q = gain;
}

/* ------------------------------------------------------------------ */
/* Humanizer (Q16 degrees / seconds)                                   */
/* ------------------------------------------------------------------ */
void __aux_new_target(s32 yaw, s32 pitch)
{
    s32 hr = __aux_prof_hit +
             __aux_mul(__NA_HIT_HI_Q - __aux_prof_hit, __aux_randf());
    u32 ms = __aux_prof_react +
             (u32)(((u64)__aux_randf() * 60u) >> 16);
    {
        s32 mode = (__cfg_get_val && __NA_SOFTLK_EN)
                   ? __cfg_get_val(__NC_SOFTLK) : 0;
        if (__cfg_get_val && __cfg_get_val(__NC_HUMANHAND)) {
            s32 hfov = __aux_f2q(__aux_ldf(&__aux_off.hfov_deg));
            mode = (hfov > 0 && hfov < (70 << 16)) ? 2 : 3; /* ADS: steady, hip: human hand */
        }
        if (mode == 1) {
            hr = 42598 + __aux_mul(22938, __aux_randf()); /* 0.65..1.00 */
            ms += 40;
        } else if (mode >= 2) {
            hr = 55706 + __aux_mul(9830, __aux_randf());  /* 0.85..1.00 */
            ms += 80;
        }
    }
    __aux_tgt_yaw = yaw;
    __aux_tgt_pitch = pitch;
    __aux_hit_ok = (__aux_randf() < hr) ? 1u : 0u;
    __aux_react_at = jiffies + msecs_to_jiffies(ms);
    __aux_tgt_valid = 1;
}
void __aux_human_update(s32 yaw_err, s32 pitch_err,
                              s32 *out_yaw, s32 *out_pitch)
{
    s32 dyaw, dpit, e, shake, sy, sp;
    *out_yaw = 0; *out_pitch = 0;
    if (!__aux_tgt_valid || !__aux_hit_ok) return;
    if (time_before(jiffies, __aux_react_at)) return;
    dyaw = __aux_clamp(__aux_norm180(yaw_err), -__aux_prof_step, __aux_prof_step);
    dpit = __aux_clamp(__aux_norm180(pitch_err), -__aux_prof_step, __aux_prof_step);
    e = __NA_Q_ONE - __aux_exp_neg(__aux_mul(__aux_prof_ease, __NA_DT_Q));
    sy = __aux_mul(dyaw, e); sp = __aux_mul(dpit, e);
    shake = 0;
    {
        s32 mode = (__cfg_get_val && __NA_SOFTLK_EN)
                   ? __cfg_get_val(__NC_SOFTLK) : 0;
        if (__cfg_get_val && __cfg_get_val(__NC_HUMANHAND)) {
            s32 hfov = __aux_f2q(__aux_ldf(&__aux_off.hfov_deg));
            mode = (hfov > 0 && hfov < (70 << 16)) ? 2 : 3; /* ADS: steady, hip: human hand */
        }
        if (mode == 0) {
            /* fast / default: mild humanization */
            e = __aux_mul(e, 22938);                /* 0.35 Q16 */
            if (__aux_prof_step > 26214) {          /* 0.40 Q16 */
                dyaw = __aux_clamp(dyaw, -__aux_mul(__aux_prof_step, 26214),
                                        __aux_mul(__aux_prof_step, 26214));
                dpit = __aux_clamp(dpit, -__aux_mul(__aux_prof_step, 26214),
                                        __aux_mul(__aux_prof_step, 26214));
            }
            sy = __aux_mul(dyaw, e); sp = __aux_mul(dpit, e);
            __aux_aim_t += __NA_DT_Q;
            shake = __aux_mul(__aux_sin(__aux_mul(__aux_aim_t, __NA_SHAKE_FQ_Q)),
                             __NA_SHAKE_AMP_Q)
                  + __aux_mul(__aux_randf() - __NA_Q_HALF, __NA_SHAKE_NOISE_Q);
        } else if (mode == 1) {
            /* soft lock: slow glide, tight final tracking, minimal jitter */
            s32 cap = __aux_mul(__aux_prof_step, 19661); /* 0.30 step */
            dyaw = __aux_clamp(dyaw, -cap, cap);
            dpit = __aux_clamp(dpit, -cap, cap);
            sy = __aux_mul(dyaw, 13107);               /* 0.20 ease */
            sp = __aux_mul(dpit, 13107);
            /* settle boost when already close: accurate, no overshoot */
            if (yaw_err < 6554 && yaw_err > -6554 &&
                pitch_err < 6554 && pitch_err > -6554) {
                sy = __aux_mul(__aux_norm180(yaw_err), 16384);   /* 0.25 */
                sp = __aux_mul(__aux_norm180(pitch_err), 16384);
            }
            shake = __aux_mul(__aux_randf() - __NA_Q_HALF, 1311); /* 0.02 deg */
        } else if (mode == 3) {
            /* human hand: slow curved glide, human reaction + micro-tremor,
             * tightens when close so it tracks accurately without snapping */
            s32 cap = __aux_mul(__aux_prof_step, 22938); /* 0.35 step */
            dyaw = __aux_clamp(dyaw, -cap, cap);
            dpit = __aux_clamp(dpit, -cap, cap);
            sy = __aux_mul(dyaw, 16384);                /* 0.25 ease */
            sp = __aux_mul(dpit, 16384);
            if (yaw_err < 9830 && yaw_err > -9830 &&
                pitch_err < 9830 && pitch_err > -9830) {
                sy = __aux_mul(__aux_norm180(yaw_err), 19661); /* 0.30 hold */
                sp = __aux_mul(__aux_norm180(pitch_err), 19661);
            }
            __aux_aim_t += __NA_DT_Q;
            shake = __aux_mul(__aux_sin(__aux_mul(__aux_aim_t, __NA_SHAKE_FQ_Q)),
                             4588)                    /* 0.07 deg slow sway */
                  + __aux_mul(__aux_randf() - __NA_Q_HALF, 2621); /* 0.04 deg tremor */
        } else {
            /* steady lock: even slower, near-zero jitter, dead-on hold */
            s32 cap = __aux_mul(__aux_prof_step, 13107);  /* 0.20 step */
            dyaw = __aux_clamp(dyaw, -cap, cap);
            dpit = __aux_clamp(dpit, -cap, cap);
            sy = __aux_mul(dyaw, 9830);                  /* 0.15 ease */
            sp = __aux_mul(dpit, 9830);
            if (yaw_err < 6554 && yaw_err > -6554 &&
                pitch_err < 6554 && pitch_err > -6554) {
                sy = __aux_mul(__aux_norm180(yaw_err), 19661);   /* 0.30 */
                sp = __aux_mul(__aux_norm180(pitch_err), 19661);
            }
            shake = __aux_mul(__aux_randf() - __NA_Q_HALF, 655);  /* 0.01 deg */
        }
    }
    sy += shake; sp += __aux_mul(shake, __NA_SHAKE_PITCH_Q);
    __aux_cur_yaw   = __aux_norm180(__aux_cur_yaw + sy);
    __aux_cur_pitch = __aux_norm180(__aux_cur_pitch + sp);
    *out_yaw = sy; *out_pitch = sp;
}

/* ------------------------------------------------------------------ */
/* angle delta -> angular rate -> axis map -> snapshot (Q16 rad/s)      */
/* ------------------------------------------------------------------ */
void __aux_emit(s32 yaw_deg, s32 pitch_deg)
{
    s32 yr, pr, out[3], lim = __NA_GYRO_MAX_Q;
    s32 dtc = __NA_DT_Q > __NA_DT120_Q ? __NA_DT_Q : __NA_DT120_Q;

    if (yaw_deg < __NA_EPS_Q && yaw_deg > -__NA_EPS_Q &&
        pitch_deg < __NA_EPS_Q && pitch_deg > -__NA_EPS_Q) {
        WRITE_ONCE(__aux_rate_x, (s32)0);
        WRITE_ONCE(__aux_rate_y, (s32)0);
        WRITE_ONCE(__aux_rate_z, (s32)0);
        WRITE_ONCE(__aux_seq, __aux_seq + 1);
        return;
    }
    yr = __aux_div(__aux_mul(yaw_deg, __NA_RAD_Q), dtc);
    pr = __aux_div(__aux_mul(pitch_deg, __NA_RAD_Q), dtc);
    out[0] = out[1] = out[2] = 0;
    out[__NA_YAW_AXIS]   += __aux_mul(yr, __NA_SIGN_ONE_Q);
    out[__NA_PITCH_AXIS] += __aux_mul(pr, __NA_SIGN_ONE_Q);
    out[0] = __aux_clamp(out[0], -lim, lim);
    out[1] = __aux_clamp(out[1], -lim, lim);
    out[2] = __aux_clamp(out[2], -lim, lim);
    WRITE_ONCE(__aux_rate_x, out[0]);
    WRITE_ONCE(__aux_rate_y, out[1]);
    WRITE_ONCE(__aux_rate_z, out[2]);
    WRITE_ONCE(__aux_seq, __aux_seq + 1);
}



/* Auto-detect the ELF load base of a mapped shared object by walking the
 * target process's VMA list. Pure mm-list read under mmap lock: no hook, no
 * ptrace, no fd, no syscall. The lowest vm_start of a file-backed VMA whose
 * dentry name equals `soname` is the module base (the ELF-header mapping). */
unsigned long __aux_auto_base(const char *soname)
{
    struct pid *p;
    struct task_struct *t;
    struct mm_struct *mm;
    struct vm_area_struct *vma;
    unsigned long base = 0;

    if (!__aux_pid || !soname || !soname[0])
        return 0;
    p = find_vpid(__aux_pid);
    if (!p) return 0;
    t = pid_task(p, PIDTYPE_PID);
    if (!t) return 0;
    get_task_struct(t);
    mm = get_task_mm(t);          /* pins mm even if the task is exiting */
    put_task_struct(t);
    if (!mm) return 0;

    __NA_MMAP_RDLOCK(mm);
    __NA_FOR_EACH_VMA(mm, vma) {
        struct file *f = vma->vm_file;
        const char *name;
        if (!f || !f->f_path.dentry)
            continue;
        name = f->f_path.dentry->d_name.name;
        if (name && !strcmp(name, soname)) {
            if (!base || vma->vm_start < base)
                base = vma->vm_start;
        }
    }
    __NA_MMAP_UNLOCK(mm);
    mmput(mm);
    return base;
}


/* read a 64-bit pointer / 32-bit value at a target virtual address */

/* VV-style name/weapon: read an UE4 FString (UTF-16LE) data pointer through
 * the SAME low-exposure access_process_vm path used for bones (no ptrace,
 * no fd, no syscall -> no new detection surface). Store RAW UTF-16LE bytes
 * (cap bytes = cap/2 code units); nova_draw renders ASCII via 5x7 and CJK
 * via the embedded 16x16 bitmap font. Zero detection surface: pure read. */
void __aux_name_utf16(u64 strptr, char *out, int cap)
{
    int bytes = cap;

    out[0] = 0;
    if (!strptr || cap < 2)
        return;
    if (__aux_rm((unsigned long)strptr, out, bytes) != bytes) {
        out[0] = 0;
        return;
    }
    /* ensure NUL-termination on a UTF-16 code-unit boundary */
    {
        int i;
        for (i = 0; i + 1 < bytes; i += 2)
            if (out[i] == 0 && out[i + 1] == 0) { out[i] = 0; break; }
    }
}

/* ------------------------------------------------------------------ */
/* throwable scan: GWorld->Level->Actors ->      /  /  /       */
/*     Q16       + W2S   ;    access_process_vm,    .    */
/* 4       (0)          ,    n=0,      .         */
/* ------------------------------------------------------------------ */
