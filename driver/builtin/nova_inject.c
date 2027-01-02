/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_inject.c - ZERO-MEMORY in-kernel INPUT executor (view turn + fire).
 *
 *     (2026-12-20):         +    .
 *                 :
 *       : nova_aim.c (        ) -> __aux_rate_x/y/z (Q16    )
 *       :                 +        tap
 *        (nova_aim    )      ,          ;
 *          ptrace /   fd /        .
 *
 *      =         (input_report_abs/key + input_sync),   
 * InputReader -> InputDispatcher -> MotionEvent  ,       hook /  
 * GOT    /      .   android-cheat-kb core/06  3/ 5:
 *   -    /vendor/product        IC(    )
 *   - INPUT_PROP_DIRECT + ABS_MT_*    B slot
 *   - PRESSURE/TOUCH_MAJOR    ,     (core/06  5    )
 *   -       ,      
 *
 *     (60Hz,      workqueue):
 *   1) __aux_gr(&rx,&ry,&rz)   nova_aim   Q16      
 *   2)     ->        dx/dy(Q16 ->     ,   )
 *   3)   fire   (__aux_gf),           tap
 *        "  ":   ->        move ->   .
 *
 *      :arm64 GKI -mgeneral-regs-only.        /    
 *   (Q16 s32),  struct     (     )        .
 *
 *   :built-in only(  MODULE_ * /module_exit, late_initcall), global static
 * + code name (__inp_*), no pr_* logs.
 *
 * Angular velocity source: nova_aim.c __aux_gr() (kernel extern, not EXPORT_SYMBOL);
 * no nova/cheat semantic symbol in /proc/kallsyms.
 *
 * API check (torvalds/linux v6.12):
 *   include/linux/input.h  input_allocate_device/input_register_device/
 *     input_set_abs_params/input_mt_init_slots/input_report_abs/input_sync
 *   include/linux/random.h get_random_u32
 */
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/device.h>
#include <linux/percpu.h>
#include <linux/smp.h>
#include <linux/string.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/random.h>
#include <linux/delay.h>
#include <linux/workqueue.h>
#include <linux/hrtimer.h>
#include <linux/jiffies.h>
#include <linux/input/mt.h>
#include <linux/ktime.h>

#include "nova_game.h"

/*     :           ,    getevent -p           IC
 *        (name/vendor/product/version/phys),             
 *                .  hook        "       "  
 *     ,                (      hook       ,   
 *      hook   ,   ). */
#ifndef __NI_TOUCH_NAME
/*      2026-12-23 (getevent -il /dev/input/event5):         touchpanel */
#define __NI_TOUCH_NAME   "nova_touch"
#endif
#ifndef __NI_VENDOR
#define __NI_VENDOR       0x0000      /*      bus=0 vendor=0 */
#endif
#ifndef __NI_PRODUCT
#define __NI_PRODUCT      0x0000      /*      product=0 */
#endif
#ifndef __NI_VERSION
#define __NI_VERSION      0x0000      /*      version=0 */
#endif
#ifndef __NI_PHYS
#define __NI_PHYS         ""
#endif

/* ----     (humanized touch)   ----
 *     "      "       :    ,    ,    ,
 *     ,    .          .           
 *            ,       . */
#ifndef __NI_HUMAN_STEPS
#define __NI_HUMAN_STEPS   6      /*        (   6~12) */
#endif
#ifndef __NI_HUMAN_STEP_US
#define __NI_HUMAN_STEP_US 900    /*       (us),        */
#endif
#ifndef __NI_HUMAN_JITTER
#define __NI_HUMAN_JITTER  1      /*         px(      ) */
#endif
#ifndef __NI_HUMAN_ORIGIN
#define __NI_HUMAN_ORIGIN  5      /*           px(        ) */
#endif

/*            (    ,    ),     tap    ,
 *                  ioctl      . */

/* 2027-01-01 v16: no virtual input device. Inject straight into the real
 * touchpanel input_dev through input_event() (same call a real touch driver
 * makes). /dev/input/eventN count and getDeviceId() stay unchanged. */
static struct input_dev *__inp_tp;
static unsigned long __inp_tp_scan_j;
DEFINE_PER_CPU(int, __inp_inj_guard);
static DEFINE_MUTEX(__inp_lk);
static int __inp_tracking = 1;
/*      2026-12-23 (   Ace6T / PLR110): 1272x2800    */
static int __inp_screen_w = 1272;
static int __inp_screen_h = 2800;

