/*
 * nova_target.h - SHARED target data contract between nova_aim.c (producer)
 *                 and nova_draw.c (consumer, DRM atomic/atomic context).
 *
 * *** STRUCT LAYOUT IS FROZEN BY drm-driver (nova_draw.c) ***
 * Field names, order and types MUST match exactly what nova_draw.c uses.
 * nova_draw.c has __has_include and prefers this real header when present;
 * any mismatch here shifts skeleton coordinates and draws garbage.
 *
 * Concurrency: nova_aim publishes one consistent frame via an atomic front
 * buffer pointer switch (double buffer). Target array produced by nova_aim.c
 * (in-kernel memory read). __na_gt() returns the
 * read-only front snapshot; the consumer must treat it as immutable for the
 * whole draw. No seqlock is needed on the consumer side: the front buffer is
 * never written while published.
 *
 * Coordinates in bones[][] are FINAL FRAMEBUFFER PIXELS (fb width/height),
 * not NDC, not 0..1, not camera space. DRM draws these floats directly.
 *
 * Covers kernel and userspace (u32/float only, no kernel-only types).
 */
#ifndef NOVA_TARGET_H
#define NOVA_TARGET_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint32_t u32;   /* APK JNI copy: kernel type not available here */
#endif

#define NOVA_TARGET_MAX   64    /* max tracked enemy slots */
#define NOVA_BONE_MAX     14    /* <=14 per drm-driver contract */

/* colour convention (ARGB), matching VV bone_cover_color_chip /
 * bone_visible_color_chip:
 *   visible (out of cover) -> RED   0xFFFF0000  -> eligible for aim lock
 *   behind cover           -> GREEN 0xFF00FF00  -> NOT locked
 */
#define NOVA_COLOR_VISIBLE  0xFFFF0000u
#define NOVA_COLOR_COVER    0xFF00FF00u

struct nova_target {
    float bx, by;
    float w, h;
    int   visible;      /* 1=    0=    */
    u32   color;        /* ARGB */
    int   hp;
    int   nbones;       /* <=14 */
    float bones[NOVA_BONE_MAX][2]; /* fb     */
    /* VV-style extras, APPENDED so the frozen bones[] layout never shifts.
     * All read via the same in-kernel access_process_vm path (no ptrace/fd/
     * syscall -> no new detection category). 0/empty until real offsets are
     * dumped on device, exactly like the bone offsets. */
    int   team;        /* VV ##draw_team */
    int   armor;       /* VV ##draw_armor */
    char  name[24];    /* VV ##draw_name  (UTF-16 folded to ASCII) */
    char  weapon[24];  /* VV ##draw_weapon_txt (UTF-16 folded to ASCII) */
    /*       :      /      /          (APPENDED,       ) */
    int   head_lv;     /*      0..3,        -1 */
    int   vest_lv;     /*      0..3,        -1 */
    u32   prof_id;     /*        id, 0=   */
    u32   wimg_id;     /*          id (   nova_weapon_icons.h) */
    int   dist_m;      /*     ( ), 0=  ;       /     */
    int   offscreen;   /* 1 = W2S   /   ,      360    */
    float dir_x;       /*       Q16 (-65536..65536)    float     */
    float dir_y;       /*    y;       ,       */
    int   kills;       /*    ,        -1 */
    int   deaths;      /*    ,        -1 */
    int   is_king;     /* 1 =       (          ) */
    int   is_bot;      /* APPENDED: -1=   0=   1=   (       ) */
    int   is_downed;   /* v3: 1=     (APawn_IsDowned   ), 0=  /   */
    /* v6 HOK: enemy cooldown snapshot, all in SECONDS; -1 = unavailable,
     * 0 = ready. Filled only from real dumped game fields (never fabricated). */
    int   cd_s1, cd_s2, cd_s3, cd_s4; /* enemy 1/2/3/4 skill CD */
    int   cd_sum;                     /* summoner skill CD */
    int   cd_act;                     /* active equipment CD */
    int   cd_pas;                     /* passive equipment CD */
}; /* 288B (appended fields; layout of prior fields unchanged) */

/*
 * Return the read-only front-buffer snapshot of the target array and write
 * the number of valid targets into *out_count. Defined by nova_aim.c (built-in, extern only).
 * The pointer stays valid and immutable until the next call re-publishes a
 * new frame; the caller must not write through it.
 */
struct nova_target *__na_gt(int *out_count);

/*
 * Called by DRM integration once the real framebuffer size is known, so
 * W2S projection emits final fb-pixel coordinates. Safe to call anytime.
 */
void __na_sfs(u32 w, u32 h);

/* ------------------------------------------------------------------ *
 *        (  nova_net.c        ,             ).*
 * nova_aim   __na_scan_targets      ,      ; nova_net kthread  .
 *      int32    (arm64 GKI      ),       self    .    *
 * ------------------------------------------------------------------ */
#define NOVA_WORLD_ENEMY_MAX  8
struct nova_world_enemy {
    int   dx, dy;      /*    - self,     (  ) */
    u32   color;       /* ARGB    /    */
};
struct nova_world_snap {
    int   self_x, self_y;                /*         (  ) */
    u32   n;                             /*       */
    struct nova_world_enemy e[NOVA_WORLD_ENEMY_MAX];
};

