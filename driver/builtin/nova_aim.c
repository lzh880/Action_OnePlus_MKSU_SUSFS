/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_aim.c - built-in aim/recoil/target helper.  [Q16.16 FIXED-POINT BUILD]
 *
 * ============================================================================
 *  WHY THIS FILE IS FULLY INTEGER (no FP registers at all)
 * ============================================================================
 *  arm64 Android GKI compiles with -mgeneral-regs-only (soft-float aapcs).
 *  ANY float/local/param/return/arith/compare/cast emits an FP instruction and
 *  the build fails with:
 *      "__aux_xxx requires 'float' type support, but ABI 'aapcs' does not
 *       support it"
 *  The original file had 82 such uses. Every numeric value is now Q16.16
 *  s32 (1.0 == 65536). IEEE754 floats read from game memory are decoded to
 *  Q16 by __aux_f2q() using pure integer bit ops; values written back into
 *  ABI float struct fields are encoded by __aux_q2f() via memcpy of raw bits.
 *  Struct field DECLARATIONS of type float remain (legal: pure memory layout,
 *  no FP opcode); only OPERATIONS on float are forbidden and are all gone.
 * ============================================================================
 *
 * THREE pure-computation features + in-kernel target acquisition:
 *   1) auto recoil  : shot index n -> reverse angular delta (a*n+b*n^2,
 *                     c*sin(w*n+p)). No target needed.
 *   2) no-target recoil: same, driven only by SET_FIRE shot_index.
 *   3) gyro aim     : target angle error comes from IN-KERNEL memory read
 *                     (find_vpid/pid_task/access_process_vm, no ptrace, no
 *                     fd, no syscall -> invisible to anticheat), not from
 *                     userspace ioctl. Humanizer + W2S + visibility.
 *
 * TARGET DATA FLOW (producer -> consumer):
 *   SET_PID + SET_OFFSET -> this driver reads game memory each ~20Hz:
 *     GWorld->PersistentLevel->Actors -> actor world pos / hp / team /
 *     visible -> W2S projection (to fb PIXELS) -> visibility colour (cover
 *     GREEN / visible RED) -> writes BACK buffer, then atomically switches
 *     the front pointer (DOUBLE BUFFER, no seqlock in the consumer).
 *   nova_draw.c (built-in, separate TU) calls the exported __aux_gt()
 *   to get the read-only FRONT snapshot and draws skeletons from it.
 *   Only visible=true (RED) targets are eligible for aim lock.
 *   bones[][] are final fb-pixel coordinates; fb size is configurable via
 *   the exported __aux_sfs() (DRM integration) or SET_FB ioctl.
 *
 * ANGULAR-RATE OUTPUT:
 *   60Hz loop: Humanizer + recoil_compensate -> angular delta -> axis map
 *   -> global snapshot {x,y,z,seq} (rad/s). A sensor-HAL overlay point
 *   consumes it (see design doc  6,    ). This driver alone does NOT make
 *   the game turn; the HAL overlay step is external and unconfirmed.
 *
 * STYLE (matches nova_draw.c / nova_bi.c built-ins):
 *   globals static +   (__aux_*); no pr_* anywhere; no MODULE_*; no module_exit;
 *   late_initcall only; misc char device /dev/nova_aim 0666.
 *
 * KERNEL PORTABILITY:
 *   - no libm: sin/exp/sqrt replaced by INTEGER fixed-point routines.
 *   - hrtimer callback only schedule_work(); all compute + memory reads in
 *     workqueue (process context, may sleep).
 *   - private xorshift32 PRNG, no get_random_*() ABI dependency.
 *   - access_process_vm explicitly redeclared (5 args) to fail loudly on
 *     prototype drift (same as nova_bi.c).
 *   - ALL offsets are PLACEHOLDER, supplied via SET_OFFSET; scanning is
 *     gated by version==NOVA_OFF_VERSION. No concrete address is fabricated.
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
#include "nova_weapon.h"
#include "nova_pick.h"
#include "nova_dec.h"


