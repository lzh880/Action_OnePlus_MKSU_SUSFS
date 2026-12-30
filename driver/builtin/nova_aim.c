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
 *      "__na_xxx requires 'float' type support, but ABI 'aapcs' does not
 *       support it"
 *  The original file had 82 such uses. Every numeric value is now Q16.16
 *  s32 (1.0 == 65536). IEEE754 floats read from game memory are decoded to
 *  Q16 by __na_f2q() using pure integer bit ops; values written back into
 *  ABI float struct fields are encoded by __na_q2f() via memcpy of raw bits.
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
 *   nova_draw.c (built-in, separate TU) calls the exported __na_gt()
 *   to get the read-only FRONT snapshot and draws skeletons from it.
 *   Only visible=true (RED) targets are eligible for aim lock.
 *   bones[][] are final fb-pixel coordinates; fb size is configurable via
 *   the exported __na_sfs() (DRM integration) or SET_FB ioctl.
 *
 * ANGULAR-RATE OUTPUT:
 *   60Hz loop: Humanizer + recoil_compensate -> angular delta -> axis map
 *   -> global snapshot {x,y,z,seq} (rad/s). A sensor-HAL overlay point
 *   consumes it (see design doc  6,    ). This driver alone does NOT make
 *   the game turn; the HAL overlay step is external and unconfirmed.
 *
 * STYLE (matches nova_draw.c / nova_bi.c built-ins):
 *   globals static +   (__na_*); no pr_* anywhere; no MODULE_*; no module_exit;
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
#include "nova_target.h"
#include "nova_cfg.h"
#include "nova_track.h"
#include "nova_loot.h"
#include "nova_loot_catalog.h"
#include "nova_weapon_icons.h"

/* ------------------------------------------------------------------ */
/* Q16.16 fixed-point core. 1.0 == 65536. ALL math below is integer.   */
/* ------------------------------------------------------------------ */
#define __NA_Q_ONE       ((s32)65536)        /* 1.0  */
#define __NA_Q_HALF      ((s32)32768)        /* 0.5  */
#define __NA_Q_MAX       ((s32)0x7fffffff)
#define __NA_Q_MIN       ((s32)0x80000000u)

/* Q16 constants converted from the original float literals (integer values
 * written literally so no float token ever appears in this translation unit). */
#define __NA_DT_Q        1092    /* 1/60   = 0.0166667 */
#define __NA_RAD_Q       1144    /* 0.01745329252 rad per degree */
#define __NA_DT120_Q     546     /* 1/120  = 0.0083333 */
#define __NA_MAX_STEP_Q  786432  /* 12.0 deg */
#define __NA_EASE_K_Q    786432  /* 12.0 */
#define __NA_SHAKE_FQ_Q  411595  /* 6.28 rad/s */
#define __NA_SHAKE_AMP_Q 9830    /* 0.15 deg */
#define __NA_SHAKE_NOISE_Q 10486 /* 0.16 deg */
#define __NA_SHAKE_PITCH_Q 39322 /* 0.6 coupling */
#define __NA_HIT_LO_Q    26214   /* 0.40 */
#define __NA_HIT_HI_Q    42598   /* 0.65 */
#define __NA_SOFTLK_EN   1       /* soft lock mode: 0=fast 1=soft(slow+accurate) 2=steady */
#define __NA_GYRO_MAX_Q  570163  /* 8.7 rad/s clamp,     per device */
#define __NA_SIGN_ONE_Q  __NA_Q_ONE
#define __NA_EPS_Q       7       /* 1e-4 */
#define __NA_W_EPS_Q     65      /* 0.001 (w2s denominator guard) */
#define __NA_PI_Q        205887  /* 3.14159265 */
#define __NA_2PI_Q       411775  /* 6.28318531 */
#define __NA_HPI_Q       102944  /* 1.57079632 */
#define __NA_DEG180_Q    11796480 /* 180 deg in Q16 */
#define __NA_DEG360_Q    23592960 /* 360 deg in Q16 */
#define __NA_DEG90_Q     5898240  /* 90 deg in Q16 */

/* humanizer timing + axis map (integers, no FP) */
#define __NA_REACT_MS_LO    120
#define __NA_REACT_MS_HI    270
#define __NA_YAW_AXIS       2
#define __NA_PITCH_AXIS     1
/* __NA_YAW_SIGN / __NA_PITCH_SIGN were +1.0 in the original: the Q16
 * multiply by __NA_SIGN_ONE_Q in __na_emit() preserves that identity. */

/* Q16 multiply / divide. s64 intermediate avoids overflow. */
static inline s32 __na_mul(s32 a, s32 b)
{
    return (s32)(((s64)a * (s64)b) >> 16);
}
static inline s32 __na_div(s32 a, s32 b)
{
    if (!b)
        return 0;
    return (s32)((((s64)a) * 65536) / (s64)b);
}

/* ---- IEEE754 binary32 <-> Q16.16, PURE INTEGER (no FP register ever) ---- */
/* float bits -> Q16: value = sign * mant * 2^(exp-127-23); Q16 = value<<16. */
static s32 __na_f2q(u32 bits)
{
    u32 sign = bits >> 31;
    s32 e = (s32)((bits >> 23) & 0xffu);
    u32 m = bits & 0x7fffffu;
    s64 q;

    if (e == 0xff)
        return sign ? __NA_Q_MIN : __NA_Q_MAX;      /* inf / NaN saturate */
    if (e == 0)
        return 0;                                   /* zero / subnormal < 1 Q16 */
    m |= 0x800000u;                                 /* implicit leading 1 */
    e -= 127;                                       /* unbiased exponent */
    /* Q16 = m * 2^(e-7) */
    if (e >= 7) {
        if (e - 7 >= 40)
            return sign ? __NA_Q_MIN : __NA_Q_MAX;
        q = (s64)m << (e - 7);
    } else {
        s32 sh = 7 - e;
        if (sh >= 32)
            return 0;
        q = (s64)m >> sh;
    }
    if (sign)
        q = -q;
    if (q > (__NA_Q_MAX))
        return __NA_Q_MAX;
    if (q < ((s64)__NA_Q_MIN))
        return __NA_Q_MIN;
    return (s32)q;
}

/* Q16 -> float bits: normalize significand, bias exponent by -16 (the Q16
 * scale) and +127 (IEEE bias). Inverse of __na_f2q. */
static u32 __na_q2f(s32 q)
{
    u32 sign = 0, uq, m;
    s32 e;

    if (q == 0)
        return 0;
    if (q == __NA_Q_MIN)
        return 0xff800000u;                          /* saturate to -inf */
    if (q < 0) {
        sign = 0x80000000u;
        uq = (u32)(-q);
    } else {
        uq = (u32)q;
    }
    e = 31 - __builtin_clz(uq);                      /* floor(log2) */
    m = (e >= 23) ? (uq >> (e - 23)) : (uq << (23 - e));
    e = e - 16 + 127;
    if (e <= 0)
        return sign;                                 /* underflow -> 0 */
    if (e >= 255)
        return sign | 0x7f800000u;                   /* overflow -> inf */
    return sign | ((u32)e << 23) | (m & 0x7fffffu);
}

/* raw IEEE754 bits of an in-memory float field (ABI struct field stays float,
 * but we never create a float lvalue -- memcpy of 4 bytes only). */
static u32 __na_ldf(const void *p)
{
    u32 b;
    memcpy(&b, p, sizeof(b));
    return b;
}
static void __na_stf(void *p, u32 bits)
{
    memcpy(p, &bits, sizeof(bits));
}

/* ------------------------------------------------------------------ */
/* global state -- all static +  , process independent                 */
/* ------------------------------------------------------------------ */
static DEFINE_MUTEX(__na_lk);

/* recoil curve descriptor -- INTERNAL struct (not part of any ABI), so its
 * coefficients are Q16 s32. Avoids any float field operation entirely. */
struct __na_curve {
    u32   weapon_id;
    s32   a, b;
    s32   c, w, p;
    s32   k_up, k_side;
    int   shots_max;
};

#define __NA_HZ           60
#define __NA_SCAN_EVERY   3     /* 60Hz / 3 = 20Hz memory read, per offsets.json */

/* angular-rate snapshot (Q16 rad/s) */
static s32      __na_rate_x, __na_rate_y, __na_rate_z;
static u32      __na_seq;

/* aim branch state (Q16 degrees) */
static s32      __na_tgt_yaw, __na_tgt_pitch;
static u32      __na_tgt_valid;
static u32      __na_hit_ok;
static unsigned long __na_react_at;
static s32      __na_cur_yaw, __na_cur_pitch;
static s32      __na_aim_t;     /* Q16 seconds */
/* VV aim trigger gate (cfg __NC_AIM_TRIG = 331):
 * 0 = fire-triggered, 1 = scope-triggered (one-shot lock on ADS edge),
 * 2 = scope+fire (scope one-shot + continuous while firing). */
static u32      __na_ads_prev;       /* previous tick ADS state */
static u32      __na_scope_shot;     /* one-shot ADS lock still active */
static unsigned long __na_scope_shot_until; /* expiry of one-shot window */
/*   /           (  __na_pick_aim_target      ) */
static s32      __na_prof_ease = 786432, __na_prof_step = 786432;
static s32      __na_prof_hit  = 26214;
static u32      __na_prof_react = 60;

/* recoil branch state */
static u32      __na_recoil_en;
static u32      __na_weapon_id;
static u32      __na_use_custom;
static u32      __na_shot_index;
static u32      __na_firing;
static unsigned long __na_fire_seen_at;  /* last input_handler fire/touch event */
/* Pure-kernel fire/touch trigger source (nova_draw input_handler -> here).
 * No APK / ioctl: __zq_flt reports real touch-down/up and fire hotkey. */
void __na_set_fire(int firing)
{
    WRITE_ONCE(__na_firing, firing ? 1u : 0u);
    __na_fire_seen_at = jiffies;
    if (firing)
        WRITE_ONCE(__na_shot_index, READ_ONCE(__na_shot_index) + 1u);
}
static struct __na_curve __na_custom;
/*        +    +             */
static u32      __na_auto_wpn_sig;      /*   +      ,         */
static u32 __maybe_unused __na_auto_att_n; /*        (       ) */
static struct __na_curve __na_auto_curve; /*            */
static u32      __na_auto_curve_ok;
static s32      __na_gyro_gain_q = 26214; /*            Q16 (0.4   ) */
/* VV recoil cfg consumers (pure in-kernel input/algorithm, no game-memory decrypt). */
static u32      __na_vv_antirec_prev;
static u32      __na_vv_gyro_prev;
static u32      __na_vv_mask_prev;

/* loop control */
static u32 __maybe_unused __na_ready = 1;
static u32      __na_aim_active;
static u32      __na_aim_en;      /* VV-panel master switch: 1 = aim enabled */
static u32      __na_recoil_active;
static u32      __na_scan_cd;   /* randomised scan countdown */
static u32      __na_disc_cd;   /* auto-discovery throttle countdown */

/* ----          (         ,    2026-12-22   ) ----
 *   :   access_process_vm      /        ,       
 *         "  20Hz +        actor"     .
 *   burst_left  :        (       )
 *   quiet_left  :        (       )
 *   actor_phase : actor     ,      (       0   ) */
static u32      __na_burst_left;
static u32      __na_quiet_left;
static u32      __na_actor_phase;

/* Kernel-only game-process auto discovery. task->comm is 15 chars on Android,
 * so match a prefix. Add more game comm prefixes here (no APK needed). */
static const char *const __na_game_comms[] = {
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
 * nova_draw uses __na_game_id() to load a per-game feature menu.
 * ------------------------------------------------------------------ */
enum {
    __NA_GAME_NONE = 0,
    __NA_GAME_PUBG = 1,     /*       UE4          com.tencent.tmgp.pubgmhd */
    __NA_GAME_HOK  = 2,     /*       Unity/IL2CPP com.tencent.tmgp.sgame   */
    __NA_GAME_DFM  = 3,     /*        UE5          com.tencent.tmgp.dfm     */
    __NA_GAME_VCT  = 4,     /*       UE4          com.tencent.tmgp.codev   */
};
/* bit mask for per-game menu gating in nova_draw (BIT(id-1)). */
#define __NA_GAME_Mask(id)  (1u << ((id) - 1))
#define __NA_GAME_M_ALL     0x0Fu
static const struct {
    int   id;
    const char *pkg;
} __na_game_pkgs[] = {
    { __NA_GAME_PUBG, "com.tencent.tmgp.pubgmhd" },
    { __NA_GAME_HOK,  "com.tencent.tmgp.sgame"   },
    { __NA_GAME_DFM,  "com.tencent.tmgp.dfm"     },
    { __NA_GAME_VCT,  "com.tencent.tmgp.codev"   },
};
static int __na_curgame = __NA_GAME_NONE;
static struct hrtimer __na_timer;
static struct work_struct __na_work;

/* memory-read configuration */
static int      __na_pid;
/*     offset  (   :  APK    SET_OFFSET).
 *       ,    libUE4.so            .
 * module_base   __na_auto_base()         .
 * 2026-12-29: pure-kernel mode0/2 fire gate needs a real trigger source.
 * __na_set_fire() (from nova_draw input_handler) is authoritative; the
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
static struct nova_aim_offsets __na_off = {
    .version    = NOVA_OFF_VERSION,     /*      */
    .screen_w   = __NA_DFLT_SCREEN_W,
    .screen_h   = __NA_DFLT_SCREEN_H,
    .hfov_deg   = __NA_DFLT_HFOV,
    .bone_stride= 44,
    .bone_count = NOVA_BONE_MAX,
    /* GWorld / ViewMatrix / bone_idx /      : 0 =       */
};
static u32      __na_ray_slot;
static u32      __na_ray_valid;
static u32      __na_ray_vis;
/* HOK real-visibility gate: DRM pixel scan + userspace raycast votes.
 * __na_ray_valid carries the userspace raycast result (2/3 vote from camera
 * to head/chest/feet). __na_drm_vis_valid carries the DRM framebuffer pixel
 * verification (game actually rendered the enemy red). Both are optional:
 * when neither is configured, __na_off.AActor_bVisible remains authoritative.
 * A target is aim-eligible ONLY when its FB box is painted VISIBLE_RED
 * (cfg135), which is the exact "game showed him on screen" condition. */
#define __NA_DRM_VIS_MAX  NOVA_TARGET_MAX
static u32      __na_drm_vis_valid;
static u32      __na_drm_vis_n;
static u8       __na_drm_vis_px[__NA_DRM_VIS_MAX];

/* ----      (cfg86):               ,         ----
 *      /                read/     watching;   
 *       __na_scan_targets               ,    ,   . */
static u32      __na_patrol_ticks;
static u32      __na_patrol_flags;   /* bit0=     , bit1=      */
u32             __na_patrol_alert;   /*   nova_draw      */
static unsigned long __na_patrol_last;

/* ----           (    /    /     ) ---- */
static int __na_cstr_has(const char *hay, const char *needle)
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
static void __na_ascii_fold(const char *utf16, char *out, int cap)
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
static u32 __na_wicon_for(const char *weapon_ascii)
{
    int i;
    if (!weapon_ascii || !weapon_ascii[0]) return 0;
    for (i = 0; i < NOVA_WICON_N; i++) {
        char key[24];
        __na_ascii_fold(__na_wicons[i].key, key, sizeof(key));
        if (__na_cstr_has(weapon_ascii, key))
            return __na_wicons[i].id;
    }
    return 0;
}

