// SPDX-License-Identifier: GPL-2.0
/*
 * nova_mem - in-kernel game memory read (access_process_vm, pure read),
 * W2S projection, and four-game blind-wall track RW helpers.
 * Decoupled from nova_aim.c.
 */
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/string.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/sched/task.h>
#include <linux/sched/mm.h>

#include "nova_math.h"
#include "nova_track.h"
#include "nova_cfg.h"
#include "nova_mem.h"

extern int __aux_pid;
extern struct mutex __aux_lk;
extern u32 __aux_shot_index;
extern int access_process_vm(struct task_struct *tsk, unsigned long addr,
                             void *buf, int len, unsigned int gup_flags);
extern s32 __cfg_get_val(u32 id) __attribute__((weak));

/* ------------------------------------------------------------------ */
/* in-kernel memory read -- no ptrace, no fd, no syscall (like nova_bi) */
/* ------------------------------------------------------------------ */
int __aux_rm(unsigned long addr, void *buf, int len)
{
    struct pid *p;
    struct task_struct *t;
    int ret = -EINVAL;

    if (!__aux_pid || !buf || len <= 0)
        return -EINVAL;
    /*            (burst)    :1/16     0..15us */
    if ((__aux_rand() & 0xf) == 0)
        udelay(__aux_rand() % 16);
    mutex_lock(&__aux_lk);
    p = find_vpid(__aux_pid);
    if (!p) { ret = -ESRCH; goto out; }
    t = pid_task(p, PIDTYPE_PID);
    if (!t) { ret = -ESRCH; goto out; }
    /* dummy read       :   1/4       ,          
     *     (    256B)  scratch,   access_process_vm   (addr,len)
     *       ,       "      "         .
     *     scratch,          buf;        . */
    if ((__aux_rand() & 0x3) == 0) {
        u8 scratch[64];
        long off = (long)(__aux_rand() % 512) - 256;
        unsigned long dummy = addr + (unsigned long)off;
        int dlen = 4 + (int)(__aux_rand() % 61);   /* 4..64 */
        (void)access_process_vm(t, dummy, scratch, dlen, 0);
    }
    get_task_struct(t);
    ret = access_process_vm(t, addr, buf, len, 0);  /* pure read, flags=0 */
    put_task_struct(t);
out:
    mutex_unlock(&__aux_lk);
    return ret;
}

/* ------------------------------------------------------------------ */
/* v9: four-game independent "blind wall" bullet tracking.             */
/* Pure RW runtime data-field transient write via access_process_vm.    */
/* No .text / GOT / PLT / HWBP / PTE / ptrace / fd / node / module.     */
/* Safe mode (__NC_TRK_MODE=0) and per-game so_crc=0 fail closed.       */
/* ------------------------------------------------------------------ */
u32 __aux_trk_last_shot;

/* v2 read-chain: pure-read pointer walk via access_process_vm (flags=0). */
int __aux_trk_rd64(struct task_struct *t, unsigned long addr, u64 *out)
{
    u8 b[8];
    int i;

    if (access_process_vm(t, addr, b, 8, 0) != 8)
        return 0;
    *out = 0;
    for (i = 7; i >= 0; i--)
        *out = (*out << 8) | (u64)b[i];
    return 1;
}

unsigned long __aux_trk_resolve(struct task_struct *t,
                                       unsigned long base,
                                       const struct nova_trk_field *f)
{
    u64 v;
    u32 i, n;

    if (!__aux_trk_rd64(t, base + (unsigned long)f->goff, &v))
        return 0;
    if (v < 0x10000000ull || v >= 0x70000000ull)
        return 0;
    n = f->nhops;
    if (n > NOVA_TRK_HOPS)
        n = NOVA_TRK_HOPS;
    for (i = 0; i < n; i++) {
        if (!__aux_trk_rd64(t, (unsigned long)v + (unsigned long)f->hops[i], &v))
            return 0;
        if (v < 0x10000000ull || v >= 0x70000000ull)
            return 0;
    }
    return (unsigned long)v + (unsigned long)f->field;
}