static int __inp_tp_match(struct device *d, void *data)
{
    struct input_dev *dev = to_input_dev(d);

    if (dev && dev->name && !strcmp(dev->name, "touchpanel")) {
        WRITE_ONCE(*(struct input_dev **)data, dev);
        return 1;
    }
    return 0;
}

static void __inp_find_tp(void)
{
    struct input_dev *found = NULL;

    class_for_each_device(&input_class, NULL, &found, __inp_tp_match);
    if (found)
        WRITE_ONCE(__inp_tp, found);
}

/* lookup is allowed to sleep: call only from workqueue context */
static struct input_dev *__inp_get_tp(void)
{
    struct input_dev *dev = READ_ONCE(__inp_tp);

    if (dev)
        return dev;
    if (!time_after(jiffies, __inp_tp_scan_j + msecs_to_jiffies(2000)))
        return NULL;
    __inp_tp_scan_j = jiffies;
    __inp_find_tp();
    return READ_ONCE(__inp_tp);
}

/* screen px (1272x2800) -> raw MT coordinate (abs max 20351x44799 on PLR110) */
static void __inp_raw_xy(struct input_dev *dev, int x, int y, int *rx, int *ry)
{
    int mx = input_abs_get_max(dev, ABS_MT_POSITION_X);
    int my = input_abs_get_max(dev, ABS_MT_POSITION_Y);
    int w = __inp_screen_w - 1, h = __inp_screen_h - 1;

    if (mx <= 0) mx = 20351;
    if (my <= 0) my = 44799;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > w) x = w;
    if (y > h) y = h;
    *rx = (int)(((s64)x * (s64)mx) / (s64)w);
    *ry = (int)(((s64)y * (s64)my) / (s64)h);
}

/* nova_aim.c         (Q16 rad/s)      */
extern void __aux_gr(s32 *x, s32 *y, s32 *z);
extern u32  __aux_gf(void);
/* 2026-12-31: 触摸注入只允许王者(HOK=2)。三角洲/无畏契约/和平无触摸注入。 */
static inline bool __inp_touch_allowed(void)
{
    return __aux_game_id() == __NA_GAME_HOK;
}


/*    (   ) */
static inline int __inp_rand(int lo, int hi)
{
    return lo + (int)(get_random_u32() % (unsigned)(hi - lo + 1));
}

/* ----    B     (       )----
 *          +     ,     (major/minor) +   (orientation)
 * +          .       ,    InputReader        . */
static void __inp_emit(int x, int y, int p, int m, int mnr, int ori, int track, int down)
{
    struct input_dev *dev = READ_ONCE(__inp_tp);
    int rx, ry;

    if (!dev || !__inp_touch_allowed()) return;
    __inp_raw_xy(dev, x, y, &rx, &ry);
    get_cpu();
    this_cpu_inc(__inp_inj_guard);
    input_event(dev, EV_ABS, ABS_MT_SLOT, 0);
    if (track)
        input_event(dev, EV_ABS, ABS_MT_TRACKING_ID, __inp_tracking++);
    input_event(dev, EV_ABS, ABS_MT_POSITION_X, rx);
    input_event(dev, EV_ABS, ABS_MT_POSITION_Y, ry);
    input_event(dev, EV_ABS, ABS_MT_TOUCH_MAJOR, m);
    input_event(dev, EV_ABS, ABS_MT_TOUCH_MINOR, mnr);
    input_event(dev, EV_ABS, ABS_MT_ORIENTATION, ori);
    input_event(dev, EV_ABS, ABS_MT_PRESSURE, p);
    input_event(dev, EV_ABS, ABS_X, x);
    input_event(dev, EV_ABS, ABS_Y, y);
    if (down) input_event(dev, EV_KEY, BTN_TOUCH, 1);
    input_event(dev, EV_SYN, SYN_REPORT, 0);
    this_cpu_dec(__inp_inj_guard);
    put_cpu();
}

static void __inp_down(int x, int y, int p, int m, int mnr, int ori)
{
    __inp_emit(x, y, p, m, mnr, ori, 1, 1);
}

static void __inp_move(int x, int y, int p, int m, int mnr, int ori)
{
    __inp_emit(x, y, p, m, mnr, ori, 0, 0);
}

