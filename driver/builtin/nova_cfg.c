/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_cfg.c -        (     ).
 *
 *    late_initcall      /data/local/tmp/nova_cfg.bin (CRC32   ),
 *        __cfg_mark_dirty()    150ms            ->     ;
 * nova_aim.c               ,     __cfg_auto_init()   
 *   /  /     ->           +      .
 *
 *                ,           .
 *     (  pr_*),  MODULE_*,  late_initcall.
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
#include <linux/vmalloc.h>

#include "nova_cfg.h"
#include "nova_loot.h"
#include "nova_loot_catalog.h"

/* 10   :     /     /     /   /   /   /   /   /   /    */
const u32 __cfg_palette[NOVA_PALETTE_N] = {
    0xffff2020u, 0xff00e000u, 0xffffe000u, 0xff00e5ffu, 0xffff40c0u,
    0xffff9020u, 0xff4080ffu, 0xffffffffu, 0xffc040ffu, 0xff80ff40u,
};

/* att_mask/ammo_mask       u32   ,     32       ;
 *    test_bit/set_bit/change_bit   arm64   unsigned long*    ,
 *     -Wincompatible-pointer-types        8   . */
#define __NC_BIT_T(arr, n)  (((arr)[(n) >> 5] >> ((n) & 31)) & 1u)
#define __NC_BIT_F(arr, n)  ((arr)[(n) >> 5] ^= (1u << ((n) & 31)))
#define __NC_BIT_S(arr, n)  ((arr)[(n) >> 5] |= (1u << ((n) & 31)))

static struct nova_cfg_store __cfg_s;
static struct delayed_work __cfg_dw;
static u32 __cfg_dirty;

/* ---- CRC32 (bitwise,     .rodata   ) ---- */
static u32 __cfg_crc(const void *p, u32 len)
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