/* humanizer timing + axis map (integers, no FP) */
#define __NA_REACT_MS_LO    120
#define __NA_REACT_MS_HI    270
#define __NA_YAW_AXIS       2
#define __NA_PITCH_AXIS     1
/* __NA_YAW_SIGN / __NA_PITCH_SIGN were +1.0 in the original: the Q16
 * multiply by __NA_SIGN_ONE_Q in __aux_emit() preserves that identity. */


/* ------------------------------------------------------------------ */
/* global state -- all static +  , process independent                 */
/* ------------------------------------------------------------------ */
DEFINE_MUTEX(__aux_lk);

/* recoil curve descriptor -- INTERNAL struct (not part of any ABI), so its
 * coefficients are Q16 s32. Avoids any float field operation entirely. */
struct __aux_curve {
    u32   weapon_id;
    s32   a, b;
    s32   c, w, p;
    s32   k_up, k_side;
    int   shots_max;
};

#define __NA_HZ           60
#define __NA_SCAN_EVERY   3     /* 60Hz / 3 = 20Hz memory read, per offsets.json */

/* angular-rate snapshot (Q16 rad/s) */
s32      __aux_rate_x, __aux_rate_y, __aux_rate_z;
u32      __aux_seq;

/* aim branch state (Q16 degrees) */
s32      __aux_tgt_yaw, __aux_tgt_pitch;
u32      __aux_tgt_valid;
u32      __aux_hit_ok;
unsigned long __aux_react_at;
s32      __aux_cur_yaw, __aux_cur_pitch;
s32      __aux_aim_t;     /* Q16 seconds */
/* VV aim trigger gate (cfg __NC_AIM_TRIG = 331):
 * 0 = fire-triggered, 1 = scope-triggered (one-shot lock on ADS edge),
 * 2 = scope+fire (scope one-shot + continuous while firing). */
static u32      __aux_ads_prev;       /* previous tick ADS state */
static u32      __aux_scope_shot;     /* one-shot ADS lock still active */
static unsigned long __aux_scope_shot_until; /* expiry of one-shot window */
/*   /           (  __aux_pick_aim_target      ) */
s32      __aux_prof_ease = 786432, __aux_prof_step = 786432;
s32      __aux_prof_hit  = 26214;
u32      __aux_prof_react = 60;

/* recoil branch state */
static u32      __aux_recoil_en;
static u32      __aux_weapon_id;
static u32      __aux_use_custom;
u32      __aux_shot_index;
static u32      __aux_firing;
static unsigned long __aux_fire_seen_at;  /* last input_handler fire/touch event */
/* Pure-kernel fire/touch trigger source (nova_draw input_handler -> here).
 * No APK / ioctl: __gfx_flt reports real touch-down/up and fire hotkey. */
void __aux_set_fire(int firing)
{
    WRITE_ONCE(__aux_firing, firing ? 1u : 0u);
    __aux_fire_seen_at = jiffies;
    if (firing)
        WRITE_ONCE(__aux_shot_index, READ_ONCE(__aux_shot_index) + 1u);
}
static struct __aux_curve __aux_custom;
/*        +    +             */
u32      __aux_auto_wpn_sig;      /*   +      ,         */
static u32 __maybe_unused __aux_auto_att_n; /*        (       ) */
struct __aux_curve __aux_auto_curve; /*            */
u32      __aux_auto_curve_ok;
s32      __aux_gyro_gain_q = 26214; /*            Q16 (0.4   ) */
/* VV recoil cfg consumers (pure in-kernel input/algorithm, no game-memory decrypt). */
static u32      __aux_vv_antirec_prev;
static u32      __aux_vv_gyro_prev;
static u32      __aux_vv_mask_prev;

/* loop control */
static u32 __maybe_unused __aux_ready = 1;
static u32      __aux_aim_active;
static u32      __aux_aim_en;      /* VV-panel master switch: 1 = aim enabled */
static u32      __aux_recoil_active;
static u32      __aux_scan_cd;   /* randomised scan countdown */
static u32      __aux_disc_cd;   /* auto-discovery throttle countdown */