int __aux_trk_write_u32(struct task_struct *t, unsigned long addr,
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

void __aux_trk_restore(struct task_struct *t, unsigned long addr,
                             const u8 *saved, u32 width)
{
    (void)access_process_vm(t, addr, (void *)saved, width, FOLL_WRITE);
}

int __aux_trk_try(unsigned long module_base, u32 so_crc, int game_id, int firing)
{
    struct pid *p;
    struct task_struct *t;
    const struct nova_trk_game *g = NULL;
    u32 shot, prob;
    int i, k, wrote = 0;

    /* hard gate 1: safe mode -> absolutely no game-memory access */
    if (!__cfg_get_val || !__cfg_get_val(__NC_TRK_MODE))
        return 0;
    if (!firing || !module_base || !__aux_pid || !__cfg_get_val)
        return 0;
    for (i = 0; i < 4; i++)
        if (__trk_games[i].game_id == (u32)game_id) { g = &__trk_games[i]; break; }
    if (!g || !g->so_crc || g->so_crc != so_crc)
        return 0;                       /* per-game CRC fail-closed */
    if (!__cfg_get_val(g->cfg_enable))
        return 0;
    /* one decision per distinct shot (fire edge increments __aux_shot_index) */
    shot = READ_ONCE(__aux_shot_index);
    if (shot == __aux_trk_last_shot)
        return 0;
    __aux_trk_last_shot = shot;
    prob = (u32)__cfg_get_val(g->cfg_prob);
    if (prob > 100u) prob = 100u;
    /* independent per-shot probability P (30% => ~3 of 10 shots) */
    if ((__aux_rand() % 100u) >= prob)
        return 0;

    p = find_vpid(__aux_pid);
    if (!p) return 0;
    t = pid_task(p, PIDTYPE_PID);
    if (!t) return 0;
    get_task_struct(t);
    mutex_lock(&__aux_lk);
    for (k = 0; k < 4; k++) {
        const struct nova_trk_field *f = &g->fields[k];
        unsigned long addr;
        u8 saved[8] = {};
        u32 oldv = 0, want = 0;
        if (!f->width) continue;
        if (f->rel) {
            addr = module_base + f->rel;
        } else if (f->goff) {
            addr = __aux_trk_resolve(t, module_base, f);
            if (!addr) continue;
        } else {
            continue;
        }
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
                if (!__aux_trk_write_u32(t, addr, want, saved, f->width))
                    { wrote = 1; __aux_trk_restore(t, addr, saved, f->width); }
            }
        } else {
            /* zero out numeric spread term for this shot, then restore */
            if (!__aux_trk_write_u32(t, addr, 0u, saved, f->width))
                { wrote = 1; __aux_trk_restore(t, addr, saved, f->width); }
        }
    }
    mutex_unlock(&__aux_lk);
    put_task_struct(t);
    return wrote;
}

u64 __aux_rd64(unsigned long addr)
{
    u64 v = 0;
    if (__aux_rm(addr, &v, sizeof(v)) != sizeof(v)) return 0;
    return v;
}
u32 __aux_rd32(unsigned long addr)
{
    u32 v = 0;
    if (__aux_rm(addr, &v, sizeof(v)) != sizeof(v)) return 0;
    return v;
}
/* was: static float __aux_rdf(); now returns the raw IEEE754 bit pattern.
 * No float lvalue, no FP register -- process vm read into u32. */
u32 __aux_rdf(unsigned long addr)
{
    u32 v = 0;
    if (__aux_rm(addr, &v, sizeof(v)) != sizeof(v)) return 0;
    return v;
}

/* W2S, column-major MVP of 16 IEEE754-float bit patterns. Everything is
 * decoded to Q16 with __aux_f2q and multiplied with __aux_mul; the two output
 * fb-pixel coords are written back into the float ABI fields via memcpy. */
int __aux_w2s(const u32 *m, const u32 pb[3], s32 sw, s32 sh,
                    void *sx, void *sy)
{
    s32 mm[16], pp[3];
    s32 x, y, w;
    s32 swq = sw << 16, shq = sh << 16;   /* pixels -> Q16 (fb < 32768) */
    s32 px, py, half;
    int i;

    for (i = 0; i < 16; i++)
        mm[i] = __aux_f2q(m[i]);
    for (i = 0; i < 3; i++)
        pp[i] = __aux_f2q(pb[i]);
    x = __aux_mul(mm[0], pp[0]) + __aux_mul(mm[4], pp[1]) +
        __aux_mul(mm[8], pp[2]) + mm[12];
    y = __aux_mul(mm[1], pp[0]) + __aux_mul(mm[5], pp[1]) +
        __aux_mul(mm[9], pp[2]) + mm[13];
    w = __aux_mul(mm[3], pp[0]) + __aux_mul(mm[7], pp[1]) +
        __aux_mul(mm[11], pp[2]) + mm[15];
    if (w <= __NA_W_EPS_Q)
        return 0;
    half = __aux_mul(__aux_div(x, w), __NA_Q_HALF) + __NA_Q_HALF;
    px = __aux_mul(half, swq);
    half = __aux_mul(__aux_div(y, w), __NA_Q_HALF) + __NA_Q_HALF;
    py = __aux_mul(__NA_Q_ONE - half, shq);      /* Y flip     */
    __aux_stf(sx, __aux_q2f(px));
    __aux_stf(sy, __aux_q2f(py));
    return (px >= 0 && px <= swq && py >= 0 && py <= shq);
}
