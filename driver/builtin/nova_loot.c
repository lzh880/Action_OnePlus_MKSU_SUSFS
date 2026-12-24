/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_loot.c - 物资过滤薄代理 (状态统一归 nova_cfg.c 持久化).
 *
 * 保留原有 __na_lc_* API 供 nova_draw/nova_aim 调用; 所有位图/开关状态
 * 实际存放在 nova_cfg_store, 由 nova_cfg.c 自动保存 + 启动时自动读取.
 * 另增加空投/淘汰盒子/金叉/信号枪/召唤信号枪/自定义物资的类别过滤.
 */
#include <linux/kernel.h>
#include <linux/compiler.h>
#include <linux/string.h>

#include "nova_loot.h"
#include "nova_loot_catalog.h"
#include "nova_cfg.h"

extern s32 __zq_cfg_get(u32 id);

int __na_lc_att_idx(u32 item_id)
{
    int is_ammo = 0, pos = 0, i;
    for (i = 0; i < NOVA_LOOT_CAT_N; i++) {
        u32 c = __na_loot_cat[i].category;
        if (c != NOVA_LC_ATTACH && c != NOVA_LC_MAG && c != NOVA_LC_AMMO)
            continue;
        if (__na_loot_cat[i].item_id == item_id)
            return (pos < NOVA_LOOT_ATT_N && !is_ammo) ? pos : -1;
        pos++;
    }
    (void)is_ammo;
    return -1;
}
int __na_lc_ammo_idx(u32 item_id)
{
    int is_ammo = 0, pos = 0, i;
    for (i = 0; i < NOVA_LOOT_CAT_N; i++) {
        u32 c = __na_loot_cat[i].category;
        if (c != NOVA_LC_ATTACH && c != NOVA_LC_MAG && c != NOVA_LC_AMMO)
            continue;
        if (__na_loot_cat[i].item_id == item_id)
            return (pos >= NOVA_LOOT_ATT_N && is_ammo)
                   ? pos - NOVA_LOOT_ATT_N : -1;
        pos++;
    }
    return -1;
}
int  __na_lc_att_selected(u32 item_id)  { return __ncfg_att_selected(item_id); }
int  __na_lc_ammo_selected(u32 item_id) { return __ncfg_ammo_selected(item_id); }
void __na_lc_att_toggle(u32 idx)        { __ncfg_att_toggle(idx); }
void __na_lc_ammo_toggle(u32 idx)       { __ncfg_ammo_toggle(idx); }
void __na_lc_att_set_mode(int p)        { __ncfg_att_set_mode(p); }
void __na_lc_ammo_set_mode(int p)       { __ncfg_ammo_set_mode(p); }
int  __na_lc_att_mode(void)             { return __ncfg_att_mode(); }
int  __na_lc_ammo_mode(void)            { return __ncfg_ammo_mode(); }
void __na_lc_att_select_all(void)       { __ncfg_att_select_all(); }
void __na_lc_ammo_select_all(void)      { __ncfg_ammo_select_all(); }
void __na_lc_att_clear_all(void)
{
    struct nova_cfg_store *s = __ncfg_get();
    memset(s->att_mask, 0, sizeof(s->att_mask));
    __ncfg_mark_dirty();
}
void __na_lc_ammo_clear_all(void)
{
    struct nova_cfg_store *s = __ncfg_get();
    s->ammo_mask[0] = 0;
    __ncfg_mark_dirty();
}

/* 主过滤判据: 总开关 -> 新类别开关 -> 配件/子弹特殊池 -> 其余全部显示 */
int __na_lc_should_draw(u32 item_id, u32 category)
{
    if (!__zq_cfg_get(__NC_LOOT))
        return 0;
    switch (category) {
    case NOVA_LC_AIRDROP:
        return __zq_cfg_get(__NC_AIRD) ? 1 : 0;
    case NOVA_LC_BOX:
        return __zq_cfg_get(__NC_BOXIT) ? 1 : 0;
    case NOVA_LC_GOLD:
        return __zq_cfg_get(__NC_GOLD) ? 1 : 0;
    case NOVA_LC_FLARE:
        return __zq_cfg_get(__NC_FLAR) ? 1 : 0;
    case NOVA_LC_RECALL:
        return __zq_cfg_get(__NC_SFLR) ? 1 : 0;
    case NOVA_LC_CUSTOM:
        return __zq_cfg_get(__NC_CSTM) ? 1 : 0;
    case NOVA_LC_AIRWEAPON:
        /* 空投限定枪/特殊弹/珍贵物资: 跟物资绘制总开关+珍贵标注开关走,
         * 不受普通枪械/子弹位图过滤影响, 始终把位置标注出来. */
        return (__zq_cfg_get(__NC_LOOT) && __zq_cfg_get(__NC_RLIST_MK)) ? 1 : 0;
    case NOVA_LC_ATTACH:
    case NOVA_LC_MAG:
        if (!__zq_cfg_get(__NC_ATT))
            return 0;
        if (__ncfg_att_mode())
            return __ncfg_att_selected(item_id);
        return 1;
    case NOVA_LC_AMMO:
        if (!__zq_cfg_get(__NC_AMMO))
            return 0;
        if (__ncfg_ammo_mode())
            return __ncfg_ammo_selected(item_id);
        return 1;
    default:
        return 1;
    }
}
