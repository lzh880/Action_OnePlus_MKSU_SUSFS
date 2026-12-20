/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_aim.c - built-in aim/recoil/target helper.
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
 *   nova_draw.c (built-in, separate TU) calls the exported nova_get_targets()
 *   to get the read-only FRONT snapshot and draws skeletons from it.
 *   Only visible=true (RED) targets are eligible for aim lock.
 *   bones[][] are final fb-pixel coordinates; fb size is configurable via
 *   the exported nova_set_fb_size() (DRM integration) or SET_FB ioctl.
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
 *   - no libm: sinf/expf replaced by range-reduced polynomials.
 *   - hrtimer callback only schedule_work(); all FP + memory reads in
 *     workqueue (process context, may sleep).
 *   - private xorshift32 PRNG, no get_random_*() ABI dependency.
 *   - access_process_vm explicitly redeclared (5 args) to fail loudly on
 *     prototype drift (same as nova_bi.c).
 *   - ALL offsets are PLACEHOLDER, supplied via SET_OFFSET; scanning is
 *     gated by version==NOVA_OFF_VERSION. No concrete address is fabricated.
 *
 * API signatures verified against torvalds/linux v6.12:
 *   include/linux/pid.h find_vpid; include/linux/sched/task.h pid_task;
 *   include/linux/mm.h access_process_vm; include/linux/seqlock.h;
 *   include/linux/hrtimer.h; include/linux/miscdevice.h.
 *   Unconfirmed items marked 待核对源码 / 待实测 in the design doc.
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
#include <linux/pid.h>
#include <linux/sched/task.h>
#include <linux/mm.h>
#include <linux/seqlock.h>
#include <linux/export.h>

#include "nova_aim.h"

/* ------------------------------------------------------------------ */
/* global state -- all static +代号, process independent                 */
/* ------------------------------------------------------------------ */
static DEFINE_MUTEX(__na_lk);

/* recoil curve descriptor -- defined BEFORE __na_custom below so the static
 * variable has a complete type (was previously at line 220, after use).
 * Fields are float for ABI parity with nova_aim.h; struct layout itself is
 * legal under -mgeneral-regs-only (only float *operations* are restricted). */
struct __na_curve {
    u32   weapon_id;
    float a, b;
    float c, w, p;
    float k_up, k_side;
    int   shots_max;
};

#define __NA_HZ           60
#define __NA_DT           (1.0f / (float)__NA_HZ)
#define __NA_RAD          (0.01745329252f)
#define __NA_SCAN_EVERY   3     /* 60Hz / 3 = 20Hz memory read, per offsets.json */

/* angular-rate snapshot */
static float    __na_rate_x, __na_rate_y, __na_rate_z;
static u32      __na_seq;

/* aim branch state */
static float    __na_tgt_yaw, __na_tgt_pitch;
static u32      __na_tgt_valid;
static u32      __na_hit_ok;
static unsigned long __na_react_at;
static float    __na_cur_yaw, __na_cur_pitch;
static float    __na_aim_t;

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
static u32      __na_tick_n;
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
static u32               __na_fb_w, __na_fb_h;          /* fb pixels, configurable */

/* Front snapshot accessor (exported, declared in nova_target.h) */
struct nova_target *nova_get_targets(int *out_count)
{
    int f = smp_load_acquire(&__na_tg_front);
    if (out_count)
        *out_count = READ_ONCE(__na_tg_n[f]);
    return __na_tg_buf[f];
}
EXPORT_SYMBOL(nova_get_targets);

/* DRM integration / SET_FB: publish fb pixel dimensions used by W2S. */
void nova_set_fb_size(u32 w, u32 h)
{
    if (w && h) {
        WRITE_ONCE(__na_fb_w, w);
        WRITE_ONCE(__na_fb_h, h);
    }
}
EXPORT_SYMBOL(nova_set_fb_size);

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
static float __na_randf(void)
{
    return (float)(__na_rand() & 0x00ffffffu) / (float)0x01000000u;
}