static void __inp_up(int x, int y)
{
    struct input_dev *dev = READ_ONCE(__inp_tp);
    int rx, ry;

    if (!dev || !__inp_touch_allowed()) return;
    __inp_raw_xy(dev, x, y, &rx, &ry);
    get_cpu();
    this_cpu_inc(__inp_inj_guard);
    input_event(dev, EV_ABS, ABS_MT_SLOT, 0);
    input_event(dev, EV_ABS, ABS_MT_POSITION_X, rx);
    input_event(dev, EV_ABS, ABS_MT_POSITION_Y, ry);
    input_event(dev, EV_ABS, ABS_MT_TRACKING_ID, -1);
    input_event(dev, EV_KEY, BTN_TOUCH, 0);
    input_event(dev, EV_SYN, SYN_REPORT, 0);
    this_cpu_dec(__inp_inj_guard);
    put_cpu();
}

/* Q16     : ease(t)=t*t*(3-2t), t [0,65536] */
static int __inp_ease(u32 t_q16)
{
    s64 t = t_q16;
    s64 e = (t * t) / 65536;              /* t^2 in Q16 */
    e = (e * (196608 - 2 * t)) / 65536;   /* * (3 - 2t) in Q16 */
    return (int)(e / 65536);
}

/*       :     +      +    +          +      .
 *     ,    workqueue      (    usleep_range).
 *      : FPS      __inp_tick          + dx/dy;
 * MOBA         __inp_moba_press/release      input_report_abs. */
static void __inp_human_drag_to(int sx, int sy, int ex, int ey)
{
    if (!__inp_touch_allowed()) return;
    int steps = __NI_HUMAN_STEPS;
    int dx = ex - sx, dy = ey - sy;
    int step, ori;
    int major, minor;

    /*     :    +   (    ,          ) */
    major = __inp_rand(7, 13);
    minor = major * 3 / 5;                /* minor   0.6*major */
    ori   = __inp_rand(-90, 90);           /* orientation */

    __inp_down(sx, sy, __inp_rand(30, 45), major, minor, ori);

    for (step = 1; step <= steps; step++) {
        u32 t = (u32)(step * 65536 / steps);  /* t in Q16 */
        int eq = __inp_ease(t);                 /* 0..65536 ease    */
        int cxp = sx + (int)(((s64)dx * eq) / 65536);
        int cyp = sy + (int)(((s64)dy * eq) / 65536);
        int pbell;                             /*     :        */
        int p;

        cxp += __inp_rand(-__NI_HUMAN_JITTER, __NI_HUMAN_JITTER);
        cyp += __inp_rand(-__NI_HUMAN_JITTER, __NI_HUMAN_JITTER);

        /* 4*t*(1-t) Q16      0..65536 */
        pbell = (int)(((s64)4 * t * (65536 - t)) / 65536 / 65536);
        p = 40 + (int)(((s64)35 * pbell) / 65536) + __inp_rand(-3, 3);
        if (p < 20) p = 20;
        if (p > 255) p = 255;

        __inp_move(cxp, cyp, p, major, minor, ori);
        usleep_range(__NI_HUMAN_STEP_US, __NI_HUMAN_STEP_US + __inp_rand(150, 700));
    }

    __inp_up(ex, ey);
}

/* Q16     ->     :    Q16 (  /  ),     */
#define __NI_SENS_Q   65536   /* 1.0: 1 rad -> 1 px(  ,     ) */
static int __inp_rate_to_px(s32 rate_q)
{
    /* rate(Q16 rad/s) * sens(Q16 px/rad) / 60(Hz) / 65536(Q16) -> px */
    s64 v = (s64)rate_q * (s64)__NI_SENS_Q;
    v = v / 60 / 65536;
    if (v > 60) v = 60;
    if (v < -60) v = -60;
    return (int)v;
}

/* 60Hz    tick:      (    ).
 *            ,      ,      tap           
 *   hook   ,              . */
static void __inp_tick(void)
{
    s32 rx = 0, ry = 0, rz = 0;
    int dx, dy, sx, sy;

    if (!__inp_get_tp())
        return;
    __aux_gr(&rx, &ry, &rz);
    dx = __inp_rate_to_px(rx);
    dy = __inp_rate_to_px(ry);

    if (!dx && !dy)
        return;

    sx = __inp_screen_w / 2 + __inp_rand(-__NI_HUMAN_ORIGIN, __NI_HUMAN_ORIGIN);
    sy = __inp_screen_h / 2 + __inp_rand(-__NI_HUMAN_ORIGIN, __NI_HUMAN_ORIGIN);
    mutex_lock(&__inp_lk);
    __inp_human_drag_to(sx, sy, sx + dx, sy + dy);
    mutex_unlock(&__inp_lk);
}