/* ----          (         ,    2026-12-22   ) ----
 *   :   access_process_vm      /        ,       
 *         "  20Hz +        actor"     .
 *   burst_left  :        (       )
 *   quiet_left  :        (       )
 *   actor_phase : actor     ,      (       0   ) */
static u32      __aux_burst_left;
static u32      __aux_quiet_left;
u32      __aux_actor_phase;

/* Kernel-only game-process auto discovery. task->comm is 15 chars on Android,
 * so match a prefix. Add more game comm prefixes here (no APK needed). */
const char *const __aux_game_comms[] = {
    "com.tencent.tmg",     /*      / PUBG Mobile (comm     ) */
    NULL
};
#ifndef __NA_AUTO_SO
#define __NA_AUTO_SO "libUE4.so"
#endif

/* ------------------------------------------------------------------ */
/* Game identity: task->comm is truncated to 15 chars on Android, so all
 * three tencent games share "com.tencent.tmg" and CANNOT be told apart by
 * comm. Resolve the full package name from the process VMA shebang path
 * (d_path of a mapped APK/ODEX file), then map to a stable numeric id.
 * nova_draw uses __aux_game_id() to load a per-game feature menu.
 * ------------------------------------------------------------------ */
static struct hrtimer __aux_timer;
static struct work_struct __aux_work;

/* memory-read configuration */
int      __aux_pid;
/*     offset  (   :  APK    SET_OFFSET).
 *       ,    libUE4.so            .
 * module_base   __aux_auto_base()         .
 * 2026-12-29: pure-kernel mode0/2 fire gate needs a real trigger source.
 * __aux_set_fire() (from nova_draw input_handler) is authoritative; the
 * legacy userspace SET_FIRE ioctl is gone. If no input fire event has
 * arrived for a while while the game is alive, fall back to target lock so
 * aim works even when the fire path is external. */
#ifndef __NA_FIRE_TTL_MS
#define __NA_FIRE_TTL_MS 3000u
#endif
#ifndef __NA_DFLT_SCREEN_W
/*      2026-12-23 (   Ace6T / PLR110 / wm size): 1272x2800    */
#define __NA_DFLT_SCREEN_W 1272
#endif
#ifndef __NA_DFLT_SCREEN_H
#define __NA_DFLT_SCREEN_H 2800
#endif
#ifndef __NA_DFLT_HFOV
#define __NA_DFLT_HFOV 90.0f
#endif
struct nova_aim_offsets __aux_off = {
    .version    = NOVA_OFF_VERSION,     /*      */
    .screen_w   = __NA_DFLT_SCREEN_W,
    .screen_h   = __NA_DFLT_SCREEN_H,
    .hfov_deg   = __NA_DFLT_HFOV,
    .bone_stride= 44,
    .bone_count = NOVA_BONE_MAX,
    /* 2027-01-02 和平(pubg.so)静态确认合并（相对字段偏移；GWorld/GNames/
     * ViewMatrix 是运行时绝对地址，留 0 由 APK 下发或真机动态补）。 */
    .UWorld_PersistentLevel           = 0x30,
    .ULevel_Actors                    = 0x28,
    .USceneComponent_RelativeLocation = 0x1cc,
    .AActor_bVisible                  = 0x300,
    .APawn_Health                     = 0xcb8,
    .APawn_PlayerState                = 0x848,
    .APawn_TeamID                     = 0x944,  /* 候选：邻居 TeamPlayerIDs 0x948 / bIsInWater 0xa80 */
    .APlayerState_NamePtr             = 0x5d8,
};
u32      __aux_ray_slot;
u32      __aux_ray_valid;
u32      __aux_ray_vis;
/* HOK real-visibility gate: DRM pixel scan + userspace raycast votes.
 * __aux_ray_valid carries the userspace raycast result (2/3 vote from camera
 * to head/chest/feet). __aux_drm_vis_valid carries the DRM framebuffer pixel
 * verification (game actually rendered the enemy red). Both are optional:
 * when neither is configured, __aux_off.AActor_bVisible remains authoritative.
 * A target is aim-eligible ONLY when its FB box is painted VISIBLE_RED
 * (cfg135), which is the exact "game showed him on screen" condition. */
