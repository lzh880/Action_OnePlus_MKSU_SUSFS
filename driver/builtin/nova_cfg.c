/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_cfg.c - 统一配置中心 (纯内核实现).
 *
 * 启动 late_initcall 自动读取 /data/local/tmp/nova_cfg.bin (CRC32 校验),
 * 每次菜单改动 __ncfg_mark_dirty() 排入 150ms 延迟工作队列写回磁盘 -> 自动保存;
 * nova_aim.c 自动发现游戏进程时配置已就绪, 并调用 __ncfg_auto_init() 同步
 * 自瞄/压枪/绘制开关 -> 开游戏自动读取配置 + 自动初始化.
 *
 * 文件仅存放本模块自己的整数配置, 绝不读写游戏进程内存.
 * 零日志 (无 pr_*)、无 MODULE_*、仅 late_initcall.
 */
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/compiler.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <linux/delay.h>
#include <linux/slab.h>

#include "nova_cfg.h"
#include "nova_loot.h"
#include "nova_loot_catalog.h"

/* 10 色板: 可见红 / 掩体绿 / 背敌黄 / 青 / 粉 / 橙 / 蓝 / 白 / 紫 / 亮绿 */
const u32 __ncfg_palette[NOVA_PALETTE_N] = {
    0xffff2020u, 0xff00e000u, 0xffffe000u, 0xff00e5ffu, 0xffff40c0u,
    0xffff9020u, 0xff4080ffu, 0xffffffffu, 0xffc040ffu, 0xff80ff40u,
};

/* att_mask/ammo_mask 是持久化的 u32 位图, 必须用 32 位位运算访问;
 * 内核 test_bit/set_bit/change_bit 在 arm64 按 unsigned long* 解引用,
 * 既触发 -Wincompatible-pointer-types 也会越界访问 8 字节. */
#define __NC_BIT_T(arr, n)  (((arr)[(n) >> 5] >> ((n) & 31)) & 1u)
#define __NC_BIT_F(arr, n)  ((arr)[(n) >> 5] ^= (1u << ((n) & 31)))
#define __NC_BIT_S(arr, n)  ((arr)[(n) >> 5] |= (1u << ((n) & 31)))

static struct nova_cfg_store __ncfg_s;
static struct delayed_work __ncfg_dw;
static u32 __ncfg_dirty;

/* ---- CRC32 (bitwise, 无查表 .rodata 依赖) ---- */
static u32 __ncfg_crc(const void *p, u32 len)
{
    const u8 *b = (const u8 *)p;
    u32 c = 0xffffffffu, i;
    while (len--) {
        c ^= *b++;
        for (i = 0; i < 8; i++)
            c = (c >> 1) ^ ((c & 1u) ? 0xedb88320u : 0u);
    }
    return ~c;
}

