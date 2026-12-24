/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_loot.h - VV-style 物资绘制 + 配件/子弹逐项单选框架 (纯内核).
 *
 * 与 nova_target.h 一致: 结构体布局由 nova_aim.c(生产者) 与 nova_draw.c(消费者)
 * 共享, 无 hook / 无注入 / 无游戏内存写入, 全部通过 access_process_vm 只读快照.
 *
 * 配件/子弹的"打开后可单独选某个"由位图实现:
 *   - cfg 40 = LOOT 总开关 (物资绘制开/关)
 *   - cfg 41 = ATT 配件类别总开关 (打开后进入配件单选页)
 *   - cfg 42 = AMMO 子弹类别总开关 (打开后进入子弹单选页)
 *   - cfg 43 = ATT_MODE 配件页模式 (0=全选/按类别 1=逐项单选)
 *   - cfg 44 = AMMO_MODE 子弹页模式 (0=全选 1=逐项单选)
 *   - 单选池位图 __na_lc_att_mask[2] / __na_lc_ammo_mask[1] 共 46 bit,
 *     对应 nova_loot_catalog.h 中 Attachment(30)+Mag(9) 与 Ammo(7) 的 itemId.
 *
 * 真机待校准: __na_off.Loot*** 偏移; 未校准时返回 0 项, 绝不伪造坐标.
 */
#ifndef NOVA_LOOT_H
#define NOVA_LOOT_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint32_t u32;
#endif

#define NOVA_LOOT_MAX      32     /* 单帧最多绘制的地面物资数 */
#define NOVA_LOOT_NAME_MAX 24     /* 物资 ASCII 短名 */
#define NOVA_LOOT_ATT_N    39     /* Attachment 30 + Mag 9 */
#define NOVA_LOOT_AMMO_N   7      /* Ammo 7 */
#define NOVA_LOOT_MASK_W   2      /* 39 bits -> 2 x u32 */

/* 与 VV loot_catalog.json 的 Category 顺序对应 (nova_loot_catalog.h) */
enum nova_loot_cat {
    NOVA_LC_RIFLE = 0,
    NOVA_LC_SMG,
    NOVA_LC_SNIPER,
    NOVA_LC_SHOTGUN,
    NOVA_LC_PISTOL,
    NOVA_LC_OTHER,
    NOVA_LC_MELEE,
    NOVA_LC_ATTACH,
    NOVA_LC_MAG,
    NOVA_LC_AMMO,
    NOVA_LC_BAG,
    NOVA_LC_HELMET,
    NOVA_LC_THROW,
    NOVA_LC_NEWS,
    NOVA_LC_ARMOR,
    NOVA_LC_MEDIC,
    /* 新增特殊物资类别 (空投/淘汰盒子/金叉/信号枪/召唤信号枪/自定义) */
    NOVA_LC_AIRDROP,
    NOVA_LC_BOX,
    NOVA_LC_GOLD,
    NOVA_LC_FLARE,
    NOVA_LC_RECALL,
    NOVA_LC_CUSTOM,
    NOVA_LC_AIRWEAPON,   /* 空投限定武器 (AWM/Mk14/Groza/M249/MG3/P90/AMR/M200) */
    NOVA_LC_CAT_N
};

/* 单个地面物资快照 (pure POD, 无指针; 位布局跨 TU 冻结) */
struct nova_loot_item {
    float bx, by;             /* fb 像素坐标 (由 __na_w2s 投影, 浮点位模式) */
    u32   item_id;            /* VV itemId */
    u32   category;           /* enum nova_loot_cat */
    u32   color;              /* ARGB, 取自 VV itemTextColor / 自定义色 */
    s32   dist_m;             /* 距离(米), 0=未知; 用于距离过滤 */
    u32   flags;              /* bit0=空投已打开/已捡, bit1=超体金叉已打开, bit2=盒子/空投内物资预览 */
    char  name[NOVA_LOOT_NAME_MAX]; /* ASCII 折叠类名/短名 */
};

/* 双缓冲只读快照: 与 nova_target 同一 front 索引发布, 原子切换无锁 */
#define NOVA_LOOT_GLYPH_W 6
#define NOVA_LOOT_GLYPH_H 9
struct nova_loot_snap {
    struct nova_loot_item item[NOVA_LOOT_MAX];
    int n;
};

/* nova_aim.c 导出 (纯内核只读采集) */
struct nova_loot_snap *__na_get_loot_snap(void);

/* 配件/子弹位图选择 API (nova_loot.c, nova_draw.c 调用) */
int  __na_lc_att_idx(u32 item_id);             /* -> 0..38 或 -1 */
int  __na_lc_ammo_idx(u32 item_id);            /* -> 0..6 或 -1 */
int  __na_lc_att_selected(u32 item_id);        /* 1 = 该配件被单独勾选 */
int  __na_lc_ammo_selected(u32 item_id);       /* 1 = 该子弹被单独勾选 */
void __na_lc_att_toggle(u32 idx);              /* idx 0..38 */
void __na_lc_ammo_toggle(u32 idx);             /* idx 0..6 */
void __na_lc_att_set_mode(int per_item);       /* 0=类别全选 1=逐项单选 */
void __na_lc_ammo_set_mode(int per_item);
int  __na_lc_att_mode(void);
int  __na_lc_ammo_mode(void);
void __na_lc_att_select_all(void);
void __na_lc_ammo_select_all(void);
void __na_lc_att_clear_all(void);
void __na_lc_ammo_clear_all(void);

/* 物资绘制是否应显示此 item (nova_draw.c 调用) */
int  __na_lc_should_draw(u32 item_id, u32 category);

#endif /* NOVA_LOOT_H */
