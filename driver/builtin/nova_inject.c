/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_inject.c - ZERO-MEMORY in-kernel INPUT executor (view turn + fire).
 *
 *     (2026-12-20):         +    .
 *                 :
 *       : nova_aim.c (        ) -> __na_rate_x/y/z (Q16    )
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
 *   1) __na_gr(&rx,&ry,&rz)   nova_aim   Q16      
 *   2)     ->        dx/dy(Q16 ->     ,   )
 *   3)   fire   (__na_gf),           tap
 *        "  ":   ->        move ->   .
 *
 *      :arm64 GKI -mgeneral-regs-only.        /    
 *   (Q16 s32),  struct     (     )        .
 *
 *   :built-in only(  MODULE_ * /module_exit, late_initcall), global static
 * + code name (__ni_*), no pr_* logs.
 *
 * Angular velocity source: nova_aim.c __na_gr() (kernel extern, not EXPORT_SYMBOL);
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

static struct input_dev *__ni_dev;
static DEFINE_MUTEX(__ni_lk);
static int __ni_tracking = 1;
/*      2026-12-23 (   Ace6T / PLR110): 1272x2800    */
static int __ni_screen_w = 1272;
static int __ni_screen_h = 2800;

/* nova_aim.c         (Q16 rad/s)      */
extern void __na_gr(s32 *x, s32 *y, s32 *z);
extern u32  __na_gf(void);
extern int  __na_game_id(void);
static inline int __ni_touch_allowed(void)
{
    return __na_game_id() == 2;
}

/*    (   ) */
static inline int __ni_rand(int lo, int hi)
{
    return lo + (int)(get_random_u32() % (unsigned)(hi - lo + 1));
}

/* ----    B     (       )----
 *          +     ,     (major/minor) +   (orientation)
 * +          .       ,    InputReader        . */
static void __ni_emit(int x, int y, int p, int m, int mnr, int ori, int track, int down)
{
    if (!__ni_touch_allowed()) return;
    input_report_abs(__ni_dev, ABS_MT_SLOT, 0);
    if (track)
        input_report_abs(__ni_dev, ABS_MT_TRACKING_ID, __ni_tracking++);
    input_report_abs(__ni_dev, ABS_MT_POSITION_X, x);
    input_report_abs(__ni_dev, ABS_MT_POSITION_Y, y);
    input_report_abs(__ni_dev, ABS_MT_TOUCH_MAJOR, m);
    input_report_abs(__ni_dev, ABS_MT_TOUCH_MINOR, mnr);
    input_report_abs(__ni_dev, ABS_MT_ORIENTATION, ori);
    input_report_abs(__ni_dev, ABS_MT_PRESSURE, p);
    input_report_abs(__ni_dev, ABS_X, x);
    input_report_abs(__ni_dev, ABS_Y, y);
    if (down) input_report_key(__ni_dev, BTN_TOUCH, 1);
    input_sync(__ni_dev);
}

static void __ni_down(int x, int y, int p, int m, int mnr, int ori)
{
    __ni_emit(x, y, p, m, mnr, ori, 1, 1);
}

static void __ni_move(int x, int y, int p, int m, int mnr, int ori)
{
    __ni_emit(x, y, p, m, mnr, ori, 0, 0);
}

static void __ni_up(int x, int y)
{
    if (!__ni_touch_allowed()) return;
    input_report_abs(__ni_dev, ABS_MT_SLOT, 0);
    input_report_abs(__ni_dev, ABS_MT_POSITION_X, x);
    input_report_abs(__ni_dev, ABS_MT_POSITION_Y, y);
    input_report_abs(__ni_dev, ABS_MT_TRACKING_ID, -1);
    input_report_key(__ni_dev, BTN_TOUCH, 0);
    input_sync(__ni_dev);
}

/* Q16     : ease(t)=t*t*(3-2t), t [0,65536] */
static int __ni_ease(u32 t_q16)
{
    s64 t = t_q16;
    s64 e = (t * t) / 65536;              /* t^2 in Q16 */
    e = (e * (196608 - 2 * t)) / 65536;   /* * (3 - 2t) in Q16 */
    return (int)(e / 65536);
}

/*       :     +      +    +          +      .
 *     ,    workqueue      (    usleep_range).
 *      : FPS      __ni_tick          + dx/dy;
 * MOBA         __ni_moba_press/release      input_report_abs. */
