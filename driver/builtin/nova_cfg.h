/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_cfg.h -        (   ,     /    /     ).
 *
 *             POD   ,   nova_cfg.c   :
 *   - late_initcall      /data/local/tmp/nova_cfg.bin         CRC
 *   -          __ncfg_mark_dirty()      (    )
 *   -       nova_aim.c      ,        (     )
 *
 *   :           ,           /  hook/   .
 *         (arm64 GKI -mgeneral-regs-only,      ).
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
#define NOVA_CFG_VERSION 5u     /* v5:    cfg 145..149 (        :   /    /   ) */
#define NOVA_CFG_PATH    "/data/local/tmp/nova_cfg.bin"

#define NOVA_CFG_N        160    /*     /   cfg id 0..159 */
#define NOVA_CUSTOM_N     24     /*        /         24   */
#define NOVA_CUSTOM_LEN   24     /*    ASCII          */
#define NOVA_PALETTE_N    10     /*          */

/*       : 0=  (hip) 1=  (scope).
 *    Q16   ; 0 =       ,   0 =        . */
#define NOVA_AIM_PROFILE_N 2
struct nova_aim_profile {
    s32 ease_k;      /*      Q16 ( = )    786432 */
    s32 max_step;    /*      Q16      786432 */
    s32 hit_lo;      /*        Q16    26214 (0.4) */
    s32 react_ms;    /*            60 */
    s32 range_m;     /*         , 0=   */
    s32 fov_px;      /*            , 0=   */
};

struct nova_cfg_store {
    u32 magic;
    u32 version;
    s32 cfg[NOVA_CFG_N];                       /*  /    */
    struct nova_aim_profile aim[NOVA_AIM_PROFILE_N];
    u32 color_visible;                         /* ARGB     (    ) */
    u32 color_cover;                           /* ARGB     */
    u32 color_back;                            /* ARGB       */
    u32 color_loot;                            /* ARGB        */
    u32 att_mask[2];                           /* 39 bit        */
    u32 ammo_mask[1];                          /* 7 bit        */
    s32 loot_text_scale;                       /*        1..3 */
    s32 loot_max_dist;                         /*        m */
    s32 back_scale;                            /*        1..4 */
    s32 back_max_dist;                         /*        m */
    char custom_class[NOVA_CUSTOM_N][NOVA_CUSTOM_LEN]; /*          */
    char custom_loot[NOVA_CUSTOM_N][NOVA_CUSTOM_LEN];  /*         */
    u32 custom_class_n;
    u32 custom_loot_n;
    u32 crc32;                                 /*      */
};

/*    :       +/-   , ARGB   24     */
extern const u32 __ncfg_palette[NOVA_PALETTE_N];

/* nova_cfg.c    (   weak-callable       ;
 *     nova_draw.c   weak     ,    if(__ncfg_get_val)    -Wpointer-bool-conversion) */
#if defined(__KERNEL__) && defined(__GNUC__)
#define __NC_WEAK_FN(decl) decl __attribute__((weak))
#else
#define __NC_WEAK_FN(decl) decl
#endif
__NC_WEAK_FN(struct nova_cfg_store *__ncfg_get(void));
__NC_WEAK_FN(s32  __ncfg_get_val(u32 id));
__NC_WEAK_FN(void __ncfg_set_val(u32 id, s32 v));
void __ncfg_mark_dirty(void);          /*          */
int  __ncfg_save(void);
int  __ncfg_load(void);
void __ncfg_reset_defaults(void);
void __ncfg_auto_init(void);           /*          (  ,   aim      ) */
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

