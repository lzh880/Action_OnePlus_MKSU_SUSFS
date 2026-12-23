/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_inject_gyro.c - 陀螺仪角速度注入【消费端骨架】(零用户态痕迹)
 *
 * 爸爸铁律 (2026-12-19): 后续功能全走内核态/驱动, 不希望看见一点被检测的风险。
 * 用户态 hook sensorservice/HAL .so 作废; 落点必须在内核或硬件数据源。
 *
 * 本文件是【消费端骨架】 —— 生产端已在 nova_aim.c 完成:
 *   nova_aim.c: 读内存拿坐标 -> Humanizer -> __na_rate_x/y/z (Q16 rad/s 快照)
 *               __na_gr(s32*x,s32*y,s32*z) 内核导出读取快照
 *   本驱动:     60Hz 读 __na_gr() -> 写厂商 fake 注入节点, 把角速度叠加进陀螺仪数据流
 *
 * 全链路内核闭环, 游戏进程侧: 零注入 / 零 hook / 零 maps 变化 / 零 GOT / 零额外线程。
 *
 * ★ 唯一落点 = 厂商 fake 注入节点 (零 hook, 零 kprobe, 零 ftrace):
 *   写 /sys/class/sensors/*/fake_* 或 /dev/iio:deviceN 之类节点。检测面为零,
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
 * 隐蔽: built-in only (无 MODULE_*/module_exit, late_initcall), 全局 static + 代号
 * (__nig_*), 零 pr_* 日志。软浮点约束: arm64 -mgeneral-regs-only, 全整数 Q16。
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

/* ---- 厂商 fake 注入节点路径 (真机占位, 留空=本驱动 no-op) ----
 * 探测命令: adb shell su -c 'ls -l /sys/class/sensors/ /dev/*sensor* /dev/iio*'
 * 找到可写且被 sensorservice 消费的节点后, 把完整路径填进来。留空则本驱动安全
 * no-op, 绝不瞎写不存在的节点 —— 这是"真机定的部分"留白。 */
#ifndef __NIG_FAKE_NODE
#define __NIG_FAKE_NODE ""
#endif

/* ---- 注入参数 ----
 *   __NIG_MAX_Q : 角速度限幅 (Q16 rad/s), 对齐真机 lsm6dsv maxRange
 *   __NIG_SCALE : Q16 快照 -> 节点写入单位 的换算 (占位 1.0)
 *   __NIG_HZ    : 注入 tick 频率, 对齐游戏注册的传感器采样率 */
#ifndef __NIG_MAX_Q
/* 真机实测 2026-12-23 (dumpsys sensorservice --proto): maxRange=34.906036 rad/s */
#define __NIG_MAX_Q 2287602   /* 34.906036 rad/s in Q16 */
#endif
#ifndef __NIG_SCALE_Q
#define __NIG_SCALE_Q 65536   /* 1.0, 真机按量程/单位校准 */
#endif
#ifndef __NIG_HZ
/* 真机实测 2026-12-22 (一加Ace6T / lsm6dsv / dumpsys sensorservice):
 * 系统 gyro-rate=200Hz; 游戏包 gv3.e 以 samplingPeriod=5000us(200Hz) 注册
 * lsm6dsv gyro(handle=0x29,type=4 校准 / 0xa1 type=16 未校准)。注入 tick 对齐 200Hz。*/
#define __NIG_HZ 200
#endif

/* 生产端快照读取 (nova_aim.c 内核导出, 代号化无 cheat 语义). weak 容错: aim
 * 未编入时链接仍通过, 三轴恒 0 -> 本驱动全程 no-op。 */
extern void __na_gr(s32 *x, s32 *y, s32 *z) __attribute__((weak));

static s32 __nig_clamp(s32 v)
{
    if (v > __NIG_MAX_Q)  v = __NIG_MAX_Q;
    if (v < -__NIG_MAX_Q) v = -__NIG_MAX_Q;
    return v;
}

/* Q16 快照 -> 节点写入整数 (占位换算, 真机按量程/单位改). 全整数无 FP。 */
static s32 __nig_scale(s32 rate_q)
{
    return (s32)(((s64)rate_q * (s64)__NIG_SCALE_Q) >> 16);
}

/* ==================================================================== */
/* 唯一落点: 厂商 fake 注入节点 (零 hook / 零 kprobe / 零 ftrace)            */
/* ==================================================================== */
/*
 * 落点细节留真机: 拿到节点后, 用 filp_open(__NIG_FAKE_NODE) + kernel_write
 * 把 {x,y,z} 按厂商约定的格式写进去。不同厂商格式差异极大 (有的写 ASCII
 * "x y z", 有的写二进制 sensors_event_t), 硬编=瞎猜, 故此处只留接口骨架。
 * 当前 __NIG_FAKE_NODE 为空 -> 明确 no-op, 不触碰任何节点。
 */
static void __nig_backend_emit(s32 x, s32 y, s32 z)
{
    if (!__NIG_FAKE_NODE[0])
        return;                       /* 真机节点未填: 安全 no-op */
    /* TODO(真机): filp_open + kernel_write 按厂商格式写 x/y/z。
     * 关闭时三轴为 0 -> 不写 -> 逐字节透传。 */
}

/* ==================================================================== */
/* 60Hz 消费 tick: 读快照 -> 限幅/换算 -> 下发后端                          */
/* ==================================================================== */
static void __nig_tick(void)
{
    s32 rx = 0, ry = 0, rz = 0;
    s32 x, y, z;

    if (__na_gr)
        __na_gr(&rx, &ry, &rz);

    /* 三轴全 0 (瞄准关闭/未命中) -> 完全不触碰传感器, 逐字节透传硬指标 */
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