static void __ni_human_drag_to(int sx, int sy, int ex, int ey)
{
    if (!__ni_touch_allowed()) return;
    int steps = __NI_HUMAN_STEPS;
    int dx = ex - sx, dy = ey - sy;
    int step, ori;
    int major, minor;

    /*     :    +   (    ,          ) */
    major = __ni_rand(7, 13);
    minor = major * 3 / 5;                /* minor   0.6*major */
    ori   = __ni_rand(-90, 90);           /* orientation */

    __ni_down(sx, sy, __ni_rand(30, 45), major, minor, ori);

    for (step = 1; step <= steps; step++) {
        u32 t = (u32)(step * 65536 / steps);  /* t in Q16 */
        int eq = __ni_ease(t);                 /* 0..65536 ease    */
        int cxp = sx + (int)(((s64)dx * eq) / 65536);
        int cyp = sy + (int)(((s64)dy * eq) / 65536);
        int pbell;                             /*     :        */
        int p;

        cxp += __ni_rand(-__NI_HUMAN_JITTER, __NI_HUMAN_JITTER);
        cyp += __ni_rand(-__NI_HUMAN_JITTER, __NI_HUMAN_JITTER);

        /* 4*t*(1-t) Q16      0..65536 */
        pbell = (int)(((s64)4 * t * (65536 - t)) / 65536 / 65536);
        p = 40 + (int)(((s64)35 * pbell) / 65536) + __ni_rand(-3, 3);
        if (p < 20) p = 20;
        if (p > 255) p = 255;

        __ni_move(cxp, cyp, p, major, minor, ori);
        usleep_range(__NI_HUMAN_STEP_US, __NI_HUMAN_STEP_US + __ni_rand(150, 700));
    }

    __ni_up(ex, ey);
}

/* Q16     ->     :    Q16 (  /  ),     */
#define __NI_SENS_Q   65536   /* 1.0: 1 rad -> 1 px(  ,     ) */
static int __ni_rate_to_px(s32 rate_q)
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
static void __ni_tick(void)
{
    s32 rx = 0, ry = 0, rz = 0;
    int dx, dy, sx, sy;

    if (!__ni_dev)
        return;
    __na_gr(&rx, &ry, &rz);
    dx = __ni_rate_to_px(rx);
    dy = __ni_rate_to_px(ry);

    if (!dx && !dy)
        return;

    sx = __ni_screen_w / 2 + __ni_rand(-__NI_HUMAN_ORIGIN, __NI_HUMAN_ORIGIN);
    sy = __ni_screen_h / 2 + __ni_rand(-__NI_HUMAN_ORIGIN, __NI_HUMAN_ORIGIN);
    mutex_lock(&__ni_lk);
    __ni_human_drag_to(sx, sy, sx + dx, sy + dy);
    mutex_unlock(&__ni_lk);
}

/* ---- MOBA             (    ,    2026-12-22   ) ----
 *    (   2026-12-22   ,        ):
 *          filter     input_report    +              
 *              (    workqueue,      );
 *          60Hz hrtimer tick     __na_moba_track()     ,   
 *              __ni_move      (    /      );
 *          filter     __ni_up,             .
 *
 * input_report_abs   atomic/filter      ,     sleep;      
 *     filter   ,                .        / hook/
 *        . */
extern int __na_moba_track(int *x, int *y);
extern int __na_moba_select_slot(int slot);
extern void __na_moba_unlock(void);

/*    MOBA      165Hz (6060us),           ;
 * FPS 60Hz     / nova_aim.c          . */
#define __NI_MOBA_HZ        165
#define __NI_MOBA_PERIOD_US (1000000 / __NI_MOBA_HZ)
static struct work_struct __ni_moba_work;
static struct hrtimer __ni_moba_timer;

static DEFINE_SPINLOCK(__ni_moba_lk);
static int __ni_moba_tx, __ni_moba_ty;      /*          */
static int __ni_moba_major, __ni_moba_minor, __ni_moba_ori;
static int __ni_moba_down;                  /* 1 =           */