/* ------------------------------------------------------------------ */
/* Humanizer config (placeholder defaults; 待实测)                     */
/* ------------------------------------------------------------------ */
#define __NA_MAX_STEP_DEG   12.0f
#define __NA_EASE_K         12.0f
#define __NA_SHAKE_FREQ     6.28f
#define __NA_SHAKE_AMP      0.15f
#define __NA_HIT_RATE_LO    0.40f
#define __NA_HIT_RATE_HI    0.65f
#define __NA_REACT_MS_LO    120
#define __NA_REACT_MS_HI    270
#define __NA_GYRO_MAX_RATE  8.7f     /* rad/s clamp, 待实测 per device */

/* default axis map {yaw_axis,yaw_sign,pitch_axis,pitch_sign}; 待实测 */
#define __NA_YAW_AXIS       2
#define __NA_YAW_SIGN       1.0f
#define __NA_PITCH_AXIS     1
#define __NA_PITCH_SIGN     1.0f

/* ------------------------------------------------------------------ */
/* math helpers -- kernel has no libm                                  */
/* ------------------------------------------------------------------ */
static float __na_clamp(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}
static float __na_norm180(float a)
{
    while (a > 180.0f) a -= 360.0f;
    while (a < -180.0f) a += 360.0f;
    return a;
}
static float __na_sin(float x)
{
    const float pi = 3.14159265f, half = 1.57079632f, two = 6.28318531f;
    float x2, r;
    while (x > pi) x -= two;
    while (x < -pi) x += two;
    if (x > half) x = pi - x;
    else if (x < -half) x = -pi - x;
    x2 = x * x;
    r = x - x2 * x / 6.0f
          + x2 * x2 * x / 120.0f
          - x2 * x2 * x2 * x / 5040.0f;
    return r;
}
static float __na_exp_neg(float y)
{
    float y2 = y * y;
    return 1.0f - y + y2 * 0.5f - y2 * y / 6.0f + y2 * y2 / 24.0f;
}

/* ------------------------------------------------------------------ */
/* recoil curve table -- PLACEHOLDER, must be fitted on real device     */
/* (struct __na_curve definition moved up near global state, above)      */
/* ------------------------------------------------------------------ */
static const struct __na_curve __na_curves[] = {
    { 0, 0.12f, 0.0008f, 0.35f, 0.7f, 0.0f, 0.8f, 0.8f, 30 }, /* M416 placeholder */
    { 1, 0.22f, 0.0015f, 0.55f, 0.9f, 0.0f, 0.8f, 0.8f, 30 }, /* AKM  placeholder */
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
                             float *dy, float *dx)
{
    float k = (float)((n < 1) ? 1 : (n > r->shots_max ? r->shots_max : n));
    *dy = r->a * k + r->b * k * k;
    *dx = r->c * __na_sin(r->w * k + r->p);
}
static void __na_recoil_comp(const struct __na_curve *r, int shot,
                             float *d_pitch, float *d_yaw)
{
    float dy = 0.0f, dx = 0.0f;
    __na_recoil_step(r, shot < 1 ? 1 : shot, &dy, &dx);
    *d_pitch = -dy * r->k_up;   /* sign_pitch=+1, 待实测 */
    *d_yaw   = -dx * r->k_side;
}