#define __NA_DRM_VIS_MAX  NOVA_TARGET_MAX
u32      __aux_drm_vis_valid;
u32      __aux_drm_vis_n;
u8       __aux_drm_vis_px[__NA_DRM_VIS_MAX];

/* ----      (cfg86):               ,         ----
 *      /                read/     watching;   
 *       __aux_scan_targets               ,    ,   . */
static u32      __aux_patrol_ticks;
static u32      __aux_patrol_flags;   /* bit0=     , bit1=      */
u32             __aux_patrol_alert;   /*   nova_draw      */
static unsigned long __aux_patrol_last;

/* ----           (    /    /     ) ---- */
int __aux_cstr_has(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) return 0;
    while (*hay) {
        const char *a = hay, *b = needle;
        while (*a && *b) {
            int x = (int)(u8)*a, y = (int)(u8)*b;
            if (x >= 'A' && x <= 'Z') x += 32;
            if (y >= 'A' && y <= 'Z') y += 32;
            if (x != y) break;
            a++; b++;
        }
        if (!*b) return 1;
        hay++;
    }
    return 0;
}
/*   UTF-16LE      ASCII       (     name/weapon   ) */
void __aux_ascii_fold(const char *utf16, char *out, int cap)
{
    int i, o = 0;
    if (!utf16 || cap < 2) { if (cap) out[0] = 0; return; }
    for (i = 0; i + 1 < cap - 1 && o < cap - 1; i += 2) {
        u8 c = (u8)utf16[i];
        if (utf16[i + 1]) break;
        if (!c) break;
        if (c >= 'A' && c <= 'Z') c += 32;
        out[o++] = (char)c;
    }
    out[o] = 0;
}
/* DRM integration / SET_FB: publish fb pixel dimensions used by W2S. */
void __aux_sfs(u32 w, u32 h)
{
    if (w && h) {
        WRITE_ONCE(__aux_fb_w, w);
        WRITE_ONCE(__aux_fb_h, h);
    }
}
/*      :      +     ,  nova_inject          .
 *    __aux_*   ,kallsyms    nova/cheat   . */
void __aux_gr(s32 *x, s32 *y, s32 *z)
{
    if (x) *x = READ_ONCE(__aux_rate_x);
    if (y) *y = READ_ONCE(__aux_rate_y);
    if (z) *z = READ_ONCE(__aux_rate_z);
}
u32 __aux_gf(void)
{
    return READ_ONCE(__aux_firing);
}
/*             (  __aux_tick          ):
 *         0,       __aux_pid      0.
 *   nova_draw   HUD     /    .      ,   cheat   . */
int __aux_game_alive(void)
{
    return READ_ONCE(__aux_pid) > 0;
}
/* VV-style panel master switches. Weak-callable from nova_draw.c. */
void __aux_set_aim_en(int enable)
{
    WRITE_ONCE(__aux_aim_en, enable ? 1u : 0u);
}
void __aux_set_recoil_en(int enable)
{
    WRITE_ONCE(__aux_recoil_en, enable ? 1u : 0u);
    if (!enable)
        WRITE_ONCE(__aux_firing, 0);
}
static void __aux_clear(void);   /* fwd decl:      , lifecycle reset   */
/* explicit prototype: v6.12 five-arg form, drift -> build failure */
extern int access_process_vm(struct task_struct *tsk, unsigned long addr,
                             void *buf, int len, unsigned int gup_flags);


/* ------------------------------------------------------------------ */
/* recoil curve table -- PLACEHOLDER coefficients now Q16 integers      */
/* ------------------------------------------------------------------ */
/*          (Q16       ,        ):
 *      hash ->   ;             /    ,        . */

