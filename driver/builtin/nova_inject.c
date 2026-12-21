/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_inject.c - ZERO-MEMORY in-kernel INPUT executor (view turn + fire).
 *
 * 爸爸红线（2026-12-20）：所有功能走内核层 + 零内存。
 *   本驱动是三大功能的执行端闭环：
 *     自瞄: nova_aim.c (内核读内存拿坐标) -> __na_rate_x/y/z (Q16 角速度)
 *     开火: 本驱动读角速度转触摸滑动转视角 + 在开火键坐标 tap
 *   角速度来源(nova_aim 读内存)发生在内核态，目标用户态可见面无痕；
 *   本驱动自身零 ptrace / 零 fd / 零注入用户进程。
 *
 * 执行通道 = 内核虚拟触摸设备（input_report_abs/key + input_sync），走完整
 * InputReader -> InputDispatcher -> MotionEvent 链，游戏进程侧零 hook / 零
 * GOT 改动 / 零额外线程。依据 android-cheat-kb core/06 §3/§5：
 *   - 设备名/vendor/product 伪装真实触控 IC（编译期宏）
 *   - INPUT_PROP_DIRECT + ABS_MT_* 协议 B slot
 *   - PRESSURE/TOUCH_MAJOR 随机化，杜绝恒定值（core/06 §5 检测面）
 *   - 事件间隔抖动，杜绝规整频率
 *
 * 运行逻辑（60Hz，进程上下文 workqueue）：
 *   1) __na_gr(&rx,&ry,&rz) 读 nova_aim 的 Q16 角速度快照
 *   2) 角速度 -> 本帧触点位移 dx/dy（Q16 -> 像素整数，纯整数）
 *   3) 若 fire 使能（__na_gf），在开火键坐标注入一次 tap
 *   视角转动走"拖动"：按下 -> 按角速度分步 move -> 抬起。
 *
 * 软浮点约束：arm64 GKI -mgeneral-regs-only。本文件所有角速度/坐标均为
 * 整数（Q16 s32），除 struct 字段声明（纯内存布局）外无任何浮点运算。
 *
 * 隐蔽：built-in only（无 MODULE_*/module_exit，late_initcall），全局 static
 * +代号（__ni_*），零 pr_* 日志。
 *
 * 角速度来源：nova_aim.c 的 __na_gr()（内核 extern，非 EXPORT_SYMBOL）；闭环全程
 * 无 nova/cheat 语义符号进 /proc/kallsyms。
 *
 * API 核对（torvalds/linux v6.12）：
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

/* 深度伪装: 所有标识编译期可配置, 真机 getevent -p 校准后填入与真实触控IC
 * 完全一致的参数(name/vendor/product/version/phys), 使这个虚拟节点在设备指纹
 * 白名单核对时与真实触控节点同构。零 hook 前提下无法消除"多一个输入设备"这一
 * 物理事实, 只能靠指纹对齐把检测面降到最低(彻底消除需 hook 真实触控设备, 违反
 * 爸爸的零 hook 红线, 不做)。 */
#ifndef __NI_TOUCH_NAME
#define __NI_TOUCH_NAME   "ft5x06"    /* 伪装真实触控 IC 名 */
#endif
#ifndef __NI_VENDOR
#define __NI_VENDOR       0x04f3      /* ELAN */
#endif
#ifndef __NI_PRODUCT
#define __NI_PRODUCT      0x0001
#endif
#ifndef __NI_VERSION
#define __NI_VERSION      0x0100
#endif
#ifndef __NI_PHYS
#define __NI_PHYS         "touchscreen/input0"
#endif

/* ---- 模拟人手（humanized touch）参数 ----
 * 反作弊的"触摸轨迹分析"抓的是机器特征：均匀位移、恒定压力、规整采样、
 * 精确落点、正圆触点。真人手指滑动恰恰相反。下列宏把一次转视角拆成
 * 多步并注入真人物理特征，全部编译期可调。 */
#ifndef __NI_HUMAN_STEPS
#define __NI_HUMAN_STEPS   6      /* 一次拖动拆几步（真人 6~12） */
#endif
#ifndef __NI_HUMAN_STEP_US
#define __NI_HUMAN_STEP_US 900    /* 每步基准间隔(us), 再叠随机抖动 */
#endif
#ifndef __NI_HUMAN_JITTER
#define __NI_HUMAN_JITTER  1      /* 每步坐标微抖 ±px（真人手指震颤） */
#endif
#ifndef __NI_HUMAN_ORIGIN
#define __NI_HUMAN_ORIGIN  5      /* 落点偏离屏幕中心 ±px（真人不会精确正中） */
#endif