static void __ncfg_defaults_locked(void)
{
    memset(&__ncfg_s, 0, sizeof(__ncfg_s));
    __ncfg_s.magic   = NOVA_CFG_MAGIC;
    __ncfg_s.version = NOVA_CFG_VERSION;
    __ncfg_s.cfg[__NC_S1] = 1;
    __ncfg_s.cfg[__NC_S2] = 1;
    __ncfg_s.cfg[__NC_S3] = 1;
    __ncfg_s.cfg[__NC_S4] = 1;
    __ncfg_s.cfg[__NC_AVTR] = 1;
    __ncfg_s.cfg[__NC_SHARE2] = 0;
    __ncfg_s.cfg[__NC_SHRNG] = 100;
    __ncfg_s.cfg[__NC_SHSRC] = 0;
    __ncfg_s.cfg[__NC_ASAVE] = 1;
    __ncfg_s.cfg[__NC_AINIT] = 1;
    __ncfg_s.cfg[__NC_VCOL] = 0;   /* 红 */
    __ncfg_s.cfg[__NC_CCOL] = 1;   /* 绿 */
    __ncfg_s.cfg[__NC_BCOL] = 2;   /* 黄 */
    __ncfg_s.cfg[__NC_LCOL] = 2;   /* 黄 */
    __ncfg_s.cfg[__NC_BKSZ] = 2;
    __ncfg_s.cfg[__NC_BKDS] = 150;
    __ncfg_s.cfg[__NC_TXTZ] = 1;
    __ncfg_s.cfg[__NC_LSTD] = 150;
    __ncfg_s.cfg[__NC_QSD] = 45;    /* 喷子闪镜默认按住 45ms */
    __ncfg_s.cfg[__NC_QSX] = 0;     /* 0 = 尚未校准开镜键坐标 */
    __ncfg_s.cfg[__NC_QSY] = 0;
    __ncfg_s.cfg[__NC_QFX] = 0;     /* 0 = 尚未校准开火键坐标 */
    __ncfg_s.cfg[__NC_QFY] = 0;
    __ncfg_s.cfg[__NC_QSV] = 1;     /* 触摸区域可视化默认开 */
    /* 灵动岛 + 投掷物预测默认值 (v2) */
    __ncfg_s.cfg[__NC_ISLAND] = 1;  /* 灵动岛默认开 */
    __ncfg_s.cfg[__NC_ISCOL]  = 3;  /* 青色胶囊 */
    __ncfg_s.cfg[__NC_THROW]  = 1;  /* 手雷预测默认开 */
    __ncfg_s.cfg[__NC_GRNR]   = 700;   /* 7.0m Q16 */
    __ncfg_s.cfg[__NC_THRN]   = 24;    /* 24 采样点 */
    __ncfg_s.cfg[__NC_SMOKE]  = 1;
    __ncfg_s.cfg[__NC_SMR]    = 1500;  /* 15.0m Q16 */
    __ncfg_s.cfg[__NC_SMT]    = 20;    /* 20s */
    __ncfg_s.cfg[__NC_FIRE]   = 1;
    __ncfg_s.cfg[__NC_FIR]    = 600;   /* 6.0m Q16 */
    __ncfg_s.cfg[__NC_FIT]    = 10;    /* 10s */
    __ncfg_s.cfg[__NC_THERM]  = 1;
    __ncfg_s.cfg[__NC_ALUR]   = 800;   /* 8.0m Q16 */
    __ncfg_s.cfg[__NC_ALUT]   = 15;    /* 15s */
    __ncfg_s.cfg[__NC_THD]    = 120;   /* 120m */
    __ncfg_s.cfg[__NC_THRCOL] = 0;    /* 手雷/轨迹: 红 */
    __ncfg_s.cfg[__NC_SMKCOL] = 7;    /* 烟雾: 白 */
    __ncfg_s.cfg[__NC_FIRCOL] = 5;    /* 燃烧瓶: 橙 */
    __ncfg_s.cfg[__NC_ALUCOL] = 4;    /* 铝热弹: 粉 */
    __ncfg_s.cfg[__NC_THSRC]  = 0;    /* 默认真实只读快照 */
    __ncfg_s.cfg[__NC_THANG]  = 2000; /* 20.0 m/s Q16 */
    __ncfg_s.cfg[__NC_THP]    = 3000; /* 30.0 deg Q16 */
    __ncfg_s.cfg[__NC_THS]    = 200;  /* 2.0 s Q16 */
    /* v3 默认: 陀螺仪辅助/自适应/自动识别枪械/软锁/倒地不锁/预览/载具/安全区 */
    __ncfg_s.cfg[__NC_GYRO]      = 0;  /* 陀螺仪辅助微调默认关 (须真机校准) */
    __ncfg_s.cfg[__NC_GYRO_GAIN] = 40; /* 辅助强度 0..100 */
    __ncfg_s.cfg[__NC_GYRO_ADAPT]= 1;  /* 自适应增益默认开 */
    __ncfg_s.cfg[__NC_AWEAPON]   = 1;  /* 自动识别枪械+配件选稳压枪曲线 */
    __ncfg_s.cfg[__NC_SOFTLK]    = 0;  /* 0 = 软锁 */
    __ncfg_s.cfg[__NC_NODN]      = 1;  /* 倒地不锁默认开 */
    __ncfg_s.cfg[__NC_BPREV]     = 1;  /* 盒子/空投物资远程预览默认开 */
    __ncfg_s.cfg[__NC_AOPEN]     = 1;  /* 空投打开状态默认开 */
    __ncfg_s.cfg[__NC_GCROSS]    = 1;  /* 超体金叉状态默认开 */
    __ncfg_s.cfg[__NC_VEH]       = 1;  /* 载具绘制默认开 */
    __ncfg_s.cfg[__NC_ZONE]      = 1;  /* 安全区预测默认开 */
    __ncfg_s.cfg[__NC_VISR]      = 1;  /* 出掩体红增强+顶部射线默认开 */
    /* v4 默认: 珍贵物资竖列表 (位置/尺寸 0 = 用屏幕自适应默认) */
    __ncfg_s.cfg[__NC_RLIST]     = 1;  /* 竖列表默认开 */
    __ncfg_s.cfg[__NC_RLIST_FX]  = 0;  /* 默认未固定, 可拖动/缩放 */
    __ncfg_s.cfg[__NC_RLIST_X]   = 0;
    __ncfg_s.cfg[__NC_RLIST_Y]   = 0;
    __ncfg_s.cfg[__NC_RLIST_W]   = 0;
    __ncfg_s.cfg[__NC_RLIST_H]   = 0;
    __ncfg_s.cfg[__NC_RLIST_BG]  = 45; /* 背景深度 45% */
    __ncfg_s.cfg[__NC_RLIST_MK]  = 1;  /* 屏幕标注名称+距离默认开 */
    __ncfg_s.cfg[__NC_RLIST_DIST]= 0;  /* 距离上限 0=不限 */
    __ncfg_s.cfg[__NC_RLIST_DBG] = 0;  /* 距离调试默认关 */
    /* v5 默认: 敌人掐投掷物预警 */
    __ncfg_s.cfg[__NC_PINWARN]   = 1;  /* 预警总开关默认开 */
    __ncfg_s.cfg[__NC_PINTXT]    = 1;  /* 动作+种类文字+倒计时默认开 */
    __ncfg_s.cfg[__NC_PINDIST]   = 80; /* 预警距离 80 米 (0=不限) */
    __ncfg_s.cfg[__NC_PINC]      = 0;  /* 默认红 */
    __ncfg_s.cfg[__NC_PINCDBG]   = 0;  /* 调试默认关 */
    __ncfg_s.cfg[__NC_HSML] = 50;
    __ncfg_s.cfg[__NC_HSPD] = 50;
    __ncfg_s.cfg[__NC_HRNG] = 50;
    __ncfg_s.cfg[__NC_HDST] = 100;
    __ncfg_s.cfg[__NC_SSML] = 70;
    __ncfg_s.cfg[__NC_SSPD] = 70;
    __ncfg_s.cfg[__NC_SRNG] = 70;
    __ncfg_s.cfg[__NC_SDST] = 300;
    __ncfg_s.color_visible = __ncfg_palette[0];
    __ncfg_s.color_cover   = __ncfg_palette[1];
    __ncfg_s.color_back    = __ncfg_palette[2];
    __ncfg_s.color_loot    = __ncfg_palette[2];
    __ncfg_s.aim[0].ease_k   = 786432;  /* 0.75 Q16 */
    __ncfg_s.aim[0].max_step = 786432;  /* 12 deg Q16 */
    __ncfg_s.aim[0].hit_lo   = 26214;   /* 0.40 Q16 */
    __ncfg_s.aim[0].react_ms = 60;
    __ncfg_s.aim[1].ease_k   = 786432;
    __ncfg_s.aim[1].max_step = 786432;
    __ncfg_s.aim[1].hit_lo   = 26214;
    __ncfg_s.aim[1].react_ms = 60;
    __ncfg_s.crc32 = __ncfg_crc(&__ncfg_s,
                        offsetof(struct nova_cfg_store, crc32));
}

