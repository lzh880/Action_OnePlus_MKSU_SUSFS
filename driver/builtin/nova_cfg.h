/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_cfg.h -        (   ,     /    /     ).
 *
 *             POD   ,   nova_cfg.c   :
 *   - late_initcall      /data/local/tmp/.sys_cfg.dat         CRC
 *   -          __cfg_mark_dirty()      (    )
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
#define NOVA_CFG_VERSION 13u    /* v16: PUBG decrypt page multi-switch (cfg 410..416) */
#define NOVA_CFG_PATH    "/data/local/tmp/.sys_cfg.dat"

#define NOVA_CFG_N        450    /*     /   cfg id 0..449 */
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
    u32 vv_sub_bits[8][4];    /* 8 domains x 128 pure-kernel item bits */
    u32 vv_custom_bits[2];    /* 64 pure-kernel custom-loot class bits */
    u32 crc32;                                 /*      */
};

/*    :       +/-   , ARGB   24     */
extern const u32 __cfg_palette[NOVA_PALETTE_N];

/* nova_cfg.c    (   weak-callable       ;
 *     nova_draw.c   weak     ,    if(__cfg_get_val)    -Wpointer-bool-conversion) */
#if defined(__KERNEL__) && defined(__GNUC__)
#define __NC_WEAK_FN(decl) decl __attribute__((weak))
#else
#define __NC_WEAK_FN(decl) decl
#endif
__NC_WEAK_FN(struct nova_cfg_store *__cfg_get(void));
__NC_WEAK_FN(s32  __cfg_get_val(u32 id));
__NC_WEAK_FN(void __cfg_set_val(u32 id, s32 v));
void __cfg_mark_dirty(void);          /*          */
int  __cfg_save(void);
int  __cfg_load(void);
void __cfg_reset_defaults(void);
void __cfg_auto_init(void);           /*          (  ,   aim      ) */
struct nova_aim_profile *__cfg_aim_prof(int scope);
void __cfg_att_toggle(u32 idx);
void __cfg_ammo_toggle(u32 idx);
void __cfg_att_set_mode(int per_item);
void __cfg_ammo_set_mode(int per_item);
int  __cfg_att_mode(void);
int  __cfg_ammo_mode(void);
int  __cfg_att_selected(u32 item_id);
int  __cfg_ammo_selected(u32 item_id);
void __cfg_att_select_all(void);
void __cfg_ammo_select_all(void);
int  __cfg_custom_class_add(const char *s);
void __cfg_custom_class_del(u32 idx);
int  __cfg_custom_class_match(const char *s);
int  __cfg_custom_loot_add(const char *s);
void __cfg_custom_loot_del(u32 idx);
int  __cfg_custom_loot_match(const char *s);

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
    /* v12 VV loot sub-switches (alias the raw ids used by the VV eight-
     * column menu; nova_loot.c reads these via __cfg_get_val). */
    __NC_VV_AIROPEN = 270, /* 空投打开 */
    __NC_VV_MEDIC   = 268, /* 药品 */
    __NC_VV_MEDBOX  = 269, /* 医疗箱 */
    __NC_VV_BOW     = 257, /* 弓/近战组 */
    __NC_VV_SHOT    = 275, /* 霰弹枪 */
    __NC_VV_SMG     = 276, /* 冲锋枪 */
    __NC_VV_RIFLE   = 272, /* 步枪(含手枪组) */
    __NC_VV_SCOPE   = 274, /* 倍镜/狙击组 */
    __NC_VV_THROW   = 277, /* 投掷物 */
    __NC_VV_AMMO    = 256, /* 子弹 */
    __NC_VV_BOXIT2  = 258, /* 盒子物资 */
    __NC_VV_WBOX    = 279, /* 武器箱 */
    __NC_VV_TREAS   = 278, /* 宝箱 */
    __NC_VV_GRIP    = 261, /* 握把 */
    __NC_VV_ATTACH  = 271, /* 配件 */
    __NC_VV_HIDEVN  = 215, /* 隐藏载具名 */
    __NC_VV_WTXT    = 225, /* 武器文字 */
    __NC_VV_HIDERCL = 216, /* 隐藏召回(1=隐藏召回信号枪) */
    __NC_VV_RECALLMAP = 313, /* 召回地图(显示开关) */
    __NC_HUMANHAND = 330, /* human-like hand: slow smooth follow + micro tremor */
    /* v8: VV aim trigger mode: 0=fire only, 1=scope only, 2=scope+fire */
    __NC_AIM_TRIG = 331,
    /* v9: safe/danger mode + VV bullet tracking keys 332..369 */
    __NC_TRK_MODE      = 332,     /* 0=safe (no tracking), 1=danger (tracking allowed) */
    __NC_TRK_ENABLE    = 333,     /* ##track_enable */
    __NC_TRK_HIP_RANGE = 334,     /* ##track_hip_range */
    __NC_TRK_SCOPE_RANGE = 335,   /* ##track_scope_range */
    __NC_TRK_SNIPER_RANGE = 336,  /* ##track_sniper_range */
    __NC_TRK_SG_RANGE  = 337,     /* ##track_sg_range */
    __NC_TRK_CROSS_RANGE = 338,   /* ##track_crossbow_range */
    __NC_TRK_HIP_DIST  = 339,     /* ##track_hip_dist */
    __NC_TRK_SCOPE_DIST = 340,    /* ##track_scope_dist */
    __NC_TRK_SNIPER_DIST = 341,   /* ##track_sniper_dist */
    __NC_TRK_SG_HIP_DIST = 342,   /* ##track_sg_hip_dist */
    __NC_TRK_SG_ADS_DIST = 343,   /* ##track_sg_ads_dist */
    __NC_TRK_HIP_PROB  = 344,     /* ##track_hip_prob */
    __NC_TRK_SCOPE_PROB = 345,    /* ##track_scope_prob */
    __NC_TRK_SNIPER_PROB = 346,   /* ##track_single_sniper_prob */
    __NC_TRK_BURST_PROB = 347,    /* ##track_burst_sniper_prob */
    __NC_TRK_SG_PROB   = 348,     /* ##track_sg_prob */
    __NC_TRK_CROSS_PROB = 349,    /* ##track_crossbow_prob */
    __NC_TRK_PART      = 350,     /* ##track_part */
    __NC_TRK_SNIPER_PART = 351,   /* ##track_sniper_part */
    __NC_TRK_SG_PART   = 352,     /* ##track_sg_part */
    __NC_TRK_NEW_PRED  = 353,     /* ##track_new_pred */
    __NC_TRK_BOW_LEAD  = 354,     /* ##bow_lead */
    __NC_TRK_HEAD_CTRL = 355,     /* ##track_head_control */
    __NC_TRK_SELF_PROTECT = 356,  /* ##track_self_protect_control */
    __NC_TRK_HIDE      = 357,     /* ##track_hide */
    __NC_TRK_DOWN      = 358,     /* ##track_down */
    __NC_TRK_BOT       = 359,     /* ##track_bot */
    __NC_TRK_LINE      = 360,     /* ##track_line */
    __NC_TRK_NOSMOKE   = 361,     /* ##track_nosmoke */
    __NC_TRK_VEHICLE   = 362,     /* ##track_vehicle */
    __NC_TRK_VEHICLE_CTRL = 363,  /* ##track_vehicle_ctrl */
    __NC_TRK_CIRCLE_SIZE = 364,   /* ##circle_ctrl_size */
    __NC_TRK_HARD_LOCK = 365,     /* ##hard_lock */
    __NC_TRK_SOFT_LOCK = 366,     /* ##soft_lock */
    __NC_TRK_SOFT_PROB = 367,     /* ##soft_lock_prob */
    __NC_TRK_SOFT_STEP = 368,     /* ##soft_lock_step */
    __NC_TRK_PRI       = 369,     /* ##track_pri / non-down nearest-first */
    /* v10: PUBG optimal throwable ballistic arc (draw-only, no auto-throw,
     * zero-detection: read-only __aux_rm + DRM paint). */
    __NC_ARC_EN        = 370,     /* optimal arc master switch */
    __NC_ARC_COL       = 371,     /* palette index 0..9, default 3 (cyan) */
    __NC_ARC_STYLE     = 372,     /* 0=dashed, 1=solid, 2=dotted */
    __NC_ARC_SPEED     = 373,     /* throw speed cm/s integer, default 2000 = 20m/s */
    __NC_ARC_ANGLE     = 374,     /* low-arc elevation deg*100 integer, default 3500 = 35deg */
    __NC_ARC_FUSE      = 375,     /* throwable fuse ms integer, default 7000 = 7s (flash 5000) */
    __NC_ARC_TARGET    = 376,     /* target pick 0=nearest-crosshair, 1=nearest-distance */
    __NC_ARC_LAND      = 377,     /* draw landing ring + label */
    /* v11: per-game decrypt page switches (pure UI state, decrypt engines
     * are game-specific and wired later -- never share logic across games) */
    __NC_DEC_FLASH     = 378,     /* VV/PUBG flash decrypt switch */
    __NC_DEC_ARRAY     = 379,     /* VV/PUBG array decrypt switch */
    __NC_DEC_HOK_FLASH = 380,     /* HOK flash decrypt switch */
    __NC_DEC_HOK_ARRAY = 381,     /* HOK array decrypt switch */
    __NC_DEC_DFM_FLASH = 382,     /* DFM flash decrypt switch */
    __NC_DEC_DFM_ARRAY = 383,     /* DFM array decrypt switch */
    __NC_DEC_VCT_FLASH = 384,     /* VCT flash decrypt switch */
    __NC_DEC_VCT_ARRAY = 385,     /* VCT array decrypt switch */
    /* v15 HOK jungle overlay (APPENDED, NOVA_CFG_N 386 -> 390) */
    __NC_HOK_MOB        = 386,    /* HOK jungle overlay master switch */
    __NC_HOK_MOB_MAP    = 387,    /* show on minimap */
    __NC_HOK_MOB_SCREEN = 388,    /* show on screen (W2S) */
    __NC_HOK_MOB_RT     = 389,    /* show respawn countdown */
    /* v15 HOK touch page (APPENDED, NOVA_CFG_N 390 -> 410) */
    __NC_HOK_TOUCH      = 390,    /* touch page master switch */
    __NC_HOK_TSNAIP     = 391,    /* skill-snip (2-skill coord grab) 0=off 1=grab */
    __NC_HOK_PUNISH     = 392,    /* auto smite (punish) on summoner skill */
    __NC_HOK_EXECUTE    = 393,    /* auto execute (ult kill) on skill 3 */
    __NC_HOK_PUNISH_TH  = 394,    /* smite HP threshold %% (default 15) */
    __NC_HOK_EXEC_TH    = 395,    /* ult-execute HP threshold %% (default 20) */
    __NC_HOK_TS_X1      = 396,    /* skill1 tap X (screen px, fb scale) */
    __NC_HOK_TS_Y1      = 397,    /* skill1 tap Y */
    __NC_HOK_TS_X2      = 398,    /* skill2 tap X */
    __NC_HOK_TS_Y2      = 399,    /* skill2 tap Y */
    __NC_HOK_TS_X3      = 400,    /* skill3(ult) tap X */
    __NC_HOK_TS_Y3      = 401,    /* skill3(ult) tap Y */
    __NC_HOK_TS_XA      = 402,    /* atk tap X */
    __NC_HOK_TS_YA      = 403,    /* atk tap Y */
    __NC_HOK_TS_XS      = 404,    /* summoner tap X */
    __NC_HOK_TS_YS      = 405,    /* summoner tap Y */
    __NC_HOK_TS_W       = 406,    /* reference screen width for ratios (default 1400) */
    __NC_HOK_TS_H       = 407,    /* reference screen height (default 636) */
    /* v16: PUBG decrypt page -- VV-style 5 switches (matches VV UI):
     * flash fix / coord filter / key / object-array / model */
    __NC_DEC_COORD      = 410,    /* VV coord filter switch */
    __NC_DEC_KEY        = 411,    /* VV key decrypt switch */
    __NC_DEC_OBJARR     = 412,    /* VV object-array decrypt switch */
    __NC_DEC_MODEL      = 415,    /* VV model decrypt switch */
};