/*   :      (sx,sy)              (ex,ey) */
void __ni_moba_press(int sx, int sy, int ex, int ey)
{
    unsigned long fl;
    spin_lock_irqsave(&__ni_moba_lk, fl);
    if (__ni_moba_down) { spin_unlock_irqrestore(&__ni_moba_lk, fl); return; }
    __ni_moba_major = __ni_rand(7, 13);
    __ni_moba_minor = __ni_moba_major * 3 / 5;
    __ni_moba_ori   = __ni_rand(-90, 90);
    __ni_moba_tx = sx; __ni_moba_ty = sy;
    __ni_moba_down = 1;
    /*      165Hz      (hrtimer_start   atomic/filter      ) */
    if (__ni_moba_timer.function)
        hrtimer_start(&__ni_moba_timer, ns_to_ktime((u64)__NI_MOBA_PERIOD_US * NSEC_PER_USEC),
                      HRTIMER_MODE_REL);
    __ni_down(sx, sy, __ni_rand(30, 45),
              __ni_moba_major, __ni_moba_minor, __ni_moba_ori);
    /*           (   ,   sleep) */
    __ni_move(ex, ey, __ni_rand(45, 65),
              __ni_moba_major, __ni_moba_minor, __ni_moba_ori);
    __ni_moba_tx = ex; __ni_moba_ty = ey;
    spin_unlock_irqrestore(&__ni_moba_lk, fl);
}
/*   :       ,              */
void __ni_moba_release(void)
{
    unsigned long fl;
    int was_down;
    spin_lock_irqsave(&__ni_moba_lk, fl);
    was_down = __ni_moba_down;
    if (was_down) {
        __ni_up(__ni_moba_tx, __ni_moba_ty);
        __ni_moba_down = 0;
    }
    spin_unlock_irqrestore(&__ni_moba_lk, fl);
    /* hrtimer_cancel                  spinlock     */
    if (was_down)
        hrtimer_cancel(&__ni_moba_timer);   /*      165Hz   ,     */
    __na_moba_unlock();
}
/*      :                               
 *               (   ,     __ni_moba_release   ). */
void __ni_moba_select(int slot, int vx, int vy)
{
    unsigned long fl;
    int tx, ty;

    if (!__na_moba_select_slot(slot))
        return;
    if (!__na_moba_track(&tx, &ty)) {
        tx = vx; ty = vy;
    }
    spin_lock_irqsave(&__ni_moba_lk, fl);
    if (__ni_moba_down) {
        __ni_move(tx, ty, __ni_rand(42, 68),
                  __ni_moba_major, __ni_moba_minor, __ni_moba_ori);
        __ni_moba_tx = tx; __ni_moba_ty = ty;
    }
    spin_unlock_irqrestore(&__ni_moba_lk, fl);
}
/* 60Hz     :         /              */
static void __ni_moba_tick(void)
{
    int tx, ty;
    unsigned long fl;

    if (!READ_ONCE(__ni_moba_down))
        return;
    if (!__na_moba_track(&tx, &ty))
        return;
    spin_lock_irqsave(&__ni_moba_lk, fl);
    if (__ni_moba_down && (__ni_moba_tx != tx || __ni_moba_ty != ty)) {
        /*       ,    1px      +      */
        int nx = __ni_moba_tx + (tx - __ni_moba_tx) / 2
                 + __ni_rand(-__NI_HUMAN_JITTER, __NI_HUMAN_JITTER);
        int ny = __ni_moba_ty + (ty - __ni_moba_ty) / 2
                 + __ni_rand(-__NI_HUMAN_JITTER, __NI_HUMAN_JITTER);
        __ni_move(nx, ny, __ni_rand(42, 68),
                  __ni_moba_major, __ni_moba_minor, __ni_moba_ori);
        __ni_moba_tx = nx; __ni_moba_ty = ny;
    }
    spin_unlock_irqrestore(&__ni_moba_lk, fl);
}

/* MOBA 165Hz      (workqueue      , input_report   ) */
static void __ni_moba_work_fn(struct work_struct *w)
{
    (void)w;
    __ni_moba_tick();   /* MOBA     165Hz          */
}
static enum hrtimer_restart __ni_moba_timer_fn(struct hrtimer *t)
{
    schedule_work(&__ni_moba_work);
    hrtimer_forward_now(t, ns_to_ktime((u64)__NI_MOBA_PERIOD_US * NSEC_PER_USEC));
    return HRTIMER_RESTART;
}

/* ----         :           ----
 *   nova_draw.c            (   __na_is_shotgun()     ),
 *             fb    (x,y)       hold_ms (20..200).
 * filter       sleep,         schedule_work;        
 *    -> msleep(hold) ->   ,      __ni_dev   __ni_lk,        . */
static struct work_struct __ni_qs_work;
static int __ni_qs_x, __ni_qs_y, __ni_qs_hold;

