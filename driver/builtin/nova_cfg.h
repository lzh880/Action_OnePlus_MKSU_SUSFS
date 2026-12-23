/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_cfg.h - 统一配置中心 (纯内核, 自动保存/自动读取/自动初始化).
 *
 * 所有配置状态集中在一个 POD 结构, 由 nova_cfg.c 负责:
 *   - late_initcall 启动时从 /data/local/tmp/nova_cfg.bin 自动读取并校验 CRC
 *   - 菜单每次改动调用 __ncfg_mark_dirty() 立刻写回 (自动保存)
 *   - 游戏进程由 nova_aim.c 自动发现时, 配置早已就绪 (自动初始化)
 *
 * 红线: 只读写自己的数据文件, 绝不触碰游戏进程内存/不 hook/不注入.
 * 字段全部为整数 (arm64 GKI -mgeneral-regs-only, 无浮点指令).
 */
#ifndef NOVA_CFG_H
#define NOVA_CFG_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint32_t u32;
typedef int32_t  s32;
#endif

#define NOVA_CFG_MAGIC   0x4E564346u   /* 'NVCF' */
#define NOVA_CFG_VERSION 1u
#define NOVA_CFG_PATH    "/data/local/tmp/nova_cfg.bin"

#define NOVA_CFG_N        128    /* 通用开关/数值 cfg id 0..127 */
#define NOVA_CUSTOM_N     24     /* 自定义类名锁 / 自定义物资 各 24 条 */
#define NOVA_CUSTOM_LEN   24     /* 单条 ASCII 类名子串最大长度 */
#define NOVA_PALETTE_N    10     /* 可选调色板颜色数 */

/* 自瞄分档参数: 0=腰射(hip) 1=开镜(scope).
 * 全部 Q16 定点; 0 = 使用内建默认, 非 0 = 用户自定义覆盖. */
#define NOVA_AIM_PROFILE_N 2
struct nova_aim_profile {
    s32 ease_k;      /* 平滑系数 Q16 (大=快) 默认 786432 */
    s32 max_step;    /* 单步上限 Q16 度 默认 786432 */
    s32 hit_lo;      /* 命中概率下限 Q16 默认 26214 (0.4) */
    s32 react_ms;    /* 反应延迟毫秒  默认 60 */
    s32 range_m;     /* 锁定距离上限 米, 0=不限 */
    s32 fov_px;      /* 屏幕锁定范围 像素半径, 0=不限 */
};

struct nova_cfg_store {
    u32 magic;
    u32 version;
    s32 cfg[NOVA_CFG_N];                       /* 键/值数组 */
    struct nova_aim_profile aim[NOVA_AIM_PROFILE_N];
    u32 color_visible;                         /* ARGB 可见色 (掩体变色) */
    u32 color_cover;                           /* ARGB 掩体色 */
    u32 color_back;                            /* ARGB 背敌箭头色 */
    u32 color_loot;                            /* ARGB 物资自定义色 */
    u32 att_mask[2];                           /* 39 bit 配件单选位图 */
    u32 ammo_mask[1];                          /* 7 bit 子弹单选位图 */
    s32 loot_text_scale;                       /* 物资文字大小 1..3 */
    s32 loot_max_dist;                         /* 物资最大距离 m */
    s32 back_scale;                            /* 背敌箭头大小 1..4 */
    s32 back_max_dist;                         /* 背敌最大距离 m */
    char custom_class[NOVA_CUSTOM_N][NOVA_CUSTOM_LEN]; /* 类名锁自定义类名 */
    char custom_loot[NOVA_CUSTOM_N][NOVA_CUSTOM_LEN];  /* 自定义物资类名 */
    u32 custom_class_n;
    u32 custom_loot_n;
    u32 crc32;                                 /* 结构校验 */
};

/* 调色板: 索引由菜单 +/- 循环, ARGB 低 24 位有效 */
extern const u32 __ncfg_palette[NOVA_PALETTE_N];