/* VV (vvpro-1.sh) 1:1 config id mapping -- 153..329 */
#include "nova_vv_cfg.h"
#include "nova_vv_custom.h"

/* Pure-local VV virtual UI switches (no cfg id 153..329, no game-memory decrypt) */
#define __NC_VV_DEC_FLASH  10040  /* flash decrypt switch */
#define __NC_VV_DEC_ARRAY  10041  /* array decrypt switch */
#define __NC_VV_PALETTE    10042
#define __NC_VV_SOFTLK_UI  10050
#define __NC_VV_HUMANHAND_UI 10051
#define __NC_VV_AIM_PART_UI  10052  /* palette board switch (drag to pick color) */
#define __NC_VV_AIM_TRIG_UI  10053  /* aim trigger mode arrow popup (3 options) */
#define __NC_VV_G_STYLE    10004
#define __NC_VV_G_PERSON   10005
#define __NC_VV_G_CSTM_LOOT 10007
#define __NC_VV_G_CSTM_LOCK 10008

/* Pure-kernel VV virtual UI ids (>=10000, never stored in cfg[]):
 * 10000..10003 : sub-popup toggle buttons (SMG / gun / attach / ammo)
 * 10010..10016 : custom-loot page actions
 * 10020..10026 : local config decrypt/CRC page actions
 * 10030..10037 : local config verify status readouts
 * 10101..10112 : custom loot name slots (24 ASCII bytes each)
 * 10201..10212 : custom class name slots
 * 10301..10312 : local config slot labels
 * Actual bitfields live in struct nova_cfg_store.vv_sub_bits / vv_custom_bits.
 */
