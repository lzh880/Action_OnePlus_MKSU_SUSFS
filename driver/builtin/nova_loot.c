/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_loot.c -         (      nova_cfg.c    ).
 *
 *      __aux_lc_* API   nova_draw/nova_aim   ;     /    
 *       nova_cfg_store,   nova_cfg.c      +        .
 *      /    /  /   /     /          .
 */
#include <linux/kernel.h>
#include <linux/compiler.h>
#include <linux/string.h>

#include "nova_loot.h"
#include "nova_loot_catalog.h"
#include "nova_cfg.h"


int __aux_lc_att_idx(u32 item_id)
{
    int is_ammo = 0, pos = 0, i;
    for (i = 0; i < NOVA_LOOT_CAT_N; i++) {
        u32 c = __aux_loot_cat[i].category;
        if (c != NOVA_LC_ATTACH && c != NOVA_LC_MAG && c != NOVA_LC_AMMO)
            continue;
        if (__aux_loot_cat[i].item_id == item_id)
            return (pos < NOVA_LOOT_ATT_N && !is_ammo) ? pos : -1;
        pos++;
    }
    (void)is_ammo;
    return -1;
}
int __aux_lc_ammo_idx(u32 item_id)
{
    int is_ammo = 0, pos = 0, i;
    for (i = 0; i < NOVA_LOOT_CAT_N; i++) {
        u32 c = __aux_loot_cat[i].category;
        if (c != NOVA_LC_ATTACH && c != NOVA_LC_MAG && c != NOVA_LC_AMMO)
            continue;
        if (__aux_loot_cat[i].item_id == item_id)
            return (pos >= NOVA_LOOT_ATT_N && is_ammo)
                   ? pos - NOVA_LOOT_ATT_N : -1;
        pos++;
    }
    return -1;
}
int  __aux_lc_att_selected(u32 item_id)  { return __cfg_att_selected(item_id); }
int  __aux_lc_ammo_selected(u32 item_id) { return __cfg_ammo_selected(item_id); }
void __aux_lc_att_toggle(u32 idx)        { __cfg_att_toggle(idx); }
void __aux_lc_ammo_toggle(u32 idx)       { __cfg_ammo_toggle(idx); }
void __aux_lc_att_set_mode(int p)        { __cfg_att_set_mode(p); }
void __aux_lc_ammo_set_mode(int p)       { __cfg_ammo_set_mode(p); }
int  __aux_lc_att_mode(void)             { return __cfg_att_mode(); }
int  __aux_lc_ammo_mode(void)            { return __cfg_ammo_mode(); }
void __aux_lc_att_select_all(void)       { __cfg_att_select_all(); }
void __aux_lc_ammo_select_all(void)      { __cfg_ammo_select_all(); }
void __aux_lc_att_clear_all(void)
{
    struct nova_cfg_store *s = __cfg_get();
    memset(s->att_mask, 0, sizeof(s->att_mask));
    __cfg_mark_dirty();
}
void __aux_lc_ammo_clear_all(void)
{
    struct nova_cfg_store *s = __cfg_get();
    s->ammo_mask[0] = 0;
    __cfg_mark_dirty();
}

/*      :     ->       ->   /      ->        */
int __aux_lc_should_draw(u32 item_id, u32 category)
{
    if (!__cfg_get_val(__NC_LOOT))
        return 0;
    switch (category) {
    case NOVA_LC_AIRDROP:
        return __cfg_get_val(__NC_AIRD) ? 1 : 0;
    case NOVA_LC_BOX:
        if (!__cfg_get_val(__NC_BOXIT))
            return 0;
        /* v15: cfg258 box-loot sub-switch (0 = hide). */
        return __cfg_get_val(__NC_VV_BOXIT2) ? 1 : 0;
    case NOVA_LC_GOLD:
        return __cfg_get_val(__NC_GOLD) ? 1 : 0;
    case NOVA_LC_FLARE:
        return __cfg_get_val(__NC_FLAR) ? 1 : 0;
    case NOVA_LC_RECALL:
        /* v13: VV 召回组 — cfg313 召回地图(显示开关) + cfg216 隐藏召回
         * (1=隐藏). 老开关 __NC_SFLR 仍生效(与链保持 OR 语义). */
        if (!__cfg_get_val(__NC_SFLR))
            return 0;
        if (!__cfg_get_val(__NC_VV_RECALLMAP))
            return 0;
        if (__cfg_get_val(__NC_VV_HIDERCL))
            return 0;
        return 1;
    case NOVA_LC_CUSTOM:
        return __cfg_get_val(__NC_CSTM) ? 1 : 0;
    case NOVA_LC_AIRWEAPON:
        /*      /   /    :         +       ,
         *       /        ,          . */
        return (__cfg_get_val(__NC_LOOT) && __cfg_get_val(__NC_RLIST_MK)) ? 1 : 0;
    case NOVA_LC_ATTACH:
    case NOVA_LC_MAG:
        if (!__cfg_get_val(__NC_ATT))
            return 0;
        if (__cfg_att_mode())
            return __cfg_att_selected(item_id);
        /* v12 VV loot sub-switches: cfg274 倍镜 / cfg271 配件.
         * 0 = hide that class. */
        if (category == NOVA_LC_MAG && !__cfg_get_val(__NC_VV_SCOPE))
            return 0;
        if (category == NOVA_LC_ATTACH && !__cfg_get_val(__NC_VV_ATTACH))
            return 0;
        /* v15: cfg261 grip sub-switch (0 = hide the 5 foregrips). */
        if (category == NOVA_LC_ATTACH && !__cfg_get_val(__NC_VV_GRIP) &&
            (item_id == 202001 || item_id == 202002 || item_id == 202004 ||
             item_id == 202005 || item_id == 202006))
            return 0;
        return 1;
    case NOVA_LC_AMMO:
        if (!__cfg_get_val(__NC_AMMO))
            return 0;
        /* v12: cfg256 子弹 sub-switch */
        if (!__cfg_get_val(__NC_VV_AMMO))
            return 0;
        if (__cfg_ammo_mode())
            return __cfg_ammo_selected(item_id);
        return 1;
    /* v12 VV loot sub-switches (VV eight-column menu ids). 0 = hide,
     * nonzero = show; unset keeps legacy "show". */
    case NOVA_LC_RIFLE:
        return __cfg_get_val(__NC_VV_RIFLE) ? 1 : 0;
    case NOVA_LC_SMG:
        return __cfg_get_val(__NC_VV_SMG) ? 1 : 0;
    case NOVA_LC_SHOTGUN:
        return __cfg_get_val(__NC_VV_SHOT) ? 1 : 0;
    case NOVA_LC_SNIPER:
        return __cfg_get_val(__NC_VV_SCOPE) ? 1 : 0;
    case NOVA_LC_PISTOL:
        return __cfg_get_val(__NC_VV_RIFLE) ? 1 : 0;
    case NOVA_LC_MELEE:
        return __cfg_get_val(__NC_VV_BOW) ? 1 : 0;
    case NOVA_LC_THROW:
        return __cfg_get_val(__NC_VV_THROW) ? 1 : 0;
    case NOVA_LC_MEDIC:
        return (__cfg_get_val(__NC_VV_MEDIC) ||
                __cfg_get_val(__NC_VV_MEDBOX)) ? 1 : 0;
    default:
        return 1;
    }
}