/* ------------------------------------------------------------------ */
/* Humanizer                                                           */
/* ------------------------------------------------------------------ */
static void __na_new_target(float yaw, float pitch)
{
    float hr = __NA_HIT_RATE_LO +
               (__NA_HIT_RATE_HI - __NA_HIT_RATE_LO) * __na_randf();
    u32   ms = __NA_REACT_MS_LO +
               (u32)(__na_randf() * (float)(__NA_REACT_MS_HI - __NA_REACT_MS_LO));
    __na_tgt_yaw = yaw;
    __na_tgt_pitch = pitch;
    __na_hit_ok = (__na_randf() < hr) ? 1u : 0u;
    __na_react_at = jiffies + msecs_to_jiffies(ms);
    __na_tgt_valid = 1;
}
static void __na_human_update(float yaw_err, float pitch_err,
                              float *out_yaw, float *out_pitch)
{
    float dyaw, dpit, e, shake, sy, sp;
    *out_yaw = 0.0f; *out_pitch = 0.0f;
    if (!__na_tgt_valid || !__na_hit_ok) return;
    if (time_before(jiffies, __na_react_at)) return;
    dyaw = __na_clamp(__na_norm180(yaw_err), -__NA_MAX_STEP_DEG, __NA_MAX_STEP_DEG);
    dpit = __na_clamp(__na_norm180(pitch_err), -__NA_MAX_STEP_DEG, __NA_MAX_STEP_DEG);
    e = 1.0f - __na_exp_neg(__NA_EASE_K * __NA_DT);
    sy = dyaw * e; sp = dpit * e;
    __na_aim_t += __NA_DT;
    shake = __na_sin(__na_aim_t * __NA_SHAKE_FREQ) * __NA_SHAKE_AMP
          + (__na_randf() - 0.5f) * 0.16f;
    sy += shake; sp += shake * 0.6f;
    __na_cur_yaw   = __na_norm180(__na_cur_yaw + sy);
    __na_cur_pitch = __na_norm180(__na_cur_pitch + sp);
    *out_yaw = sy; *out_pitch = sp;
}