void __ncfg_reset_defaults(void)
{
    __ncfg_defaults_locked();
    __ncfg_mark_dirty();
}

int __ncfg_load(void)
{
    struct file *f;
    loff_t pos = 0;
    struct nova_cfg_store tmp;
    u32 crc;
    int ret;

    __ncfg_defaults_locked();
    f = filp_open(NOVA_CFG_PATH, O_RDONLY, 0);
    if (IS_ERR(f))
        return -1;
    ret = kernel_read(f, &tmp, sizeof(tmp), &pos);
    filp_close(f, NULL);
    if (ret != (int)sizeof(tmp))
        return -2;
    if (tmp.magic != NOVA_CFG_MAGIC || tmp.version != NOVA_CFG_VERSION)
        return -3;
    crc = __ncfg_crc(&tmp, offsetof(struct nova_cfg_store, crc32));
    if (crc != tmp.crc32)
        return -4;
    /* CRC 通过才整体替换 (原子赋值不保证, 启动时单线程安全) */
    __ncfg_s = tmp;
    /* 颜色缓存与色板索引同步 */
    {
        s32 vi = __ncfg_s.cfg[__NC_VCOL];
        s32 ci = __ncfg_s.cfg[__NC_CCOL];
        s32 bi = __ncfg_s.cfg[__NC_BCOL];
        s32 li = __ncfg_s.cfg[__NC_LCOL];
        if (vi >= 0 && vi < NOVA_PALETTE_N) __ncfg_s.color_visible = __ncfg_palette[vi];
        if (ci >= 0 && ci < NOVA_PALETTE_N) __ncfg_s.color_cover   = __ncfg_palette[ci];
        if (bi >= 0 && bi < NOVA_PALETTE_N) __ncfg_s.color_back    = __ncfg_palette[bi];
        if (li >= 0 && li < NOVA_PALETTE_N) __ncfg_s.color_loot    = __ncfg_palette[li];
    }
    return 0;
}