static void __cfg_defaults_locked(void)
{
    memset(&__cfg_s, 0, sizeof(__cfg_s));
    __cfg_s.magic   = NOVA_CFG_MAGIC;
    __cfg_s.version = NOVA_CFG_VERSION;
    __cfg_s.cfg[__NC_S1] = 1;
    __cfg_s.cfg[__NC_S2] = 1;
    __cfg_s.cfg[__NC_S3] = 1;
    __cfg_s.cfg[__NC_S4] = 1;
    __cfg_s.cfg[__NC_AVTR] = 1;
    __cfg_s.cfg[__NC_VGATE] = 1;   /*     :           */
    __cfg_s.cfg[__NC_HOKCD] = 1;   /*     :          CD   */
    __cfg_s.cfg[__NC_HOKGT] = 1;   /*     :              */
    __cfg_s.cfg[__NC_SHARE2] = 0;
    __cfg_s.cfg[__NC_SHRNG] = 100;
    __cfg_s.cfg[__NC_SHSRC] = 0;
    __cfg_s.cfg[__NC_ASAVE] = 1;   /* always auto-save */
    __cfg_s.cfg[__NC_AINIT] = 1;   /* always auto-apply */
    __cfg_s.cfg[__NC_VCOL] = 0;   /*   */
    __cfg_s.cfg[__NC_CCOL] = 1;   /*   */
    __cfg_s.cfg[__NC_BCOL] = 2;   /*   */
    __cfg_s.cfg[__NC_LCOL] = 2;   /*   */
    __cfg_s.cfg[__NC_BKSZ] = 2;
    __cfg_s.cfg[__NC_BKDS] = 150;
    __cfg_s.cfg[__NC_TXTZ] = 1;
    __cfg_s.cfg[__NC_LSTD] = 150;
    __cfg_s.cfg[__NC_QSD] = 45;    /*          45ms */
    __cfg_s.cfg[__NC_QSX] = 0;     /* 0 =           */
    __cfg_s.cfg[__NC_QSY] = 0;
    __cfg_s.cfg[__NC_QFX] = 0;     /* 0 =           */
    __cfg_s.cfg[__NC_QFY] = 0;
    __cfg_s.cfg[__NC_QSV] = 1;     /*            */
    /*     +          (v2) */
    __cfg_s.cfg[__NC_ISLAND] = 1;  /*        */
    __cfg_s.cfg[__NC_ISCOL]  = 3;  /*      */
    __cfg_s.cfg[__NC_THROW]  = 1;  /*         */
    __cfg_s.cfg[__NC_GRNR]   = 700;   /* 7.0m Q16 */
    __cfg_s.cfg[__NC_THRN]   = 24;    /* 24     */
    __cfg_s.cfg[__NC_SMOKE]  = 1;
    __cfg_s.cfg[__NC_SMR]    = 1500;  /* 15.0m Q16 */
    __cfg_s.cfg[__NC_SMT]    = 20;    /* 20s */
    __cfg_s.cfg[__NC_FIRE]   = 1;
    __cfg_s.cfg[__NC_FIR]    = 600;   /* 6.0m Q16 */
    __cfg_s.cfg[__NC_FIT]    = 10;    /* 10s */
    __cfg_s.cfg[__NC_THERM]  = 1;
    __cfg_s.cfg[__NC_ALUR]   = 800;   /* 8.0m Q16 */
    __cfg_s.cfg[__NC_ALUT]   = 15;    /* 15s */
    __cfg_s.cfg[__NC_THD]    = 120;   /* 120m */
    __cfg_s.cfg[__NC_THRCOL] = 0;    /*   /  :   */
    __cfg_s.cfg[__NC_SMKCOL] = 7;    /*   :   */
    __cfg_s.cfg[__NC_FIRCOL] = 5;    /*    :   */
    __cfg_s.cfg[__NC_ALUCOL] = 4;    /*    :   */
    __cfg_s.cfg[__NC_THSRC]  = 0;    /*          */
    __cfg_s.cfg[__NC_THANG]  = 2000; /* 20.0 m/s Q16 */
    __cfg_s.cfg[__NC_THP]    = 3000; /* 30.0 deg Q16 */
    __cfg_s.cfg[__NC_THS]    = 200;  /* 2.0 s Q16 */
    /* v3   :      /   /      /  /    /  /  /    */
    __cfg_s.cfg[__NC_GYRO]      = 0;  /*            (     ) */
    __cfg_s.cfg[__NC_GYRO_GAIN] = 40; /*      0..100 */
    __cfg_s.cfg[__NC_GYRO_ADAPT]= 1;  /*          */
    __cfg_s.cfg[__NC_AWEAPON]   = 1;  /*       +         */
    __cfg_s.cfg[__NC_SOFTLK]    = 1; /* soft lock auto-on */
    __cfg_s.cfg[__NC_HUMANHAND] = 1;  /* human hand auto-on */  /* 0 =    */
    __cfg_s.cfg[__NC_NODN]      = 1;  /*         */
    __cfg_s.cfg[__NC_BPREV]     = 1;  /*   /            */
    __cfg_s.cfg[__NC_AOPEN]     = 1;  /*           */
    __cfg_s.cfg[__NC_GCROSS]    = 1;  /*           */
    __cfg_s.cfg[__NC_VEH]       = 1;  /*         */
    __cfg_s.cfg[__NC_ZONE]      = 1;  /*          */
    __cfg_s.cfg[__NC_VISR]      = 1;  /*       +        */
    /* v4   :         (  /   0 =         ) */
    __cfg_s.cfg[__NC_RLIST]     = 1;  /*        */
    __cfg_s.cfg[__NC_RLIST_FX]  = 0;  /*      ,    /   */
    __cfg_s.cfg[__NC_RLIST_X]   = 0;
    __cfg_s.cfg[__NC_RLIST_Y]   = 0;
    __cfg_s.cfg[__NC_RLIST_W]   = 0;
    __cfg_s.cfg[__NC_RLIST_H]   = 0;
    __cfg_s.cfg[__NC_RLIST_BG]  = 45; /*      45% */
    __cfg_s.cfg[__NC_RLIST_MK]  = 1;  /*       +      */
    __cfg_s.cfg[__NC_RLIST_DIST]= 0;  /*      0=   */
    __cfg_s.cfg[__NC_RLIST_DBG] = 0;  /*         */
    /* v5   :          */
    __cfg_s.cfg[__NC_PINWARN]   = 1;  /*          */
    __cfg_s.cfg[__NC_PINTXT]    = 1;  /*   +    +       */
    __cfg_s.cfg[__NC_PINDIST]   = 80; /*      80   (0=  ) */
    __cfg_s.cfg[__NC_PINC]      = 0;  /*     */
    __cfg_s.cfg[__NC_PINCDBG]   = 0;  /*       */
    __cfg_s.cfg[__NC_HSML] = 50;
    __cfg_s.cfg[__NC_HSPD] = 50;
    __cfg_s.cfg[__NC_HRNG] = 50;
    __cfg_s.cfg[__NC_HDST] = 100;
    __cfg_s.cfg[__NC_SSML] = 70;
    __cfg_s.cfg[__NC_SSPD] = 70;
    __cfg_s.cfg[__NC_SRNG] = 70;
    __cfg_s.cfg[__NC_SDST] = 300;
    __cfg_s.color_visible = __cfg_palette[0];
    __cfg_s.color_cover   = __cfg_palette[1];
    __cfg_s.color_back    = __cfg_palette[2];
    __cfg_s.color_loot    = __cfg_palette[2];
    __cfg_s.aim[0].ease_k   = 786432;  /* 0.75 Q16 */
    __cfg_s.aim[0].max_step = 786432;  /* 12 deg Q16 */
    __cfg_s.aim[0].hit_lo   = 26214;   /* 0.40 Q16 */
    __cfg_s.aim[0].react_ms = 60;
    __cfg_s.aim[1].ease_k   = 786432;
    __cfg_s.aim[1].max_step = 786432;
    __cfg_s.aim[1].hit_lo   = 26214;
    __cfg_s.aim[1].react_ms = 60;
    /* v9: default SAFE mode (tracking off), danger mode enables __NC_TRK_ENABLE.
     * VV tracking knobs keep VV-like defaults; per-game offsets are loaded separately. */
    __cfg_s.cfg[__NC_TRK_MODE]         = 0;  /* default SAFE (0), danger=1 */
    __cfg_s.cfg[__NC_TRK_ENABLE]       = 1;
    __cfg_s.cfg[__NC_TRK_HIP_RANGE]    = 50;
    __cfg_s.cfg[__NC_TRK_SCOPE_RANGE]  = 70;
    __cfg_s.cfg[__NC_TRK_SNIPER_RANGE] = 70;
    __cfg_s.cfg[__NC_TRK_SG_RANGE]     = 45;
    __cfg_s.cfg[__NC_TRK_CROSS_RANGE]  = 60;
    __cfg_s.cfg[__NC_TRK_HIP_DIST]     = 100;
    __cfg_s.cfg[__NC_TRK_SCOPE_DIST]   = 300;
    __cfg_s.cfg[__NC_TRK_SNIPER_DIST]  = 300;
    __cfg_s.cfg[__NC_TRK_SG_HIP_DIST]  = 50;
    __cfg_s.cfg[__NC_TRK_SG_ADS_DIST]  = 80;
    __cfg_s.cfg[__NC_TRK_HIP_PROB]     = 30;
    __cfg_s.cfg[__NC_TRK_SCOPE_PROB]   = 30;
    __cfg_s.cfg[__NC_TRK_SNIPER_PROB]  = 30;
    __cfg_s.cfg[__NC_TRK_BURST_PROB]   = 30;
    __cfg_s.cfg[__NC_TRK_SG_PROB]      = 30;
    __cfg_s.cfg[__NC_TRK_CROSS_PROB]   = 30;
    /* v10: draw-only optimal arc, distinct cyan dashed line; PUBG fuse 7s, flash 5s. */
    __cfg_s.cfg[__NC_ARC_EN]       = 0;    /* default off,启用后只画不自动扔 */
    __cfg_s.cfg[__NC_ARC_COL]      = 3;    /* palette[3] 0xff00e5ff cyan (not game white/yellow) */
    __cfg_s.cfg[__NC_ARC_STYLE]    = 0;    /* dashed */
    __cfg_s.cfg[__NC_ARC_SPEED]    = 2000; /* 20.0 m/s integer cm/s */
    __cfg_s.cfg[__NC_ARC_ANGLE]    = 3500; /* 35.00 deg integer deg*100 */
    __cfg_s.cfg[__NC_ARC_FUSE]     = 7000; /* PUBG frag 7.0 s integer ms */
    __cfg_s.cfg[__NC_ARC_TARGET]   = 0;    /* 0=nearest crosshair, 1=nearest distance */
    __cfg_s.cfg[__NC_ARC_LAND]     = 1;    /* landing ring + label */
    /* v11: per-game decrypt page switches (default off, UI state only) */
    __cfg_s.cfg[__NC_DEC_FLASH]    = 0;    /* PUBG */
    __cfg_s.cfg[__NC_DEC_ARRAY]    = 0;
    __cfg_s.cfg[__NC_DEC_HOK_FLASH] = 0;   /* HOK */
    __cfg_s.cfg[__NC_DEC_HOK_ARRAY] = 0;
    __cfg_s.cfg[__NC_DEC_DFM_FLASH] = 0;   /* DFM */
    __cfg_s.cfg[__NC_DEC_DFM_ARRAY] = 0;
    __cfg_s.cfg[__NC_DEC_VCT_FLASH] = 0;   /* VCT */
    __cfg_s.cfg[__NC_DEC_VCT_ARRAY] = 0;
    /* v15 HOK jungle overlay: master ON (screen+map+respawn all on) */
    __cfg_s.cfg[__NC_HOK_MOB]        = 1;
    __cfg_s.cfg[__NC_HOK_MOB_MAP]    = 1;
    __cfg_s.cfg[__NC_HOK_MOB_SCREEN] = 1;
    __cfg_s.cfg[__NC_HOK_MOB_RT]     = 1;
    /* v15 HOK touch page: master off by default (opt-in), taps given in
     * fb-scale screen px measured from a 1400x636 reference frame
     * (Baoli XuanCe HUD; 1=skill1 2=skill2 3=ult ATK=auto-attack
     * SUM=summoner). Engine maps px -> ratio via TS_W/TS_H then rescales
     * to the live fb size, so one set of numbers fits every device. */
    __cfg_s.cfg[__NC_HOK_TOUCH]      = 0;     /* opt-in */
    __cfg_s.cfg[__NC_HOK_TSNAIP]     = 0;     /* 2-skill coord grab off */
    __cfg_s.cfg[__NC_HOK_PUNISH]     = 0;
    __cfg_s.cfg[__NC_HOK_EXECUTE]    = 0;
    __cfg_s.cfg[__NC_HOK_PUNISH_TH]  = 15;    /* 15%% HP */
    __cfg_s.cfg[__NC_HOK_EXEC_TH]    = 20;    /* 20%% HP */
    __cfg_s.cfg[__NC_HOK_TS_X1]      = 1053;  /* ratio 0.7521 */
    __cfg_s.cfg[__NC_HOK_TS_Y1]      = 515;   /* ratio 0.8097 */
    __cfg_s.cfg[__NC_HOK_TS_X2]      = 1090;  /* ratio 0.7786 */
    __cfg_s.cfg[__NC_HOK_TS_Y2]      = 400;   /* ratio 0.6289 */
    __cfg_s.cfg[__NC_HOK_TS_X3]      = 1200;  /* ratio 0.8571 */
    __cfg_s.cfg[__NC_HOK_TS_Y3]      = 290;   /* ratio 0.4560 */
    __cfg_s.cfg[__NC_HOK_TS_XA]      = 1263;  /* ratio 0.9021 */
    __cfg_s.cfg[__NC_HOK_TS_YA]      = 520;   /* ratio 0.8176 */
    __cfg_s.cfg[__NC_HOK_TS_XS]      = 927;   /* ratio 0.6621: 1500 summoner slot
                                                        (smite/execute BOTH live here,
                                                        NOT the green heal at 795) */
    __cfg_s.cfg[__NC_HOK_TS_YS]      = 588;   /* ratio 0.9245 */
    __cfg_s.cfg[__NC_HOK_TS_W]       = 1400;
    __cfg_s.cfg[__NC_HOK_TS_H]       = 636;
    /* v12 VV loot sub-switches: default 1 = show (legacy behavior kept) */
    __cfg_s.cfg[__NC_VV_AIROPEN] = 1;
    __cfg_s.cfg[__NC_VV_MEDIC]   = 1;
    __cfg_s.cfg[__NC_VV_MEDBOX]  = 1;
    __cfg_s.cfg[__NC_VV_BOW]     = 1;
    __cfg_s.cfg[__NC_VV_SHOT]    = 1;
    __cfg_s.cfg[__NC_VV_SMG]     = 1;
    __cfg_s.cfg[__NC_VV_RIFLE]   = 1;
    __cfg_s.cfg[__NC_VV_SCOPE]   = 1;
    __cfg_s.cfg[__NC_VV_THROW]   = 1;
    __cfg_s.cfg[__NC_VV_AMMO]    = 1;
    __cfg_s.cfg[__NC_VV_BOXIT2]  = 1;
    __cfg_s.cfg[__NC_VV_WBOX]    = 1;
    __cfg_s.cfg[__NC_VV_TREAS]   = 1;
    __cfg_s.cfg[__NC_VV_GRIP]    = 1;
    __cfg_s.cfg[__NC_VV_ATTACH]  = 1;
    __cfg_s.cfg[__NC_VV_HIDERCL] = 0;   /* 1=hide recall; legacy = show */
    __cfg_s.cfg[__NC_VV_RECALLMAP] = 1;
    __cfg_s.crc32 = __cfg_crc(&__cfg_s,
                        offsetof(struct nova_cfg_store, crc32));
}