/* ---- MOBA             (    ,    2026-12-22   ) ----
 *    (   2026-12-22   ,        ):
 *          filter     input_report    +              
 *              (    workqueue,      );
 *          60Hz hrtimer tick     __aux_moba_track()     ,   
 *              __inp_move      (    /      );
 *          filter     __inp_up,             .
 *
 * input_report_abs   atomic/filter      ,     sleep;      
 *     filter   ,                .        / hook/
 *        . */
extern int __aux_moba_track(int *x, int *y);
extern int __aux_moba_select_slot(int slot);
extern void __aux_moba_unlock(void);

/*    MOBA      165Hz (6060us),           ;
 * FPS 60Hz     / nova_aim.c          . */
#define __NI_MOBA_HZ        165
#define __NI_MOBA_PERIOD_US (1000000 / __NI_MOBA_HZ)
static struct work_struct __inp_moba_work;
static struct hrtimer __inp_moba_timer;

static DEFINE_SPINLOCK(__inp_moba_lk);
static int __inp_moba_tx, __inp_moba_ty;      /*          */
static int __inp_moba_major, __inp_moba_minor, __inp_moba_ori;
static int __inp_moba_down;                  /* 1 =           */

/*   :      (sx,sy)              (ex,ey) */
void __inp_moba_press(int sx, int sy, int ex, int ey)
{
    unsigned long fl;
    spin_lock_irqsave(&__inp_moba_lk, fl);
    if (__inp_moba_down) { spin_unlock_irqrestore(&__inp_moba_lk, fl); return; }
    __inp_moba_major = __inp_rand(7, 13);
    __inp_moba_minor = __inp_moba_major * 3 / 5;
    __inp_moba_ori   = __inp_rand(-90, 90);
    __inp_moba_tx = sx; __inp_moba_ty = sy;
    __inp_moba_down = 1;
    /*      165Hz      (hrtimer_start   atomic/filter      ) */
    if (__inp_moba_timer.function)
        hrtimer_start(&__inp_moba_timer, ns_to_ktime((u64)__NI_MOBA_PERIOD_US * NSEC_PER_USEC),
                      HRTIMER_MODE_REL);
    __inp_down(sx, sy, __inp_rand(30, 45),
              __inp_moba_major, __inp_moba_minor, __inp_moba_ori);
    /*           (   ,   sleep) */
    __inp_move(ex, ey, __inp_rand(45, 65),
              __inp_moba_major, __inp_moba_minor, __inp_moba_ori);
    __inp_moba_tx = ex; __inp_moba_ty = ey;
    spin_unlock_irqrestore(&__inp_moba_lk, fl);
}
/*   :       ,              */
void __inp_moba_release(void)
{
    unsigned long fl;
    int was_down;
    spin_lock_irqsave(&__inp_moba_lk, fl);
    was_down = __inp_moba_down;
    if (was_down) {
        __inp_up(__inp_moba_tx, __inp_moba_ty);
        __inp_moba_down = 0;
    }
    spin_unlock_irqrestore(&__inp_moba_lk, fl);
    /* hrtimer_cancel                  spinlock     */
    if (was_down)
        hrtimer_cancel(&__inp_moba_timer);   /*      165Hz   ,     */
    __aux_moba_unlock();
}
/*      :                               
 *               (   ,     __inp_moba_release   ). */