/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* 60Hz compute tick -- workqueue (process context)                      */
/* ------------------------------------------------------------------ */
static void __aux_tick(void)
{
    const struct __aux_curve *c;
    s32 ay = 0, ap = 0, ry = 0, rp = 0;

    /* game lifecycle:            ,  pid/base     
     * autodiscover            (       /       ). */
    if (READ_ONCE(__aux_pid)) {
        struct pid *p;
        struct task_struct *t;
        int alive;
        rcu_read_lock();
        p = find_vpid(READ_ONCE(__aux_pid));
        t = p ? pid_task(p, PIDTYPE_PID) : NULL;
        alive = (t != NULL);
        rcu_read_unlock();
        if (!alive) {
            WRITE_ONCE(__aux_pid, 0);
            WRITE_ONCE(__aux_off.module_base, 0);
            WRITE_ONCE(__aux_curgame, __NA_GAME_NONE);
            __aux_clear();
        }
    }

    /* zero-APK auto discovery: keep trying until pid + base are bound. */
    if (!READ_ONCE(__aux_pid) || !READ_ONCE(__aux_off.module_base)) {
        if (__aux_disc_cd == 0) {
            __aux_autodiscover();
            __aux_disc_cd = 20;        /* ~300ms between attempts */
        } else {
            __aux_disc_cd--;
        }
    }
    /*         :               /  /     */
    if (READ_ONCE(__aux_pid))
        __cfg_auto_init();
    /*        /          humanizer (        ) */
    {
        s32 hfov = __aux_f2q(__aux_ldf(&__aux_off.hfov_deg));
        struct nova_aim_profile *p =
            __cfg_aim_prof(hfov > 0 && hfov < (70 << 16) ? 1 : 0);
        __aux_prof_ease = p->ease_k;
        __aux_prof_step = p->max_step;
        __aux_prof_hit  = p->hit_lo;
        __aux_prof_react = p->react_ms > 0 ? (u32)p->react_ms : 60u;
    }

    /*        (cfg86):                   ,
     *         (  /  )     ;         /      . */
    if (__cfg_get_val(__NC_PATROL)) {
        unsigned long now = jiffies;
        if (__aux_patrol_last) {
            unsigned long dt = now - __aux_patrol_last;
            if (dt <= 1) {
                __aux_patrol_flags |= 1u;
                __aux_patrol_ticks++;
            } else if (dt > HZ) {
                __aux_patrol_flags |= 2u;
                __aux_patrol_ticks++;
            } else {
                __aux_patrol_ticks = 0;
                __aux_patrol_flags = 0;
            }
            WRITE_ONCE(__aux_patrol_alert,
                       (__aux_patrol_ticks >= 6 && __aux_patrol_flags) ? 1u : 0u);
        }
        __aux_patrol_last = now;
    } else {
        WRITE_ONCE(__aux_patrol_alert, 0);
        __aux_patrol_last = 0;
        __aux_patrol_ticks = 0;
        __aux_patrol_flags = 0;
    }

    /*   -    :      20Hz,        burst(     )  
     * quiet(     ),                  .      
     * scan_cd   ,          ;       ,   /ESP    . */
    if (__aux_quiet_left) {
        __aux_quiet_left--;
    } else if (__aux_scan_cd == 0 || __aux_burst_left) {
        /* burst     scan_cd    ,        ,       */
        if (__aux_burst_left)
            __aux_burst_left--;
        __aux_scan_targets();
        __aux_pick_aim_target();
        __aux_scan_cd = (__NA_SCAN_EVERY - 1) + (__aux_rand() % 3); /* 2..4 tick    */
        /*     ,         :
         *   ~1/8    quiet 1..3   (    )
         *   ~1/6    burst 1..2   (     ) */
        if ((__aux_rand() & 0x7) == 0)
            __aux_quiet_left = 1 + (__aux_rand() % 3);
        else if ((__aux_rand() % 6) == 0)
            __aux_burst_left = 1 + (__aux_rand() % 2);
    } else {
        __aux_scan_cd--;
    }
    __aux_moba_vel_tick();     /* MOBA          (        ) */
    __aux_hok_auto_tap();      /* v15 HOK touch: auto smite / ult-execute    */
    __dec_tick();              /* PUBG local decrypt engine: state + decode  */
    /* VV trigger gate: aim output runs ONLY when the selected trigger is active.
     * mode 0 = fire held (default, backwards compatible with old cfg);
     * mode 1 = scope edge -> one-shot lock toward target inside aim circle;
     * mode 2 = scope edge one-shot OR fire held (continuous aim). */
    {
        s32 trig = __cfg_get_val ? __cfg_get_val(__NC_AIM_TRIG) : 0;
        s32 hfov = __aux_f2q(__aux_ldf(&__aux_off.hfov_deg));
        u32 ads = (hfov > 0 && hfov < (70 << 16)) ? 1u : 0u;
        u32 fire = READ_ONCE(__aux_firing) ? 1u : 0u;
        u32 aim_gate = 0;
        /* If the input_handler is absent on this device (external fire path),
         * mode0/mode2 must not be permanently dead. Only fall back when no
         * fire event has EVER been seen; once __gfx_flt is active, fire is
         * authoritative and release must stop the aim. */
        if (!__aux_fire_seen_at &&
            time_after(jiffies, msecs_to_jiffies(__NA_FIRE_TTL_MS)))
            fire = 1u;
        if (trig == 1) {
            if (ads && !__aux_ads_prev) {
                __aux_scope_shot = 1;
                __aux_scope_shot_until = jiffies + msecs_to_jiffies(600);
                /* force a fresh target scan at the ADS edge */
                __aux_scan_cd = 0;
            }
            if (!ads) __aux_scope_shot = 0;
            aim_gate = __aux_scope_shot && time_before(jiffies, __aux_scope_shot_until);
            if (!aim_gate) __aux_scope_shot = 0;
        } else if (trig == 2) {
            if (ads && !__aux_ads_prev) {
                __aux_scope_shot = 1;
                __aux_scope_shot_until = jiffies + msecs_to_jiffies(600);
                __aux_scan_cd = 0;
            }
            if (!ads) __aux_scope_shot = 0;
            aim_gate = fire ||
                       (__aux_scope_shot && time_before(jiffies, __aux_scope_shot_until));
            if (!aim_gate) __aux_scope_shot = 0;
        } else {
            aim_gate = fire;
        }
        __aux_ads_prev = ads;
        if (__aux_aim_en && aim_gate && __aux_tgt_valid) {
            __aux_human_update(__aux_tgt_yaw - __aux_cur_yaw,
                              __aux_tgt_pitch - __aux_cur_pitch, &ay, &ap);
        }
        WRITE_ONCE(__aux_aim_active,
                   (__aux_aim_en && aim_gate && __aux_tgt_valid && __aux_hit_ok)
                   ? 1u : 0u);
    }

    /*       +  :      /               */
    if (__cfg_get_val && __cfg_get_val(__NC_AWEAPON)) {
        char lw[24];
        u32 sig;
        __aux_local_weapon(lw, sizeof(lw));
        sig = __aux_hash_str(lw) ^ (__aux_att_recoil_scale() << 16);
        if (sig != __aux_auto_wpn_sig) {
            __aux_auto_wpn_sig = sig;
            __aux_auto_select_curve(lw);
        }
    }
    /* VV recoil consumers: 13 main + 236 antirec + 185 power + 124 gyro
     * + 174 adapt + 196 speed + 197 step + 123 gyro assist.
     * All in-kernel input/algorithm params, zero game-memory decrypt. */
    if (__cfg_get_val && (__cfg_get_val(__NC_REC) || __cfg_get_val(236))) {
        u32 v_antirec = (u32)__cfg_get_val(236);   /* home_antirec     */
        u32 v_gyro    = (u32)__cfg_get_val(124);   /* ordinary_gyro_recoil       */
        u32 v_adapt   = (u32)__cfg_get_val(174);   /* bow_adapt_gain       */
        u32 v_pow     = (u32)__cfg_get_val(185);   /* bow_gain      */
        u32 v_spd     = (u32)__cfg_get_val(196);   /* bow_speed    */
        u32 v_step    = (u32)__cfg_get_val(197);   /* bow_step    */
        u32 v_gyro_en = (u32)__cfg_get_val(123);   /* ordinary_gyro_preset       */
        u32 v_mask    = (u32)__cfg_get_val(125);   /* gyro_mask        */
        u32 rec_on = __aux_recoil_en || v_antirec;
        struct __aux_curve cur;
        /*      0..100          Q16      */
        if (v_gyro  > 100u) v_gyro  = 100u;
        if (v_adapt > 100u) v_adapt = 100u;
        if (v_pow   > 100u) v_pow   = 100u;
        if (v_spd   > 100u) v_spd   = 100u;
        if (v_step  > 100u) v_step  = 100u;
        if (v_antirec != __aux_vv_antirec_prev ||
            v_gyro != __aux_vv_gyro_prev || v_mask != __aux_vv_mask_prev) {
            __aux_vv_antirec_prev = v_antirec;
            __aux_vv_gyro_prev = v_gyro;
            __aux_vv_mask_prev = v_mask;
            /* 0 =         0.4 Q16 >0 = 0..100     0.15..0.85 Q16 */
            __aux_gyro_gain_q = v_gyro
                ? (9830 + (s32)((v_gyro * 45706u) / 100u)) : 26214;
        }
        if (v_mask)
            __aux_gyro_adapt(ay, ap);
        if (rec_on) {
            if (__cfg_get_val(__NC_AWEAPON) && __aux_auto_curve_ok && !__aux_use_custom)
                cur = __aux_auto_curve;
            else
                cur = *(__aux_use_custom ? &__aux_custom : __aux_curve_get(__aux_weapon_id));
            if (v_pow) {
                s32 m = 32768 + (s32)((v_pow * 32768u) / 100u); /* 0.5..1.5 Q16 */
                cur.a = __aux_mul(cur.a, m);
                cur.b = __aux_mul(cur.b, m);
                cur.c = __aux_mul(cur.c, m);
            }
            if (__cfg_get_val && __cfg_get_val(__NC_AWEAPON))
                __aux_lock_apply(&cur, &rp, &ry);  /* auto weapon+attachment closed-loop lock <=3 dots */
            else
                __aux_recoil_comp(&cur, (int)__aux_shot_index, &rp, &ry);
            if (v_spd || v_step) {
                s32 m = __NA_Q_ONE;
                if (v_spd)  m = __aux_mul(m, 32768 + (s32)((v_spd  * 32768u) / 100u));
                if (v_step) m = __aux_mul(m, 32768 + (s32)((v_step * 32768u) / 100u));
                rp = __aux_mul(rp, m);
                ry = __aux_mul(ry, m);
            }
        }
        if (v_gyro_en || v_adapt || (__cfg_get_val && __cfg_get_val(__NC_GYRO))) {
            s32 g = __aux_gyro_gain_q;
            if (v_adapt) g = 9830 + (s32)((v_adapt * 45706u) / 100u);
            else if (__cfg_get_val && __cfg_get_val(__NC_GYRO))
                g = __aux_mul(g, __cfg_get_val(__NC_GYRO_GAIN) << 10);
            if (g > 65536) g = 65536;
            rp = __aux_mul(rp, (__NA_Q_ONE - (g >> 2)));
            ry = __aux_mul(ry, (__NA_Q_ONE - (g >> 2)));
        }
    } else if (__aux_recoil_en) {
        /*        VV             */
        if (__cfg_get_val && __cfg_get_val(__NC_AWEAPON) &&
            __aux_auto_curve_ok && !__aux_use_custom)
            c = &__aux_auto_curve;
        else
            c = __aux_use_custom ? &__aux_custom : __aux_curve_get(__aux_weapon_id);
        if (__cfg_get_val && __cfg_get_val(__NC_AWEAPON))
            __aux_lock_apply(c, &rp, &ry);
        else
            __aux_recoil_comp(c, (int)__aux_shot_index, &rp, &ry);
        if (__cfg_get_val && __cfg_get_val(__NC_GYRO)) {
            s32 g = (__cfg_get_val(__NC_GYRO_GAIN) << 10);
            if (g > 65536) g = 65536;
            __aux_gyro_adapt(ay, ap);
            g = __aux_mul(g, __aux_gyro_gain_q);
            rp = __aux_mul(rp, (__NA_Q_ONE - (g >> 2)));
            ry = __aux_mul(ry, (__NA_Q_ONE - (g >> 2)));
        }
    }
    WRITE_ONCE(__aux_recoil_active,
               __aux_recoil_en || (__cfg_get_val && __cfg_get_val(__NC_REC) &&
                                  __cfg_get_val(236)));
    /* v9 bullet tracking: per-game independent, safe-mode gated, RW transient. */
    if (__cfg_get_val && __cfg_get_val(__NC_TRK_MODE) &&
        __cfg_get_val(__NC_TRK_ENABLE) && READ_ONCE(__aux_firing) &&
        READ_ONCE(__aux_off.module_base) && READ_ONCE(__aux_off.so_crc))
        (void)__aux_trk_try(READ_ONCE(__aux_off.module_base),
                           READ_ONCE(__aux_off.so_crc),
                           READ_ONCE(__aux_curgame), 1);
    __aux_emit(ay + ry, ap + rp);
}