/* 开火键屏幕坐标（真机按游戏 HUD 布局校准；默认右下开火区） */
static int __ni_fire_x = 2200;
static int __ni_fire_y = 1200;

static struct input_dev *__ni_dev;
static DEFINE_MUTEX(__ni_lk);
static int __ni_tracking = 1;
static int __ni_screen_w = 2560;
static int __ni_screen_h = 1440;

/* nova_aim.c 提供的角速度快照（Q16 rad/s）与开火状态 */
extern void __na_gr(s32 *x, s32 *y, s32 *z);
extern u32  __na_gf(void);

/* 随机化（反检测） */
static inline int __ni_rand(int lo, int hi)
{
    return lo + (int)(get_random_u32() % (unsigned)(hi - lo + 1));
}

/* ---- 协议 B 原子事件（真人手指特征版）----
 * 真人触点不是正圆 + 恒定压力，而是扁椭圆(major/minor) + 朝向(orientation)
 * + 压力随按压相位渐变。这些轴一起上报，轨迹在 InputReader 看来就是真手指。 */
static void __ni_emit(int x, int y, int p, int m, int mnr, int ori, int track, int down)
{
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
    input_report_abs(__ni_dev, ABS_MT_SLOT, 0);
    input_report_abs(__ni_dev, ABS_MT_POSITION_X, x);
    input_report_abs(__ni_dev, ABS_MT_POSITION_Y, y);
    input_report_abs(__ni_dev, ABS_MT_TRACKING_ID, -1);
    input_report_key(__ni_dev, BTN_TOUCH, 0);
    input_sync(__ni_dev);
}

/* Q16 缓入缓出: ease(t)=t*t*(3-2t), t∈[0,65536] */
static int __ni_ease(u32 t_q16)
{
    s64 t = t_q16;
    s64 e = (t * t) / 65536;              /* t^2 in Q16 */
    e = (e * (196608 - 2 * t)) / 65536;   /* * (3 - 2t) in Q16 */
    return (int)(e / 65536);
}

/* 真人手指拖动: 拆多步 + 缓入缓出 + 微抖 + 压力钟形渐入渐出 + 随机步间隔。
 * 全部整数，运行于 workqueue 进程上下文（可安全 usleep_range）。 */
static void __ni_human_drag(int dx, int dy)
{
    int steps = __NI_HUMAN_STEPS;
    int sx, sy, ex, ey, step, ori;
    int major, minor;

    /* 落点偏离正中几像素（真人不会精确按屏幕中心） */
    sx = __ni_screen_w / 2 + __ni_rand(-__NI_HUMAN_ORIGIN, __NI_HUMAN_ORIGIN);
    sy = __ni_screen_h / 2 + __ni_rand(-__NI_HUMAN_ORIGIN, __NI_HUMAN_ORIGIN);
    ex = sx + dx;
    ey = sy + dy;

    /* 触点形状：扁椭圆 + 朝向（一按一变，真人手指落点角度不同） */
    major = __ni_rand(7, 13);
    minor = major * 3 / 5;                /* minor ≈ 0.6*major */
    ori   = __ni_rand(-90, 90);           /* orientation */

    __ni_down(sx, sy, __ni_rand(30, 45), major, minor, ori);

    for (step = 1; step <= steps; step++) {
        u32 t = (u32)(step * 65536 / steps);  /* t in Q16 */
        int eq = __ni_ease(t);                 /* 0..65536 ease 权重 */
        int cxp = sx + (int)(((s64)dx * eq) / 65536);
        int cyp = sy + (int)(((s64)dy * eq) / 65536);
        int pbell;                             /* 压力钟形: 中段高两端低 */
        int p;

        cxp += __ni_rand(-__NI_HUMAN_JITTER, __NI_HUMAN_JITTER);
        cyp += __ni_rand(-__NI_HUMAN_JITTER, __NI_HUMAN_JITTER);

        /* 4*t*(1-t) Q16 → 钟形 0..65536 */
        pbell = (int)(((s64)4 * t * (65536 - t)) / 65536 / 65536);
        p = 40 + (int)(((s64)35 * pbell) / 65536) + __ni_rand(-3, 3);
        if (p < 20) p = 20;
        if (p > 255) p = 255;

        __ni_move(cxp, cyp, p, major, minor, ori);
        usleep_range(__NI_HUMAN_STEP_US, __NI_HUMAN_STEP_US + __ni_rand(150, 700));
    }

    __ni_up(ex, ey);
}

/* Q16 角速度 -> 像素位移：灵敏度 Q16 (像素/弧度)，真机校准 */
#define __NI_SENS_Q   65536   /* 1.0: 1 rad -> 1 px（占位，待实测调大） */
static int __ni_rate_to_px(s32 rate_q)
{
    /* rate(Q16 rad/s) * sens(Q16 px/rad) / 60(Hz) / 65536(Q16) -> px */
    s64 v = (s64)rate_q * (s64)__NI_SENS_Q;
    v = v / 60 / 65536;
    if (v > 60) v = 60;
    if (v < -60) v = -60;
    return (int)v;
}

