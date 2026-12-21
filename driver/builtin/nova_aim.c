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
 *   consumes it (see design doc §6, 待实测). This driver alone does NOT make
 *   the game turn; the HAL overlay step is external and unconfirmed.
 *
 * STYLE (matches nova_draw.c / nova_bi.c built-ins):
 *   globals static +代号 (__na_*); no pr_* anywhere; no MODULE_*; no module_exit;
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
#include <linux/seqlock.h>
#include <linux/export.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
#include <linux/mmap_lock.h>
#include <linux/sched.h>       /* task_pid_nr */
#include <linux/sched/signal.h>/* for_each_process / next_task (6.12) */
#include <linux/sched/mm.h>    /* get_task_mm / mmput */
#include <linux/rcupdate.h>    /* rcu_read_lock/unlock */
#include <linux/file.h>        /* f_path / dentry access for VMA scan */
#define __NA_MMAP_RDLOCK(mm) mmap_read_lock(mm)
#define __NA_MMAP_UNLOCK(mm) mmap_read_unlock(mm)
#else
#define __NA_MMAP_RDLOCK(mm) down_read(&(mm)->mmap_sem)
#define __NA_MMAP_UNLOCK(mm) up_read(&(mm)->mmap_sem)
#endif

#include "nova_aim.h"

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
#define __NA_GYRO_MAX_Q  570163  /* 8.7 rad/s clamp, 待实测 per device */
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
/* global state -- all static +代号, process independent                 */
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

/* recoil branch state */
static u32      __na_recoil_en;
static u32      __na_weapon_id;
static u32      __na_use_custom;
static u32      __na_shot_index;
static u32      __na_firing;
static struct __na_curve __na_custom;

/* loop control */
static u32      __na_ready = 1;
static u32      __na_aim_active;
static u32      __na_recoil_active;
static u32      __na_scan_cd;   /* randomised scan countdown */
static u32      __na_disc_cd;   /* auto-discovery throttle countdown */

/* Kernel-only game-process auto discovery. task->comm is 15 chars on Android,
 * so match a prefix. Add more game comm prefixes here (no APK needed). */
static const char *const __na_game_comms[] = {
    "com.tencent.tmg",     /* 和平精英 / PUBG Mobile (comm 截断前缀) */
    NULL
};
#ifndef __NA_AUTO_SO
#define __NA_AUTO_SO "libUE4.so"
#endif
static struct hrtimer __na_timer;
static struct work_struct __na_work;

/* memory-read configuration */
static int      __na_pid;
static struct nova_aim_offsets __na_off;   /* all-zeros until SET_OFFSET */
static u32      __na_ray_slot;
static u32      __na_ray_valid;
static u32      __na_ray_vis;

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
    if (out_count)
        *out_count = READ_ONCE(__na_tg_n[f]);
    return __na_tg_buf[f];
}
/* 只读世界坐标快照 (与 target 同一 front, 一帧一致). nova_net kthread 读;
 * 无有效数据时(初始化前) n=0, 调用方按空处理即可, 不会返回 NULL 崩溃. */
struct nova_world_snap *__na_get_world_snap(void)
{
    int f = smp_load_acquire(&__na_tg_front);
    return &__na_ws_buf[f];
}
/* DRM integration / SET_FB: publish fb pixel dimensions used by W2S. */
void __na_sfs(u32 w, u32 h)
{
    if (w && h) {
        WRITE_ONCE(__na_fb_w, w);
        WRITE_ONCE(__na_fb_h, h);
    }
}
/* 代号化导出：角速度快照 + 开火状态，供 nova_inject 虚拟触摸执行端消费。
 * 全部 __na_* 代号，kallsyms 里无 nova/cheat 语义。 */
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
static const struct __na_curve __na_curves[] = {
    /* a=0.12 b=0.0008 c=0.35 w=0.7 p=0 k_up=0.8 k_side=0.8 */
    { 0, 7864, 52, 22938, 45875, 0, 52429, 52429, 30 }, /* M416 placeholder */
    /* a=0.22 b=0.0015 c=0.55 w=0.9 p=0 k_up=0.8 k_side=0.8 */
    { 1, 14418, 98, 36045, 58982, 0, 52429, 52429, 30 }, /* AKM  placeholder */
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
    *d_pitch = -__na_mul(dy, r->k_up);   /* sign_pitch=+1, 待实测 */
    *d_yaw   = -__na_mul(dx, r->k_side);
}