/* nova_cfg.c 导出 (全部 weak-callable 兼容精简构建) */
struct nova_cfg_store *__ncfg_get(void);
s32  __ncfg_get_val(u32 id);
void __ncfg_set_val(u32 id, s32 v);
void __ncfg_mark_dirty(void);          /* 调完立刻自动保存 */
int  __ncfg_save(void);
int  __ncfg_load(void);
void __ncfg_reset_defaults(void);
void __ncfg_auto_init(void);           /* 开游戏自动初始化 (幂等, 由 aim 绑定时调用) */
struct nova_aim_profile *__ncfg_aim_prof(int scope);
void __ncfg_att_toggle(u32 idx);
void __ncfg_ammo_toggle(u32 idx);
void __ncfg_att_set_mode(int per_item);
void __ncfg_ammo_set_mode(int per_item);
int  __ncfg_att_mode(void);
int  __ncfg_ammo_mode(void);
int  __ncfg_att_selected(u32 item_id);
int  __ncfg_ammo_selected(u32 item_id);
void __ncfg_att_select_all(void);
void __ncfg_ammo_select_all(void);
int  __ncfg_custom_class_add(const char *s);
void __ncfg_custom_class_del(u32 idx);
int  __ncfg_custom_class_match(const char *s);
int  __ncfg_custom_loot_add(const char *s);
void __ncfg_custom_loot_del(u32 idx);
int  __ncfg_custom_loot_match(const char *s);