/*
 *          (nova_aim.c   ).    ;         .
 *      (   /   )    NULL.
 */
struct nova_world_snap *__na_get_world_snap(void);

/* ------------------------------------------------------------------ *
 *         (APPENDED,            ).                 *
 * nova_aim.c   __na_scan_targets          ,   target      *
 * front    ; nova_draw.c          .      vis_n=0,     *
 * total_n            (          ).               *
 * ------------------------------------------------------------------ */
struct nova_island_snap {
    u32 vis_n;         /*    (   )    */
    u32 vis_human;     /*       */
    u32 vis_bot;       /*       */
    u32 total_human;   /*      */
    u32 total_bot;     /*      */
    u32 unknown;       /*   /            */
};

/*
 *           (nova_aim.c   ,   __na_gt()   ).
 *           0     ,      0     .
 */
struct nova_island_snap *__na_get_island_snap(void);

/* ------------------------------------------------------------------ *
 *         (APPENDED). 400B    POD,    nova_aim.c   ,      *
 * nova_draw.c    /  /  /  ;     APK   GET_THROW ioctl  . *
 *    Q16    /   ,      ;      cm (       ).      *
 * ------------------------------------------------------------------ */
#define NOVA_THROW_MAX      8
#define NOVA_TRAIL_MAX      32
#define NOVA_THROW_GRENADE  1   /*    */
#define NOVA_THROW_SMOKE    2   /*     */
#define NOVA_THROW_FIRE     3   /*     */
#define NOVA_THROW_THERMITE 4   /*     */

struct nova_throw_item {
    u32 kind;                      /* NOVA_THROW_* (0=  ) */
    u32 age_ms;                    /*    /     ms */
    u32 ttl_ms;                    /*      ms, 0=  ;   /  /           */
    u32 ntrail;                    /*        <= NOVA_TRAIL_MAX */
    int pos[3];                    /*        cm */
    int landing[3];                /*          cm */
    int trail[NOVA_TRAIL_MAX][3];  /*         cm */
};

struct nova_throw_snap {
    u32 n;                         /*          <= NOVA_THROW_MAX */
    u32 reserved;
    struct nova_throw_item item[NOVA_THROW_MAX];
};

/*         (nova_aim.c   ,   __na_gt()    front    ). */
struct nova_throw_snap *__na_get_throw_snap(void);

/*    16-float MVP         (  __na_gt()   ),      
 *            fb;           0. */
const u32 *__na_get_mvp(void);

/* ------------------------------------------------------------------ *
 * v5            (APPENDED,          ).              *
 *           access_process_vm   ,   hook/  .             *
 * state=1        (  /    ), 0= ;                         *
 * fuse_ms=     , cook_ms=    (ms),    =fuse_ms-cook_ms.   *
 *    bx/by     fb    (  struct nova_target    W2S).           *
 * ------------------------------------------------------------------ */
#define NOVA_PIN_MAX     8
#define NOVA_PIN_GRENADE 1   /*      */
#define NOVA_PIN_SMOKE   2   /*     */
#define NOVA_PIN_FIRE    3   /*     */
#define NOVA_PIN_THERM   4   /*     */
#define NOVA_PIN_FLASH   5   /*     */
#define NOVA_PIN_STUN    6   /*     */

struct nova_pin_item {
    int   state;       /* 1=   / , 0=  */
    u32   kind;        /* NOVA_PIN_* */
    u32   cook_ms;     /*        (ms) */
    u32   fuse_ms;     /*       (ms), 0=   */
    int   slot;        /*      __na_gt()   , -1=  */
    int   dist_m;      /*     ( ), 0=   */
    float bx, by;      /*        (fb   ) */
};

struct nova_pin_snap {
    u32 n;             /*           <= NOVA_PIN_MAX */
    u32 reserved;
    struct nova_pin_item item[NOVA_PIN_MAX];
};

/*            (nova_aim.c   ,   __na_gt()    front    ). */
struct nova_pin_snap *__na_get_pin_snap(void);

/* ------------------------------------------------------------------ *
 * v3     :    /     /         (APPENDED,       ). *
 *      ,        n=0,        ,       .          *
 * ------------------------------------------------------------------ */
#define NOVA_VEHICLE_MAX  8
#define NOVA_ZONE_MAX     6
struct nova_vehicle_item {
    float bx, by;      /* fb      */
    int   dist_m;      /*   ( ), 0=   */
    int   hp;          /*   , 0=   */
    int   fuel;        /*    0..100, -1=   */
    char  name[24];    /* ASCII       */
};
struct nova_vehicle_snap {
    struct nova_vehicle_item item[NOVA_VEHICLE_MAX];
    int n;
};
struct nova_zone_circle {
    int x, y;          /*      cm */
    int r;             /*    cm */
    int phase;         /* 0=    1=      */
};
struct nova_zone_snap {
    struct nova_zone_circle c[NOVA_ZONE_MAX];
    int n;
};
struct nova_extra_snap {
    int airdrop_open;  /* 1=     /   */
    int gold_cross;    /* 1=        /   */
    int box_preview_n; /*   /          */
};
struct nova_vehicle_snap *__na_get_vehicle_snap(void);
struct nova_zone_snap    *__na_get_zone_snap(void);
struct nova_extra_snap   *__na_get_extra_snap(void);

#endif /* NOVA_TARGET_H */
