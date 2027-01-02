/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_inject_gyro.c -         [     ](      )
 *
 *      (2026-12-19):          /  ,              .
 *     hook sensorservice/HAL .so   ;              .
 *
 *     [     ]          nova_aim.c   :
 *   nova_aim.c:        -> Humanizer -> __aux_rate_x/y/z (Q16 rad/s   )
 *               __aux_gr(s32*x,s32*y,s32*z)         
 *      :     60Hz   __aux_gr() ->     fake     ,              
 *
 *        ,      :     /   hook /   maps    /   GOT /      .
 *
 *        =    fake      (  hook,   kprobe,   ftrace):
 *     /sys/class/sensors/ and /dev/iio:deviceN style nodes. Zero detection surface,
 *   but must confirm node exists on device and is consumed by sensorservice.
 *   * Rejected landing spots (2026-12-22, never implement):
 *     - kprobe/kretprobe hook sensor driver: visible in /sys/kernel/debug/kprobes/list,
 *       self-defeating stealth, conflicts with "scan kprobe/ftrace all empty" rule - skip.
 *     - uinput fake device: getDeviceId can spot oversized device id - skip.
 *
 *   * Disable raw passthrough hard requirement: when __aux_rate_x/y/z all 0 this driver
 *     writes NO node / emits NO event. Raw sensor data passthrough (vv_gyrokm README:24).
 *
 *   Real-device calibration (see gyro kernel injection plan.md section 3): in-game gyro
 *   switch / range clamp / yaw_axis+sign mapping / sample rate align / no timestamp edit /
 *   cover both type=4 and type=16.
 *
 * Hidden: built-in only (no MODULE_ * /module_exit, late_initcall), global static + codename
 * (__gyr_*), no pr_* logs. Soft-float constraint: arm64 -mgeneral-regs-only, integer Q16.
 */
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/hrtimer.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/string.h>
#include <linux/compiler.h>
#include <linux/err.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/fs.h>

#include "nova_math.h"
#include "nova_mem.h"

/* ----    fake        (    ,   =    no-op) ----
 *     : adb shell su -c 'ls -l /sys/class/sensors/ /dev/iio devices'
 *        sensorservice       ,         .        
 * no-op,                 "      "  . */
#ifndef __NIG_FAKE_NODE
#define __NIG_FAKE_NODE ""
#endif

/* ----      ----
 *   __NIG_MAX_Q :       (Q16 rad/s),      lsm6dsv maxRange
 *   __NIG_SCALE : Q16    ->            (   1.0)
 *   __NIG_HZ    :    tick   ,               */
#ifndef __NIG_MAX_Q
/*      2026-12-23 (dumpsys sensorservice --proto): maxRange=34.906036 rad/s */
#define __NIG_MAX_Q 2287602   /* 34.906036 rad/s in Q16 */
#endif
#ifndef __NIG_SCALE_Q
#define __NIG_SCALE_Q 65536   /* 1.0,      /     */
#endif
#ifndef __NIG_HZ
/*      2026-12-22 (  Ace6T / lsm6dsv / dumpsys sensorservice):
 *    gyro-rate=200Hz;     gv3.e   samplingPeriod=5000us(200Hz)   
 * lsm6dsv gyro(handle=0x29,type=4    / 0xa1 type=16    ).   tick    200Hz.*/
#define __NIG_HZ 200
#endif

/*         (nova_aim.c     ,      cheat   ). weak   : aim
 *          ,     0 ->       no-op. */
extern void __aux_gr(s32 *x, s32 *y, s32 *z) __attribute__((weak));

static s32 __gyr_clamp(s32 v)
{
    if (v > __NIG_MAX_Q)  v = __NIG_MAX_Q;
    if (v < -__NIG_MAX_Q) v = -__NIG_MAX_Q;
    return v;
}

/* Q16    ->        (    ,      /   ).      FP. */
static s32 __gyr_scale(s32 rate_q)
{
    return (s32)(((s64)rate_q * (s64)__NIG_SCALE_Q) >> 16);
}

