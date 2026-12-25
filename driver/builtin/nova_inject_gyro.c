/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_inject_gyro.c -         [     ](      )
 *
 *      (2026-12-19):          /  ,              .
 *     hook sensorservice/HAL .so   ;              .
 *
 *     [     ]          nova_aim.c   :
 *   nova_aim.c:        -> Humanizer -> __na_rate_x/y/z (Q16 rad/s   )
 *               __na_gr(s32*x,s32*y,s32*z)         
 *      :     60Hz   __na_gr() ->     fake     ,              
 *
 *        ,      :     /   hook /   maps    /   GOT /      .
 *
 *        =    fake      (  hook,   kprobe,   ftrace):
 *     /sys/class/sensors/*/fake_* 或 /dev/iio:deviceN 之类节点。检测面为零,
 *   但需真机确认节点存在且被 sensorservice 消费。
 *   ★ 已被爸爸否决的落点 (2026-12-22, 一律不实现):
 *     - kprobe/kretprobe hook sensor driver: /sys/kernel/debug/kprobes/list 可见,
 *       自废隐蔽, 与"扫 kprobe/ftrace 全打空"原则正面冲突 —— 不做。
 *     - uinput 伪设备: getDeviceId 可识破设备号偏大 —— 不做。
 *
 * ★ 关闭逐字节透传硬指标: __na_rate_x/y/z 全 0 时本驱动【不写任何节点/不发任何事件】,
 *   传感器数据逐字节原生透传 (vv_gyrokm README:24)。
 *
 * 真机必做校准 (见 陀螺仪纯内核注入方案.md §3): 游戏内开陀螺仪开关 / 量程限幅 /
 * 轴映射 yaw_axis+sign / 采样率对齐 / 不改时间戳 / type=4 和 type=16 都覆盖。
 *
 * Hidden: built-in only (no MODULE_ * /module_exit, late_initcall), global static + codename
 * (__nig_*), no pr_* logs. Soft-float constraint: arm64 -mgeneral-regs-only, integer Q16.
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

/* ----    fake        (    ,   =    no-op) ----
 *     : adb shell su -c 'ls -l /sys/class/sensors/ /dev/*sensor* /dev/iio*'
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
extern void __na_gr(s32 *x, s32 *y, s32 *z) __attribute__((weak));

static s32 __nig_clamp(s32 v)
{
    if (v > __NIG_MAX_Q)  v = __NIG_MAX_Q;
    if (v < -__NIG_MAX_Q) v = -__NIG_MAX_Q;
    return v;
}

/* Q16    ->        (    ,      /   ).      FP. */
static s32 __nig_scale(s32 rate_q)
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
static void __nig_backend_emit(s32 x, s32 y, s32 z)
{
    if (!__NIG_FAKE_NODE[0])
        return;                       /*       :    no-op */
    /* TODO(  ): filp_open + kernel_write        x/y/z.
     *        0 ->    ->      . */
}

/* ==================================================================== */
/* 60Hz    tick:     ->   /   ->                               */
/* ==================================================================== */
static void __nig_tick(void)
{
    s32 rx = 0, ry = 0, rz = 0;
    s32 x, y, z;

    if (__na_gr)
        __na_gr(&rx, &ry, &rz);

    /*     0 (    /   ) ->         ,          */
    if (!rx && !ry && !rz)
        return;

    x = __nig_scale(__nig_clamp(rx));
    y = __nig_scale(__nig_clamp(ry));
    z = __nig_scale(__nig_clamp(rz));
    __nig_backend_emit(x, y, z);
}

static struct work_struct __nig_work;
static struct hrtimer __nig_timer;

static void __nig_work_fn(struct work_struct *w)
{
    (void)w;
    __nig_tick();
}

static enum hrtimer_restart __nig_timer_fn(struct hrtimer *t)
{
    (void)t;
    schedule_work(&__nig_work);
    hrtimer_forward_now(t, ms_to_ktime(1000 / __NIG_HZ));
    return HRTIMER_RESTART;
}

static int __init __nig_init(void)
{
    INIT_WORK(&__nig_work, __nig_work_fn);
    hrtimer_init(&__nig_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    __nig_timer.function = __nig_timer_fn;
    hrtimer_start(&__nig_timer, ms_to_ktime(1000 / __NIG_HZ), HRTIMER_MODE_REL);
    return 0;
}
late_initcall(__nig_init);