void __ni_qscope_tap(int x, int y, int hold_ms)
{
    if (x < 0 || y < 0 || !__ni_dev)
        return;
    if (hold_ms < 20) hold_ms = 20;
    if (hold_ms > 200) hold_ms = 200;
    WRITE_ONCE(__ni_qs_x, x);
    WRITE_ONCE(__ni_qs_y, y);
    WRITE_ONCE(__ni_qs_hold, hold_ms);
    schedule_work(&__ni_qs_work);
}

static void __ni_qs_work_fn(struct work_struct *w)
{
    int x = READ_ONCE(__ni_qs_x), y = READ_ONCE(__ni_qs_y);
    int hold = READ_ONCE(__ni_qs_hold);
    int major, minor, ori;

    (void)w;
    if (!__ni_dev || x < 0 || y < 0)
        return;
    major = __ni_rand(7, 13);
    minor = major * 3 / 5;
    ori   = __ni_rand(-90, 90);
    mutex_lock(&__ni_lk);
    __ni_down(x, y, __ni_rand(30, 45), major, minor, ori);
    msleep(hold);
    __ni_up(x, y);
    mutex_unlock(&__ni_lk);
}

/* FPS     60Hz -> workqueue(     ,input_report      ) */
static struct work_struct __ni_work;
static struct hrtimer __ni_timer;

static void __ni_work_fn(struct work_struct *w)
{
    (void)w;
    __ni_tick();        /* FPS     (60Hz) */
}

static enum hrtimer_restart __ni_timer_fn(struct hrtimer *t)
{
    (void)t;
    schedule_work(&__ni_work);
    hrtimer_forward_now(t, ms_to_ktime(1000 / 60));
    return HRTIMER_RESTART;
}

static int __init __ni_init(void)
{
    int ret;

    __ni_dev = input_allocate_device();
    if (!__ni_dev)
        return -ENOMEM;
    __ni_dev->name = __NI_TOUCH_NAME;
    __ni_dev->phys = __NI_PHYS;
    __ni_dev->id.bustype = BUS_I2C;
    __ni_dev->id.vendor  = __NI_VENDOR;
    __ni_dev->id.product = __NI_PRODUCT;
    __ni_dev->id.version = __NI_VERSION;

    set_bit(EV_ABS, __ni_dev->evbit);
    set_bit(EV_KEY, __ni_dev->evbit);
    set_bit(EV_SYN, __ni_dev->evbit);
    set_bit(BTN_TOUCH, __ni_dev->keybit);
    set_bit(INPUT_PROP_DIRECT, __ni_dev->propbit);

    input_set_abs_params(__ni_dev, ABS_MT_SLOT, 0, 1, 0, 0);
    input_set_abs_params(__ni_dev, ABS_MT_TRACKING_ID, 0, 65535, 0, 0);
    input_set_abs_params(__ni_dev, ABS_MT_POSITION_X, 0, __ni_screen_w, 0, 0);
    input_set_abs_params(__ni_dev, ABS_MT_POSITION_Y, 0, __ni_screen_h, 0, 0);
    input_set_abs_params(__ni_dev, ABS_MT_PRESSURE, 0, 255, 0, 0);
    input_set_abs_params(__ni_dev, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
    input_set_abs_params(__ni_dev, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);
    input_set_abs_params(__ni_dev, ABS_MT_ORIENTATION, -90, 90, 0, 0);
    input_set_abs_params(__ni_dev, ABS_X, 0, __ni_screen_w, 0, 0);
    input_set_abs_params(__ni_dev, ABS_Y, 0, __ni_screen_h, 0, 0);
    input_mt_init_slots(__ni_dev, 1, INPUT_MT_DIRECT);

    ret = input_register_device(__ni_dev);
    if (ret) { input_free_device(__ni_dev); __ni_dev = NULL; return ret; }
    INIT_WORK(&__ni_qs_work, __ni_qs_work_fn);
    INIT_WORK(&__ni_work, __ni_work_fn);
    hrtimer_init(&__ni_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    __ni_timer.function = __ni_timer_fn;
    hrtimer_start(&__ni_timer, ms_to_ktime(1000 / 60), HRTIMER_MODE_REL);
    INIT_WORK(&__ni_moba_work, __ni_moba_work_fn);
    hrtimer_init(&__ni_moba_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    __ni_moba_timer.function = __ni_moba_timer_fn;   /*     ,      */
    return 0;
}
late_initcall(__ni_init);