/* ------------------------------------------------------------------ */
/* Humanizer (Q16 degrees / seconds)                                   */
/* ------------------------------------------------------------------ */
static void __na_new_target(s32 yaw, s32 pitch)
{
    s32 hr = __NA_HIT_LO_Q +
             __na_mul(__NA_HIT_HI_Q - __NA_HIT_LO_Q, __na_randf());
    u32 ms = (u32)__NA_REACT_MS_LO +
             (u32)(((u64)__na_randf() * (__NA_REACT_MS_HI - __NA_REACT_MS_LO)) >> 16);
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
    dyaw = __na_clamp(__na_norm180(yaw_err), -__NA_MAX_STEP_Q, __NA_MAX_STEP_Q);
    dpit = __na_clamp(__na_norm180(pitch_err), -__NA_MAX_STEP_Q, __NA_MAX_STEP_Q);
    e = __NA_Q_ONE - __na_exp_neg(__na_mul(__NA_EASE_K_Q, __NA_DT_Q));
    sy = __na_mul(dyaw, e); sp = __na_mul(dpit, e);
    __na_aim_t += __NA_DT_Q;
    shake = __na_mul(__na_sin(__na_mul(__na_aim_t, __NA_SHAKE_FQ_Q)),
                     __NA_SHAKE_AMP_Q)
          + __na_mul(__na_randf() - __NA_Q_HALF, __NA_SHAKE_NOISE_Q);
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
    /* 打散背靠背内存读的突发(burst)时序特征：1/16 概率插 0..15us */
    if ((__na_rand() & 0xf) == 0)
        udelay(__na_rand() % 16);
    mutex_lock(&__na_lk);
    p = find_vpid(__na_pid);
    if (!p) { ret = -ESRCH; goto out; }
    t = pid_task(p, PIDTYPE_PID);
    if (!t) { ret = -ESRCH; goto out; }
    get_task_struct(t);
    ret = access_process_vm(t, addr, buf, len, 0);  /* pure read, flags=0 */
    put_task_struct(t);
out:
    mutex_unlock(&__na_lk);
    return ret;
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
    for (vma = mm->mmap; vma; vma = vma->vm_next) {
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
    py = __na_mul(__NA_Q_ONE - half, shq);      /* Y flip 待实测 */
    __na_stf(sx, __na_q2f(px));
    __na_stf(sy, __na_q2f(py));
    return (px >= 0 && px <= swq && py >= 0 && py <= shq);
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

    cam = __na_rd64((unsigned long)__na_off.CameraCachePrivate); /* 待实测 */
    local_team = __na_rd32((unsigned long)(cam + __na_off.APawn_TeamID));
    /* 本地玩家世界坐标: 相机缓存的 FVector Location (cam+0/4/8, IEEE754 float)
     * -> 整数厘米 (__na_f2q 软浮点解码后 >>16). 相机≈玩家头部, 水平 x/y 作为
     * 雷达 self 原点. 读不到(cam==0)时 self=0, 退化为绝对世界坐标 —— 队友共用
     * 同一世界坐标系, 接收端用自己的 self 减去还原出的绝对坐标仍可对齐.
     * cam 内 Location 偏移待真机实测 (UE4 FCameraCacheEntry 可能需 +4 跳过 TimeStamp). */
    if (cam) {
        self_x = (int)(__na_f2q(__na_rdf(cam + 0)) >> 16);
        self_y = (int)(__na_f2q(__na_rdf(cam + 4)) >> 16);
    }

    /* fill the BACK buffer (nobody reads it while we build) */
    front = smp_load_acquire(&__na_tg_front);
    back = front ^ 1;
    buf = __na_tg_buf[back];
    ws = &__na_ws_buf[back];
    memset(ws, 0, sizeof(*ws));         /* back 快照无并发读者, 直接清 */

    for (i = 0; i < n && out < NOVA_TARGET_MAX; i++) {
        u64 actor = __na_rd64((unsigned long)(actors + (u64)i * 8));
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

        /* visible bool field (main path); 待实测 offset */
        vis = __na_rd32((unsigned long)(actor + __na_off.AActor_bVisible)) ? 1u : 0u;
        /* userspace raycast fallback overrides (SET_RAY), 待实测 */
        if (__na_ray_valid && __na_ray_slot == out)
            vis = __na_ray_vis;   /* value supplied by userspace raycast */

        /* world snap: 敌人相对 self 的世界坐标(厘米, 整数), 供异地雷达共享.
         * 放在 W2S 之前 -> 屏幕外/被遮挡敌人也进雷达 (共享雷达的核心价值).
         * 上限 NOVA_WORLD_ENEMY_MAX, 只发最近的 N 个(工业界常见做法). */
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
        sq = (s64)__na_mul(__na_f2q(wpos[0]), __na_f2q(wpos[0])) +
             (s64)__na_mul(__na_f2q(wpos[1]), __na_f2q(wpos[1])) +
             (s64)__na_mul(__na_f2q(wpos[2]), __na_f2q(wpos[2]));
        /* keep a rough size hint in w/h from projected bbox below; x/y center */
        if (!__na_w2s(mvp, wpos, (s32)sw, (s32)sh, &t->bx, &t->by))
            continue;                      /* behind camera / off screen */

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
        /* bbox w/h from bone cloud (fb pixels), 待实测 refine */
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
        (void)sq;
        out++;
    }

    /* publish: count first, then release-store the front index. nova_draw's
     * smp_load_acquire(front) pairs with this barrier -> consistent frame. */
    /* world snap 与 target 共用 front: 同一帧发布, 双端一致.
     * 先写 n 再 store_release; 消费者 load_acquire 后看到完整快照. */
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
static void __na_pick_aim_target(void)
{
    int i, cnt = 0, best = -1;
    s64 d, best_d = ((s64)1 << 60);   /* squared distance, s64 avoids overflow */
    s32 cx = 0, cy = 0, dx, dy;
    u32 sw = READ_ONCE(__na_fb_w) ? READ_ONCE(__na_fb_w) : __na_off.screen_w;
    u32 sh = READ_ONCE(__na_fb_h) ? READ_ONCE(__na_fb_h) : __na_off.screen_h;
    s32 swq, shq, halfw, halfh;
    struct nova_target *tg = __na_gt(&cnt);

    if (!sw || !sh || !tg || cnt <= 0)
        return;
    swq = (s32)sw << 16; shq = (s32)sh << 16;
    halfw = __na_mul(swq, __NA_Q_HALF);
    halfh = __na_mul(shq, __NA_Q_HALF);
    for (i = 0; i < cnt; i++) {
        if (!tg[i].visible) continue;                 /* RED only */
        dx = __na_f2q(__na_ldf(&tg[i].bx)) - halfw;
        dy = __na_f2q(__na_ldf(&tg[i].by)) - halfh;
        d = (s64)dx * (s64)dx + (s64)dy * (s64)dy;
        if (d < best_d) {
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
        /* pixel_to_angle(): dx->yaw, dy->pitch (dy down positive) */
        __na_new_target(__na_mul(__na_div(dx, swq), hfov),
                        -__na_mul(__na_div(dy, shq), vfov));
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

    base = __na_auto_base(__NA_AUTO_SO);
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

    /* zero-APK auto discovery: keep trying until pid + base are bound. */
    if (!READ_ONCE(__na_pid) || !READ_ONCE(__na_off.module_base)) {
        if (__na_disc_cd == 0) {
            __na_autodiscover();
            __na_disc_cd = 20;        /* ~300ms between attempts */
        } else {
            __na_disc_cd--;
        }
    }

    if (__na_scan_cd == 0) {
        __na_scan_targets();
        __na_pick_aim_target();
        __na_scan_cd = (__NA_SCAN_EVERY - 1) + (__na_rand() % 3); /* 2..4 tick 随机 */
    } else {
        __na_scan_cd--;
    }
    if (__na_tgt_valid)
        __na_human_update(__na_tgt_yaw - __na_cur_yaw,
                          __na_tgt_pitch - __na_cur_pitch, &ay, &ap);
    WRITE_ONCE(__na_aim_active, (__na_tgt_valid && __na_hit_ok) ? 1u : 0u);

    if (__na_recoil_en) {
        c = __na_use_custom ? &__na_custom : __na_curve_get(__na_weapon_id);
        __na_recoil_comp(c, (int)__na_shot_index, &rp, &ry);
    }
    WRITE_ONCE(__na_recoil_active, __na_recoil_en);
    __na_emit(ay + ry, ap + rp);
}

/* 打破规整 16.67ms 节拍：base ±30% 随机，反作弊看不到固定周期。
 * 用 __na_rand()（jiffies 播种），无浮点，纯整数。 */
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
static int __na_op(struct inode *i, struct file *f) { (void)i; (void)f; return 0; }
static int __na_rl(struct inode *i, struct file *f) { (void)i; (void)f; return 0; }

static void __na_clear(void)
{
    __na_tgt_valid = 0; __na_hit_ok = 0; __na_react_at = 0;
    __na_cur_yaw = 0; __na_cur_pitch = 0; __na_aim_t = 0;
    __na_recoil_en = 0; __na_use_custom = 0; __na_shot_index = 0; __na_firing = 0;
    __na_ray_valid = 0; __na_ray_vis = 0; __na_ray_slot = 0;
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

static long __na_ctl(struct file *f, unsigned int cmd, unsigned long arg)
{
    int ret = 0;
    (void)f;
    switch (cmd) {
    case NOVA_AIM_SET_TARGET: {
        struct nova_aim_target t;
        if (copy_from_user(&t, (void __user *)arg, sizeof(t))) return -EFAULT;
        if (t.valid)
            __na_new_target(__na_f2q(__na_ldf(&t.yaw_deg)),
                            __na_f2q(__na_ldf(&t.pitch_deg)));
        else __na_tgt_valid = 0;
        break;
    }
    case NOVA_AIM_SET_RECOIL: {
        struct nova_aim_recoil r;
        if (copy_from_user(&r, (void __user *)arg, sizeof(r))) return -EFAULT;
        __na_recoil_en = r.enable ? 1u : 0u;
        __na_weapon_id = r.weapon_id;
        __na_use_custom = r.use_custom ? 1u : 0u;
        if (__na_use_custom) {
            __na_custom.weapon_id = r.weapon_id;
            __na_custom.a = __na_f2q(__na_ldf(&r.a));
            __na_custom.b = __na_f2q(__na_ldf(&r.b));
            __na_custom.c = __na_f2q(__na_ldf(&r.c));
            __na_custom.w = __na_f2q(__na_ldf(&r.w));
            __na_custom.p = __na_f2q(__na_ldf(&r.p));
            __na_custom.k_up = __na_f2q(__na_ldf(&r.k_up));
            __na_custom.k_side = __na_f2q(__na_ldf(&r.k_side));
            __na_custom.shots_max = (int)r.shots_max;
        }
        break;
    }
    case NOVA_AIM_SET_FIRE: {
        struct nova_aim_fire fr;
        if (copy_from_user(&fr, (void __user *)arg, sizeof(fr))) return -EFAULT;
        __na_shot_index = fr.shot_index;
        __na_firing = fr.firing ? 1u : 0u;
        break;
    }
    case NOVA_AIM_GET_STATUS: {
        struct nova_aim_status s;
        memset(&s, 0, sizeof(s));
        s.ready = READ_ONCE(__na_ready);
        s.aim_active = READ_ONCE(__na_aim_active);
        s.recoil_active = READ_ONCE(__na_recoil_active);
        s.seq = READ_ONCE(__na_seq);
        /* Q16 rad/s -> float ABI field via raw bits (no FP store) */
        __na_stf(&s.rate_x, __na_q2f(READ_ONCE(__na_rate_x)));
        __na_stf(&s.rate_y, __na_q2f(READ_ONCE(__na_rate_y)));
        __na_stf(&s.rate_z, __na_q2f(READ_ONCE(__na_rate_z)));
        if (copy_to_user((void __user *)arg, &s, sizeof(s))) return -EFAULT;
        break;
    }
    case NOVA_AIM_SET_PID: {
        int pid;
        if (copy_from_user(&pid, (void __user *)arg, sizeof(pid))) return -EFAULT;
        __na_pid = pid;
        break;
    }
    case NOVA_AIM_AUTO_BASE: {
        struct nova_aim_autobase a;
        if (copy_from_user(&a, (void __user *)arg, sizeof(a))) return -EFAULT;
        a.soname[sizeof(a.soname) - 1] = '\0';
        a.base = (uint64_t)__na_auto_base(a.soname);
        a.ok = a.base ? 1u : 0u;
        if (a.ok)
            __na_off.module_base = a.base;   /* fill the base automatically */
        if (copy_to_user((void __user *)arg, &a, sizeof(a))) return -EFAULT;
        break;
    }
    case NOVA_AIM_SET_OFFSET: {
        struct nova_aim_offsets o;
        if (copy_from_user(&o, (void __user *)arg, sizeof(o))) return -EFAULT;
        __na_off = o;
        break;
    }
    case NOVA_AIM_SET_RAY: {
        struct nova_aim_ray r;
        if (copy_from_user(&r, (void __user *)arg, sizeof(r))) return -EFAULT;
        __na_ray_slot = r.slot;
        __na_ray_valid = 1u;
        __na_ray_vis = r.visible ? 1u : 0u;
        break;
    }
    case NOVA_AIM_GET_TARGET: {
        struct nova_aim_target_req q;
        int cnt = 0;
        struct nova_target *tg;
        if (copy_from_user(&q, (void __user *)arg, sizeof(q.index))) return -EFAULT;
        tg = __na_gt(&cnt);
        q.n = (u32)cnt;
        memset(&q.t, 0, sizeof(q.t));
        if (tg && q.index < (u32)cnt)
            memcpy(&q.t, &tg[q.index], sizeof(q.t));  /* raw byte copy, no FP */
        if (copy_to_user((void __user *)arg, &q, sizeof(q))) return -EFAULT;
        break;
    }
    case NOVA_AIM_SET_FB: {
        struct nova_aim_fb fb;
        if (copy_from_user(&fb, (void __user *)arg, sizeof(fb))) return -EFAULT;
        __na_sfs(fb.w, fb.h);
        break;
    }
    case NOVA_AIM_CLEAR:
        __na_clear();
        break;
    default:
        return -ENOTTY;
    }
    return ret;
}

static const struct file_operations __na_fops = {
    .open           = __na_op,
    .release        = __na_rl,
    .unlocked_ioctl = __na_ctl,
    .compat_ioctl   = __na_ctl,
};
static struct miscdevice __na_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name  = "ksensor0",   /* 代号化，真机调试用；无 nova/aim 语义 */
    .fops  = &__na_fops,
    .mode  = 0666,
};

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
    return misc_register(&__na_misc);
}
late_initcall(__na_init);