void __cfg_reset_defaults(void)
{
    __cfg_defaults_locked();
    __cfg_mark_dirty();
}

int __cfg_load(void)
{
    struct file *f;
    loff_t pos = 0;
    struct nova_cfg_store *tmp;
    u32 crc;
    int ret;

    tmp = vmalloc(sizeof(*tmp));
    if (!tmp)
        return -5;
    __cfg_defaults_locked();
    f = filp_open(NOVA_CFG_PATH, O_RDONLY, 0);
    if (IS_ERR(f)) {
        vfree(tmp);
        return -1;
    }
    ret = kernel_read(f, tmp, sizeof(*tmp), &pos);
    filp_close(f, NULL);
    if (ret != (int)sizeof(*tmp)) {
        vfree(tmp);
        return -2;
    }
    if (tmp->magic != NOVA_CFG_MAGIC || tmp->version != NOVA_CFG_VERSION) {
        vfree(tmp);
        return -3;
    }
    crc = __cfg_crc(tmp, offsetof(struct nova_cfg_store, crc32));
    if (crc != tmp->crc32) {
        vfree(tmp);
        return -4;
    }
    /* CRC         (       ,         ) */
    __cfg_s = *tmp;
    vfree(tmp);
    /*             */
    {
        s32 vi = __cfg_s.cfg[__NC_VCOL];
        s32 ci = __cfg_s.cfg[__NC_CCOL];
        s32 bi = __cfg_s.cfg[__NC_BCOL];
        s32 li = __cfg_s.cfg[__NC_LCOL];
        if (vi >= 0 && vi < NOVA_PALETTE_N) __cfg_s.color_visible = __cfg_palette[vi];
        if (ci >= 0 && ci < NOVA_PALETTE_N) __cfg_s.color_cover   = __cfg_palette[ci];
        if (bi >= 0 && bi < NOVA_PALETTE_N) __cfg_s.color_back    = __cfg_palette[bi];
        if (li >= 0 && li < NOVA_PALETTE_N) __cfg_s.color_loot    = __cfg_palette[li];
    }
    return 0;
}