int __ncfg_save(void)
{
    struct file *f;
    loff_t pos = 0;
    int ret;

    if (!__ncfg_s.cfg[__NC_ASAVE])
        return 0;
    __ncfg_s.magic   = NOVA_CFG_MAGIC;
    __ncfg_s.version = NOVA_CFG_VERSION;
    __ncfg_s.crc32   = __ncfg_crc(&__ncfg_s,
                          offsetof(struct nova_cfg_store, crc32));
    f = filp_open(NOVA_CFG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (IS_ERR(f))
        return -1;
    ret = kernel_write(f, &__ncfg_s, sizeof(__ncfg_s), &pos);
    filp_close(f, NULL);
    return (ret == (int)sizeof(__ncfg_s)) ? 0 : -2;
}

static void __ncfg_dw_fn(struct work_struct *w)
{
    (void)w;
    if (READ_ONCE(__ncfg_dirty)) {
        WRITE_ONCE(__ncfg_dirty, 0);
        __ncfg_save();
    }
}

void __ncfg_mark_dirty(void)
{
    if (!READ_ONCE(__ncfg_s.cfg[__NC_ASAVE]))
        return;
    WRITE_ONCE(__ncfg_dirty, 1);
    schedule_delayed_work(&__ncfg_dw, msecs_to_jiffies(150));
}

struct nova_cfg_store *__ncfg_get(void)
{
    return &__ncfg_s;
}

s32 __ncfg_get_val(u32 id)
{
    if (id >= NOVA_CFG_N) return 0;
    return READ_ONCE(__ncfg_s.cfg[id]);
}

static void __ncfg_sync_colors(void)
{
    struct nova_cfg_store *s = &__ncfg_s;
    s32 v, c, b, l;
    v = s->cfg[__NC_VCOL]; c = s->cfg[__NC_CCOL];
    b = s->cfg[__NC_BCOL]; l = s->cfg[__NC_LCOL];
    if (v >= 0 && v < NOVA_PALETTE_N) s->color_visible = __ncfg_palette[v];
    if (c >= 0 && c < NOVA_PALETTE_N) s->color_cover   = __ncfg_palette[c];
    if (b >= 0 && b < NOVA_PALETTE_N) s->color_back    = __ncfg_palette[b];
    if (l >= 0 && l < NOVA_PALETTE_N) s->color_loot    = __ncfg_palette[l];
}

void __ncfg_set_val(u32 id, s32 v)
{
    if (id >= NOVA_CFG_N) return;
    WRITE_ONCE(__ncfg_s.cfg[id], v);
    __ncfg_sync_colors();
    __ncfg_mark_dirty();
}

struct nova_aim_profile *__ncfg_aim_prof(int scope)
{
    return &__ncfg_s.aim[scope ? 1 : 0];
}

/* 开游戏自动初始化: 由 nova_aim.c 在绑定游戏进程后调用一次(幂等).
 * 把持久化的 AIM/REC/SHARE 开关同步到各执行端; 用户菜单改动仍实时生效. */
extern void __na_set_aim_en(u32 v);
extern void __na_set_recoil_en(u32 v);
extern void __nh_set_enabled(u32 v) __attribute__((weak));
static u32 __ncfg_inited;
void __ncfg_auto_init(void)
{
    if (__ncfg_inited)
        return;
    if (!__ncfg_s.cfg[__NC_AINIT])
        return;
    __ncfg_inited = 1;
    __na_set_aim_en(__ncfg_s.cfg[__NC_AIM] ? 1u : 0u);
    __na_set_recoil_en(__ncfg_s.cfg[__NC_REC] ? 1u : 0u);
    if (__nh_set_enabled)
        __nh_set_enabled(__ncfg_s.cfg[__NC_SHARE2] ? 1u : 0u);
}

/* ---- 配件/子弹位图 (索引 = nova_loot_catalog.h 表内位置) ---- */
static int __ncfg_cat_pos(u32 item_id, int *is_ammo)
{
    int i, pos = 0;
    for (i = 0; i < NOVA_LOOT_CAT_N; i++) {
        u32 c = __na_loot_cat[i].category;
        if (c != NOVA_LC_ATTACH && c != NOVA_LC_MAG && c != NOVA_LC_AMMO)
            continue;
        if (__na_loot_cat[i].item_id == item_id) {
            *is_ammo = (c == NOVA_LC_AMMO);
            return pos;
        }
        pos++;
    }
    return -1;
}
int __ncfg_att_selected(u32 item_id)
{
    int ia = 0, p = __ncfg_cat_pos(item_id, &ia);
    return (p >= 0 && p < NOVA_LOOT_ATT_N && !ia &&
            __NC_BIT_T(__ncfg_s.att_mask, p)) ? 1 : 0;
}
int __ncfg_ammo_selected(u32 item_id)
{
    int ia = 0, p = __ncfg_cat_pos(item_id, &ia);
    return (p >= NOVA_LOOT_ATT_N &&
            p < NOVA_LOOT_ATT_N + NOVA_LOOT_AMMO_N && ia &&
            __NC_BIT_T(__ncfg_s.ammo_mask, p - NOVA_LOOT_ATT_N)) ? 1 : 0;
}
void __ncfg_att_toggle(u32 idx)
{
    if (idx < NOVA_LOOT_ATT_N) {
        __NC_BIT_F(__ncfg_s.att_mask, idx);
        WRITE_ONCE(__ncfg_s.cfg[__NC_ATSEL], 1);
        __ncfg_mark_dirty();
    }
}
void __ncfg_ammo_toggle(u32 idx)
{
    if (idx < NOVA_LOOT_AMMO_N) {
        __NC_BIT_F(__ncfg_s.ammo_mask, idx);
        WRITE_ONCE(__ncfg_s.cfg[__NC_AMSEL], 1);
        __ncfg_mark_dirty();
    }
}
void __ncfg_att_set_mode(int per_item)
{
    WRITE_ONCE(__ncfg_s.cfg[__NC_ATSEL], per_item ? 1 : 0);
    __ncfg_mark_dirty();
}
void __ncfg_ammo_set_mode(int per_item)
{
    WRITE_ONCE(__ncfg_s.cfg[__NC_AMSEL], per_item ? 1 : 0);
    __ncfg_mark_dirty();
}
int __ncfg_att_mode(void)  { return READ_ONCE(__ncfg_s.cfg[__NC_ATSEL]); }
int __ncfg_ammo_mode(void) { return READ_ONCE(__ncfg_s.cfg[__NC_AMSEL]); }
void __ncfg_att_select_all(void)
{
    int i;
    for (i = 0; i < NOVA_LOOT_ATT_N; i++)
        __NC_BIT_S(__ncfg_s.att_mask, i);
    WRITE_ONCE(__ncfg_s.cfg[__NC_ATSEL], 0);
    __ncfg_mark_dirty();
}
void __ncfg_ammo_select_all(void)
{
    int i;
    for (i = 0; i < NOVA_LOOT_AMMO_N; i++)
        __NC_BIT_S(__ncfg_s.ammo_mask, i);
    WRITE_ONCE(__ncfg_s.cfg[__NC_AMSEL], 0);
    __ncfg_mark_dirty();
}

/* ---- 自定义类名锁 / 自定义物资: ASCII 大小写不敏感子串匹配 ---- */
static int __ncfg_str_ieq(const char *a, const char *b, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'a' && x <= 'z') x = (char)(x - 32);
        if (y >= 'a' && y <= 'z') y = (char)(y - 32);
        if (x != y) return 0;
        if (!x) return 1;
    }
    return 1;
}
static int __ncfg_contains(const char *hay, const char *needle)
{
    int hn = strnlen(hay, 96), nn = strnlen(needle, NOVA_CUSTOM_LEN);
    int i;
    if (!nn || nn > hn) return 0;
    for (i = 0; i + nn <= hn; i++)
        if (__ncfg_str_ieq(hay + i, needle, nn)) return 1;
    return 0;
}
static int __ncfg_add(char arr[NOVA_CUSTOM_N][NOVA_CUSTOM_LEN], u32 *pn,
                      const char *s)
{
    u32 n = READ_ONCE(*pn), len;
    int i;
    if (!s) return 0;
    len = strnlen(s, NOVA_CUSTOM_LEN);
    if (!len || len >= NOVA_CUSTOM_LEN) return 0;
    for (i = 0; i < (int)n; i++)
        if (__ncfg_str_ieq(arr[i], s, NOVA_CUSTOM_LEN)) return 1; /* 已存在 */
    if (n >= NOVA_CUSTOM_N) return 0;
    memset(arr[n], 0, NOVA_CUSTOM_LEN);
    memcpy(arr[n], s, len);
    WRITE_ONCE(*pn, n + 1);
    __ncfg_mark_dirty();
    return 1;
}
static void __ncfg_del(char arr[NOVA_CUSTOM_N][NOVA_CUSTOM_LEN], u32 *pn, u32 idx)
{
    u32 n = READ_ONCE(*pn);
    if (idx >= n) return;
    if (idx + 1 < n)
        memmove(arr[idx], arr[idx + 1], (n - idx - 1) * NOVA_CUSTOM_LEN);
    memset(arr[n - 1], 0, NOVA_CUSTOM_LEN);
    WRITE_ONCE(*pn, n - 1);
    __ncfg_mark_dirty();
}
static int __ncfg_match(const char arr[NOVA_CUSTOM_N][NOVA_CUSTOM_LEN],
                        u32 pn, const char *s)
{
    u32 i;
    if (!s) return 0;
    for (i = 0; i < pn && i < NOVA_CUSTOM_N; i++)
        if (arr[i][0] && __ncfg_contains(s, arr[i])) return 1;
    return 0;
}
int  __ncfg_custom_class_add(const char *s)
{ return __ncfg_add(__ncfg_s.custom_class, &__ncfg_s.custom_class_n, s); }
void __ncfg_custom_class_del(u32 idx)
{ __ncfg_del(__ncfg_s.custom_class, &__ncfg_s.custom_class_n, idx); }
int  __ncfg_custom_class_match(const char *s)
{ return __ncfg_match(__ncfg_s.custom_class, READ_ONCE(__ncfg_s.custom_class_n), s); }
int  __ncfg_custom_loot_add(const char *s)
{ return __ncfg_add(__ncfg_s.custom_loot, &__ncfg_s.custom_loot_n, s); }
void __ncfg_custom_loot_del(u32 idx)
{ __ncfg_del(__ncfg_s.custom_loot, &__ncfg_s.custom_loot_n, idx); }
int  __ncfg_custom_loot_match(const char *s)
{ return __ncfg_match(__ncfg_s.custom_loot, READ_ONCE(__ncfg_s.custom_loot_n), s); }

static int __init __ncfg_init(void)
{
    INIT_DELAYED_WORK(&__ncfg_dw, __ncfg_dw_fn);
    __ncfg_load();
    return 0;
}
late_initcall(__ncfg_init);
