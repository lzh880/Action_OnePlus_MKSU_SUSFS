/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_loot.h - VV-style      +   /         (   ).
 *
 *   nova_target.h   :        nova_aim.c(   )   nova_draw.c(   )
 *   ,   hook /     /        ,      access_process_vm     .
 *
 *   /   "         "     :
 *   - cfg 40 = LOOT     (     / )
 *   - cfg 41 = ATT         (          )
 *   - cfg 42 = AMMO         (          )
 *   - cfg 43 = ATT_MODE       (0=  /    1=    )
 *   - cfg 44 = AMMO_MODE       (0=   1=    )
 *   -       __aux_lc_att_mask[2] / __aux_lc_ammo_mask[1]   46 bit,
 *        nova_loot_catalog.h   Attachment(30)+Mag(9)   Ammo(7)   itemId.
 *
 *      : __aux_off.Loot***   ;        0  ,       .
 */
#ifndef NOVA_LOOT_H
#define NOVA_LOOT_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint32_t u32;
#endif

#define NOVA_LOOT_MAX      32     /*              */
#define NOVA_LOOT_NAME_MAX 24     /*    ASCII    */
#define NOVA_LOOT_ATT_N    39     /* Attachment 30 + Mag 9 */
#define NOVA_LOOT_AMMO_N   7      /* Ammo 7 */
#define NOVA_LOOT_MASK_W   2      /* 39 bits -> 2 x u32 */

/*   VV loot_catalog.json   Category      (nova_loot_catalog.h) */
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
    /*          (  /    /  /   /     /   ) */
    NOVA_LC_AIRDROP,
    NOVA_LC_BOX,
    NOVA_LC_GOLD,
    NOVA_LC_FLARE,
    NOVA_LC_RECALL,
    NOVA_LC_CUSTOM,
    NOVA_LC_AIRWEAPON,   /*        (AWM/Mk14/Groza/M249/MG3/P90/AMR/M200) */
    NOVA_LC_CAT_N
};

/*          (pure POD,    ;      TU   ) */
struct nova_loot_item {
    float bx, by;             /* fb      (  __aux_w2s   ,      ) */
    u32   item_id;            /* VV itemId */
    u32   category;           /* enum nova_loot_cat */
    u32   color;              /* ARGB,    VV itemTextColor /      */
    s32   dist_m;             /*   ( ), 0=  ;        */
    u32   flags;              /* bit0=     /  , bit1=       , bit2=  /        */
    char  name[NOVA_LOOT_NAME_MAX]; /* ASCII     /   */
};

/*        :   nova_target    front     ,        */
#define NOVA_LOOT_GLYPH_W 6
#define NOVA_LOOT_GLYPH_H 9
struct nova_loot_snap {
    struct nova_loot_item item[NOVA_LOOT_MAX];
    int n;
};

/* nova_aim.c    (       ) */
struct nova_loot_snap *__aux_get_loot_snap(void);

/*   /       API (nova_loot.c, nova_draw.c   ) */
int  __aux_lc_att_idx(u32 item_id);             /* -> 0..38   -1 */
int  __aux_lc_ammo_idx(u32 item_id);            /* -> 0..6   -1 */
int  __aux_lc_att_selected(u32 item_id);        /* 1 =          */
int  __aux_lc_ammo_selected(u32 item_id);       /* 1 =          */
void __aux_lc_att_toggle(u32 idx);              /* idx 0..38 */
void __aux_lc_ammo_toggle(u32 idx);             /* idx 0..6 */
void __aux_lc_att_set_mode(int per_item);       /* 0=     1=     */
void __aux_lc_ammo_set_mode(int per_item);
int  __aux_lc_att_mode(void);
int  __aux_lc_ammo_mode(void);
void __aux_lc_att_select_all(void);
void __aux_lc_ammo_select_all(void);
void __aux_lc_att_clear_all(void);
void __aux_lc_ammo_clear_all(void);

/*            item (nova_draw.c   ) */
int  __aux_lc_should_draw(u32 item_id, u32 category);

#endif /* NOVA_LOOT_H */