/* cfg id 分配 (nova_draw.c / nova_aim.c / nova_loot.c 共用, 唯一真源) */
enum {
    __NC_BONE = 1, __NC_BOX = 2, __NC_HP = 3, __NC_SHARE = 5,
    __NC_NAME = 6, __NC_DIST = 7, __NC_ARMOR = 8, __NC_WPN = 9,
    __NC_TEAM = 10, __NC_CROSS = 11, __NC_AIM = 12, __NC_REC = 13,
    __NC_LOCAL = 14, __NC_RADAR = 15, __NC_ENEMY = 16, __NC_FACTION = 17,
    __NC_STAT = 18, __NC_VIS = 19, __NC_LOCK = 20, __NC_SCLP = 21,
    __NC_SCLM = 22, __NC_PEN = 23, __NC_VKEY = 24, __NC_FPS = 25,
    __NC_TMP = 26, __NC_SAVE = 27, __NC_HOME = 28,
    __NC_MAIM = 30, __NC_S1 = 31, __NC_S2 = 32, __NC_S3 = 33, __NC_S4 = 34,
    __NC_AVTR = 35,
    __NC_LOOT = 40, __NC_ATT = 41, __NC_AMMO = 42,
    __NC_ATSEL = 43, __NC_AMSEL = 44,
    /* 1 掩体变色 + 2 掩体漏打 + 3 背敌绘制 */
    __NC_COVC = 45,   /* 掩体变色开关 */
    __NC_COVH = 46,   /* 掩体漏打 (允许锁遮挡目标/锁脚) */
    __NC_BACK = 47,   /* 背敌 360° 箭头绘制 */
    __NC_BKSZ = 48,   /* 背敌箭头大小 (1..4) */
    __NC_BKDS = 49,   /* 背敌距离上限 (10..300m) */
    __NC_VCOL = 50,   /* 可见色板索引 */
    __NC_CCOL = 51,   /* 掩体色板索引 */
    __NC_BCOL = 52,   /* 背敌色板索引 */
    /* 4 物资绘制增强 */
    __NC_AIRD = 53,   /* 空投 */
    __NC_BOXIT = 54,  /* 淘汰盒子 */
    __NC_GOLD = 55,   /* 金叉 */
    __NC_FLAR = 56,   /* 信号枪/信号枪弹 */
    __NC_SFLR = 57,   /* 召唤(召回)信号枪 */
    __NC_CSTM = 58,   /* 自定义物资总开关 */
    __NC_TXTZ = 59,   /* 物资文本大小 (1..3) */
    __NC_LSTD = 60,   /* 物资最大显示距离 (10..300m) */
    __NC_LCOL = 61,   /* 物资颜色板索引 */
    __NC_CSUB = 62,   /* 打开自定义物资编辑子页 */
    __NC_CLSUB = 63,  /* 打开类名锁编辑子页 */
    /* 5-9 自瞄自定义参数 + 枪类/类名锁 */
    __NC_HSML = 64,   /* 腰射平滑 0..100 */
    __NC_HSPD = 65,   /* 腰射速度 0..100 */
    __NC_HRNG = 66,   /* 腰射范围 0..100 (屏幕半径%) */
    __NC_HDST = 67,   /* 腰射距离 0..300m */
    __NC_SSML = 68,   /* 开镜平滑 0..100 */
    __NC_SSPD = 69,   /* 开镜速度 0..100 */
    __NC_SRNG = 70,   /* 开镜范围 0..100 */
    __NC_SDST = 71,   /* 开镜距离 0..300m */
    __NC_SNIP = 72,   /* 狙击枪锁 (含弓弩) */
    __NC_SHOT = 73,   /* 喷子锁 */
    __NC_DRAG = 74,   /* 龙息弹锁 (追猎模式技能) */
    __NC_CLSL = 75,   /* 类名锁总开关 */
    __NC_SCOPE = 76,  /* 开镜自动判定开关 (0=按腰射 1=按开镜) */
    /* 10-12 自动保存 / 自动读取 / 自动初始化 */
    __NC_ASAVE = 77,  /* 自动保存开关 (默认 1) */
    __NC_AINIT = 78,  /* 开游戏自动初始化 (默认 1) */
    /* 追加绘制: 头甲 / 超体职业 / 敌人手持武器图片 */
    __NC_HHEAD = 79,  /* 绘制头盔等级 (draw headgear) */
    __NC_HVEST = 80,  /* 绘制护甲等级 (draw vest) */
    __NC_PROF  = 81,  /* 绘制超体职业 (draw super-body class) */
    __NC_WIMG  = 82,  /* 绘制敌人手持武器图片 (draw held weapon icon) */
    __NC_TEAMG = 83,  /* 绘制队伍分组标记 (同队同色编号, 判断敌人是否同队) */
    __NC_KD    = 84,  /* 绘制 KD (击杀/死亡比) */
    __NC_KING  = 85,  /* 绘制淘汰王 (淘汰数最高标记) */
    __NC_PATROL= 86,  /* 巡查预警 (只读检测异常视角/高频内存读特征) */
    __NC_SHARE2 = 87, /* 共享雷达总开关 (与 cfg5 同步, 独立持久化键) */
    __NC_SHRNG = 88,  /* 共享雷达显示半径 (25/50/100/200m) */
    __NC_SHSRC = 89,  /* 共享雷达数据源 0=同局域网 1=云端 */
    /* 喷子开火自动闪镜 (两个自定义触摸区: 开镜键 + 开火键, 自动识别喷子) */
    __NC_QSC   = 90,  /* 闪镜总开关 (0=关 1=开) */
    __NC_QSB   = 91,  /* 抓取/微调 开镜键 坐标 (拖到开镜键上松手定格) */
    __NC_QSX   = 92,  /* 自定义开镜键 X 坐标 (fb 像素) */
    __NC_QSY   = 93,  /* 自定义开镜键 Y 坐标 (fb 像素) */
    __NC_QSD   = 94,  /* 闪镜按住时长 ms (默认 45, 20..200) */
    __NC_QFB   = 95,  /* 抓取/微调 开火键 坐标 (拖到开火键上松手定格) */
    __NC_QFX   = 96,  /* 自定义开火键 X 坐标 (fb 像素) */
    __NC_QFY   = 97,  /* 自定义开火键 Y 坐标 (fb 像素) */
    __NC_QSV   = 98,  /* 触摸区域可视化开关 (默认 1, 看得见两个框) */
};

#endif /* NOVA_CFG_H */