/* cfg id    (nova_draw.c / nova_aim.c / nova_loot.c   ,     ) */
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
    /* 1      + 2      + 3      */
    __NC_COVC = 45,   /*        */
    __NC_COVH = 46,   /*      (       /  ) */
    __NC_BACK = 47,   /*    360       */
    __NC_BKSZ = 48,   /*        (1..4) */
    __NC_BKDS = 49,   /*        (10..300m) */
    __NC_VCOL = 50,   /*        */
    __NC_CCOL = 51,   /*        */
    __NC_BCOL = 52,   /*        */
    /* 4        */
    __NC_AIRD = 53,   /*    */
    __NC_BOXIT = 54,  /*      */
    __NC_GOLD = 55,   /*    */
    __NC_FLAR = 56,   /*    /     */
    __NC_SFLR = 57,   /*   (  )    */
    __NC_CSTM = 58,   /*          */
    __NC_TXTZ = 59,   /*        (1..3) */
    __NC_LSTD = 60,   /*          (10..300m) */
    __NC_LCOL = 61,   /*         */
    __NC_CSUB = 62,   /*             */
    __NC_CLSUB = 63,  /*           */
    /* 5-9         +   /    */
    __NC_HSML = 64,   /*      0..100 */
    __NC_HSPD = 65,   /*      0..100 */
    __NC_HRNG = 66,   /*      0..100 (    %) */
    __NC_HDST = 67,   /*      0..300m */
    __NC_SSML = 68,   /*      0..100 */
    __NC_SSPD = 69,   /*      0..100 */
    __NC_SRNG = 70,   /*      0..100 */
    __NC_SDST = 71,   /*      0..300m */
    __NC_SNIP = 72,   /*      (   ) */
    __NC_SHOT = 73,   /*     */
    __NC_DRAG = 74,   /*      (      ) */
    __NC_CLSL = 75,   /*        */
    __NC_SCOPE = 76,  /*          (0=    1=   ) */
    /* 10-12      /      /       */
    __NC_ASAVE = 77,  /*        (   1) */
    __NC_AINIT = 78,  /*          (   1) */
    /*     :    /      /          */
    __NC_HHEAD = 79,  /*        (draw headgear) */
    __NC_HVEST = 80,  /*        (draw vest) */
    __NC_PROF  = 81,  /*        (draw super-body class) */
    __NC_WIMG  = 82,  /*            (draw held weapon icon) */
    __NC_TEAMG = 83,  /*          (      ,         ) */
    __NC_KD    = 84,  /*    KD (  /   ) */
    __NC_KING  = 85,  /*       (       ) */
    __NC_PATROL= 86,  /*      (        /       ) */
    __NC_SHARE2 = 87, /*         (  cfg5   ,       ) */
    __NC_SHRNG = 88,  /*          (25/50/100/200m) */
    __NC_SHSRC = 89,  /*         0=     1=   */
    /*          (        :     +    ,       ) */
    __NC_QSC   = 90,  /*       (0=  1= ) */
    __NC_QSB   = 91,  /*   /          (          ) */
    __NC_QSX   = 92,  /*        X    (fb   ) */
    __NC_QSY   = 93,  /*        Y    (fb   ) */
    __NC_QSD   = 94,  /*        ms (   45, 20..200) */
    __NC_QFB   = 95,  /*   /          (          ) */
    __NC_QFX   = 96,  /*        X    (fb   ) */
    __NC_QFY   = 97,  /*        Y    (fb   ) */
    __NC_QSV   = 98,  /*           (   1,       ) */
    /*     +       (cfg 100..127,          ) */
    __NC_ISLAND = 100, /*        (      :      /   +     ) */
    __NC_ISCOL  = 101, /*         0..9 (   ) */
    __NC_THROW  = 102, /*        +    +       */
    __NC_GRNR   = 103, /*        Q16   (   700 = 7.0m, 1..2000) */
    __NC_THRN   = 104, /*        (   24, 6..48) */
    __NC_SMOKE  = 105, /*      +      */
    __NC_SMR    = 106, /*      Q16   (   1500 = 15.0m) */
    __NC_SMT    = 107, /*          (   20) */
    __NC_FIRE   = 108, /*       +      */
    __NC_FIR    = 109, /*       Q16   (   600 = 6.0m) */
    __NC_FIT    = 110, /*           (   10) */
    __NC_THERM  = 111, /*       +      */
    __NC_ALUR   = 112, /*       Q16   (   800 = 8.0m) */
    __NC_ALUT   = 113, /*           (   15) */
    __NC_THD    = 114, /*             (   120, 0=  ) */
    __NC_THRCOL = 115, /*   /       (   0= ) */
    __NC_SMKCOL = 116, /*        (   7= ) */
    __NC_FIRCOL = 117, /*         (   5= ) */
    __NC_ALUCOL = 118, /*         (   4= ) */
    __NC_THSRC  = 119, /*       : 0=       1=    (  +cfg  ) */
    __NC_THANG  = 120, /*        Q16  /  (   2000 = 20m/s) */
    __NC_THP    = 121, /*        Q16   (   3000 = 30 ) */
    __NC_THS    = 122, /*          Q16   (   200 = 2.0s) */
    /* 123..159:        +    +   /  /  /    (v3) */
    __NC_GYRO   = 123, /*            (   0) */
    __NC_GYRO_GAIN = 124, /*         0..100 (   40) */
    __NC_GYRO_ADAPT = 125, /*         (         ) 0/1 */
    __NC_AWEAPON = 126, /*        +    ->           */
    __NC_SOFTLK = 127, /*      (0=   1=  ;    0=  ) */
    __NC_NODN   = 128, /*        (1=    ,      ) */
    __NC_BPREV  = 129, /*   /         (  <=100m,     ) */
    __NC_AOPEN  = 130, /*          (    ) */
    __NC_GCROSS = 131, /*             */
    __NC_VEH    = 132, /*      (  /  /  /  /      ) */
    __NC_ZONE   = 133, /*       (   +     ) */
    __NC_VISR   = 134, /*          (    ) +          */
    /* 135..159:    /         +      +      (v4) */
    __NC_RLIST    = 135, /*            (       ) */
    __NC_RLIST_FX = 136, /*       : 1=     , 0=   /   */
    __NC_RLIST_X  = 137, /*       X    (0=    ) */
    __NC_RLIST_Y  = 138, /*       Y    (0=    ) */
    __NC_RLIST_W  = 139, /*        (0=   440) */
    __NC_RLIST_H  = 140, /*        (0=   380) */
    __NC_RLIST_BG = 141, /*          0..100 (0=    100=   ) */
    __NC_RLIST_MK = 142, /*       :     +   (  1) */
    __NC_RLIST_DIST = 143, /*       /      ( , 0=  ;      ) */
    __NC_RLIST_DBG = 144, /*       :           (  0) */
    /* 145..159:          (v5,     ,   hook/  ) */
    __NC_PINWARN   = 145, /*             (  1) */
    __NC_PINTXT    = 146, /*      +         +     (  1) */
    __NC_PINDIST   = 147, /*          (  80, 0=  ) */
    __NC_PINC      = 148, /*        0..9 (  0= ) */
    __NC_PINCDBG   = 149, /*   :       /  /    (  0) */
    /* v6 HOK: 150..153 (real-visibility gate + enemy CD readout) */
    __NC_VGATE     = 150, /* HOK true-visibility gate (FB red box) */
    __NC_HOKCD     = 151, /* HOK enemy CD readout (1/2/3/4+SUM+ACT+PAS) */
    __NC_HOKGT     = 152, /* HOK skill gate on real visibility */
};

#endif /* NOVA_CFG_H */