/* ==================================================================== */
/*     :    fake      (  hook /   kprobe /   ftrace)            */
/* ==================================================================== */
/*
 *        :      ,   filp_open(__NIG_FAKE_NODE) + kernel_write
 *   {x,y,z}            .           (    ASCII
 * "x y z",        sensors_event_t),   =  ,          .
 *    __NIG_FAKE_NODE    ->    no-op,        .
 */

extern int __aux_pid;
extern u64 __aux_lock_cam_addr;
extern int __aux_trk_write_u32(struct task_struct *t, unsigned long addr,
                               u32 want, u8 *saved, u32 width);

/* camera-angle path: turn the per-tick angular rate into a pitch/yaw delta
 * and add it straight to the camera cache floats via access_process_vm.
 * No sensor event, no input device, no hook. */
static void __gyr_cam_write(s32 rate_pitch, s32 rate_yaw)
{
    uint64_t cam = READ_ONCE(__aux_lock_cam_addr);
    struct pid *p;
    struct task_struct *t;
    s32 dp, dy;
    u8 sv[4];

    if (!cam || !__aux_pid || (!rate_pitch && !rate_yaw))
        return;
    dp = __aux_div(__aux_mul(rate_pitch, __NA_DT_Q), __NA_RAD_Q);
    dy = __aux_div(__aux_mul(rate_yaw, __NA_DT_Q), __NA_RAD_Q);
    p = find_vpid(__aux_pid);
    t = p ? pid_task(p, PIDTYPE_PID) : NULL;
    if (!t)
        return;
    get_task_struct(t);
    (void)__aux_trk_write_u32(t, (unsigned long)(cam + 16),
                              __aux_q2f(__aux_f2q(__aux_rdf((unsigned long)(cam + 16))) + dp),
                              sv, 4);
    (void)__aux_trk_write_u32(t, (unsigned long)(cam + 20),
                              __aux_q2f(__aux_f2q(__aux_rdf((unsigned long)(cam + 20))) + dy),
                              sv, 4);
    put_task_struct(t);
}

static struct file *__gyr_fp;

static void __gyr_backend_emit(s32 x, s32 y, s32 z)
{
    char buf[48];
    int n;

    __gyr_cam_write(y, z);
    if (!__NIG_FAKE_NODE[0])
        return;                       /* no node configured: pure no-op */
    if (!__gyr_fp || IS_ERR(__gyr_fp)) {
        __gyr_fp = filp_open(__NIG_FAKE_NODE, O_WRONLY, 0);
        if (IS_ERR(__gyr_fp)) {
            __gyr_fp = NULL;
            return;
        }
    }
    n = scnprintf(buf, sizeof(buf), "%d %d %d\n", x, y, z);
    if (n > 0)
        kernel_write(__gyr_fp, buf, (size_t)n, &__gyr_fp->f_pos);
}

/* ==================================================================== */
/* 60Hz    tick:     ->   /   ->                               */
/* ==================================================================== */
static void __gyr_tick(void)
{
    s32 rx = 0, ry = 0, rz = 0;
    s32 x, y, z;

    if (__aux_gr)
        __aux_gr(&rx, &ry, &rz);

    /*     0 (    /   ) ->         ,          */
    if (!rx && !ry && !rz)
        return;

    x = __gyr_scale(__gyr_clamp(rx));
    y = __gyr_scale(__gyr_clamp(ry));
    z = __gyr_scale(__gyr_clamp(rz));
    __gyr_backend_emit(x, y, z);
}

static struct work_struct __gyr_work;
static struct hrtimer __gyr_timer;

static void __gyr_work_fn(struct work_struct *w)
{
    (void)w;
    __gyr_tick();
}

static enum hrtimer_restart __gyr_timer_fn(struct hrtimer *t)
{
    (void)t;
    schedule_work(&__gyr_work);
    hrtimer_forward_now(t, ms_to_ktime(1000 / __NIG_HZ));
    return HRTIMER_RESTART;
}

static int __init __gyr_init(void)
{
    INIT_WORK(&__gyr_work, __gyr_work_fn);
    hrtimer_init(&__gyr_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    __gyr_timer.function = __gyr_timer_fn;
    hrtimer_start(&__gyr_timer, ms_to_ktime(1000 / __NIG_HZ), HRTIMER_MODE_REL);
    return 0;
}
late_initcall(__gyr_init);