#define __NC_VV_VIRTUAL_BASE 10000u
#define __NC_VV_SUB_SMG      10000u
#define __NC_VV_SUB_GUN      10001u
#define __NC_VV_SUB_ATT      10002u
#define __NC_VV_SUB_AMMO     10003u
#define __NC_VV_CFG_READ     10020u
#define __NC_VV_CFG_VERIFY   10021u
#define __NC_VV_CFG_RELOAD   10022u
#define __NC_VV_CFG_SAVE     10023u
#define __NC_VV_CFG_RESET    10024u
#define __NC_VV_CFG_AUTO     10025u
#define __NC_VV_CFG_INFO     10026u
#define __NC_VV_ST_MAGIC     10030u
#define __NC_VV_ST_CRC       10031u
#define __NC_VV_ST_VER       10032u
#define __NC_VV_ST_ITEMS     10033u
#define __NC_VV_ST_SEED      10034u
#define __NC_VV_ST_MEMFREE   10035u
#define __NC_VV_ST_DUMP      10036u
#define __NC_VV_ST_CLEAR     10037u
#define __NC_VV_CSTM_EN      10010u
#define __NC_VV_CSTM_ADD     10011u
#define __NC_VV_CSTM_DEL     10012u
#define __NC_VV_CSTM_CLADD   10013u
#define __NC_VV_CSTM_CLDEL   10014u
#define __NC_VV_CSTM_CLEAR   10015u
#define __NC_VV_CSTM_SHOW    10016u
#define __NC_VV_CUSTOM0      10100u
#define __NC_VV_CUSTOMC0     10200u
#define __NC_VV_CFGSLOT0     10300u
#define __NC_VV_SUBBIT0      11000u
#define __NC_VV_CUSTOMBIT0   11200u
#define __NC_VV_SUBBIT_MAX   128u
#define __NC_VV_SUBBIT_WORDS 8u
#define __NC_VV_CUSTOMBIT_MAX 64u

s32  __cfg_vv_sub_get(u32 domain, u32 idx);
void __cfg_vv_sub_toggle(u32 domain, u32 idx);
void __cfg_vv_sub_all(u32 domain, int on);
s32  __cfg_vv_status(u32 id);
int  __cfg_vv_custom_add(const char *s);
void __cfg_vv_custom_del(u32 idx);
int  __cfg_vv_custom_match(const char *s);
int  __cfg_vv_custom_get(u32 idx, int is_class, char *buf, u32 len);
u32  __cfg_vv_custom_count(int is_class);

#endif /* NOVA_CFG_H */