/*      16.67ms   :base  30%   ,          .
 *   __aux_rand()(jiffies   ),   ,   . */
static u32 __aux_next_delay_ms(void)
{
    u32 base = 1000 / __NA_HZ;      /* 16ms */
    u32 d = base / 3 + 1;           /* 5ms */
    return base - d + (__aux_rand() % (2 * d + 1));  /* 11..21ms */
}

static void __aux_work_fn(struct work_struct *w)
{
    (void)w;
    __aux_tick();
}
static enum hrtimer_restart __aux_timer_fn(struct hrtimer *t)
{
    (void)t;
    schedule_work(&__aux_work);
    hrtimer_forward_now(t, ms_to_ktime(__aux_next_delay_ms()));
    return HRTIMER_RESTART;
}

/* ------------------------------------------------------------------ */
/* misc device / ioctl                                                 */
/* ------------------------------------------------------------------ */
static void __aux_clear(void)
{
    __aux_tgt_valid = 0; __aux_hit_ok = 0; __aux_react_at = 0;
    __aux_cur_yaw = 0; __aux_cur_pitch = 0; __aux_aim_t = 0;
    __aux_recoil_en = 0; __aux_use_custom = 0; __aux_shot_index = 0; __aux_firing = 0;
    __aux_lock_has_base = 0; __aux_lock_int_p = 0; __aux_lock_int_y = 0;
    __aux_lock_cam_addr = 0; __aux_lock_idle = 0;
    __aux_ray_valid = 0; __aux_ray_vis = 0; __aux_ray_slot = 0;
    WRITE_ONCE(__aux_drm_vis_valid, 0);
    WRITE_ONCE(__aux_drm_vis_n, 0);
    memset(__aux_drm_vis_px, 0, sizeof(__aux_drm_vis_px));
    WRITE_ONCE(__aux_aim_active, 0);
    WRITE_ONCE(__aux_recoil_active, 0);
    WRITE_ONCE(__aux_rate_x, (s32)0);
    WRITE_ONCE(__aux_rate_y, (s32)0);
    WRITE_ONCE(__aux_rate_z, (s32)0);
    /* clear both buffers; publish buffer 0 as empty front */
    memset(__aux_tg_buf, 0, sizeof(__aux_tg_buf));
    memset(__aux_ws_buf, 0, sizeof(__aux_ws_buf));
    memset(__aux_mobs_buf, 0, sizeof(__aux_mobs_buf));
    memset(__aux_mate_buf, 0, sizeof(__aux_mate_buf));
    __aux_tg_n[0] = __aux_tg_n[1] = 0;
    smp_store_release(&__aux_tg_front, 0);
}

/* ------------------------------------------------------------------ */
/* init -- late_initcall, no module_exit, no MODULE_*                   */
/* ------------------------------------------------------------------ */
static int __init __aux_init(void)
{
    __aux_rand_seed((u32)jiffies);
    __aux_clear();
    INIT_WORK(&__aux_work, __aux_work_fn);
    hrtimer_init(&__aux_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    __aux_timer.function = __aux_timer_fn;
    hrtimer_start(&__aux_timer, ms_to_ktime(__aux_next_delay_ms()), HRTIMER_MODE_REL);
    return 0;
}
late_initcall(__aux_init);