/* target array: DOUBLE BUFFER (producer here, consumer nova_draw in atomic
 * context). Producer fills the BACK buffer with no concurrent reader, then
 * publishes by one atomic pointer switch; the FRONT buffer is immutable
 * while published, so nova_draw can traverse it with no lock at all. */
static struct nova_target __na_tg_buf[2][NOVA_TARGET_MAX];
static int               __na_tg_front;                 /* 0 or 1 */
static int               __na_tg_n[2];                  /* count per buffer */
/* world-coord snapshot for nova_net remote radar; shares the SAME front index
 * as the target double buffer so both snapshots come from one scan frame. */
static struct nova_world_snap __na_ws_buf[2];
static u32               __na_fb_w, __na_fb_h;          /* fb pixels, configurable */

/* Front snapshot accessor (built-in extern, declared in nova_target.h) */
struct nova_target *__na_gt(int *out_count)
{
    int f = smp_load_acquire(&__na_tg_front);
    /*         target / world / loot      (common front) */
    if (out_count)
        *out_count = READ_ONCE(__na_tg_n[f]);
    return __na_tg_buf[f];
}
/*          (  target    front,     ). nova_net kthread  ;
 *       (    ) n=0,          ,      NULL   . */
struct nova_world_snap *__na_get_world_snap(void)
{
    int f = smp_load_acquire(&__na_tg_front);
    return &__na_ws_buf[f];
}

/* VV        (  target/world    front,      ,    ).
 *     +    front,          n=0, nova_draw     . */
static struct nova_loot_snap __na_loot_buf[2];
struct nova_loot_snap *__na_get_loot_snap(void)
{
    int f = smp_load_acquire(&__na_tg_front);
    return &__na_loot_buf[f];
}
/*       +        :   target/world/loot    front,      */
static struct nova_island_snap __na_island_buf[2];
static struct nova_throw_snap  __na_throw_buf[2];
static struct nova_pin_snap    __na_pin_buf[2];   /* v5          */
static u32                     __na_pin_state_prev[2]; /*              */
static u32                     __na_pin_start[2][32];  /*         ms (  cook       ) */
static u32                     __na_mvp_buf[2][16]; /* raw MVP bits,         */
/* v3     :    /     /         (  front    ) */
static struct nova_vehicle_snap __na_veh_buf[2];
static struct nova_zone_snap    __na_zone_buf[2];
static struct nova_extra_snap   __na_extra_buf[2];
struct nova_vehicle_snap *__na_get_vehicle_snap(void)
{
    int f = smp_load_acquire(&__na_tg_front);
    return &__na_veh_buf[f];
}
struct nova_zone_snap *__na_get_zone_snap(void)
{
    int f = smp_load_acquire(&__na_tg_front);
    return &__na_zone_buf[f];
}
struct nova_extra_snap *__na_get_extra_snap(void)
{
    int f = smp_load_acquire(&__na_tg_front);
    return &__na_extra_buf[f];
}
struct nova_island_snap *__na_get_island_snap(void)
{
    int f = smp_load_acquire(&__na_tg_front);
    return &__na_island_buf[f];
}
struct nova_throw_snap *__na_get_throw_snap(void)
{
    int f = smp_load_acquire(&__na_tg_front);
    return &__na_throw_buf[f];
}
struct nova_pin_snap *__na_get_pin_snap(void)
{
    int f = smp_load_acquire(&__na_tg_front);
    return &__na_pin_buf[f];
}
const u32 *__na_get_mvp(void)
{
    int f = smp_load_acquire(&__na_tg_front);
    return __na_mvp_buf[f];
}
/*   UClass         VV loot_catalog.json    itemClass (  ).
 *         ,    /   ;       NULL. */
static const struct nova_loot_entry *__na_lc_match(const char *cls)
{
    int i;
    if (!cls || !cls[0])
        return NULL;
    for (i = 0; i < NOVA_LOOT_CAT_N; i++) {
        const char *pat = __na_loot_cat[i].cls;
        const char *a = cls, *b = pat;
        while (*a && *b) {
            if (*a != *b) break;
            a++; b++;
        }
        if (!*b)
            return &__na_loot_cat[i];
    }
    return NULL;
}
/* DRM integration / SET_FB: publish fb pixel dimensions used by W2S. */
void __na_sfs(u32 w, u32 h)
{
    if (w && h) {
        WRITE_ONCE(__na_fb_w, w);
        WRITE_ONCE(__na_fb_h, h);
    }
}
/*      :      +     ,  nova_inject          .
 *    __na_*   ,kallsyms    nova/cheat   . */
void __na_gr(s32 *x, s32 *y, s32 *z)
{
    if (x) *x = READ_ONCE(__na_rate_x);
    if (y) *y = READ_ONCE(__na_rate_y);
    if (z) *z = READ_ONCE(__na_rate_z);
}
u32 __na_gf(void)
{
    return READ_ONCE(__na_firing);
}
/* ---- MOBA          (    ,        ) ----
 *   FPS   __na_gr()          :
 *   __na_set_moba_aim(1)    , nova_draw.c              
 *   __na_moba_snap(&x,&y)                  (    __na_gt()
 *       ,        / hook/       ).            
 *     ,        ,        . */
/*        (fb   ):       1400px         ,        */
#define __NA_MOB_RADIUS_PX  1400
/*   :   __na_gt()                    (Q16   / ),
 *         lead_ms     ,        ,   . */
#define __NA_MOB_LEAD_MS    220
#define __NA_MOB_VEL_MAX    2400   /* Q16 px/s     ,   Actor      */
static s32      __na_moba_lx[NOVA_TARGET_MAX];  /*       Q16 px */
static s32      __na_moba_ly[NOVA_TARGET_MAX];
static s32      __na_moba_vx[NOVA_TARGET_MAX];  /*      Q16 px/s */
static s32      __na_moba_vy[NOVA_TARGET_MAX];
static u32      __na_moba_prev_n;
static int      __na_moba_prev_front;
static unsigned long __na_moba_prev_j;
static u32 __na_moba_aim_en;
static u32 __na_moba_vis_gate;  /* cfg152: 1 = block skills on non-real-vis targets */
static u32 __na_moba_skills = 0xf;       /* bit0..3 = 1/2/3/4       ,      */
static int __na_moba_lock = -1;          /*             */
void __na_set_moba_aim(int enable)
{
    WRITE_ONCE(__na_moba_aim_en, enable ? 1u : 0u);
    if (!enable) __na_moba_lock = -1;
}
/* 1/2/3/4       : mask bit N =    N+1     ,           */
void __na_set_moba_skills(u32 mask)
{
    WRITE_ONCE(__na_moba_skills, mask & 0xf);
}
void __na_set_moba_vis_gate(int enable)
{
    WRITE_ONCE(__na_moba_vis_gate, enable ? 1u : 0u);
    if (!enable) __na_moba_lock = -1;
}
int __na_moba_skill_allowed(int slot)
{
    if (slot < 0 || slot > 3)
        return 0;
    if (!((READ_ONCE(__na_moba_skills) >> slot) & 1u))
        return 0;
    /* When the real-visibility gate is on, a skill is released only if a
     * game-rendered (VISIBLE_RED) target is locked; otherwise the touch
     * gesture falls through to the game untouched. */
    if (READ_ONCE(__na_moba_vis_gate) &&
        READ_ONCE(__na_curgame) == __NA_GAME_HOK) {
        int cnt = 0;
        struct nova_target *tg = __na_gt(&cnt);
        int lock = READ_ONCE(__na_moba_lock);
        if (!tg || lock < 0 || lock >= cnt || !tg[lock].visible)
            return 0;
    }
    return 1;
}
/* Called by nova_draw.c after the VISIBLE_RED (cfg135) scan has run.
 * Pixels are the ground truth of "the game actually drew this enemy".
 * Stale results (>3 scan frames) are discarded, never treated as visible. */
void __na_set_drm_vis(const u8 *px, u32 n)
{
    u32 i;
    if (!px || n > __NA_DRM_VIS_MAX) {
        WRITE_ONCE(__na_drm_vis_valid, 0);
        WRITE_ONCE(__na_drm_vis_n, 0);
        return;
    }
    for (i = 0; i < n; i++)
        __na_drm_vis_px[i] = px[i] ? 1u : 0u;
    WRITE_ONCE(__na_drm_vis_n, n);
    smp_store_release(&__na_drm_vis_valid, 1u);
}
/*      :      caller     __na_gt()      (0..NOVA_TARGET_MAX) */
int __na_moba_select_slot(int slot)
{
    int cnt = 0;
    struct nova_target *tg;

    if (slot < 0 || !READ_ONCE(__na_moba_aim_en))
        return 0;
    tg = __na_gt(&cnt);
    if (!tg || slot >= cnt || !tg[slot].visible)
        return 0;
    __na_moba_lock = slot;
    return 1;
}
void __na_moba_unlock(void)
{
    __na_moba_lock = -1;
}
int __na_moba_enabled(void)
{
    return READ_ONCE(__na_moba_aim_en);
}
/*     :   60Hz tick      __na_gt()        ,      
 *    .      ,        ;     /         . */