int __cfg_save(void)
{
    struct file *f;
    loff_t pos = 0;
    struct nova_cfg_store *tmp;
    int ret;

    tmp = vmalloc(sizeof(*tmp));
    if (!tmp)
        return -3;
    /* always auto-save: whatever the user tuned is persisted, no manual switch */
    *tmp = __cfg_s;
    tmp->magic   = NOVA_CFG_MAGIC;
    tmp->version = NOVA_CFG_VERSION;
    tmp->crc32   = __cfg_crc(tmp, offsetof(struct nova_cfg_store, crc32));
    f = filp_open(NOVA_CFG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (IS_ERR(f)) {
        vfree(tmp);
        return -1;
    }
    ret = kernel_write(f, tmp, sizeof(*tmp), &pos);
    filp_close(f, NULL);
    vfree(tmp);
    return (ret == (int)sizeof(*tmp)) ? 0 : -2;
}

static void __cfg_dw_fn(struct work_struct *w)
{
    (void)w;
    if (READ_ONCE(__cfg_dirty)) {
        WRITE_ONCE(__cfg_dirty, 0);
        __cfg_save();
    }
}

void __cfg_mark_dirty(void)
{
    /* always auto-save: no manual switch, no gate */
    WRITE_ONCE(__cfg_dirty, 1);
    schedule_delayed_work(&__cfg_dw, msecs_to_jiffies(150));
}

struct nova_cfg_store *__cfg_get(void)
{
    return &__cfg_s;
}

s32 __cfg_get_val(u32 id)
{
    if (id >= NOVA_CFG_N) return 0;
    return READ_ONCE(__cfg_s.cfg[id]);
}

static void __cfg_sync_colors(void)
{
    struct nova_cfg_store *s = &__cfg_s;
    s32 v, c, b, l;
    v = s->cfg[__NC_VCOL]; c = s->cfg[__NC_CCOL];
    b = s->cfg[__NC_BCOL]; l = s->cfg[__NC_LCOL];
    if (v >= 0 && v < NOVA_PALETTE_N) s->color_visible = __cfg_palette[v];
    if (c >= 0 && c < NOVA_PALETTE_N) s->color_cover   = __cfg_palette[c];
    if (b >= 0 && b < NOVA_PALETTE_N) s->color_back    = __cfg_palette[b];
    if (l >= 0 && l < NOVA_PALETTE_N) s->color_loot    = __cfg_palette[l];
}

void __cfg_set_val(u32 id, s32 v)
{
    if (id >= NOVA_CFG_N) return;
    WRITE_ONCE(__cfg_s.cfg[id], v);
    __cfg_sync_colors();
    __cfg_mark_dirty();
}

struct nova_aim_profile *__cfg_aim_prof(int scope)
{
    return &__cfg_s.aim[scope ? 1 : 0];
}

/*         :   nova_aim.c             (  ).
 *       AIM/REC/SHARE          ;            . */
extern void __aux_set_aim_en(u32 v);
extern void __aux_set_recoil_en(u32 v);
extern void __htp_set_enabled(u32 v) __attribute__((weak));
static u32 __cfg_inited;
void __cfg_auto_init(void)
{
    if (__cfg_inited)
        return;
    if (!__cfg_s.cfg[__NC_AINIT])
        return;
    __cfg_inited = 1;
    __aux_set_aim_en(__cfg_s.cfg[__NC_AIM] ? 1u : 0u);
    __aux_set_recoil_en(__cfg_s.cfg[__NC_REC] ? 1u : 0u);
    if (1)
        __htp_set_enabled(__cfg_s.cfg[__NC_SHARE2] ? 1u : 0u);
}

/* ----   /     (   = nova_loot_catalog.h     ) ---- */
static int __cfg_cat_pos(u32 item_id, int *is_ammo)
{
    int i, pos = 0;
    for (i = 0; i < NOVA_LOOT_CAT_N; i++) {
        u32 c = __aux_loot_cat[i].category;
        if (c != NOVA_LC_ATTACH && c != NOVA_LC_MAG && c != NOVA_LC_AMMO)
            continue;
        if (__aux_loot_cat[i].item_id == item_id) {
            *is_ammo = (c == NOVA_LC_AMMO);
            return pos;
        }
        pos++;
    }
    return -1;
}
int __cfg_att_selected(u32 item_id)
{
    int ia = 0, p = __cfg_cat_pos(item_id, &ia);
    return (p >= 0 && p < NOVA_LOOT_ATT_N && !ia &&
            __NC_BIT_T(__cfg_s.att_mask, p)) ? 1 : 0;
}
int __cfg_ammo_selected(u32 item_id)
{
    int ia = 0, p = __cfg_cat_pos(item_id, &ia);
    return (p >= NOVA_LOOT_ATT_N &&
            p < NOVA_LOOT_ATT_N + NOVA_LOOT_AMMO_N && ia &&
            __NC_BIT_T(__cfg_s.ammo_mask, p - NOVA_LOOT_ATT_N)) ? 1 : 0;
}
void __cfg_att_toggle(u32 idx)
{
    if (idx < NOVA_LOOT_ATT_N) {
        __NC_BIT_F(__cfg_s.att_mask, idx);
        WRITE_ONCE(__cfg_s.cfg[__NC_ATSEL], 1);
        __cfg_mark_dirty();
    }
}
void __cfg_ammo_toggle(u32 idx)
{
    if (idx < NOVA_LOOT_AMMO_N) {
        __NC_BIT_F(__cfg_s.ammo_mask, idx);
        WRITE_ONCE(__cfg_s.cfg[__NC_AMSEL], 1);
        __cfg_mark_dirty();
    }
}
void __cfg_att_set_mode(int per_item)
{
    WRITE_ONCE(__cfg_s.cfg[__NC_ATSEL], per_item ? 1 : 0);
    __cfg_mark_dirty();
}
void __cfg_ammo_set_mode(int per_item)
{
    WRITE_ONCE(__cfg_s.cfg[__NC_AMSEL], per_item ? 1 : 0);
    __cfg_mark_dirty();
}
int __cfg_att_mode(void)  { return READ_ONCE(__cfg_s.cfg[__NC_ATSEL]); }
int __cfg_ammo_mode(void) { return READ_ONCE(__cfg_s.cfg[__NC_AMSEL]); }
void __cfg_att_select_all(void)
{
    int i;
    for (i = 0; i < NOVA_LOOT_ATT_N; i++)
        __NC_BIT_S(__cfg_s.att_mask, i);
    WRITE_ONCE(__cfg_s.cfg[__NC_ATSEL], 0);
    __cfg_mark_dirty();
}
void __cfg_ammo_select_all(void)
{
    int i;
    for (i = 0; i < NOVA_LOOT_AMMO_N; i++)
        __NC_BIT_S(__cfg_s.ammo_mask, i);
    WRITE_ONCE(__cfg_s.cfg[__NC_AMSEL], 0);
    __cfg_mark_dirty();
}

/* ----        /      : ASCII            ---- */
static int __cfg_str_ieq(const char *a, const char *b, int n)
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
static int __cfg_contains(const char *hay, const char *needle)
{
    int hn = strnlen(hay, 96), nn = strnlen(needle, NOVA_CUSTOM_LEN);
    int i;
    if (!nn || nn > hn) return 0;
    for (i = 0; i + nn <= hn; i++)
        if (__cfg_str_ieq(hay + i, needle, nn)) return 1;
    return 0;
}
static int __cfg_add(char arr[NOVA_CUSTOM_N][NOVA_CUSTOM_LEN], u32 *pn,
                      const char *s)
{
    u32 n = READ_ONCE(*pn), len;
    int i;
    if (!s) return 0;
    len = strnlen(s, NOVA_CUSTOM_LEN);
    if (!len || len >= NOVA_CUSTOM_LEN) return 0;
    for (i = 0; i < (int)n; i++)
        if (__cfg_str_ieq(arr[i], s, NOVA_CUSTOM_LEN)) return 1; /*     */
    if (n >= NOVA_CUSTOM_N) return 0;
    memset(arr[n], 0, NOVA_CUSTOM_LEN);
    memcpy(arr[n], s, len);
    WRITE_ONCE(*pn, n + 1);
    __cfg_mark_dirty();
    return 1;
}
static void __cfg_del(char arr[NOVA_CUSTOM_N][NOVA_CUSTOM_LEN], u32 *pn, u32 idx)
{
    u32 n = READ_ONCE(*pn);
    if (idx >= n) return;
    if (idx + 1 < n)
        memmove(arr[idx], arr[idx + 1], (n - idx - 1) * NOVA_CUSTOM_LEN);
    memset(arr[n - 1], 0, NOVA_CUSTOM_LEN);
    WRITE_ONCE(*pn, n - 1);
    __cfg_mark_dirty();
}
static int __cfg_match(const char arr[NOVA_CUSTOM_N][NOVA_CUSTOM_LEN],
                        u32 pn, const char *s)
{
    u32 i;
    if (!s) return 0;
    for (i = 0; i < pn && i < NOVA_CUSTOM_N; i++)
        if (arr[i][0] && __cfg_contains(s, arr[i])) return 1;
    return 0;
}
int  __cfg_custom_class_add(const char *s)
{ return __cfg_add(__cfg_s.custom_class, &__cfg_s.custom_class_n, s); }
void __cfg_custom_class_del(u32 idx)
{ __cfg_del(__cfg_s.custom_class, &__cfg_s.custom_class_n, idx); }
int  __cfg_custom_class_match(const char *s)
{ return __cfg_match(__cfg_s.custom_class, READ_ONCE(__cfg_s.custom_class_n), s); }
int  __cfg_custom_loot_add(const char *s)
{ return __cfg_add(__cfg_s.custom_loot, &__cfg_s.custom_loot_n, s); }
void __cfg_custom_loot_del(u32 idx)
{ __cfg_del(__cfg_s.custom_loot, &__cfg_s.custom_loot_n, idx); }
int  __cfg_custom_loot_match(const char *s)
{ return __cfg_match(__cfg_s.custom_loot, READ_ONCE(__cfg_s.custom_loot_n), s); }

/* ---- VV pure-kernel sub-popup bits + local decrypt/verify (zero game memory) ---- */
/* Stored in struct nova_cfg_store.vv_sub_bits[domain][word], never in cfg[]. */
static u32 __cfg_vv_word(u32 domain, u32 idx)
{
    if (domain >= __NC_VV_SUBBIT_WORDS || idx >= __NC_VV_SUBBIT_MAX) return 0;
    return domain * (__NC_VV_SUBBIT_MAX / 32) + (idx >> 5);
}
s32 __cfg_vv_sub_get(u32 domain, u32 idx)
{
    u32 w = __cfg_vv_word(domain, idx);
    if (domain >= __NC_VV_SUBBIT_WORDS) return 0;
    return (__cfg_s.vv_sub_bits[domain][w] >> (idx & 31)) & 1;
}
void __cfg_vv_sub_toggle(u32 domain, u32 idx)
{
    u32 w = __cfg_vv_word(domain, idx);
    if (domain >= __NC_VV_SUBBIT_WORDS || idx >= __NC_VV_SUBBIT_MAX) return;
    __cfg_s.vv_sub_bits[domain][w] ^= (1u << (idx & 31));
    __cfg_mark_dirty();
}
void __cfg_vv_sub_all(u32 domain, int on)
{
    u32 i;
    if (domain >= __NC_VV_SUBBIT_WORDS) return;
    for (i = 0; i < __NC_VV_SUBBIT_MAX / 32; i++)
        __cfg_s.vv_sub_bits[domain][i] = on ? 0xffffffffu : 0u;
    __cfg_mark_dirty();
}

/* local config status: pure file/CRC/version checks, never touches game memory */
s32 __cfg_vv_status(u32 id)
{
    struct nova_cfg_store *s = &__cfg_s;
    u32 crc = __cfg_crc(s, offsetof(struct nova_cfg_store, crc32));
    switch (id) {
    case __NC_VV_ST_MAGIC:   return (s->magic == NOVA_CFG_MAGIC) ? 1 : 0;
    case __NC_VV_ST_CRC:     return (crc == s->crc32) ? 1 : 0;
    case __NC_VV_ST_VER:     return (s->version == NOVA_CFG_VERSION) ? 1 : 0;
    case __NC_VV_ST_ITEMS:   return (s32)__NC_VV_SUBBIT0 - 1;
    case __NC_VV_ST_SEED:    return (s32)(NOVA_CFG_MAGIC ^ NOVA_CFG_VERSION);
    case __NC_VV_ST_MEMFREE: return 1; /* zero game-memory reads */
    case __NC_VV_CFG_AUTO:   return s->cfg[__NC_ASAVE];
    default:                 return 0;
    }
}

int  __cfg_vv_custom_add(const char *s)
{ return __cfg_custom_loot_add(s); }
void __cfg_vv_custom_del(u32 idx)
{ __cfg_custom_loot_del(idx); }
int  __cfg_vv_custom_match(const char *s)
{ return __cfg_custom_loot_match(s); }
u32  __cfg_vv_custom_count(int is_class)
{ return is_class ? READ_ONCE(__cfg_s.custom_class_n) : READ_ONCE(__cfg_s.custom_loot_n); }
int  __cfg_vv_custom_get(u32 idx, int is_class, char *buf, u32 len)
{
    const char (*arr)[NOVA_CUSTOM_LEN] = is_class ? __cfg_s.custom_class
                                                  : __cfg_s.custom_loot;
    u32 n = __cfg_vv_custom_count(is_class);
    if (!buf || !len || idx >= n) return 0;
    memcpy(buf, arr[idx], len < NOVA_CUSTOM_LEN ? len : NOVA_CUSTOM_LEN);
    buf[len < NOVA_CUSTOM_LEN ? len - 1 : NOVA_CUSTOM_LEN - 1] = 0;
    return 1;
}

static int __init __cfg_init(void)
{
    INIT_DELAYED_WORK(&__cfg_dw, __cfg_dw_fn);
    __cfg_load();
    return 0;
}
late_initcall(__cfg_init);