/* 60Hz 执行 tick：角速度转视角（真人拖动）。
 * 开火由爸爸手动点真屏幕，走真人真触控，本驱动绝不 tap 开火键 —— 既守住
 * 零 hook 红线，又蹭上真人开火节奏的隐蔽加成。 */
static void __ni_tick(void)
{
    s32 rx = 0, ry = 0, rz = 0;
    int dx, dy;

    if (!__ni_dev)
        return;
    __na_gr(&rx, &ry, &rz);
    dx = __ni_rate_to_px(rx);
    dy = __ni_rate_to_px(ry);

    if (!dx && !dy)
        return;

    mutex_lock(&__ni_lk);
    __ni_human_drag(dx, dy);
    mutex_unlock(&__ni_lk);
}

/* hrtimer -> workqueue（进程上下文，input_report 可安全调用） */
static struct work_struct __ni_work;
static struct hrtimer __ni_timer;

static void __ni_work_fn(struct work_struct *w)
{
    (void)w;
    __ni_tick();
}

static enum hrtimer_restart __ni_timer_fn(struct hrtimer *t)
{
    (void)t;
    schedule_work(&__ni_work);
    hrtimer_forward_now(t, ms_to_ktime(1000 / 60));
    return HRTIMER_RESTART;
}

/* ---- 控制 ioctl（/dev/nova_inject，真机配置开火坐标/屏幕） ---- */
#define __NI_MAGIC       'I'
#define __NI_SET_SCREEN  _IOW(__NI_MAGIC, 1, struct __ni_screen)
#define __NI_SET_FIREXY  _IOW(__NI_MAGIC, 2, struct __ni_xy)
#define __NI_ENABLE      _IOW(__NI_MAGIC, 3, int)

struct __ni_screen { int w, h; };
struct __ni_xy { int x, y; };
static int __ni_en;

static long __ni_ctl(struct file *f, unsigned int cmd, unsigned long arg)
{
    int v;
    (void)f;
    switch (cmd) {
    case __NI_SET_SCREEN: {
        struct __ni_screen s;
        if (copy_from_user(&s, (void __user *)arg, sizeof(s))) return -EFAULT;
        if (s.w <= 0 || s.h <= 0) return -EINVAL;
        mutex_lock(&__ni_lk);
        __ni_screen_w = s.w; __ni_screen_h = s.h;
        input_set_abs_params(__ni_dev, ABS_MT_POSITION_X, 0, s.w, 0, 0);
        input_set_abs_params(__ni_dev, ABS_MT_POSITION_Y, 0, s.h, 0, 0);
        input_set_abs_params(__ni_dev, ABS_X, 0, s.w, 0, 0);
        input_set_abs_params(__ni_dev, ABS_Y, 0, s.h, 0, 0);
        mutex_unlock(&__ni_lk);
        break;
    }
    case __NI_SET_FIREXY: {
        struct __ni_xy xy;
        if (copy_from_user(&xy, (void __user *)arg, sizeof(xy))) return -EFAULT;
        __ni_fire_x = xy.x; __ni_fire_y = xy.y;
        break;
    }
    case __NI_ENABLE:
        if (copy_from_user(&v, (void __user *)arg, sizeof(v))) return -EFAULT;
        __ni_en = v;
        break;
    default:
        return -ENOTTY;
    }
    return 0;
}

static int __ni_op(struct inode *i, struct file *f) { (void)i; (void)f; return 0; }
static int __ni_rl(struct inode *i, struct file *f) { (void)i; (void)f; return 0; }
static const struct file_operations __ni_fops = {
    .open           = __ni_op,
    .release        = __ni_rl,
    .unlocked_ioctl = __ni_ctl,
    .compat_ioctl   = __ni_ctl,
};
static struct miscdevice __ni_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name  = "ktouch0",   /* 代号化，真机调试用；无 nova/inject 语义 */
    .fops  = &__ni_fops,
    .mode  = 0666,
};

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
    ret = misc_register(&__ni_misc);
    if (ret) {
        input_unregister_device(__ni_dev);
        __ni_dev = NULL;
        return ret;
    }

    INIT_WORK(&__ni_work, __ni_work_fn);
    hrtimer_init(&__ni_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    __ni_timer.function = __ni_timer_fn;
    hrtimer_start(&__ni_timer, ms_to_ktime(1000 / 60), HRTIMER_MODE_REL);
    return 0;
}
late_initcall(__ni_init);