static void __na_moba_vel_tick(void)
{
    int cnt = 0, i;
    struct nova_target *tg;
    unsigned long now = jiffies;
    u32 dt_ms;
    int cur_front;

    if (!READ_ONCE(__na_moba_aim_en))
        return;
    tg = __na_gt(&cnt);
    if (!tg || cnt <= 0 || cnt > NOVA_TARGET_MAX) {
        __na_moba_prev_n = 0;
        return;
    }
    cur_front = smp_load_acquire(&__na_tg_front);
    dt_ms = jiffies_to_msecs(now - __na_moba_prev_j);
    if (!__na_moba_prev_n || __na_moba_prev_n != (u32)cnt ||
        dt_ms < 8 || dt_ms > 200) {
        __na_moba_prev_n = (u32)cnt;
        __na_moba_prev_front = cur_front;
        __na_moba_prev_j = now;
        for (i = 0; i < cnt; i++) {
            __na_moba_lx[i] = __na_f2q(__na_ldf(&tg[i].bx));
            __na_moba_ly[i] = __na_f2q(__na_ldf(&tg[i].by));
            __na_moba_vx[i] = 0;
            __na_moba_vy[i] = 0;
        }
        return;
    }
    /* front     =      :       ,      ;
     *     prev_j,        dt         ,     . */
    if (cur_front == __na_moba_prev_front)
        return;
    for (i = 0; i < cnt; i++) {
        s32 bx = __na_f2q(__na_ldf(&tg[i].bx));
        s32 by = __na_f2q(__na_ldf(&tg[i].by));
        s32 dx = bx - __na_moba_lx[i], dy = by - __na_moba_ly[i];
        s32 vx, vy;
        /*       :      400px/    Actor   ,       */
        if (dx > (400 << 16) || dx < -(400 << 16) ||
            dy > (400 << 16) || dy < -(400 << 16)) {
            __na_moba_vx[i] = 0; __na_moba_vy[i] = 0;
            __na_moba_lx[i] = bx; __na_moba_ly[i] = by;
            continue;
        }
        vx = (s32)(((s64)dx * 1000) / dt_ms);
        vy = (s32)(((s64)dy * 1000) / dt_ms);
        if (vx >  __NA_MOB_VEL_MAX) vx =  __NA_MOB_VEL_MAX;
        if (vx < -__NA_MOB_VEL_MAX) vx = -__NA_MOB_VEL_MAX;
        if (vy >  __NA_MOB_VEL_MAX) vy =  __NA_MOB_VEL_MAX;
        if (vy < -__NA_MOB_VEL_MAX) vy = -__NA_MOB_VEL_MAX;
        /*     ,          */
        __na_moba_vx[i] = (__na_moba_vx[i] * 2 + vx) / 3;
        __na_moba_vy[i] = (__na_moba_vy[i] * 2 + vy) / 3;
        __na_moba_lx[i] = bx;
        __na_moba_ly[i] = by;
    }
    __na_moba_prev_j = now;
    __na_moba_prev_front = cur_front;
}
/*    1      (x,y)          (   ); 0 =     */
int __na_moba_snap(int *x, int *y)
{
    int cnt = 0, i, found = 0;
    s64 best = ((s64)1 << 60);
    struct nova_target *tg;
    s32 bx, by, dx, dy, best_x = 0, best_y = 0;
    int best_i = -1;

    if (!x || !y || !READ_ONCE(__na_moba_aim_en))
        return 0;
    tg = __na_gt(&cnt);
    if (!tg || cnt <= 0)
        return 0;
    for (i = 0; i < cnt; i++) {
        s64 d;
        if (!tg[i].visible)      /*        ,   FPS        */
            continue;
        bx = __na_f2q(__na_ldf(&tg[i].bx));
        by = __na_f2q(__na_ldf(&tg[i].by));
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
        __na_moba_lock = best_i;
        /*          (     __na_moba_track   ) */
        {
            s32 lx = (s32)(((s64)__na_moba_vx[best_i] * __NA_MOB_LEAD_MS) / 1000);
            s32 ly = (s32)(((s64)__na_moba_vy[best_i] * __NA_MOB_LEAD_MS) / 1000);
            s32 px = (best_x + lx) >> 16;
            s32 py = (best_y + ly) >> 16;
            u32 w = READ_ONCE(__na_fb_w), h = READ_ONCE(__na_fb_h);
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
int __na_moba_track(int *x, int *y)
{
    int cnt = 0;
    struct nova_target *tg;
    s32 lx, ly, px, py;
    u32 w, h;

    if (!x || !y || !READ_ONCE(__na_moba_aim_en) ||
        __na_moba_lock < 0 || __na_moba_lock >= NOVA_TARGET_MAX)
        return 0;
    tg = __na_gt(&cnt);
    if (!tg || __na_moba_lock >= cnt || !tg[__na_moba_lock].visible)
        return 0;
    /*      (vx/vy   Q16 px/s) */
    lx = (s32)(((s64)__na_moba_vx[__na_moba_lock] * __NA_MOB_LEAD_MS) / 1000);
    ly = (s32)(((s64)__na_moba_vy[__na_moba_lock] * __NA_MOB_LEAD_MS) / 1000);
    px = (__na_f2q(__na_ldf(&tg[__na_moba_lock].bx)) + lx) >> 16;
    py = (__na_f2q(__na_ldf(&tg[__na_moba_lock].by)) + ly) >> 16;
    w = READ_ONCE(__na_fb_w); h = READ_ONCE(__na_fb_h);
    if (px < 0) px = 0;
    if (py < 0) py = 0;
    if (w && (u32)px >= w) px = (s32)w - 1;
    if (h && (u32)py >= h) py = (s32)h - 1;
    *x = px;
    *y = py;
    return 1;
}
/*             (  __na_tick          ):
 *         0,       __na_pid      0.
 *   nova_draw   HUD     /    .      ,   cheat   . */
int __na_game_alive(void)
{
    return READ_ONCE(__na_pid) > 0;
}
/* VV-style panel master switches. Weak-callable from nova_draw.c. */
void __na_set_aim_en(int enable)
{
    WRITE_ONCE(__na_aim_en, enable ? 1u : 0u);
}
void __na_set_recoil_en(int enable)
{
    WRITE_ONCE(__na_recoil_en, enable ? 1u : 0u);
    if (!enable)
        WRITE_ONCE(__na_firing, 0);
}
static void __na_clear(void);   /* fwd decl:      , lifecycle reset   */
/* explicit prototype: v6.12 five-arg form, drift -> build failure */
extern int access_process_vm(struct task_struct *tsk, unsigned long addr,
                             void *buf, int len, unsigned int gup_flags);

/* private PRNG (xorshift32) */
static u32 __na_rng = 0x12345678u;
static u32 __na_rand(void)
{
    u32 x = __na_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    __na_rng = x;
    return x;
}
/* was __na_randf(): now Q16 in [0,1). No float anywhere. */
static s32 __na_randf(void)
{
    return (s32)((__na_rand() & 0x00ffffffu) >> 8);  /* 24-bit -> 16-bit */
}

/* ------------------------------------------------------------------ */
/* math helpers -- fixed point, kernel has no libm and NO FP ABI       */
/* ------------------------------------------------------------------ */
static s32 __na_clamp(s32 v, s32 lo, s32 hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}
static s32 __na_norm180(s32 a)
{
    while (a > __NA_DEG180_Q) a -= __NA_DEG360_Q;
    while (a < -__NA_DEG180_Q) a += __NA_DEG360_Q;
    return a;
}
/* sin(x), x in Q16 radians, result Q16.
 * Taylor: x - x^3/6 + x^5/120 - x^7/5040, range-reduced to [-pi/2,pi/2]. */
static s32 __na_sin(s32 x)
{
    s32 x2, r;
    while (x > __NA_PI_Q) x -= __NA_2PI_Q;
    while (x < -__NA_PI_Q) x += __NA_2PI_Q;
    if (x > __NA_HPI_Q) x = __NA_PI_Q - x;
    else if (x < -__NA_HPI_Q) x = -__NA_PI_Q - x;
    x2 = __na_mul(x, x);
    r = x - __na_mul(__na_mul(x2, x), (__NA_Q_ONE / 6));
    r += __na_mul(__na_mul(__na_mul(x2, x2), x), (__NA_Q_ONE / 120));
    r -= __na_mul(__na_mul(__na_mul(__na_mul(x2, x2), x2), x),
                  (__NA_Q_ONE / 5040));
    return r;
}
/* e^(-y), y in Q16, result Q16: 1 - y + y^2/2 - y^3/6 + y^4/24. */
static s32 __na_exp_neg(s32 y)
{
    s32 y2 = __na_mul(y, y);
    s32 r = __NA_Q_ONE - y;
    r += __na_mul(y2, (__NA_Q_ONE / 2));
    r -= __na_mul(__na_mul(y2, y), (__NA_Q_ONE / 6));
    r += __na_mul(__na_mul(y2, y2), (__NA_Q_ONE / 24));
    return r;
}
/* integer Newton sqrt of a Q16 value -> Q16 result.
 * solve r^2 = x*65536 with r in Q16; r=(r+n/r)/2. Pure integer, no FP. */
static s32 __maybe_unused __na_sqrt(s32 x)
{
    s64 n, r, nr, t;
    int i, bl = 0;
    if (x <= 0)
        return 0;
    n = ((s64)x) << 16;                 /* target r^2 = n (both fixed Q16) */
    if (n <= 0)
        return __NA_Q_MAX;              /* x too large, saturate */
    t = n;
    while (t > 1) { t >>= 1; bl++; }    /* bl = floor(log2(n)) */
    r = (s64)1 << ((bl + 1) >> 1);      /* initial guess 2^ceil(bl/2) */
    for (i = 0; i < 12; i++) {
        nr = (r + n / r) >> 1;
        if (nr >= r)
            break;                      /* converged (integer fixed point) */
        r = nr;
    }
    return (s32)(r > __NA_Q_MAX ? __NA_Q_MAX : r);
}

/* ------------------------------------------------------------------ */
/* recoil curve table -- PLACEHOLDER coefficients now Q16 integers      */
/* ------------------------------------------------------------------ */
/*          (Q16       ,        ):
 *      hash ->   ;             /    ,        . */
static const struct __na_curve __na_curves[] = {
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
static const struct __na_curve *__na_curve_get(u32 id)
{
    int i;
    for (i = 0; i < (int)(sizeof(__na_curves) / sizeof(__na_curves[0])); i++)
        if (__na_curves[i].weapon_id == id)
            return &__na_curves[i];
    return &__na_curves[0];
}
static void __na_recoil_step(const struct __na_curve *r, int n,
                             s32 *dy, s32 *dx)
{
    s32 k = (s32)((n < 1) ? 1 : (n > r->shots_max ? r->shots_max : n)) << 16;
    *dy = __na_mul(r->a, k) + __na_mul(__na_mul(r->b, k), k);
    *dx = __na_mul(r->c, __na_sin(__na_mul(r->w, k) + r->p));
}
static void __na_recoil_comp(const struct __na_curve *r, int shot,
                             s32 *d_pitch, s32 *d_yaw)
{
    s32 dy = 0, dx = 0;
    __na_recoil_step(r, shot < 1 ? 1 : shot, &dy, &dx);
    *d_pitch = -__na_mul(dy, r->k_up);   /* sign_pitch=+1,     */
    *d_yaw   = -__na_mul(dx, r->k_side);
}

/* ------------------------------------------------------------------ */
/*        +    ->         +                      */
/*       /    , 0=           ,       .       */
/* ------------------------------------------------------------------ */
static u32 __na_hash_str(const char *s)
{
    u32 h = 2166136261u;
    int i;
    if (!s) return 0;
    for (i = 0; s[i] && i < 32; i++) {
        h ^= (u8)s[i];
        h *= 16777619u;
    }
    return h;
}
/*      (        /           ) */
static u64 __na_rd64(unsigned long addr);
static u32 __na_rd32(unsigned long addr);
static u32 __na_rdf(unsigned long addr);
static u32 __na_ldf(const void *p);
static void __na_name_utf16(u64 strptr, char *out, int cap);
static int __na_weapon_is_sniper(const char *w);
static int __na_weapon_is_shotgun(const char *w);

/*                 :   /  /  /       ,
 *                 .       Q16   . */
static s32 __na_att_recoil_scale(void)
{
    u64 arr, cnt_addr;
    u32 cnt, i;
    s32 scale = __NA_Q_ONE;   /* 1.0   ,         0.04..0.09 */
    if (!__na_off.LocalAttachList || !__na_off.LocalAttachCount)
        return scale;
    arr = __na_off.LocalAttachList;
    cnt_addr = __na_off.LocalAttachCount;
    cnt = __na_rd32((unsigned long)cnt_addr);
    if (!arr || !cnt || cnt > 16)
        return scale;
    for (i = 0; i < cnt; i++) {
        u64 ap = __na_rd64((unsigned long)(arr + (u64)i * 8));
        char nm[32];
        u64 np;
        int k;
        if (!ap) continue;
        np = __na_rd64((unsigned long)(ap + __na_off.LocalAttachList));
        /*      :         ,      ,      */
        if (!np) np = ap;
        nm[0] = 0;
        for (k = 0; k < 30; k++) {
            u8 ch = (u8)__na_rd32((unsigned long)(np + k));
            if (!ch) break;
            nm[k] = (char)ch;
        }
        nm[k] = 0;
        {
            char a[32];
            __na_ascii_fold(nm, a, sizeof(a));
            if (__na_cstr_has(a, "COMP") || __na_cstr_has(a, "SUPP") ||
                __na_cstr_has(a, "GRIP") || __na_cstr_has(a, "STOCK") ||
                __na_cstr_has(a, "MUZZLE") || __na_cstr_has(a, "VERT") ||
                __na_cstr_has(a, "ANGLED") || __na_cstr_has(a, "HALF") ||
                __na_cstr_has(a, "TACTICAL")) {
                s32 step = __na_cstr_has(a, "COMP") ? 5898 : 3932; /* 0.09 / 0.06 */
                scale -= step;
            }
        }
    }
    if (scale < 39322) scale = 39322; /*    0.60,              */
    return scale;
}
static void __na_auto_select_curve(const char *w)
{
    u32 id;
    s32 scale;
    struct __na_curve c;
    if (!w || !w[0]) {
        __na_auto_curve_ok = 0;
        return;
    }
    if (__na_weapon_is_shotgun(w))      id = 6;
    else if (__na_weapon_is_sniper(w))  id = 5;
    else if (__na_cstr_has(w, "SMG") || __na_cstr_has(w, "MP5") ||
             __na_cstr_has(w, "UMP") || __na_cstr_has(w, "Vector") ||
             __na_cstr_has(w, "P90"))   id = 4;
    else if (__na_cstr_has(w, "AK") || __na_cstr_has(w, "7.62") ||
             __na_cstr_has(w, "Groza") || __na_cstr_has(w, "M762"))
                                        id = 3;
    else if (__na_cstr_has(w, "M416") || __na_cstr_has(w, "556") ||
             __na_cstr_has(w, "5.56") || __na_cstr_has(w, "SCAR") ||
             __na_cstr_has(w, "QBZ"))   id = 2;
    else                                id = (__na_hash_str(w) % 5);
    c = *__na_curve_get(id);
    scale = __na_att_recoil_scale();
    /*          ,           */
    c.a = __na_mul(c.a, scale);
    c.b = __na_mul(c.b, scale);
    c.c = __na_mul(c.c, scale);
    c.k_up   = __na_mul(c.k_up, scale);
    c.k_side = __na_mul(c.k_side, scale);
    __na_auto_curve = c;
    __na_auto_curve_ok = 1;
}

/* ==================================================================
 * Auto weapon+attachment recoil lock (Dad 2026-12-27 m01265):
 * "every weapon converges to one point (<=3 dots) regardless of recoil"
 * Closed-loop on the REAL camera rotation (UE4 FCameraCacheEntry):
 *   +0..+8  FVector Location, +12 TimeStamp, +16 Pitch, +20 Yaw, +24 Roll
 * read via kernel access_process_vm (__na_rm), zero game-memory decrypt.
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

static s32  __na_lock_base_p, __na_lock_base_y;
static u32  __na_lock_has_base;
static s32  __na_lock_int_p, __na_lock_int_y;
static s32  __na_lock_gain = 65536;   /* 1.0 Q16 */
static u32  __na_lock_wpn_sig;
static s32  __na_lock_gains[__NA_LOCK_SLOTS];
static u32  __na_lock_learned[__NA_LOCK_SLOTS];
static u64  __na_lock_cam_addr;
static u32  __na_lock_idle;

/* tolerance in Q16 degrees = 3 screen dots at current horizontal FOV */
static s32 __na_lock_tol(void)
{
    s32 hfov = __na_f2q(__na_ldf(&__na_off.hfov_deg));
    u32 w = __na_off.screen_w ? __na_off.screen_w : 1272u;
    s32 t;
    if (hfov <= 0 || hfov > (90 << 16))
        hfov = 90 << 16;              /* 90 deg fallback */
    t = (__NA_LOCK_DOTS * hfov) / (s32)w;
    if (t < 4096) t = 4096;           /* >= 0.0625 deg */
    if (t > 65536) t = 65536;
    return t;
}

static int __na_lock_cam_rot(s32 *pitch, s32 *yaw)
{
    u64 cam = READ_ONCE(__na_lock_cam_addr);
    if (!cam || !__na_off.CameraCachePrivate)
        return 0;
    *pitch = __na_f2q(__na_rdf((unsigned long)(cam + 16)));
    *yaw   = __na_f2q(__na_rdf((unsigned long)(cam + 20)));
    return 1;
}

static void __na_lock_reset(u32 sig)
{
    __na_lock_has_base = 0;
    __na_lock_int_p = 0;
    __na_lock_int_y = 0;
    __na_lock_idle = 0;
    if (sig && sig != __na_lock_wpn_sig) {
        u32 slot = sig & (__NA_LOCK_SLOTS - 1);
        if (__na_lock_learned[slot])
            __na_lock_gain = __na_lock_gains[slot];
        else
            __na_lock_gain = 65536;
        __na_lock_wpn_sig = sig;
    }
}

/* feed-forward curve scaled by learned gain + PI closed-loop correction.
 * rp/ry are Q16 degrees, same unit as __na_recoil_comp output. */
static void __na_lock_apply(const struct __na_curve *curve, s32 *rp, s32 *ry)
{
    s32 cp, cy, ep, ey, tol, ip_max, ff_p = 0, ff_y = 0;
    u32 sig = __na_auto_wpn_sig ? __na_auto_wpn_sig
            : (__na_hash_str(__na_auto_curve_ok ? "AUTO" : "BASE") ^
               __na_att_recoil_scale());
    if (!__na_lock_cam_rot(&cp, &cy)) {
        __na_lock_has_base = 0;
        return;
    }
    tol = __na_lock_tol();
    ip_max = tol * 8;
    /* player deliberately flicked / switched weapon -> rebase, no fight */
    if (!__na_lock_has_base || __na_lock_wpn_sig != sig) {
        __na_lock_reset(sig);
        __na_lock_base_p = cp;
        __na_lock_base_y = cy;
        __na_lock_has_base = 1;
        return;
    }
    ep = cp - __na_lock_base_p;
    ey = cy - __na_lock_base_y;
    if (ep > __NA_LOCK_MANUAL_Q || ep < -__NA_LOCK_MANUAL_Q ||
        ey > __NA_LOCK_MANUAL_Q || ey < -__NA_LOCK_MANUAL_Q) {
        __na_lock_reset(sig);
        __na_lock_base_p = cp;
        __na_lock_base_y = cy;
        __na_lock_has_base = 1;
        return;
    }
    /* idle detection: camera steady for 8 ticks -> release, store gain */
    if (ep > -tol && ep < tol && ey > -tol && ey < tol) {
        if (++__na_lock_idle >= 8) {
            u32 slot = __na_lock_wpn_sig & (__NA_LOCK_SLOTS - 1);
            __na_lock_gains[slot] = __na_lock_gain;
            __na_lock_learned[slot] = 1;
            __na_lock_reset(0);
            return;
        }
    } else {
        __na_lock_idle = 0;
    }
    /* anti-windup integral */
    __na_lock_int_p += ep;
    __na_lock_int_y += ey;
    if (__na_lock_int_p > ip_max) __na_lock_int_p = ip_max;
    if (__na_lock_int_p < -ip_max) __na_lock_int_p = -ip_max;
    if (__na_lock_int_y > ip_max) __na_lock_int_y = ip_max;
    if (__na_lock_int_y < -ip_max) __na_lock_int_y = -ip_max;

    /* learn gain from real recoil magnitude: strong recoil -> more feed-forward */
    if (ep > tol) {
        __na_lock_gain += __na_mul(ep, 4096);
    } else if (ep < -tol) {
        __na_lock_gain -= __na_mul(-ep, 4096);
    }
    if (__na_lock_gain < __NA_LOCK_GAIN_MIN) __na_lock_gain = __NA_LOCK_GAIN_MIN;
    if (__na_lock_gain > __NA_LOCK_GAIN_MAX) __na_lock_gain = __NA_LOCK_GAIN_MAX;

    __na_recoil_comp(curve, 1, &ff_p, &ff_y);
    *rp = __na_mul(ff_p, __na_lock_gain)
          - __na_mul(ep, __NA_LOCK_KP)
          - __na_mul(__na_lock_int_p, __NA_LOCK_KI);
    *ry = __na_mul(ff_y, __na_lock_gain)
          - __na_mul(ey, __NA_LOCK_KP)
          - __na_mul(__na_lock_int_y, __NA_LOCK_KI);
}

/*       :                    (   , 0.15..0.85 Q16) */
static void __na_gyro_adapt(s32 err_yaw, s32 err_pitch)
{
    s32 e = err_yaw < 0 ? -err_yaw : err_yaw;
    s32 p = err_pitch < 0 ? -err_pitch : err_pitch;
    s32 gain = __na_gyro_gain_q;
    if (!__ncfg_get_val || !__ncfg_get_val(__NC_GYRO_ADAPT))
        return;
    if (e + p > __NA_Q_ONE / 4)       /*     ->      */
        gain += 655;                 /* +0.01 Q16 / tick */
    else if (e + p < __NA_Q_ONE / 40) /*    ->        */
        gain -= 328;
    if (gain < 9830) gain = 9830;     /* 0.15 */
    if (gain > 55706) gain = 55706;   /* 0.85 */
    __na_gyro_gain_q = gain;
}

/* ------------------------------------------------------------------ */
/* Humanizer (Q16 degrees / seconds)                                   */
/* ------------------------------------------------------------------ */
static void __na_new_target(s32 yaw, s32 pitch)
{
    s32 hr = __na_prof_hit +
             __na_mul(__NA_HIT_HI_Q - __na_prof_hit, __na_randf());
    u32 ms = __na_prof_react +
             (u32)(((u64)__na_randf() * 60u) >> 16);
    {
        s32 mode = (__ncfg_get_val && __NA_SOFTLK_EN)
                   ? __ncfg_get_val(__NC_SOFTLK) : 0;
        if (__ncfg_get_val && __ncfg_get_val(__NC_HUMANHAND)) {
            s32 hfov = __na_f2q(__na_ldf(&__na_off.hfov_deg));
            mode = (hfov > 0 && hfov < (70 << 16)) ? 2 : 3; /* ADS: steady, hip: human hand */
        }
        if (mode == 1) {
            hr = 42598 + __na_mul(22938, __na_randf()); /* 0.65..1.00 */
            ms += 40;
        } else if (mode >= 2) {
            hr = 55706 + __na_mul(9830, __na_randf());  /* 0.85..1.00 */
            ms += 80;
        }
    }
    __na_tgt_yaw = yaw;
    __na_tgt_pitch = pitch;
    __na_hit_ok = (__na_randf() < hr) ? 1u : 0u;
    __na_react_at = jiffies + msecs_to_jiffies(ms);
    __na_tgt_valid = 1;
}
static void __na_human_update(s32 yaw_err, s32 pitch_err,
                              s32 *out_yaw, s32 *out_pitch)
{
    s32 dyaw, dpit, e, shake, sy, sp;
    *out_yaw = 0; *out_pitch = 0;
    if (!__na_tgt_valid || !__na_hit_ok) return;
    if (time_before(jiffies, __na_react_at)) return;
    dyaw = __na_clamp(__na_norm180(yaw_err), -__na_prof_step, __na_prof_step);
    dpit = __na_clamp(__na_norm180(pitch_err), -__na_prof_step, __na_prof_step);
    e = __NA_Q_ONE - __na_exp_neg(__na_mul(__na_prof_ease, __NA_DT_Q));
    sy = __na_mul(dyaw, e); sp = __na_mul(dpit, e);
    shake = 0;
    {
        s32 mode = (__ncfg_get_val && __NA_SOFTLK_EN)
                   ? __ncfg_get_val(__NC_SOFTLK) : 0;
        if (__ncfg_get_val && __ncfg_get_val(__NC_HUMANHAND)) {
            s32 hfov = __na_f2q(__na_ldf(&__na_off.hfov_deg));
            mode = (hfov > 0 && hfov < (70 << 16)) ? 2 : 3; /* ADS: steady, hip: human hand */
        }
        if (mode == 0) {
            /* fast / default: mild humanization */
            e = __na_mul(e, 22938);                /* 0.35 Q16 */
            if (__na_prof_step > 26214) {          /* 0.40 Q16 */
                dyaw = __na_clamp(dyaw, -__na_mul(__na_prof_step, 26214),
                                        __na_mul(__na_prof_step, 26214));
                dpit = __na_clamp(dpit, -__na_mul(__na_prof_step, 26214),
                                        __na_mul(__na_prof_step, 26214));
            }
            sy = __na_mul(dyaw, e); sp = __na_mul(dpit, e);
            __na_aim_t += __NA_DT_Q;
            shake = __na_mul(__na_sin(__na_mul(__na_aim_t, __NA_SHAKE_FQ_Q)),
                             __NA_SHAKE_AMP_Q)
                  + __na_mul(__na_randf() - __NA_Q_HALF, __NA_SHAKE_NOISE_Q);
        } else if (mode == 1) {
            /* soft lock: slow glide, tight final tracking, minimal jitter */
            s32 cap = __na_mul(__na_prof_step, 19661); /* 0.30 step */
            dyaw = __na_clamp(dyaw, -cap, cap);
            dpit = __na_clamp(dpit, -cap, cap);
            sy = __na_mul(dyaw, 13107);               /* 0.20 ease */
            sp = __na_mul(dpit, 13107);
            /* settle boost when already close: accurate, no overshoot */
            if (yaw_err < 6554 && yaw_err > -6554 &&
                pitch_err < 6554 && pitch_err > -6554) {
                sy = __na_mul(__na_norm180(yaw_err), 16384);   /* 0.25 */
                sp = __na_mul(__na_norm180(pitch_err), 16384);
            }
            shake = __na_mul(__na_randf() - __NA_Q_HALF, 1311); /* 0.02 deg */
        } else if (mode == 3) {
            /* human hand: slow curved glide, human reaction + micro-tremor,
             * tightens when close so it tracks accurately without snapping */
            s32 cap = __na_mul(__na_prof_step, 22938); /* 0.35 step */
            dyaw = __na_clamp(dyaw, -cap, cap);
            dpit = __na_clamp(dpit, -cap, cap);
            sy = __na_mul(dyaw, 16384);                /* 0.25 ease */
            sp = __na_mul(dpit, 16384);
            if (yaw_err < 9830 && yaw_err > -9830 &&
                pitch_err < 9830 && pitch_err > -9830) {
                sy = __na_mul(__na_norm180(yaw_err), 19661); /* 0.30 hold */
                sp = __na_mul(__na_norm180(pitch_err), 19661);
            }
            __na_aim_t += __NA_DT_Q;
            shake = __na_mul(__na_sin(__na_mul(__na_aim_t, __NA_SHAKE_FQ_Q)),
                             4588)                    /* 0.07 deg slow sway */
                  + __na_mul(__na_randf() - __NA_Q_HALF, 2621); /* 0.04 deg tremor */
        } else {
            /* steady lock: even slower, near-zero jitter, dead-on hold */
            s32 cap = __na_mul(__na_prof_step, 13107);  /* 0.20 step */
            dyaw = __na_clamp(dyaw, -cap, cap);
            dpit = __na_clamp(dpit, -cap, cap);
            sy = __na_mul(dyaw, 9830);                  /* 0.15 ease */
            sp = __na_mul(dpit, 9830);
            if (yaw_err < 6554 && yaw_err > -6554 &&
                pitch_err < 6554 && pitch_err > -6554) {
                sy = __na_mul(__na_norm180(yaw_err), 19661);   /* 0.30 */
                sp = __na_mul(__na_norm180(pitch_err), 19661);
            }
            shake = __na_mul(__na_randf() - __NA_Q_HALF, 655);  /* 0.01 deg */
        }
    }
    sy += shake; sp += __na_mul(shake, __NA_SHAKE_PITCH_Q);
    __na_cur_yaw   = __na_norm180(__na_cur_yaw + sy);
    __na_cur_pitch = __na_norm180(__na_cur_pitch + sp);
    *out_yaw = sy; *out_pitch = sp;
}

/* ------------------------------------------------------------------ */
/* angle delta -> angular rate -> axis map -> snapshot (Q16 rad/s)      */
/* ------------------------------------------------------------------ */
static void __na_emit(s32 yaw_deg, s32 pitch_deg)
{
    s32 yr, pr, out[3], lim = __NA_GYRO_MAX_Q;
    s32 dtc = __NA_DT_Q > __NA_DT120_Q ? __NA_DT_Q : __NA_DT120_Q;

    if (yaw_deg < __NA_EPS_Q && yaw_deg > -__NA_EPS_Q &&
        pitch_deg < __NA_EPS_Q && pitch_deg > -__NA_EPS_Q) {
        WRITE_ONCE(__na_rate_x, (s32)0);
        WRITE_ONCE(__na_rate_y, (s32)0);
        WRITE_ONCE(__na_rate_z, (s32)0);
        WRITE_ONCE(__na_seq, __na_seq + 1);
        return;
    }
    yr = __na_div(__na_mul(yaw_deg, __NA_RAD_Q), dtc);
    pr = __na_div(__na_mul(pitch_deg, __NA_RAD_Q), dtc);
    out[0] = out[1] = out[2] = 0;
    out[__NA_YAW_AXIS]   += __na_mul(yr, __NA_SIGN_ONE_Q);
    out[__NA_PITCH_AXIS] += __na_mul(pr, __NA_SIGN_ONE_Q);
    out[0] = __na_clamp(out[0], -lim, lim);
    out[1] = __na_clamp(out[1], -lim, lim);
    out[2] = __na_clamp(out[2], -lim, lim);
    WRITE_ONCE(__na_rate_x, out[0]);
    WRITE_ONCE(__na_rate_y, out[1]);
    WRITE_ONCE(__na_rate_z, out[2]);
    WRITE_ONCE(__na_seq, __na_seq + 1);
}

/* ------------------------------------------------------------------ */
/* in-kernel memory read -- no ptrace, no fd, no syscall (like nova_bi) */
/* ------------------------------------------------------------------ */
static int __na_rm(unsigned long addr, void *buf, int len)
{
    struct pid *p;
    struct task_struct *t;
    int ret = -EINVAL;

    if (!__na_pid || !buf || len <= 0)
        return -EINVAL;
    /*            (burst)    :1/16     0..15us */
    if ((__na_rand() & 0xf) == 0)
        udelay(__na_rand() % 16);
    mutex_lock(&__na_lk);
    p = find_vpid(__na_pid);
    if (!p) { ret = -ESRCH; goto out; }
    t = pid_task(p, PIDTYPE_PID);
    if (!t) { ret = -ESRCH; goto out; }
    /* dummy read       :   1/4       ,          
     *     (    256B)  scratch,   access_process_vm   (addr,len)
     *       ,       "      "         .
     *     scratch,          buf;        . */
    if ((__na_rand() & 0x3) == 0) {
        u8 scratch[64];
        long off = (long)(__na_rand() % 512) - 256;
        unsigned long dummy = addr + (unsigned long)off;
        int dlen = 4 + (int)(__na_rand() % 61);   /* 4..64 */
        (void)access_process_vm(t, dummy, scratch, dlen, 0);
    }
    get_task_struct(t);
    ret = access_process_vm(t, addr, buf, len, 0);  /* pure read, flags=0 */
    put_task_struct(t);
out:
    mutex_unlock(&__na_lk);
    return ret;
}

/* ------------------------------------------------------------------ */
/* v9: four-game independent "blind wall" bullet tracking.             */
/* Pure RW runtime data-field transient write via access_process_vm.    */
/* No .text / GOT / PLT / HWBP / PTE / ptrace / fd / node / module.     */
/* Safe mode (__NC_TRK_MODE=0) and per-game so_crc=0 fail closed.       */
/* ------------------------------------------------------------------ */
static u32 __na_trk_last_shot;

static int __na_trk_write_u32(struct task_struct *t, unsigned long addr,
                              u32 want, u8 *saved, u32 width)
{
    u8 old[8] = {};
    u8 val[8] = {};
    int ret;

    if (width != 1 && width != 2 && width != 4 && width != 8)
        return -EINVAL;
    ret = access_process_vm(t, addr, old, width, 0);
    if (ret != (int)width)
        return -EIO;
    memcpy(saved, old, width);
    if (width == 1) val[0] = (u8)want;
    else if (width == 2) { val[0] = (u8)want; val[1] = (u8)(want >> 8); }
    else if (width == 4) { val[0] = (u8)want; val[1] = (u8)(want >> 8);
                           val[2] = (u8)(want >> 16); val[3] = (u8)(want >> 24); }
    else { int k; for (k = 0; k < 8; k++) val[k] = (u8)(((u64)want >> (k * 8)) & 0xffu); }
    ret = access_process_vm(t, addr, val, width, FOLL_WRITE);
    if (ret != (int)width)
        return -EIO;
    return 0;
}

static void __na_trk_restore(struct task_struct *t, unsigned long addr,
                             const u8 *saved, u32 width)
{
    (void)access_process_vm(t, addr, (void *)saved, width, FOLL_WRITE);
}

int __na_trk_try(unsigned long module_base, u32 so_crc, int game_id, int firing)
{
    struct pid *p;
    struct task_struct *t;
    const struct nova_trk_game *g = NULL;
    u32 shot, prob;
    int i, k, wrote = 0;

    /* hard gate 1: safe mode -> absolutely no game-memory access */
    if (!__ncfg_get_val || !__ncfg_get_val(__NC_TRK_MODE))
        return 0;
    if (!firing || !module_base || !__na_pid || !__ncfg_get_val)
        return 0;
    for (i = 0; i < 4; i++)
        if (__nova_trk_games[i].game_id == (u32)game_id) { g = &__nova_trk_games[i]; break; }
    if (!g || !g->so_crc || g->so_crc != so_crc)
        return 0;                       /* per-game CRC fail-closed */
    if (!__ncfg_get_val(g->cfg_enable))
        return 0;
    /* one decision per distinct shot (fire edge increments __na_shot_index) */
    shot = READ_ONCE(__na_shot_index);
    if (shot == __na_trk_last_shot)
        return 0;
    __na_trk_last_shot = shot;
    prob = (u32)__ncfg_get_val(g->cfg_prob);
    if (prob > 100u) prob = 100u;
    /* independent per-shot probability P (30% => ~3 of 10 shots) */
    if ((__na_rand() % 100u) >= prob)
        return 0;

    p = find_vpid(__na_pid);
    if (!p) return 0;
    t = pid_task(p, PIDTYPE_PID);
    if (!t) return 0;
    get_task_struct(t);
    mutex_lock(&__na_lk);
    for (k = 0; k < 4; k++) {
        const struct nova_trk_field *f = &g->fields[k];
        unsigned long addr;
        u8 saved[8] = {};
        u32 oldv = 0, want = 0;
        if (!f->rel || !f->width) continue;
        addr = module_base + f->rel;
        if (f->mask) {
            if (f->width == 1 || f->width == 2 || f->width == 4) {
                u8 tmp[4] = {};
                if (access_process_vm(t, addr, tmp, f->width, 0) != (int)f->width)
                    continue;
                oldv = (f->width == 1) ? tmp[0]
                     : (f->width == 2) ? (u32)(tmp[0] | (tmp[1] << 8))
                     : (u32)(tmp[0] | (tmp[1] << 8) | (tmp[2] << 16) | (tmp[3] << 24));
                want = oldv | (1u << (f->bit & 31u));
                if (want == oldv) continue;
                if (!__na_trk_write_u32(t, addr, want, saved, f->width))
                    { wrote = 1; __na_trk_restore(t, addr, saved, f->width); }
            }
        } else {
            /* zero out numeric spread term for this shot, then restore */
            if (!__na_trk_write_u32(t, addr, 0u, saved, f->width))
                { wrote = 1; __na_trk_restore(t, addr, saved, f->width); }
        }
    }
    mutex_unlock(&__na_lk);
    put_task_struct(t);
    return wrote;
}

/* Auto-detect the ELF load base of a mapped shared object by walking the
 * target process's VMA list. Pure mm-list read under mmap lock: no hook, no
 * ptrace, no fd, no syscall. The lowest vm_start of a file-backed VMA whose
 * dentry name equals `soname` is the module base (the ELF-header mapping). */
static unsigned long __na_auto_base(const char *soname)
{
    struct pid *p;
    struct task_struct *t;
    struct mm_struct *mm;
    struct vm_area_struct *vma;
    unsigned long base = 0;

    if (!__na_pid || !soname || !soname[0])
        return 0;
    p = find_vpid(__na_pid);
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

/* Resolve current game's stable id by scanning mapped file paths for a known
 * package name. d_path() gives the full path (comm is truncated/unusable).
 * Called once when autodiscover binds a new pid. Output stored in __na_curgame.
 * No game/cheat-semantic symbol exported to kallsyms (all __na_* code names). */
static void __na_detect_game(void)
{
    struct pid *p;
    struct task_struct *t;
    struct mm_struct *mm;
    struct vm_area_struct *vma;
    char *pathbuf;
    int id = __NA_GAME_NONE;
    int i;

    if (!__na_pid)
        return;
    pathbuf = kmalloc(PATH_MAX, GFP_KERNEL);
    if (!pathbuf)
        return;
    p = find_vpid(__na_pid);
    if (!p)
        goto out;
    t = pid_task(p, PIDTYPE_PID);
    if (!t)
        goto out;
    get_task_struct(t);
    mm = get_task_mm(t);
    put_task_struct(t);
    if (!mm)
        goto out;

    __NA_MMAP_RDLOCK(mm);
    __NA_FOR_EACH_VMA(mm, vma) {
        if (id != __NA_GAME_NONE) break;
        struct file *f = vma->vm_file;
        char *s;
        if (!f)
            continue;
        s = d_path(&f->f_path, pathbuf, PATH_MAX);
        if (IS_ERR(s) || !s)
            continue;
        for (i = 0; i < ARRAY_SIZE(__na_game_pkgs); i++) {
            if (strstr(s, __na_game_pkgs[i].pkg)) {
                id = __na_game_pkgs[i].id;
                break;
            }
        }
    }
    __NA_MMAP_UNLOCK(mm);
    mmput(mm);
out:
    WRITE_ONCE(__na_curgame, id);
    kfree(pathbuf);
}

/* Game id snapshot accessor for nova_draw (code-named export, no semantics).
 * Returns one of __NA_GAME_* or 0 when no known game is bound. */
int __na_game_id(void)
{
    return READ_ONCE(__na_curgame);
}

/* read a 64-bit pointer / 32-bit value at a target virtual address */
static u64 __na_rd64(unsigned long addr)
{
    u64 v = 0;
    if (__na_rm(addr, &v, sizeof(v)) != sizeof(v)) return 0;
    return v;
}
static u32 __na_rd32(unsigned long addr)
{
    u32 v = 0;
    if (__na_rm(addr, &v, sizeof(v)) != sizeof(v)) return 0;
    return v;
}
/* was: static float __na_rdf(); now returns the raw IEEE754 bit pattern.
 * No float lvalue, no FP register -- process vm read into u32. */
static u32 __na_rdf(unsigned long addr)
{
    u32 v = 0;
    if (__na_rm(addr, &v, sizeof(v)) != sizeof(v)) return 0;
    return v;
}

/* W2S, column-major MVP of 16 IEEE754-float bit patterns. Everything is
 * decoded to Q16 with __na_f2q and multiplied with __na_mul; the two output
 * fb-pixel coords are written back into the float ABI fields via memcpy. */
static int __na_w2s(const u32 *m, const u32 pb[3], s32 sw, s32 sh,
                    void *sx, void *sy)
{
    s32 mm[16], pp[3];
    s32 x, y, w;
    s32 swq = sw << 16, shq = sh << 16;   /* pixels -> Q16 (fb < 32768) */
    s32 px, py, half;
    int i;

    for (i = 0; i < 16; i++)
        mm[i] = __na_f2q(m[i]);
    for (i = 0; i < 3; i++)
        pp[i] = __na_f2q(pb[i]);
    x = __na_mul(mm[0], pp[0]) + __na_mul(mm[4], pp[1]) +
        __na_mul(mm[8], pp[2]) + mm[12];
    y = __na_mul(mm[1], pp[0]) + __na_mul(mm[5], pp[1]) +
        __na_mul(mm[9], pp[2]) + mm[13];
    w = __na_mul(mm[3], pp[0]) + __na_mul(mm[7], pp[1]) +
        __na_mul(mm[11], pp[2]) + mm[15];
    if (w <= __NA_W_EPS_Q)
        return 0;
    half = __na_mul(__na_div(x, w), __NA_Q_HALF) + __NA_Q_HALF;
    px = __na_mul(half, swq);
    half = __na_mul(__na_div(y, w), __NA_Q_HALF) + __NA_Q_HALF;
    py = __na_mul(__NA_Q_ONE - half, shq);      /* Y flip     */
    __na_stf(sx, __na_q2f(px));
    __na_stf(sy, __na_q2f(py));
    return (px >= 0 && px <= swq && py >= 0 && py <= shq);
}

/* VV-style name/weapon: read an UE4 FString (UTF-16LE) data pointer through
 * the SAME low-exposure access_process_vm path used for bones (no ptrace,
 * no fd, no syscall -> no new detection surface). Store RAW UTF-16LE bytes
 * (cap bytes = cap/2 code units); nova_draw renders ASCII via 5x7 and CJK
 * via the embedded 16x16 bitmap font. Zero detection surface: pure read. */
static void __na_name_utf16(u64 strptr, char *out, int cap)
{
    int bytes = cap;

    out[0] = 0;
    if (!strptr || cap < 2)
        return;
    if (__na_rm((unsigned long)strptr, out, bytes) != bytes) {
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
#define __NA_THROW_G_Q   98000    /* 9.8 m/s^2 = 980 cm/s^2       */
static void __na_scan_throws(u64 actors, u32 n, const u32 *mvp,
                             u32 sw, u32 sh, int self_x, int self_y,
                             struct nova_throw_snap *ts)
{
    u32 i, j;

    for (i = 0; i < n && ts->n < NOVA_THROW_MAX; i++) {
        u64 actor = __na_rd64((unsigned long)(actors + (u64)i * 8));
        u32 typ, age, spawned;
        u32 vbits[3], pbits[3];
        int pos[3], vel[3];
        s32 vz0, t_land, g;
        struct nova_throw_item *it;
        int k;
        s64 d2;

        if (!actor) continue;
        typ = __na_rd32((unsigned long)(actor + __na_off.AActor_ThrowType));
        if (typ < NOVA_THROW_GRENADE || typ > NOVA_THROW_THERMITE) continue;
        pbits[0] = __na_rdf((unsigned long)(actor + __na_off.AActor_ThrowVel - 12));
        pbits[1] = __na_rdf((unsigned long)(actor + __na_off.AActor_ThrowVel - 8));
        pbits[2] = __na_rdf((unsigned long)(actor + __na_off.AActor_ThrowVel - 4));
        vbits[0] = __na_rdf((unsigned long)(actor + __na_off.AActor_ThrowVel + 0));
        vbits[1] = __na_rdf((unsigned long)(actor + __na_off.AActor_ThrowVel + 4));
        vbits[2] = __na_rdf((unsigned long)(actor + __na_off.AActor_ThrowVel + 8));
        spawned = __na_rd32((unsigned long)(actor + __na_off.AActor_ThrowSpawnMs));
        /* age            (ms),        ;    30s        */
        age = (u32)jiffies_to_msecs(jiffies) - spawned;
        if (age > 30000) continue;
        for (k = 0; k < 3; k++) {
            pos[k] = __na_f2q(pbits[k]) >> 16;    /* cm */
            vel[k] = __na_f2q(vbits[k]) >> 16;    /* cm/s */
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
            s32 dur = (typ == NOVA_THROW_SMOKE) ? __ncfg_get_val(__NC_SMT)
                    : (typ == NOVA_THROW_FIRE)  ? __ncfg_get_val(__NC_FIT)
                                                : __ncfg_get_val(__NC_ALUT);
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
            s32 ntr = __ncfg_get_val(__NC_THRN);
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
            s32 dist_lim = __ncfg_get_val(__NC_THD);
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
/* target scan: GWorld->Level->Actors -> per actor pos/hp/team/visible   */
/* Every offset is a placeholder from SET_OFFSET; no hardcoded address. */
/* ------------------------------------------------------------------ */
static void __na_scan_targets(void)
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
    sw = READ_ONCE(__na_fb_w) ? READ_ONCE(__na_fb_w) : __na_off.screen_w;
    sh = READ_ONCE(__na_fb_h) ? READ_ONCE(__na_fb_h) : __na_off.screen_h;

    /* activation gate: version must match, module base + GWorld + fb present */
    if (__na_off.version != NOVA_OFF_VERSION ||
        !__na_off.module_base || !__na_off.GWorld || !sw || !sh)
        return;
    /* memory reads below may sleep -> stay outside any atomic section */
    if (__na_rm((unsigned long)__na_off.ViewMatrix, mvp, sizeof(mvp)) != sizeof(mvp))
        return;

    world = __na_rd64((unsigned long)__na_off.GWorld);
    if (!world) return;
    level = __na_rd64((unsigned long)(world + __na_off.UWorld_PersistentLevel));
    if (!level) return;
    actors = __na_rd64((unsigned long)(level + __na_off.ULevel_Actors));
    if (!actors) return;
    n = __na_rd32((unsigned long)(level + __na_off.ULevel_ActorsCount));
    if (!n || n > 4096) return;

    cam = __na_rd64((unsigned long)__na_off.CameraCachePrivate); /*     */
    WRITE_ONCE(__na_lock_cam_addr, cam);  /* auto-recoil closed loop: real camera rotation */
    local_team = __na_rd32((unsigned long)(cam + __na_off.APawn_TeamID));
    /*         :       FVector Location (cam+0/4/8, IEEE754 float)
     * ->      (__na_f2q        >>16).        ,    x/y   
     *    self   .    (cam==0)  self=0,                  
     *        ,         self               .
     * cam   Location         (UE4 FCameraCacheEntry     +4    TimeStamp). */
    if (cam) {
        self_x = (int)(__na_f2q(__na_rdf(cam + 0)) >> 16);
        self_y = (int)(__na_f2q(__na_rdf(cam + 4)) >> 16);
    }

    /* fill the BACK buffer (nobody reads it while we build) */
    front = smp_load_acquire(&__na_tg_front);
    back = front ^ 1;
    buf = __na_tg_buf[back];
    ws = &__na_ws_buf[back];
    memset(ws, 0, sizeof(*ws));         /* back        ,     */
    memset(&__na_loot_buf[back], 0, sizeof(__na_loot_buf[back]));
    memset(&__na_island_buf[back], 0, sizeof(__na_island_buf[back]));
    memset(&__na_throw_buf[back], 0, sizeof(__na_throw_buf[back]));
    memset(&__na_pin_buf[back], 0, sizeof(__na_pin_buf[back]));
    __na_pin_state_prev[back] = 0;
    memset(&__na_veh_buf[back], 0, sizeof(__na_veh_buf[back]));
    memset(&__na_zone_buf[back], 0, sizeof(__na_zone_buf[back]));
    memset(&__na_extra_buf[back], 0, sizeof(__na_extra_buf[back]));

    /* actor     :           ,        actor[0]    .
     *   access_process_vm          actor    ,        
     * "        ".       n   actor (  ),       . */
    if (n > 1) {
        __na_actor_phase = (__na_actor_phase + 1 + (__na_rand() % 7)) % n;
    } else {
        __na_actor_phase = 0;
    }
    for (i = 0; i < n && out < NOVA_TARGET_MAX; i++) {
        u32 ai = (__na_actor_phase + i) % n;   /*      */
        u64 actor = __na_rd64((unsigned long)(actors + (u64)ai * 8));
        s32 hp;
        s64 sq;   /* s64: squared Q16 sum cannot overflow; unused anyway */
        u32 team, vis;
        u64 root, bonebase;
        u32 wpos[3];       /* raw IEEE754 bits */
        int k, bn = 0;
        struct nova_target *t;

        if (!actor) continue;
        hp = __na_f2q(__na_rdf((unsigned long)(actor + __na_off.APawn_Health)));
        if (hp <= 0) continue;                         /* dead filter */
        team = __na_rd32((unsigned long)(actor + __na_off.APawn_TeamID));
        if (team == local_team) continue;               /* teammate filter */

        root = __na_rd64((unsigned long)(actor + __na_off.AActor_RootComponent));
        if (!root) continue;
        wpos[0] = __na_rdf((unsigned long)(root + __na_off.USceneComponent_RelativeLocation + 0));
        wpos[1] = __na_rdf((unsigned long)(root + __na_off.USceneComponent_RelativeLocation + 4));
        wpos[2] = __na_rdf((unsigned long)(root + __na_off.USceneComponent_RelativeLocation + 8));

        /* visible bool field (main path);     offset */
        vis = __na_rd32((unsigned long)(actor + __na_off.AActor_bVisible)) ? 1u : 0u;
        /* userspace raycast fallback overrides (SET_RAY),     */
        if (__na_ray_valid && __na_ray_slot == out)
            vis = __na_ray_vis;   /* value supplied by userspace raycast */
        /* HOK "real visibility" gate: only the HOK CD/visibility feeder
         * (userspace raycast or DRM-pixel scan) can clear a false bVisible.
         * It never promotes a hidden target to visible. */
        if (READ_ONCE(__na_curgame) == __NA_GAME_HOK &&
            (__na_ray_valid || __na_drm_vis_valid)) {
            u32 rv = __na_ray_valid ? __na_ray_vis : 0u;
            u32 dv = (__na_drm_vis_valid && out < __na_drm_vis_n)
                     ? __na_drm_vis_px[out] : 0u;
            vis = (vis && rv && dv) ? 1u : 0u;
        }

        /* world snap:      self      (  ,   ),        .
         *    W2S    ->    /          (         ).
         *    NOVA_WORLD_ENEMY_MAX,       N  (       ). */
        if (wout < NOVA_WORLD_ENEMY_MAX) {
            ws->e[wout].dx    = (int)(__na_f2q(wpos[0]) >> 16) - self_x;
            ws->e[wout].dy    = (int)(__na_f2q(wpos[1]) >> 16) - self_y;
            ws->e[wout].color = vis ? NOVA_COLOR_VISIBLE : NOVA_COLOR_COVER;
            wout++;
        }

        bonebase = __na_rd64((unsigned long)(actor + __na_off.BoneArray));

        t = &buf[out];
        memset(t, 0, sizeof(*t));
        t->visible = (int)vis;
        t->color = vis ? NOVA_COLOR_VISIBLE : NOVA_COLOR_COVER;
        t->hp = hp >> 16;          /* Q16 -> integer HP */
        /* HOK enemy cooldowns: read ONLY from dumped fields in __na_off.
         * A zero/unset address yields -1 (no data) -- never a fake number. */
        t->cd_s1 = t->cd_s2 = t->cd_s3 = t->cd_s4 = -1;
        t->cd_sum = t->cd_act = t->cd_pas = -1;
        if (READ_ONCE(__na_curgame) == __NA_GAME_HOK) {
            u64 srcs[7];
            int *dsts[7], k;
            srcs[0] = __na_off.HOK_ECD1; dsts[0] = &t->cd_s1;
            srcs[1] = __na_off.HOK_ECD2; dsts[1] = &t->cd_s2;
            srcs[2] = __na_off.HOK_ECD3; dsts[2] = &t->cd_s3;
            srcs[3] = __na_off.HOK_ECD4; dsts[3] = &t->cd_s4;
            srcs[4] = __na_off.HOK_ESUM; dsts[4] = &t->cd_sum;
            srcs[5] = __na_off.HOK_EITM; dsts[5] = &t->cd_act;
            srcs[6] = __na_off.HOK_EPAS; dsts[6] = &t->cd_pas;
            for (k = 0; k < 7; k++) {
                s32 raw;
                if (!srcs[k])
                    continue;
                raw = __na_rd32((unsigned long)(actor + srcs[k]));
                if (raw <= 0) {
                    *dsts[k] = 0;      /* ready / no cooldown */
                } else {
                    u32 sec = (__na_off.HOK_CDScale & 1u)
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
        if (__na_off.APawn_IsDowned)
            t->is_downed = __na_rd32((unsigned long)
                        (actor + __na_off.APawn_IsDowned)) ? 1 : 0;
        if (__na_off.APawn_IsBot) {
            u32 bv = __na_rd32((unsigned long)(actor + __na_off.APawn_IsBot));
            t->is_bot = bv ? 1 : 0;
        }
        if (t->is_bot < 0 && __na_off.APawn_ClassPtr) {
            u64 np = __na_rd64((unsigned long)(actor + __na_off.APawn_ClassPtr));
            if (np) {
                char bot[32];
                int bi;
                for (bi = 0; bi < 30; bi++) {
                    u8 ch = (u8)__na_rd32((unsigned long)(np + bi));
                    if (!ch) break;
                    bot[bi] = (char)ch;
                }
                bot[bi] = 0;
                if (__na_cstr_has(bot, "Bot") || __na_cstr_has(bot, "AI") ||
                    __na_cstr_has(bot, "Puppet") || __na_cstr_has(bot, "Sim"))
                    t->is_bot = 1;
            }
        }

        /* VV-style extras: same in-kernel read path, guarded by offsets so
         * an uncalibrated table yields empty/zero (never garbage). */
        t->team = (int)team;
        t->head_lv = -1; t->vest_lv = -1;
        t->kills = -1; t->deaths = -1;
        if (__na_off.APawn_Armor)
            t->armor = (int)(__na_f2q(__na_rdf((unsigned long)
                        (actor + __na_off.APawn_Armor))) >> 16);
        if (__na_off.APawn_HeadLevel)
            t->head_lv = (int)(__na_f2q(__na_rdf((unsigned long)
                        (actor + __na_off.APawn_HeadLevel))) >> 16);
        if (__na_off.APawn_VestLevel)
            t->vest_lv = (int)(__na_f2q(__na_rdf((unsigned long)
                        (actor + __na_off.APawn_VestLevel))) >> 16);
        if (__na_off.APawn_ProfId)
            t->prof_id = __na_rd32((unsigned long)
                        (actor + __na_off.APawn_ProfId));
        if (__na_off.APawn_Kills)
            t->kills = (int)(__na_f2q(__na_rdf((unsigned long)
                        (actor + __na_off.APawn_Kills))) >> 16);
        if (__na_off.APawn_Deaths)
            t->deaths = (int)(__na_f2q(__na_rdf((unsigned long)
                        (actor + __na_off.APawn_Deaths))) >> 16);
        if (__na_off.APawn_ClassPtr) {
            char cls[64];
            u64 np = __na_rd64((unsigned long)(actor + __na_off.APawn_ClassPtr));
            cls[0] = 0;
            if (np) {
                int ck;
                for (ck = 0; ck < 62; ck++) {
                    u8 ch = (u8)__na_rd32((unsigned long)(np + ck));
                    if (!ch) break;
                    cls[ck] = (char)ch;
                }
                cls[ck] = 0;
            }
            if (__ncfg_custom_class_match(cls))
                t->prof_id |= 0x80000000u;  /* bit31 =       */
        }
        if (__na_off.APawn_PlayerState) {
            u64 ps = __na_rd64((unsigned long)
                        (actor + __na_off.APawn_PlayerState));
            if (ps && __na_off.APlayerState_NamePtr)
                __na_name_utf16(__na_rd64((unsigned long)
                        (ps + __na_off.APlayerState_NamePtr)),
                        t->name, sizeof(t->name));
        }
        if (__na_off.APawn_WeaponNamePtr)
            __na_name_utf16(__na_rd64((unsigned long)
                        (actor + __na_off.APawn_WeaponNamePtr)),
                        t->weapon, sizeof(t->weapon));
        {
            char wpn[24];
            __na_ascii_fold(t->weapon, wpn, sizeof(wpn));
            t->wimg_id = __na_wicon_for(wpn);
        }
        /*   ( ):        -> Q16 ->  ,    s32    ,     */
        {
            s32 sx = __na_f2q(wpos[0]) - ((s32)self_x << 16);
            s32 sy = __na_f2q(wpos[1]) - ((s32)self_y << 16);
            s32 sz = __na_f2q(wpos[2]);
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
    if (!__na_w2s(mvp, wpos, (s32)sw, (s32)sh, &t->bx, &t->by)) {
            /*      :     /            (   ),
             *                 dx/dy    ,   FP. */
            s32 dx = __na_f2q(wpos[0]) - ((s32)self_x << 16);
            s32 dy = __na_f2q(wpos[1]) - ((s32)self_y << 16);
            s32 c0 = __na_f2q(mvp[0]), c1 = __na_f2q(mvp[1]);
            s32 r0 = __na_f2q(mvp[4]), r1 = __na_f2q(mvp[5]);
            s32 rx = __na_mul(dx, r0) + __na_mul(dy, r1);
            s32 fy = -(__na_mul(dx, c0) + __na_mul(dy, c1));
            s32 ax = rx < 0 ? -rx : rx, ay = fy < 0 ? -fy : fy;
            s32 m = ax > ay ? ax : ay;
            if (m <= 0) { rx = 0; fy = -__NA_Q_ONE; m = __NA_Q_ONE; }
            rx = __na_div(rx, m);
            fy = __na_div(fy, m);
            t->offscreen = 1;
            __na_stf(&t->dir_x, (u32)rx);
            __na_stf(&t->dir_y, (u32)fy);
            continue;                      /* behind camera / off screen */
        }

        /* per-bone W2S (indices from offset table) -> FINAL fb PIXELS */
        if (bonebase) {
            for (k = 0; k < (int)__na_off.bone_count && bn < NOVA_BONE_MAX; k++) {
                u32 bi = __na_off.bone_idx[k];
                u32 bp[3];                 /* raw IEEE754 bits */
                u64 bo = bonebase + (u64)bi * __na_off.bone_stride;
                bp[0] = __na_rdf((unsigned long)(bo + 0));
                bp[1] = __na_rdf((unsigned long)(bo + 4));
                bp[2] = __na_rdf((unsigned long)(bo + 8));
                if (__na_w2s(mvp, bp, (s32)sw, (s32)sh,
                             &t->bones[bn][0], &t->bones[bn][1]))
                    bn++;
            }
        }
        t->nbones = bn;
        /* bbox w/h from bone cloud (fb pixels),     refine */
        if (bn > 0) {
            s32 xmin, xmax, ymin, ymax, q;
            xmin = xmax = __na_f2q(__na_ldf(&t->bones[0][0]));
            ymin = ymax = __na_f2q(__na_ldf(&t->bones[0][1]));
            for (k = 1; k < bn; k++) {
                q = __na_f2q(__na_ldf(&t->bones[k][0]));
                if (q < xmin) xmin = q;
                if (q > xmax) xmax = q;
                q = __na_f2q(__na_ldf(&t->bones[k][1]));
                if (q < ymin) ymin = q;
                if (q > ymax) ymax = q;
            }
            __na_stf(&t->w, __na_q2f(xmax - xmin));
            __na_stf(&t->h, __na_q2f(ymax - ymin));
        }
        /* v5          (     +       +      ):
         *         0,       .                   ,
         *     = fuse_ms - cook_ms.    t->bx/by    W2S   . */
        if (__na_off.APawn_ThrowState && __ncfg_get_val &&
            __ncfg_get_val(__NC_PINWARN) &&
            __na_pin_buf[back].n < NOVA_PIN_MAX && out < 32) {
            u32 st = __na_rd32((unsigned long)(actor + __na_off.APawn_ThrowState));
            u32 bit = 1u << out;
            u32 now = (u32)jiffies_to_msecs(jiffies);
            u32 was = __na_pin_state_prev[back];
            if (st) {
                struct nova_pin_item *pi = &__na_pin_buf[back].item[__na_pin_buf[back].n];
                u32 item = __na_off.APawn_ThrowItem
                         ? __na_rd32((unsigned long)(actor + __na_off.APawn_ThrowItem)) : 0;
                u32 fuse = __na_off.APawn_ThrowFuseMs
                         ? __na_rd32((unsigned long)(actor + __na_off.APawn_ThrowFuseMs)) : 0;
                u32 cook = __na_off.APawn_ThrowCookMs
                         ? __na_rd32((unsigned long)(actor + __na_off.APawn_ThrowCookMs)) : 0;
                if (!cook || cook > 30000) {
                    if (!(was & bit)) __na_pin_start[back][out] = now;
                    cook = now - __na_pin_start[back][out];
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
                    fuse = (pi->kind == NOVA_PIN_SMOKE) ? (u32)__ncfg_get_val(__NC_SMT) * 1000u
                         : (pi->kind == NOVA_PIN_FIRE)  ? (u32)__ncfg_get_val(__NC_FIT) * 1000u
                         : (pi->kind == NOVA_PIN_THERM) ? (u32)__ncfg_get_val(__NC_ALUT) * 1000u
                         : 3500u;   /*          3.5s */
                pi->cook_ms = cook;
                pi->fuse_ms = fuse;
                __na_pin_buf[back].n++;
                __na_pin_state_prev[back] |= bit;
            } else {
                __na_pin_state_prev[back] &= ~bit;
            }
        }
        (void)sq;
        out++;
    }

    /* VV     :             ,    n=0 (     ).
     *       __na_rm()    access_process_vm   ,   hook/  . */
    if (__na_off.LootActors && __na_off.LootActorsCount &&
        __na_off.LootItemId && __na_off.LootClassPtr && __na_off.LootLocation) {
        u64 loots = __na_rd64((unsigned long)(level + __na_off.LootActors));
        u32 ln = __na_rd32((unsigned long)(level + __na_off.LootActorsCount));
        struct nova_loot_snap *ls = &__na_loot_buf[back];
        if (loots && ln && ln <= 256) {
            u32 li;
            for (li = 0; li < ln && ls->n < NOVA_LOOT_MAX; li++) {
                u64 la = __na_rd64((unsigned long)(loots + (u64)li * 8));
                u32 wpos[3];
                int k, rare_hit;
                char cls[64];
                const struct nova_loot_entry *e;
                struct nova_loot_item *it;
                if (!la) continue;
                cls[0] = 0;
                /* UClass       ASCII/UTF-16   ,       cls[64] */
                {
                    u64 np = __na_rd64((unsigned long)(la + __na_off.LootClassPtr));
                    for (k = 0; k < 62 && np; k++) {
                        u8 ch = (u8)__na_rd32((unsigned long)(np + k));
                        if (!ch) break;
                        cls[k] = (char)ch;
                    }
                    cls[k] = 0;
                }
                /*         (   /   /   /  /   ):
                 *   __na_lc_match   :        ,     bit3  
                 *   +      ,         /       . */
                e = __na_lc_match(cls);
                rare_hit = 0;
                {
                    int ri;
                    for (ri = 0; ri < NOVA_LOOT_RARE_N; ri++) {
                        const char *rp = __na_rare_cat[ri].cls;
                        const char *a = cls, *b = rp;
                        while (*a && *b) {
                            if (*a != *b) break;
                            a++; b++;
                        }
                        if (*b) continue;
                        rare_hit = 1;
                        if (!e) e = &__na_rare_cat[ri];
                        break;
                    }
                }
                if (!e) continue;
                wpos[0] = __na_rdf((unsigned long)(la + __na_off.LootLocation + 0));
                wpos[1] = __na_rdf((unsigned long)(la + __na_off.LootLocation + 4));
                wpos[2] = __na_rdf((unsigned long)(la + __na_off.LootLocation + 8));
                /*      (900008):               */
                if (e->item_id == 900008 &&
                    !__ncfg_custom_loot_match(cls))
                    continue;
                it = &ls->item[ls->n];
                if (__na_w2s(mvp, wpos, (s32)sw, (s32)sh,
                             &it->bx, &it->by)) {
                    s32 lx = __na_f2q(wpos[0]) - ((s32)self_x << 16);
                    s32 ly = __na_f2q(wpos[1]) - ((s32)self_y << 16);
                    s32 lz = __na_f2q(wpos[2]);
                    s64 l2 = (s64)lx * lx + (s64)ly * ly + (s64)lz * lz;
                    u64 r = 1ULL << 24;
                    int it2;
                    for (it2 = 0; it2 < 8 && l2 > 0; it2++)
                        r = (r + (u64)(l2 >> 16) / r) >> 1;
                    it->dist_m = l2 > 0 ? (int)(r / 25600ULL) : 0;
                    /*         (LCOL    9 =        , 0..8 =    ) */
                    it->color = (__ncfg_get_val(__NC_LCOL) == 9)
                                ? e->text_color
                                : __ncfg_get()->color_loot;
                    it->item_id = e->item_id;
                    it->category = e->category;
                    it->flags = 0;
                    /*      bit3:         +   (AWM/Mk14/Groza...
                     *        ,     bit3;            ). */
                    if (rare_hit) {
                        int ri;
                        it->flags |= 8u;
                        for (ri = 0; ri < NOVA_LOOT_RARE_N; ri++) {
                            const char *rp = __na_rare_cat[ri].cls;
                            const char *a = cls, *b = rp;
                            while (*a && *b) {
                                if (*a != *b) break;
                                a++; b++;
                            }
                            if (*b) continue;
                            strncpy(it->name, __na_rare_cat[ri].tag,
                                    sizeof(it->name) - 1);
                            it->name[sizeof(it->name) - 1] = 0;
                            break;
                        }
                    }
                    /*        /        (    , 0=   ) */
                    if (e->category == NOVA_LC_AIRDROP &&
                        __na_off.AActor_OpenState)
                        it->flags |= __na_rd32((unsigned long)
                                    (la + __na_off.AActor_OpenState)) ? 1u : 0u;
                    if ((e->category == NOVA_LC_GOLD ||
                         e->item_id == 901017) &&
                        __na_off.AActor_GoldCross)
                        it->flags |= __na_rd32((unsigned long)
                                    (la + __na_off.AActor_GoldCross)) ? 2u : 0u;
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
        struct nova_extra_snap *ex = &__na_extra_buf[back];
        struct nova_loot_snap *ls = &__na_loot_buf[back];
        int li;
        for (li = 0; li < ls->n; li++) {
            if (ls->item[li].category == NOVA_LC_AIRDROP &&
                (ls->item[li].flags & 1u)) ex->airdrop_open = 1;
            if (ls->item[li].flags & 2u) ex->gold_cross = 1;
            if (ls->item[li].flags & 4u) ex->box_preview_n++;
        }
        if (__na_off.VehicleActors && __na_off.VehicleActorsCount &&
            __na_off.VehicleLocation) {
            u64 va = __na_rd64((unsigned long)(level + __na_off.VehicleActors));
            u32 vn = __na_rd32((unsigned long)(level + __na_off.VehicleActorsCount));
            struct nova_vehicle_snap *vs = &__na_veh_buf[back];
            if (va && vn && vn <= 64) {
                u32 vi;
                for (vi = 0; vi < vn && vs->n < NOVA_VEHICLE_MAX; vi++) {
                    u64 a = __na_rd64((unsigned long)(va + (u64)vi * 8));
                    u32 wpos[3];
                    struct nova_vehicle_item *v;
                    if (!a) continue;
                    wpos[0] = __na_rdf((unsigned long)(a + __na_off.VehicleLocation + 0));
                    wpos[1] = __na_rdf((unsigned long)(a + __na_off.VehicleLocation + 4));
                    wpos[2] = __na_rdf((unsigned long)(a + __na_off.VehicleLocation + 8));
                    v = &vs->item[vs->n];
                    memset(v, 0, sizeof(*v));
                    v->hp = -1; v->fuel = -1;
                    if (__na_off.VehicleHealth)
                        v->hp = (int)(__na_f2q(__na_rdf((unsigned long)
                                    (a + __na_off.VehicleHealth))) >> 16);
                    if (__na_off.VehicleFuel)
                        v->fuel = (int)(__na_f2q(__na_rdf((unsigned long)
                                    (a + __na_off.VehicleFuel))) >> 16);
                    {
                        s32 dx = __na_f2q(wpos[0]) - ((s32)self_x << 16);
                        s32 dy = __na_f2q(wpos[1]) - ((s32)self_y << 16);
                        s32 dz = __na_f2q(wpos[2]);
                        s64 d2 = (s64)dx * dx + (s64)dy * dy + (s64)dz * dz;
                        u64 r = 1ULL << 24;
                        int it2;
                        for (it2 = 0; it2 < 8 && d2 > 0; it2++)
                            r = (r + (u64)(d2 >> 16) / r) >> 1;
                        v->dist_m = d2 > 0 ? (int)(r / 25600ULL) : 0;
                    }
                    if (__na_w2s(mvp, wpos, (s32)sw, (s32)sh,
                                 &v->bx, &v->by)) {
                        if (__na_off.VehicleClassPtr) {
                            u64 np = __na_rd64((unsigned long)
                                        (a + __na_off.VehicleClassPtr));
                            int ck;
                            if (np) {
                                for (ck = 0; ck < 22; ck++) {
                                    u8 ch = (u8)__na_rd32((unsigned long)(np + ck));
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
        if (__na_off.ZoneCircles && __na_off.ZoneCircleCount) {
            u64 zc = __na_rd64((unsigned long)(world + __na_off.ZoneCircles));
            u32 zn = __na_rd32((unsigned long)(world + __na_off.ZoneCircleCount));
            struct nova_zone_snap *zs = &__na_zone_buf[back];
            if (zc && zn && zn <= NOVA_ZONE_MAX) {
                u32 zi;
                for (zi = 0; zi < zn; zi++) {
                    u64 z = zc + (u64)zi * 24; /* 3 x int32: x,y,r (cm) */
                    struct nova_zone_circle *cc = &zs->c[zs->n];
                    cc->x = (int)__na_rd32((unsigned long)(z + 0));
                    cc->y = (int)__na_rd32((unsigned long)(z + 4));
                    cc->r = (int)__na_rd32((unsigned long)(z + 8));
                    cc->phase = zi ? 1 : 0;
                    zs->n++;
                }
            }
        }
    }

    /*    :         kills     (kills>=0       ) */
    if (__na_off.APawn_Kills) {
        int j, kbest = -1, kmax = -1;
        for (j = 0; j < out; j++)
            if (buf[j].kills > kmax) { kmax = buf[j].kills; kbest = j; }
        if (kbest >= 0) buf[kbest].is_king = 1;
    }

    /*        :     buf[0..out)   ,       /     unknown,
     *           (fail-closed). */
    {
        struct nova_island_snap *is = &__na_island_buf[back];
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
    if (__na_off.AActor_ThrowVel && __na_off.AActor_ThrowType &&
        __na_off.AActor_ThrowSpawnMs && actors && n) {
        __na_scan_throws(actors, n, mvp, sw, sh, self_x, self_y,
                         &__na_throw_buf[back]);
    } else if (__ncfg_get_val && __ncfg_get_val(__NC_THSRC) &&
               __ncfg_get_val(__NC_THROW)) {
        struct nova_throw_snap *ts = &__na_throw_buf[back];
        struct nova_throw_item *it = &ts->item[0];
        s32 vq = __ncfg_get_val(__NC_THANG); /* cm/s Q16 = 100*Q16 m/s */
        s32 angq = __ncfg_get_val(__NC_THP); /* deg Q16 */
        s32 durq = __ncfg_get_val(__NC_THS); /* s Q16 */
        s32 radq = __na_mul(angq, __NA_RAD_Q);
        s32 vx = __na_mul(vq, __na_sin(__NA_HPI_Q - radq));
        s32 vz = __na_mul(vq, __na_sin(radq));
        s32 tms = (s32)(((s64)durq * 1000) >> 16); /* Q16   ->    ms */
        s32 g = __NA_THROW_G_Q >> 16;
        int k;
        u32 lim = (u32)__ncfg_get_val(__NC_THRN);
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

    memcpy(__na_mvp_buf[back], mvp, sizeof(mvp));

    /* publish: count first, then release-store the front index. nova_draw's
     * smp_load_acquire(front) pairs with this barrier -> consistent frame. */
    /* world snap   target    front:      ,     .
     *    n   store_release;     load_acquire        . */
    WRITE_ONCE(ws->self_x, self_x);
    WRITE_ONCE(ws->self_y, self_y);
    WRITE_ONCE(ws->n, wout);
    WRITE_ONCE(__na_tg_n[back], (int)out);
    smp_store_release(&__na_tg_front, back);
}

/* ------------------------------------------------------------------ */
/* pick nearest visible target -> feed aim branch (only RED is lockable)  */
/* Reads the immutable FRONT snapshot; no lock, no seqlock needed.        */
/* ------------------------------------------------------------------ */
/*            (         ; 0=  ,        ) */
static void __na_local_weapon(char *out, int cap)
{
    u64 p;
    out[0] = 0;
    if (!__na_off.LocalWeaponNamePtr) return;
    p = __na_rd64((unsigned long)__na_off.LocalWeaponNamePtr);
    __na_name_utf16(p, out, cap);
}
static int __na_weapon_is_sniper(const char *w)
{
    static const char *const k[] = {
        "AWM", "Kar98", "M24", "SKS", "VSS", "Mini14", "Mk14",
        "Win94", "SLR", "QBU", "Mosin", "Mk12", "Crossbow", NULL
    };
    int i;
    char a[24];
    __na_ascii_fold(w, a, sizeof(a));
    for (i = 0; k[i]; i++)
        if (__na_cstr_has(a, k[i])) return 1;
    return 0;
}
static int __na_weapon_is_shotgun(const char *w)
{
    static const char *const k[] = {
        "S686", "S1897", "S12K", "DP12", "M1014", "Sawed", "Dragon", NULL
    };
    int i;
    char a[24];
    __na_ascii_fold(w, a, sizeof(a));
    for (i = 0; k[i]; i++)
        if (__na_cstr_has(a, k[i])) return 1;
    return 0;
}
/*          :  nova_draw.c         "       ".
 *       (LocalWeaponNamePtr==0)     0,    . */
int __na_is_shotgun(void)
{
    char lw[24];
    __na_local_weapon(lw, sizeof(lw));
    return __na_weapon_is_shotgun(lw);
}

static void __na_pick_aim_target(void)
{
    int i, cnt = 0, best = -1, best_rank = 99;
    s64 d, best_d = ((s64)1 << 60);   /* squared distance, s64 avoids overflow */
    s32 cx = 0, cy = 0, dx, dy;
    u32 sw = READ_ONCE(__na_fb_w) ? READ_ONCE(__na_fb_w) : __na_off.screen_w;
    u32 sh = READ_ONCE(__na_fb_h) ? READ_ONCE(__na_fb_h) : __na_off.screen_h;
    s32 swq, shq, halfw, halfh;
    struct nova_target *tg = __na_gt(&cnt);
    struct nova_aim_profile *prof;
    int scope;
    /* auto-detect ADS/hip from current horizontal FOV: zoomed FOV -> scope profile */
    {
        s32 hfov = __na_f2q(__na_ldf(&__na_off.hfov_deg));
        scope = (hfov > 0 && hfov < (70 << 16)) ? 1 : 0;
    }
    int cover_hit = __ncfg_get_val(__NC_COVH) ? 1 : 0;
    int no_down = __ncfg_get_val(__NC_NODN) ? 1 : 0;
    s32 range_m, fov_px, fov_px2;
    char lw[24];

    if (!sw || !sh || !tg || cnt <= 0)
        return;
    prof = __ncfg_aim_prof(scope);
    /*   /          (%     )   (m) */
    range_m = scope ? __ncfg_get_val(__NC_SDST) : __ncfg_get_val(__NC_HDST);
    {
        s32 pct = scope ? __ncfg_get_val(__NC_SRNG) : __ncfg_get_val(__NC_HRNG);
        if (pct <= 0) pct = scope ? 70 : 50;
        fov_px = __na_mul((s32)sw, (pct << 10)) >> 6;   /* sw * pct / 100, Q16   */
        fov_px = (s32)(((s64)sw * pct) / 100);
        fov_px2 = (s32)(((s64)fov_px * fov_px) >> 16);
    }
    swq = (s32)sw << 16; shq = (s32)sh << 16;
    halfw = __na_mul(swq, __NA_Q_HALF);
    halfh = __na_mul(shq, __NA_Q_HALF);
    __na_local_weapon(lw, sizeof(lw));
    {
        int snip = __ncfg_get_val(__NC_SNIP) ? 1 : 0;
        int shot = __ncfg_get_val(__NC_SHOT) ? 1 : 0;
        int drag = __ncfg_get_val(__NC_DRAG) ? 1 : 0;
        int clsl = __ncfg_get_val(__NC_CLSL) ? 1 : 0;
        int any_lock = snip || shot || drag || clsl;
        int allow = 1;
        char a[24];
        __na_ascii_fold(lw, a, sizeof(a));
        if (any_lock) {
            allow = 0;
            if (snip && __na_weapon_is_sniper(lw)) allow = 1;/*  +   */
            if (shot && __na_weapon_is_shotgun(lw)) allow = 1;/*    */
            if (drag && __na_cstr_has(a, "dragon")) allow = 1;/*       */
            if (clsl && __ncfg_custom_class_match(lw)) allow = 1;/*     */
        }
        if (!allow) { __na_tgt_valid = 0; return; }
    }
    for (i = 0; i < cnt; i++) {
        int rank;
        if (!tg[i].visible && !cover_hit) continue;   /*     :     targets */
        if (tg[i].offscreen) continue;
        if (no_down && tg[i].is_downed) continue;     /*        */
        if (range_m > 0 && tg[i].dist_m > range_m) continue;
        if (prof->range_m > 0 && tg[i].dist_m > prof->range_m) continue;
        dx = __na_f2q(__na_ldf(&tg[i].bx)) - halfw;
        dy = __na_f2q(__na_ldf(&tg[i].by)) - halfh;
        d = (s64)dx * (s64)dx + (s64)dy * (s64)dy;
        if (fov_px2 > 0 && d > (s64)fov_px2) continue;
        if (prof->fov_px > 0) {
            s64 pf = (s64)prof->fov_px << 16;
            if (d > pf * pf) continue;
        }
        /*   /     :   (0)        (1),           */
        rank = tg[i].is_downed ? 1 : 0;
        if (rank < best_rank || (rank == best_rank && d < best_d)) {
            best_rank = rank;
            best_d = d; best = i;
            cx = __na_f2q(__na_ldf(&tg[i].bx));
            cy = __na_f2q(__na_ldf(&tg[i].by));
        }
    }

    if (best >= 0) {
        s32 hfov = __na_f2q(__na_ldf(&__na_off.hfov_deg));
        s32 vfov;
        if (hfov <= 0)
            hfov = __NA_DEG90_Q;
        vfov = __na_div(__na_mul(hfov, shq), swq);
        dx = cx - halfw;
        dy = cy - halfh;
        {
            /* aim part (cfg 164): 0=head 1=chest 2=legs 3=feet 4=nearest-center.
             * Target box h (tg[i].h) shifts the aim point down from box center. */
            s32 part = __ncfg_get_val ? __ncfg_get_val(164) : 4;
            s32 bh = __na_f2q(__na_ldf(&tg[best].h));
            s32 shift = 0;
            if (part == 0)      shift = -__na_mul(bh, 16384); /* 1/4 up (head) */
            else if (part == 1) shift = 0;                   /* center (chest) */
            else if (part == 2) shift = __na_mul(bh, 19661); /* 0.30 down (legs) */
            else if (part == 3) shift = __na_mul(bh, 32768); /* 0.50 down (feet) */
            dy += shift;
        }
        __na_new_target(__na_mul(__na_div(dx, swq), hfov),
                        -__na_mul(__na_div(dy, shq), vfov));
        /*   /       +     humanizer */
        __na_prof_ease = prof->ease_k;
        __na_prof_step = prof->max_step;
        __na_prof_hit  = prof->hit_lo;
        __na_prof_react= prof->react_ms > 0 ? (u32)prof->react_ms : 60u;
    } else {
        __na_tgt_valid = 0;   /* no visible target -> release lock */
    }
}

/* ------------------------------------------------------------------ */
/* Kernel-only auto discovery: find game pid + its .so load base.         */
/* No APK, no ioctl, no ptrace/fd/syscall. Called from the 60Hz workloop. */
/* ------------------------------------------------------------------ */
static void __na_autodiscover(void)
{
    struct task_struct *p;
    int found_pid = 0;
    const char *const *cc;
    unsigned long base;

    if (READ_ONCE(__na_pid) && READ_ONCE(__na_off.module_base))
        return;                       /* already bound */

    rcu_read_lock();
    for_each_process(p) {
        for (cc = __na_game_comms; *cc; cc++) {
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
    WRITE_ONCE(__na_pid, found_pid);

    /* identify WHICH game by full package name (comm is truncated), so
     * nova_draw can load that game's   menu. */
    __na_detect_game();

    /* engine .so differs per game; pick by id, fall back to compile-time
     * default. Real-machine package/so names are placeholders to calibrate. */
    {
        const char *so = __NA_AUTO_SO;
        switch (READ_ONCE(__na_curgame)) {
        case __NA_GAME_HOK:  so = "libil2cpp.so"; break;  /* Unity/IL2CPP */
        case __NA_GAME_DFM:  so = "libUE5.so";    break;  /* UE5 */
        case __NA_GAME_VCT:  so = "libUE4.so";    break;  /*       */
        default:             so = __NA_AUTO_SO;   break;  /* PUBG: libUE4.so */
        }
        base = __na_auto_base(so);
    }
    if (base)
        WRITE_ONCE(__na_off.module_base, base);
}

/* ------------------------------------------------------------------ */
/* 60Hz compute tick -- workqueue (process context)                      */
/* ------------------------------------------------------------------ */
static void __na_tick(void)
{
    const struct __na_curve *c;
    s32 ay = 0, ap = 0, ry = 0, rp = 0;

    /* game lifecycle:            ,  pid/base     
     * autodiscover            (       /       ). */
    if (READ_ONCE(__na_pid)) {
        struct pid *p;
        struct task_struct *t;
        int alive;
        rcu_read_lock();
        p = find_vpid(READ_ONCE(__na_pid));
        t = p ? pid_task(p, PIDTYPE_PID) : NULL;
        alive = (t != NULL);
        rcu_read_unlock();
        if (!alive) {
            WRITE_ONCE(__na_pid, 0);
            WRITE_ONCE(__na_off.module_base, 0);
            WRITE_ONCE(__na_curgame, __NA_GAME_NONE);
            __na_clear();
        }
    }

    /* zero-APK auto discovery: keep trying until pid + base are bound. */
    if (!READ_ONCE(__na_pid) || !READ_ONCE(__na_off.module_base)) {
        if (__na_disc_cd == 0) {
            __na_autodiscover();
            __na_disc_cd = 20;        /* ~300ms between attempts */
        } else {
            __na_disc_cd--;
        }
    }
    /*         :               /  /     */
    if (READ_ONCE(__na_pid))
        __ncfg_auto_init();
    /*        /          humanizer (        ) */
    {
        s32 hfov = __na_f2q(__na_ldf(&__na_off.hfov_deg));
        struct nova_aim_profile *p =
            __ncfg_aim_prof(hfov > 0 && hfov < (70 << 16) ? 1 : 0);
        __na_prof_ease = p->ease_k;
        __na_prof_step = p->max_step;
        __na_prof_hit  = p->hit_lo;
        __na_prof_react = p->react_ms > 0 ? (u32)p->react_ms : 60u;
    }

    /*        (cfg86):                   ,
     *         (  /  )     ;         /      . */
    if (__ncfg_get_val(__NC_PATROL)) {
        unsigned long now = jiffies;
        if (__na_patrol_last) {
            unsigned long dt = now - __na_patrol_last;
            if (dt <= 1) {
                __na_patrol_flags |= 1u;
                __na_patrol_ticks++;
            } else if (dt > HZ) {
                __na_patrol_flags |= 2u;
                __na_patrol_ticks++;
            } else {
                __na_patrol_ticks = 0;
                __na_patrol_flags = 0;
            }
            WRITE_ONCE(__na_patrol_alert,
                       (__na_patrol_ticks >= 6 && __na_patrol_flags) ? 1u : 0u);
        }
        __na_patrol_last = now;
    } else {
        WRITE_ONCE(__na_patrol_alert, 0);
        __na_patrol_last = 0;
        __na_patrol_ticks = 0;
        __na_patrol_flags = 0;
    }

    /*   -    :      20Hz,        burst(     )  
     * quiet(     ),                  .      
     * scan_cd   ,          ;       ,   /ESP    . */
    if (__na_quiet_left) {
        __na_quiet_left--;
    } else if (__na_scan_cd == 0 || __na_burst_left) {
        /* burst     scan_cd    ,        ,       */
        if (__na_burst_left)
            __na_burst_left--;
        __na_scan_targets();
        __na_pick_aim_target();
        __na_scan_cd = (__NA_SCAN_EVERY - 1) + (__na_rand() % 3); /* 2..4 tick    */
        /*     ,         :
         *   ~1/8    quiet 1..3   (    )
         *   ~1/6    burst 1..2   (     ) */
        if ((__na_rand() & 0x7) == 0)
            __na_quiet_left = 1 + (__na_rand() % 3);
        else if ((__na_rand() % 6) == 0)
            __na_burst_left = 1 + (__na_rand() % 2);
    } else {
        __na_scan_cd--;
    }
    __na_moba_vel_tick();     /* MOBA          (        ) */
    /* VV trigger gate: aim output runs ONLY when the selected trigger is active.
     * mode 0 = fire held (default, backwards compatible with old cfg);
     * mode 1 = scope edge -> one-shot lock toward target inside aim circle;
     * mode 2 = scope edge one-shot OR fire held (continuous aim). */
    {
        s32 trig = __ncfg_get_val ? __ncfg_get_val(__NC_AIM_TRIG) : 0;
        s32 hfov = __na_f2q(__na_ldf(&__na_off.hfov_deg));
        u32 ads = (hfov > 0 && hfov < (70 << 16)) ? 1u : 0u;
        u32 fire = READ_ONCE(__na_firing) ? 1u : 0u;
        u32 aim_gate = 0;
        /* If the input_handler is absent on this device (external fire path),
         * mode0/mode2 must not be permanently dead. Only fall back when no
         * fire event has EVER been seen; once __zq_flt is active, fire is
         * authoritative and release must stop the aim. */
        if (!__na_fire_seen_at &&
            time_after(jiffies, msecs_to_jiffies(__NA_FIRE_TTL_MS)))
            fire = 1u;
        if (trig == 1) {
            if (ads && !__na_ads_prev) {
                __na_scope_shot = 1;
                __na_scope_shot_until = jiffies + msecs_to_jiffies(600);
                /* force a fresh target scan at the ADS edge */
                __na_scan_cd = 0;
            }
            if (!ads) __na_scope_shot = 0;
            aim_gate = __na_scope_shot && time_before(jiffies, __na_scope_shot_until);
            if (!aim_gate) __na_scope_shot = 0;
        } else if (trig == 2) {
            if (ads && !__na_ads_prev) {
                __na_scope_shot = 1;
                __na_scope_shot_until = jiffies + msecs_to_jiffies(600);
                __na_scan_cd = 0;
            }
            if (!ads) __na_scope_shot = 0;
            aim_gate = fire ||
                       (__na_scope_shot && time_before(jiffies, __na_scope_shot_until));
            if (!aim_gate) __na_scope_shot = 0;
        } else {
            aim_gate = fire;
        }
        __na_ads_prev = ads;
        if (__na_aim_en && aim_gate && __na_tgt_valid) {
            __na_human_update(__na_tgt_yaw - __na_cur_yaw,
                              __na_tgt_pitch - __na_cur_pitch, &ay, &ap);
        }
        WRITE_ONCE(__na_aim_active,
                   (__na_aim_en && aim_gate && __na_tgt_valid && __na_hit_ok)
                   ? 1u : 0u);
    }

    /*       +  :      /               */
    if (__ncfg_get_val && __ncfg_get_val(__NC_AWEAPON)) {
        char lw[24];
        u32 sig;
        __na_local_weapon(lw, sizeof(lw));
        sig = __na_hash_str(lw) ^ (__na_att_recoil_scale() << 16);
        if (sig != __na_auto_wpn_sig) {
            __na_auto_wpn_sig = sig;
            __na_auto_select_curve(lw);
        }
    }
    /* VV recoil consumers: 13 main + 236 antirec + 185 power + 124 gyro
     * + 174 adapt + 196 speed + 197 step + 123 gyro assist.
     * All in-kernel input/algorithm params, zero game-memory decrypt. */
    if (__ncfg_get_val && (__ncfg_get_val(__NC_REC) || __ncfg_get_val(236))) {
        u32 v_antirec = (u32)__ncfg_get_val(236);   /* home_antirec     */
        u32 v_gyro    = (u32)__ncfg_get_val(124);   /* ordinary_gyro_recoil       */
        u32 v_adapt   = (u32)__ncfg_get_val(174);   /* bow_adapt_gain       */
        u32 v_pow     = (u32)__ncfg_get_val(185);   /* bow_gain      */
        u32 v_spd     = (u32)__ncfg_get_val(196);   /* bow_speed    */
        u32 v_step    = (u32)__ncfg_get_val(197);   /* bow_step    */
        u32 v_gyro_en = (u32)__ncfg_get_val(123);   /* ordinary_gyro_preset       */
        u32 v_mask    = (u32)__ncfg_get_val(125);   /* gyro_mask        */
        u32 rec_on = __na_recoil_en || v_antirec;
        struct __na_curve cur;
        /*      0..100          Q16      */
        if (v_gyro  > 100u) v_gyro  = 100u;
        if (v_adapt > 100u) v_adapt = 100u;
        if (v_pow   > 100u) v_pow   = 100u;
        if (v_spd   > 100u) v_spd   = 100u;
        if (v_step  > 100u) v_step  = 100u;
        if (v_antirec != __na_vv_antirec_prev ||
            v_gyro != __na_vv_gyro_prev || v_mask != __na_vv_mask_prev) {
            __na_vv_antirec_prev = v_antirec;
            __na_vv_gyro_prev = v_gyro;
            __na_vv_mask_prev = v_mask;
            /* 0 =         0.4 Q16 >0 = 0..100     0.15..0.85 Q16 */
            __na_gyro_gain_q = v_gyro
                ? (9830 + (s32)((v_gyro * 45706u) / 100u)) : 26214;
        }
        if (v_mask)
            __na_gyro_adapt(ay, ap);
        if (rec_on) {
            if (__ncfg_get_val(__NC_AWEAPON) && __na_auto_curve_ok && !__na_use_custom)
                cur = __na_auto_curve;
            else
                cur = *(__na_use_custom ? &__na_custom : __na_curve_get(__na_weapon_id));
            if (v_pow) {
                s32 m = 32768 + (s32)((v_pow * 32768u) / 100u); /* 0.5..1.5 Q16 */
                cur.a = __na_mul(cur.a, m);
                cur.b = __na_mul(cur.b, m);
                cur.c = __na_mul(cur.c, m);
            }
            if (__ncfg_get_val && __ncfg_get_val(__NC_AWEAPON))
                __na_lock_apply(&cur, &rp, &ry);  /* auto weapon+attachment closed-loop lock <=3 dots */
            else
                __na_recoil_comp(&cur, (int)__na_shot_index, &rp, &ry);
            if (v_spd || v_step) {
                s32 m = __NA_Q_ONE;
                if (v_spd)  m = __na_mul(m, 32768 + (s32)((v_spd  * 32768u) / 100u));
                if (v_step) m = __na_mul(m, 32768 + (s32)((v_step * 32768u) / 100u));
                rp = __na_mul(rp, m);
                ry = __na_mul(ry, m);
            }
        }
        if (v_gyro_en || v_adapt || (__ncfg_get_val && __ncfg_get_val(__NC_GYRO))) {
            s32 g = __na_gyro_gain_q;
            if (v_adapt) g = 9830 + (s32)((v_adapt * 45706u) / 100u);
            else if (__ncfg_get_val && __ncfg_get_val(__NC_GYRO))
                g = __na_mul(g, __ncfg_get_val(__NC_GYRO_GAIN) << 10);
            if (g > 65536) g = 65536;
            rp = __na_mul(rp, (__NA_Q_ONE - (g >> 2)));
            ry = __na_mul(ry, (__NA_Q_ONE - (g >> 2)));
        }
    } else if (__na_recoil_en) {
        /*        VV             */
        if (__ncfg_get_val && __ncfg_get_val(__NC_AWEAPON) &&
            __na_auto_curve_ok && !__na_use_custom)
            c = &__na_auto_curve;
        else
            c = __na_use_custom ? &__na_custom : __na_curve_get(__na_weapon_id);
        if (__ncfg_get_val && __ncfg_get_val(__NC_AWEAPON))
            __na_lock_apply(c, &rp, &ry);
        else
            __na_recoil_comp(c, (int)__na_shot_index, &rp, &ry);
        if (__ncfg_get_val && __ncfg_get_val(__NC_GYRO)) {
            s32 g = (__ncfg_get_val(__NC_GYRO_GAIN) << 10);
            if (g > 65536) g = 65536;
            __na_gyro_adapt(ay, ap);
            g = __na_mul(g, __na_gyro_gain_q);
            rp = __na_mul(rp, (__NA_Q_ONE - (g >> 2)));
            ry = __na_mul(ry, (__NA_Q_ONE - (g >> 2)));
        }
    }
    WRITE_ONCE(__na_recoil_active,
               __na_recoil_en || (__ncfg_get_val && __ncfg_get_val(__NC_REC) &&
                                  __ncfg_get_val(236)));
    /* v9 bullet tracking: per-game independent, safe-mode gated, RW transient. */
    if (__ncfg_get_val && __ncfg_get_val(__NC_TRK_MODE) &&
        __ncfg_get_val(__NC_TRK_ENABLE) && READ_ONCE(__na_firing) &&
        READ_ONCE(__na_off.module_base) && READ_ONCE(__na_off.so_crc))
        (void)__na_trk_try(READ_ONCE(__na_off.module_base),
                           READ_ONCE(__na_off.so_crc),
                           READ_ONCE(__na_curgame), 1);
    __na_emit(ay + ry, ap + rp);
}

/*      16.67ms   :base  30%   ,          .
 *   __na_rand()(jiffies   ),   ,   . */
static u32 __na_next_delay_ms(void)
{
    u32 base = 1000 / __NA_HZ;      /* 16ms */
    u32 d = base / 3 + 1;           /* 5ms */
    return base - d + (__na_rand() % (2 * d + 1));  /* 11..21ms */
}

static void __na_work_fn(struct work_struct *w)
{
    (void)w;
    __na_tick();
}
static enum hrtimer_restart __na_timer_fn(struct hrtimer *t)
{
    (void)t;
    schedule_work(&__na_work);
    hrtimer_forward_now(t, ms_to_ktime(__na_next_delay_ms()));
    return HRTIMER_RESTART;
}

/* ------------------------------------------------------------------ */
/* misc device / ioctl                                                 */
/* ------------------------------------------------------------------ */
static void __na_clear(void)
{
    __na_tgt_valid = 0; __na_hit_ok = 0; __na_react_at = 0;
    __na_cur_yaw = 0; __na_cur_pitch = 0; __na_aim_t = 0;
    __na_recoil_en = 0; __na_use_custom = 0; __na_shot_index = 0; __na_firing = 0;
    __na_lock_has_base = 0; __na_lock_int_p = 0; __na_lock_int_y = 0;
    __na_lock_cam_addr = 0; __na_lock_idle = 0;
    __na_ray_valid = 0; __na_ray_vis = 0; __na_ray_slot = 0;
    WRITE_ONCE(__na_drm_vis_valid, 0);
    WRITE_ONCE(__na_drm_vis_n, 0);
    memset(__na_drm_vis_px, 0, sizeof(__na_drm_vis_px));
    WRITE_ONCE(__na_aim_active, 0);
    WRITE_ONCE(__na_recoil_active, 0);
    WRITE_ONCE(__na_rate_x, (s32)0);
    WRITE_ONCE(__na_rate_y, (s32)0);
    WRITE_ONCE(__na_rate_z, (s32)0);
    /* clear both buffers; publish buffer 0 as empty front */
    memset(__na_tg_buf, 0, sizeof(__na_tg_buf));
    memset(__na_ws_buf, 0, sizeof(__na_ws_buf));
    __na_tg_n[0] = __na_tg_n[1] = 0;
    smp_store_release(&__na_tg_front, 0);
}

/* ------------------------------------------------------------------ */
/* init -- late_initcall, no module_exit, no MODULE_*                   */
/* ------------------------------------------------------------------ */
static int __init __na_init(void)
{
    __na_rng = (u32)jiffies | 1u;
    __na_clear();
    INIT_WORK(&__na_work, __na_work_fn);
    hrtimer_init(&__na_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    __na_timer.function = __na_timer_fn;
    hrtimer_start(&__na_timer, ms_to_ktime(__na_next_delay_ms()), HRTIMER_MODE_REL);
    return 0;
}
late_initcall(__na_init);