void __inp_moba_select(int slot, int vx, int vy)
{
    unsigned long fl;
    int tx, ty;

    if (!__aux_moba_select_slot(slot))
        return;
    if (!__aux_moba_track(&tx, &ty)) {
        tx = vx; ty = vy;
    }
    spin_lock_irqsave(&__inp_moba_lk, fl);
    if (__inp_moba_down) {
        __inp_move(tx, ty, __inp_rand(42, 68),
                  __inp_moba_major, __inp_moba_minor, __inp_moba_ori);
        __inp_moba_tx = tx; __inp_moba_ty = ty;
    }
    spin_unlock_irqrestore(&__inp_moba_lk, fl);
}
/* 60Hz     :         /              */
static void __inp_moba_tick(void)
{
    int tx, ty;
    unsigned long fl;

    if (!READ_ONCE(__inp_moba_down))
        return;
    if (!__aux_moba_track(&tx, &ty))
        return;
    spin_lock_irqsave(&__inp_moba_lk, fl);
    if (__inp_moba_down && (__inp_moba_tx != tx || __inp_moba_ty != ty)) {
        /*       ,    1px      +      */
        int nx = __inp_moba_tx + (tx - __inp_moba_tx) / 2
                 + __inp_rand(-__NI_HUMAN_JITTER, __NI_HUMAN_JITTER);
        int ny = __inp_moba_ty + (ty - __inp_moba_ty) / 2
                 + __inp_rand(-__NI_HUMAN_JITTER, __NI_HUMAN_JITTER);
        __inp_move(nx, ny, __inp_rand(42, 68),
                  __inp_moba_major, __inp_moba_minor, __inp_moba_ori);
        __inp_moba_tx = nx; __inp_moba_ty = ny;
    }
    spin_unlock_irqrestore(&__inp_moba_lk, fl);
}

/* MOBA 165Hz      (workqueue      , input_report   ) */
static void __inp_moba_work_fn(struct work_struct *w)
{
    (void)w;
    __inp_moba_tick();   /* MOBA     165Hz          */
}
static enum hrtimer_restart __inp_moba_timer_fn(struct hrtimer *t)
{
    schedule_work(&__inp_moba_work);
    hrtimer_forward_now(t, ns_to_ktime((u64)__NI_MOBA_PERIOD_US * NSEC_PER_USEC));
    return HRTIMER_RESTART;
}

/* ----         :           ----
 *   nova_draw.c            (   __aux_is_shotgun()     ),
 *             fb    (x,y)       hold_ms (20..200).
 * filter       sleep,         schedule_work;        
 *    -> msleep(hold) ->   ,      __inp_dev   __inp_lk,        . */
static struct work_struct __inp_qs_work;
static int __inp_qs_x, __inp_qs_y, __inp_qs_hold;

void __inp_qscope_tap(int x, int y, int hold_ms)
{
    if (x < 0 || y < 0)
        return;
    if (hold_ms < 20) hold_ms = 20;
    if (hold_ms > 200) hold_ms = 200;
    WRITE_ONCE(__inp_qs_x, x);
    WRITE_ONCE(__inp_qs_y, y);
    WRITE_ONCE(__inp_qs_hold, hold_ms);
    schedule_work(&__inp_qs_work);
}

static void __inp_qs_work_fn(struct work_struct *w)
{
    int x = READ_ONCE(__inp_qs_x), y = READ_ONCE(__inp_qs_y);
    int hold = READ_ONCE(__inp_qs_hold);
    int major, minor, ori;

    (void)w;
    if (!__inp_get_tp() || x < 0 || y < 0)
        return;
    major = __inp_rand(7, 13);
    minor = major * 3 / 5;
    ori   = __inp_rand(-90, 90);
    mutex_lock(&__inp_lk);
    __inp_down(x, y, __inp_rand(30, 45), major, minor, ori);
    msleep(hold);
    __inp_up(x, y);
    mutex_unlock(&__inp_lk);
}

/* FPS     60Hz -> workqueue(     ,input_report      ) */
static struct work_struct __inp_work;
static struct hrtimer __inp_timer;

static void __inp_work_fn(struct work_struct *w)
{
    (void)w;
    __inp_tick();        /* FPS     (60Hz) */
}

static enum hrtimer_restart __inp_timer_fn(struct hrtimer *t)
{
    (void)t;
    schedule_work(&__inp_work);
    hrtimer_forward_now(t, ms_to_ktime(1000 / 60));
    return HRTIMER_RESTART;
}

static int __init __inp_init(void)
{
    INIT_WORK(&__inp_qs_work, __inp_qs_work_fn);
    INIT_WORK(&__inp_work, __inp_work_fn);
    hrtimer_init(&__inp_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    __inp_timer.function = __inp_timer_fn;
    hrtimer_start(&__inp_timer, ms_to_ktime(1000 / 60), HRTIMER_MODE_REL);
    INIT_WORK(&__inp_moba_work, __inp_moba_work_fn);
    hrtimer_init(&__inp_moba_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    __inp_moba_timer.function = __inp_moba_timer_fn;   /*     ,      */
    return 0;
}
late_initcall(__inp_init);