/* ------------------------------------------------------------------ */
/* angle delta -> angular rate -> axis map -> snapshot                  */
/* ------------------------------------------------------------------ */
static void __na_emit(float yaw_deg, float pitch_deg)
{
    float yr, pr, out[3], lim = __NA_GYRO_MAX_RATE;
    float dtc = __NA_DT > 1.0f / 120.0f ? __NA_DT : 1.0f / 120.0f;

    if (yaw_deg < 1e-4f && yaw_deg > -1e-4f &&
        pitch_deg < 1e-4f && pitch_deg > -1e-4f) {
        WRITE_ONCE(__na_rate_x, 0.0f);
        WRITE_ONCE(__na_rate_y, 0.0f);
        WRITE_ONCE(__na_rate_z, 0.0f);
        WRITE_ONCE(__na_seq, __na_seq + 1);
        return;
    }
    yr = (yaw_deg * __NA_RAD) / dtc;
    pr = (pitch_deg * __NA_RAD) / dtc;
    out[0] = out[1] = out[2] = 0.0f;
    out[__NA_YAW_AXIS]   += yr * __NA_YAW_SIGN;
    out[__NA_PITCH_AXIS] += pr * __NA_PITCH_SIGN;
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
static float __na_rdf(unsigned long addr)
{
    float v = 0.0f;
    if (__na_rm(addr, &v, sizeof(v)) != sizeof(v)) return 0.0f;
    return v;
}

/* W2S, column-major MVP (features/A §W2S). Main order Y dir 待实测. */
static int __na_w2s(const float *m, const float p[3],
                    float sw, float sh, float *sx, float *sy)
{
    float x = m[0]*p[0] + m[4]*p[1] + m[8]*p[2]  + m[12];
    float y = m[1]*p[0] + m[5]*p[1] + m[9]*p[2]  + m[13];
    float w = m[3]*p[0] + m[7]*p[1] + m[11]*p[2] + m[15];
    if (w <= 0.001f) return 0;
    *sx = ((x / w) * 0.5f + 0.5f) * sw;
    *sy = (1.0f - ((y / w) * 0.5f + 0.5f)) * sh;  /* Y flip 待实测 */
    return (*sx >= 0 && *sx <= sw && *sy >= 0 && *sy <= sh);
}

/* ------------------------------------------------------------------ */
/* target scan: GWorld->Level->Actors -> per actor pos/hp/team/visible   */
/* Every offset is a placeholder from SET_OFFSET; no hardcoded address. */
/* ------------------------------------------------------------------ */
/* fast inverse sqrt approximation (Newton, 3 iters) -- kernel has no sqrtf */
static float __na_sqrt(float x)
{
    float y;
    u32   i;
    if (x <= 0.0f) return 0.0f;
    memcpy(&i, &x, sizeof(i));
    i = 0x5f3759dfu - (i >> 1);
    memcpy(&y, &i, sizeof(y));
    y = y * (1.5f - 0.5f * x * y * y);
    y = y * (1.5f - 0.5f * x * y * y);
    return 1.0f / y;
}

static void __na_scan_targets(void)
{
    u64 world, level, actors, cam;
    u32 n, i, out = 0;
    float mvp[16];
    u32 sw, sh;
    u32 local_team;
    int back, front;
    struct nova_target *buf;

    /* fb pixel size: prefer DRM-provided value, fall back to offset table.
     * Both are CONFIGURABLE; no hardcoded resolution. */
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

    /* fill the BACK buffer (nobody reads it while we build) */
    front = smp_load_acquire(&__na_tg_front);
    back = front ^ 1;
    buf = __na_tg_buf[back];

    for (i = 0; i < n && out < NOVA_TARGET_MAX; i++) {
        u64 actor = __na_rd64((unsigned long)(actors + (u64)i * 8));
        float hp, sq;
        u32 team, vis;
        u64 root, bonebase;
        float wpos[3];
        int k, bn = 0;
        struct nova_target *t;

        if (!actor) continue;
        hp = __na_rdf((unsigned long)(actor + __na_off.APawn_Health));
        if (hp <= 0.0f) continue;                       /* dead filter */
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

        bonebase = __na_rd64((unsigned long)(actor + __na_off.BoneArray));

        t = &buf[out];
        memset(t, 0, sizeof(*t));
        t->visible = (int)vis;
        t->color = vis ? NOVA_COLOR_VISIBLE : NOVA_COLOR_COVER;
        t->hp = (int)hp;
        sq = wpos[0]*wpos[0] + wpos[1]*wpos[1] + wpos[2]*wpos[2];
        /* keep a rough size hint in w/h from projected bbox below; x/y center */
        if (!__na_w2s(mvp, wpos, sw, sh, &t->bx, &t->by))
            continue;                      /* behind camera / off screen */

        /* per-bone W2S (indices from offset table) -> FINAL fb PIXELS */
        if (bonebase) {
            for (k = 0; k < (int)__na_off.bone_count && bn < NOVA_BONE_MAX; k++) {
                u32 bi = __na_off.bone_idx[k];
                float bp[3];
                u64 bo = bonebase + (u64)bi * __na_off.bone_stride;
                bp[0] = __na_rdf((unsigned long)(bo + 0));
                bp[1] = __na_rdf((unsigned long)(bo + 4));
                bp[2] = __na_rdf((unsigned long)(bo + 8));
                if (__na_w2s(mvp, bp, sw, sh,
                             &t->bones[bn][0], &t->bones[bn][1]))
                    bn++;
            }
        }
        t->nbones = bn;
        /* bbox w/h from bone cloud (fb pixels), 待实测 refine */
        if (bn > 0) {
            float xmin = t->bones[0][0], xmax = xmin;
            float ymin = t->bones[0][1], ymax = ymin;
            for (k = 1; k < bn; k++) {
                if (t->bones[k][0] < xmin) xmin = t->bones[k][0];
                if (t->bones[k][0] > xmax) xmax = t->bones[k][0];
                if (t->bones[k][1] < ymin) ymin = t->bones[k][1];
                if (t->bones[k][1] > ymax) ymax = t->bones[k][1];
            }
            t->w = xmax - xmin;
            t->h = ymax - ymin;
        }
        (void)sq;
        out++;
    }

    /* publish: count first, then release-store the front index. nova_draw's
     * smp_load_acquire(front) pairs with this barrier -> consistent frame. */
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
    float best_d = 1e9f, cx = 0.0f, cy = 0.0f;
    float sw = (float)(READ_ONCE(__na_fb_w) ? READ_ONCE(__na_fb_w) : __na_off.screen_w);
    float sh = (float)(READ_ONCE(__na_fb_h) ? READ_ONCE(__na_fb_h) : __na_off.screen_h);
    struct nova_target *tg = nova_get_targets(&cnt);

    if (!sw || !sh || !tg || cnt <= 0)
        return;
    for (i = 0; i < cnt; i++) {
        float dx, dy, d;
        if (!tg[i].visible) continue;                 /* RED only */
        dx = tg[i].bx - sw * 0.5f;
        dy = tg[i].by - sh * 0.5f;
        d = dx * dx + dy * dy;
        if (d < best_d) {
            best_d = d; best = i;
            cx = tg[i].bx; cy = tg[i].by;
        }
    }

    if (best >= 0) {
        float hfov = __na_off.hfov_deg > 0.0f ? __na_off.hfov_deg : 90.0f;
        float vfov = hfov * sh / sw;
        float dx = cx - sw * 0.5f, dy = cy - sh * 0.5f;
        /* pixel_to_angle(): dx->yaw, dy->pitch (dy down positive) */
        __na_new_target(dx / sw * hfov, -dy / sh * vfov);
    } else {
        __na_tgt_valid = 0;   /* no visible target -> release lock */
    }
}

/* ------------------------------------------------------------------ */
/* 60Hz compute tick -- workqueue (process context, FP + reads safe)      */
/* ------------------------------------------------------------------ */
static void __na_tick(void)
{
    const struct __na_curve *c;
    float ay = 0.0f, ap = 0.0f, ry = 0.0f, rp = 0.0f;

    if (++__na_tick_n >= __NA_SCAN_EVERY) {
        __na_tick_n = 0;
        __na_scan_targets();
        __na_pick_aim_target();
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

static void __na_work_fn(struct work_struct *w)
{
    (void)w;
    __na_tick();
}
static enum hrtimer_restart __na_timer_fn(struct hrtimer *t)
{
    (void)t;
    schedule_work(&__na_work);
    hrtimer_forward_now(t, ms_to_ktime(1000 / __NA_HZ));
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
    __na_cur_yaw = 0.0f; __na_cur_pitch = 0.0f; __na_aim_t = 0.0f;
    __na_recoil_en = 0; __na_use_custom = 0; __na_shot_index = 0; __na_firing = 0;
    __na_ray_valid = 0; __na_ray_vis = 0; __na_ray_slot = 0;
    WRITE_ONCE(__na_aim_active, 0);
    WRITE_ONCE(__na_recoil_active, 0);
    WRITE_ONCE(__na_rate_x, 0.0f);
    WRITE_ONCE(__na_rate_y, 0.0f);
    WRITE_ONCE(__na_rate_z, 0.0f);
    /* clear both buffers; publish buffer 0 as empty front */
    memset(__na_tg_buf, 0, sizeof(__na_tg_buf));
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
        if (t.valid) __na_new_target(t.yaw_deg, t.pitch_deg);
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
            __na_custom.a = r.a; __na_custom.b = r.b;
            __na_custom.c = r.c; __na_custom.w = r.w; __na_custom.p = r.p;
            __na_custom.k_up = r.k_up; __na_custom.k_side = r.k_side;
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
        s.rate_x = READ_ONCE(__na_rate_x);
        s.rate_y = READ_ONCE(__na_rate_y);
        s.rate_z = READ_ONCE(__na_rate_z);
        if (copy_to_user((void __user *)arg, &s, sizeof(s))) return -EFAULT;
        break;
    }
    case NOVA_AIM_SET_PID: {
        int pid;
        if (copy_from_user(&pid, (void __user *)arg, sizeof(pid))) return -EFAULT;
        __na_pid = pid;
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
        tg = nova_get_targets(&cnt);
        q.n = (u32)cnt;
        memset(&q.t, 0, sizeof(q.t));
        if (tg && q.index < (u32)cnt)
            q.t = tg[q.index];
        if (copy_to_user((void __user *)arg, &q, sizeof(q))) return -EFAULT;
        break;
    }
    case NOVA_AIM_SET_FB: {
        struct nova_aim_fb fb;
        if (copy_from_user(&fb, (void __user *)arg, sizeof(fb))) return -EFAULT;
        nova_set_fb_size(fb.w, fb.h);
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
    .name  = "nova_aim",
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
    hrtimer_start(&__na_timer, ms_to_ktime(1000 / __NA_HZ), HRTIMER_MODE_REL);
    return misc_register(&__na_misc);
}
late_initcall(__na_init);
