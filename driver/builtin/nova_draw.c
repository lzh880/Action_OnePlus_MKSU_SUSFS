/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Built-in scanout composition helper.
 *
 * Paints a configurable HUD directly into the framebuffer that the DRM
 * atomic commit is about to scan out. No SurfaceFlinger layer, no new
 * /dev/dri node, no game-process memory touch, no module object.
 *
 * All globals are static +   (__zq_*); no pr_* anywhere; no MODULE_*
 * metadata; no module_exit. late_initcall only.
 *
 * GLOBAL STATE OWNERSHIP:
 *   HUD state + config are process-independent global statics. The APK only
 *   issues ioctl commands and may be killed/swiped away at any time; the HUD
 *   keeps painting and the panel stays interactive. Only an explicit EXIT
 *   ioctl, volume-down long-press, or HUD-panel exit-button tap turns it off.
 *
 * INPUT HOOK (v6.12 drivers/input/input.c verified):
 *   We use input_handler.filter (NOT .event). input_handler_check_methods()
 *   enforces exactly one of filter/events/event. filter returning true removes
 *   the event from the delivered set -> the game/evdev never sees it. Filters
 *   are placed at the HEAD of dev->h_list, so we run before evdev. Volume keys
 *   are handled then PASSED (return false) -> system volume intact.
 *
 * PRIMARY PAINT PATH: source hook in msm_atomic_commit_tail() after planes
 *   commit, before flush/scanout (process context, may sleep). See design doc.
 * FALLBACK PAINT PATH: kretprobe -> ref grab -> schedule_work (no sleep in
 *   probe context).
 *
 * Verified against torvalds/linux v6.12:
 *   include/linux/input.h            struct input_handler / filter / register
 *   drivers/input/input.c            input_handler_check_methods / filter path
 *   include/uapi/linux/input-event-codes.h  KEY_VOLUMEUP/DOWN, BTN_TOUCH, ABS_MT_*
 *   include/linux/hrtimer.h          hrtimer_init/start/try_to_cancel
 *   include/drm/drm_gem_framebuffer_helper.h  drm_gem_fb_* vmap/access
 *   drivers/gpu/drm/msm/msm_atomic.c  msm_atomic_commit_tail ordering
 */
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/io.h>
#include <linux/dma-direction.h>
#include <linux/bitops.h>
#include <linux/workqueue.h>
#include <linux/compiler.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/input.h>
#include <linux/input-event-codes.h>
#include <linux/hrtimer.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/time.h>
#include <linux/thermal.h>

#include <drm/drm_atomic.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_plane.h>
#include <drm/drm_crtc.h>
#include <drm/drm_device.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_fourcc.h>

#include "nova_draw.h"
#include "nova_cfg.h"
#include "nova_vv_layout.h"
#include "nova_vv_sub_items.h"
#include "nova_vv_style_items.h"
#include "nova_vv_custom.h"
#include "nova_loot.h"
#include "nova_loot_catalog.h"
#include "nova_weapon_icons.h"

/* ------------------------------------------------------------------ */
/* target sight interface (shared with nova_aim.c).                    */
/* nova_target.h may not be landed yet: use __has_include with a local  */
/* mirror of the agreed layout. ALIGN TO THE REAL HEADER ON MERGE.     */
/* ------------------------------------------------------------------ */
#if defined(__has_include)
#  if __has_include("nova_target.h")
#    include "nova_target.h"
#    define __ZQ_TARGET_H_PRESENT 1
#  endif
#  if __has_include("nova_net.h")
#    include "nova_net.h"     /*        peer    */
#  endif
#endif

#ifndef __ZQ_TARGET_H_PRESENT
/* Mirror of the agreed struct -- REPLACE with nova_target.h on merge. */
struct nova_target {
    float bx, by;          /* box center, screen/fb pixels */
    float w, h;            /* box size */
    int   visible;         /* 1=visible(red) 0=covered(green) */
    u32   color;           /* ARGB */
    int   hp;
    int   nbones;          /* valid bone count (<=14) */
    float bones[14][2];    /* bone points, screen/fb pixels */
    /* VV-style extras, appended so the frozen bones[] layout never shifts */
    int   team;            /* VV ##draw_team */
    int   armor;           /* VV ##draw_armor */
    char  name[24];        /* VV ##draw_name  (ASCII-folded) */
    char  weapon[24];      /* VV ##draw_weapon_txt (ASCII-folded) */
};
#define NOVA_COLOR_VISIBLE  0xFFFF0000u
#define NOVA_COLOR_COVER    0xFF00FF00u
#define NOVA_WORLD_ENEMY_MAX 8
struct nova_world_enemy { int dx, dy; u32 color; };
struct nova_world_snap {
    int self_x, self_y;
    u32 n;
    struct nova_world_enemy e[NOVA_WORLD_ENEMY_MAX];
};
struct nova_island_snap {
    u32 vis_n, vis_human, vis_bot, total_human, total_bot, unknown;
};
#define NOVA_THROW_MAX      8
#define NOVA_TRAIL_MAX      32
#define NOVA_THROW_GRENADE  1
#define NOVA_THROW_SMOKE    2
#define NOVA_THROW_FIRE     3
#define NOVA_THROW_THERMITE 4
struct nova_throw_item {
    u32 kind, age_ms, ttl_ms, ntrail;
    int pos[3], landing[3];
    int trail[NOVA_TRAIL_MAX][3];
};
struct nova_throw_snap {
    u32 n, reserved;
    struct nova_throw_item item[NOVA_THROW_MAX];
};
#define NOVA_PIN_MAX     8
#define NOVA_PIN_GRENADE 1
#define NOVA_PIN_SMOKE   2
#define NOVA_PIN_FIRE    3
#define NOVA_PIN_THERM   4
#define NOVA_PIN_FLASH   5
#define NOVA_PIN_STUN    6
struct nova_pin_item {
    int state;
    u32 kind, cook_ms, fuse_ms;
    int slot, dist_m;
    float bx, by;
};
struct nova_pin_snap {
    u32 n, reserved;
    struct nova_pin_item item[NOVA_PIN_MAX];
};
extern const u32 *__na_get_mvp(void);
#endif

/* CJK font header is generated into driver/builtin and copied by the inject
 * step; include unconditionally (guarded inside the header). */
#include "nova_cjk_font.h"

/* weak: link succeeds even when nova_aim.c / nova_net.c are not built in. */
extern struct nova_target *__na_gt(int *out_count)
    __attribute__((weak));
extern struct nova_world_snap *__na_get_world_snap(void)
    __attribute__((weak));
extern struct nova_island_snap *__na_get_island_snap(void)
    __attribute__((weak));
extern struct nova_throw_snap *__na_get_throw_snap(void)
    __attribute__((weak));
extern struct nova_pin_snap *__na_get_pin_snap(void)
    __attribute__((weak));
extern const u32 *__na_get_mvp(void)
    __attribute__((weak));

/* mirror of nova_net_peer when nova_net.h is absent (kept in sync) */
#ifndef NOVA_NET_PEER_MAGIC
#define NOVA_NET_PEER_MAGIC 0x50524452u
#define NOVA_NET_PEER_ENEMY_MAX 8
#define NOVA_NET_PEER_MAX 8
struct nova_net_enemy_m { int dx, dy; u32 color; u32 reserved; };
struct nova_net_peer {
    u32 magic, dev_id, seq, stamp_ms;
    int self_x, self_y;
    u32 n_enemy, reserved;
    struct nova_net_enemy_m enemies[NOVA_NET_PEER_ENEMY_MAX];
};
#endif
extern int __nk_get_peers(struct nova_net_peer *out, int max)
    __attribute__((weak));
/*    +    : "R:XXXXXX P:XXXXXXXX",       ,        */
extern int __nk_get_room_text(char *buf, int cap)
    __attribute__((weak));
extern int __nk_set_enabled(int enable)
    __attribute__((weak));
extern int __nh_get_url(char *buf, int cap)
    __attribute__((weak));
extern int __nh_set_enabled(int enable)
    __attribute__((weak));
/*          (nova_aim.c):          ,       */
extern int __na_game_alive(void)
    __attribute__((weak));
/* VV-panel master switches (nova_aim.c). Weak: links if aim driver absent. */
extern void __na_set_aim_en(int enable)
    __attribute__((weak));
extern void __na_set_recoil_en(int enable)
    __attribute__((weak));
/* Real fire/trigger source for aim gate (nova_aim.c). */
extern void __na_set_fire(int firing)
    __attribute__((weak));
/*      id (nova_aim.c, d_path       ). Weak: aim     "   "  . */
extern int __na_game_id(void)
    __attribute__((weak));
/* MOBA          (nova_aim.c      + nova_inject.c        ).
 *      , aim/inject         . */
extern void __na_set_moba_aim(int enable)
    __attribute__((weak));
extern int __na_moba_enabled(void)
    __attribute__((weak));
extern int __na_moba_snap(int *x, int *y)
    __attribute__((weak));
extern int __na_moba_select_slot(int slot)
    __attribute__((weak));
extern void __na_set_moba_skills(u32 mask)
    __attribute__((weak));
extern int __na_moba_skill_allowed(int slot)
    __attribute__((weak));
extern void __na_set_moba_vis_gate(int enable)
    __attribute__((weak));
extern void __na_set_drm_vis(const u8 *px, u32 n)
    __attribute__((weak));
extern void __ni_moba_press(int sx, int sy, int ex, int ey)
    __attribute__((weak));
extern void __ni_moba_select(int slot, int vx, int vy)
    __attribute__((weak));
extern void __ni_moba_release(void)
    __attribute__((weak));
/*         :         nova_aim.c,         nova_inject.c */
extern int  __na_is_shotgun(void) __attribute__((weak));
extern void __ni_qscope_tap(int x, int y, int hold_ms)
    __attribute__((weak));
/* VV          (nova_loot.c,    TU; weak        ) */
extern struct nova_loot_snap *__na_get_loot_snap(void) __attribute__((weak));
extern struct nova_vehicle_snap *__na_get_vehicle_snap(void) __attribute__((weak));
extern struct nova_zone_snap    *__na_get_zone_snap(void) __attribute__((weak));
extern struct nova_extra_snap   *__na_get_extra_snap(void) __attribute__((weak));
extern int  __na_lc_should_draw(u32 item_id, u32 category) __attribute__((weak));
extern void __na_lc_att_toggle(u32 idx) __attribute__((weak));
extern void __na_lc_ammo_toggle(u32 idx) __attribute__((weak));
extern void __na_lc_att_set_mode(int per_item) __attribute__((weak));
extern void __na_lc_ammo_set_mode(int per_item) __attribute__((weak));
extern int  __na_lc_att_mode(void) __attribute__((weak));
extern int  __na_lc_ammo_mode(void) __attribute__((weak));
extern int  __na_lc_att_selected(u32 item_id) __attribute__((weak));
extern int  __na_lc_ammo_selected(u32 item_id) __attribute__((weak));
extern void __na_lc_att_select_all(void) __attribute__((weak));
extern void __na_lc_ammo_select_all(void) __attribute__((weak));
/*   /            (C         ) */
static u32  __zq_pixel(u32 argb, u32 fourcc);
static s32  __zq_cfg_get(u32 id);
static void __zq_cfg_set(u32 id, s32 v);
static void __zq_put_pixel(struct iosys_map *map, const struct drm_framebuffer *fb,
                           u32 x, u32 y, u32 word);
static u32 __zq_get_pixel(struct iosys_map *map, const struct drm_framebuffer *fb,
                          u32 x, u32 y);
static void __zq_circle(struct iosys_map *map, const struct drm_framebuffer *fb,
                        u32 cx, u32 cy, u32 r, u32 word);
static void __zq_line(struct iosys_map *map, const struct drm_framebuffer *fb,
                      u32 x0, u32 y0, u32 x1, u32 y1, u32 word, u32 t);
static void __zq_radar_ring(struct iosys_map *map, const struct drm_framebuffer *fb,
                            u32 cx, u32 cy, u32 r, u32 word);
static void __zq_q16(struct iosys_map *map, const struct drm_framebuffer *fb,
                     u32 x, u32 y, s32 q, u32 word, u32 scale);
static void __zq_cstr(struct iosys_map *map, const struct drm_framebuffer *fb,
                      u32 x, u32 y, const char *s, u32 word);
static void __zq_draw_text(struct iosys_map *map, const struct drm_framebuffer *fb,
                           u32 x, u32 y, const u8 *s, u32 n, u32 word, u32 scale);
static void __zq_num(struct iosys_map *map, const struct drm_framebuffer *fb,
                     u32 x, u32 y, s32 num, u32 word, u32 scale);
static void __zq_do_exit(void);
static void __zq_rearm(void);
static void __zq_rl_geom(struct iosys_map *map, const struct drm_framebuffer *fb);
static int __zq_rl_x, __zq_rl_y, __zq_rl_w, __zq_rl_h;
static u32 __zq_swallow_en = 0, __zq_vkey_en = 1;

/*   /        :         ,     __zq_page tab   */
#define __ZQ_SUB_NONE  0     /*     */
/* 1..11 =       (group id + 1); 100 =       ; 101 =        */
#define __ZQ_SUB_ATT   100
#define __ZQ_SUB_AMMO  101
#define __ZQ_SUB_GRP(n) ((n) + 1)
#define __ZQ_SUB_IS_GRP(n) ((n) >= 1 && (n) <= 11)
static u32 __zq_sub;
static u32 __zq_sub_scroll;
static void __zq_box(struct iosys_map *map, const struct drm_framebuffer *fb,
                     u32 x, u32 y, u32 w, u32 h, u32 word, u32 fill);
static void __zq_draw_menu_label(struct iosys_map *map, const struct drm_framebuffer *fb,
                                 u32 x, u32 y, const char *s, u32 word);
static void __zq_draw_menu_small(struct iosys_map *map, const struct drm_framebuffer *fb,
                                 u32 x, u32 y, const char *s, u32 word);
static void __zq_loot_paint_sub(struct iosys_map *map,
                                const struct drm_framebuffer *fb, u32 fourcc);
static const struct nova_loot_entry *__zq_sub_entry(u32 sub, u32 idx);
static u32 __zq_sub_max_scroll(u32 sub);
static int __zq_sub_selected(u32 sub, u32 idx);
static bool __zq_loot_touch_sub(int x, int y, int dy);
static void __zq_paint_group_sub(struct iosys_map *map,
                                 const struct drm_framebuffer *fb, u32 fourcc);
static bool __zq_touch_group_sub(int x, int y, int dy);
static void __zq_slider_val_str(u32 cid, s32 v, char *out, u32 cap);
static void __zq_slider_set(u32 cid, s32 v);
static s32  __zq_slider_min(u32 cid);
static s32  __zq_slider_max(u32 cid);
static s32  __zq_slider_step_size(u32 cid);
/* numeric slider drag state: (cid, row, col) captured on touch-down */
static u32  __zq_sld_drag;
static s32  __zq_sld_x0, __zq_sld_v0;
static u32  __zq_sld_cid, __zq_sld_bar_w, __zq_sld_last_x, __zq_sld_last_j;

/* 14-point human skeleton, 15 edges (indices into bones[]):
 * 0 head 1 neck 2 L-shoulder 3 L-elbow 4 L-wrist 5 R-shoulder
 * 6 R-elbow 7 R-wrist 8 L-hip 9 L-knee 10 L-ankle 11 R-hip
 * 12 R-knee 13 R-ankle. */
static const u8 __zq_bone_edges[15][2] = {
    { 0, 1 },                       /* head - neck */
    { 1, 2 }, { 2, 3 }, { 3, 4 },   /* neck - L shoulder - elbow - wrist */
    { 1, 5 }, { 5, 6 }, { 6, 7 },   /* neck - R shoulder - elbow - wrist */
    { 1, 8 }, { 8, 9 }, { 9, 10 },  /* neck - L hip - knee - ankle */
    { 1, 11 }, { 11, 12 }, { 12, 13 }, /* neck - R hip - knee - ankle */
    { 2, 5 },                       /* shoulder line */
    { 8, 11 },                      /* hip line */
};

/* ------------------------------------------------------------------ */
/* global state (process-independent)                                 */
/* ------------------------------------------------------------------ */
static DEFINE_MUTEX(__zq_lk);
static u32  __zq_en       = 0;              /* 1 = paint every commit      */
static u32 __maybe_unused __zq_ready = 1;   /* driver ready flag           */
static u32  __zq_color    = 0xff00ff00;     /* ARGB text/border color      */
static char __zq_text[128];                 /* HUD text (NUL-terminated)   */
static u32  __zq_text_len;                  /* valid bytes                 */
static u32  __zq_gesture_locked = 0;        /* 1 = gestures off            */
static unsigned long __zq_exited;           /* bit0 = exit already done    */

/* fb geometry cache (updated in painter, used by touch coordinate mapping) */
static u32 __zq_fb_w, __zq_fb_h;
static u32 __zq_rot;                        /* 0..3 = rotation quarters;    */

/* Function-menu state (process-independent global).
 * Pure volume-key UI: UP=show menu, DOWN=hide menu. No ball, no manual exit.
 * Function on/off is driven by game process lifecycle (auto-connect on game
 * start, auto-exit on game end) -- see __zq_work_fn. */
static u32 __zq_menu_open;                  /* 1 = VV menu expanded */

/* ------------------------------------------------------------------ */
/* extensible config: key/value array. Add entries only, no logic change. */
/* ------------------------------------------------------------------ */
struct __zq_cfg { u32 id; s32 value; };
#define __ZQ_CFG_MAX 48
/* VV-style multi-switch cfg. EVERY id below has a real consumer:
 *  1 BONE / 2 BOX / 3 HP / 6 NAME / 7 DIST / 8 ARMOR / 9 WEAPON / 10 TEAM
 *  11 CROSS / 12 AIM / 13 RECOIL / 5 SHARE-RADAR / 14 LOCAL-RADAR.
 *  15..28 =          (XF Launcher 5.0.101       ,        ):
 *  15 RADAR / 16 ENEMY / 17 FACTION / 18 SKILL / 19 VIS / 20 LOCK /
 *  21 SCL+ / 22 SCL- / 23 PEN / 24 VKEY / 25 FPS / 26 TMP / 27 SAVE /
 *  28 HOME.     id        ,     .
 *      MOBA       , XF          ->    AIM/REC. */
static struct __zq_cfg __zq_cfg[__ZQ_CFG_MAX] = {
    { .id = 1,  .value = 0 },  /* BONE             target.bones[][] */
    { .id = 2,  .value = 0 },  /* BOX              target.bx/by/w/h */
    { .id = 3,  .value = 0 },  /* HP               target.hp */
    { .id = 5,  .value = 0 },  /* SHARE          __nh_set_enabled */
    { .id = 6,  .value = 0 },  /* NAME             target.name */
    { .id = 7,  .value = 0 },  /* DIST             target.bx/by */
    { .id = 8,  .value = 0 },  /* ARMOR            target.armor */
    { .id = 9,  .value = 0 },  /* WPN              target.weapon */
    { .id = 10, .value = 0 },  /* TEAM             target.team */
    { .id = 11, .value = 0 },  /* CROSS           pure draw */
    { .id = 12, .value = 0 },  /* AIM              __na_set_aim_en */
    { .id = 13, .value = 0 },  /* REC              __na_set_recoil_en */
    { .id = 14, .value = 0 },  /* LOCAL          draw-only */
    { .id = 15, .value = 0 },  /* RADAR          __na_get_world_snap (  ) */
    { .id = 16, .value = 0 },  /* ENEMY              e[] (  ) */
    { .id = 17, .value = 0 },  /* FACTION          team    (  ) */
    { .id = 18, .value = 0 },  /* STAT           __na_gt() (  ) */
    { .id = 19, .value = 0 },  /* VIS     /      t->visible (  ) */
    { .id = 20, .value = 0 },  /* LOCK                  */
    { .id = 21, .value = 0 },  /* SCL+          __zq_radar_r */
    { .id = 22, .value = 0 },  /* SCL-          __zq_radar_r */
    { .id = 23, .value = 0 },  /* PEN            __zq_swallow_en */
    { .id = 24, .value = 0 },  /* VKEY          __zq_flt */
    { .id = 25, .value = 0 },  /* FPS            ktime     (  ) */
    { .id = 26, .value = 0 },  /* TMP            thermal_zone (  ) */
    { .id = 27, .value = 0 },  /* SAVE                   */
    { .id = 28, .value = 0 },  /* HOME             /  */
    { .id = 30, .value = 0 },  /* MAIM    MOBA         (    +    ) */
    { .id = 31, .value = 1 },  /* S1    1       (1/0) */
    { .id = 32, .value = 1 },  /* S2    2       */
    { .id = 33, .value = 1 },  /* S3    3       */
    { .id = 34, .value = 1 },  /* S4    4       */
    { .id = 35, .value = 1 },  /* AVTR                (     ) */
    /* 40..44 = VV      +   /       (      ,      ) */
    { .id = 40, .value = 0 },  /* LOOT          */
    { .id = 41, .value = 0 },  /* ATT           (        ) */
    { .id = 42, .value = 0 },  /* AMMO          (        ) */
    { .id = 43, .value = 0 },  /* ATSEL          (0=   1=  ) */
    { .id = 44, .value = 0 },  /* AMSEL          (0=   1=  ) */
};

extern s32  __ncfg_get_val(u32 id) __attribute__((weak));
extern void __ncfg_set_val(u32 id, s32 v) __attribute__((weak));
extern const u32 __ncfg_palette[10] __attribute__((weak));
extern struct nova_cfg_store *__ncfg_get(void) __attribute__((weak));
extern struct nova_aim_profile *__ncfg_aim_prof(int scope) __attribute__((weak));
extern int __ncfg_custom_class_add(const char *s) __attribute__((weak));
extern int __ncfg_custom_loot_add(const char *s) __attribute__((weak));
extern u32 __na_patrol_alert;

/*      /       : /data/local/tmp/nova_loot.txt, nova_class.txt
 *      ASCII     ,        ,     ;        . */
static void __zq_load_custom(int is_class)
{
    struct file *f;
    loff_t pos = 0;
    char buf[1024];
    int ret, i, start = 0;
    f = filp_open(is_class ? "/data/local/tmp/nova_class.txt"
                           : "/data/local/tmp/nova_loot.txt", O_RDONLY, 0);
    if (IS_ERR(f)) return;
    ret = kernel_read(f, buf, sizeof(buf) - 1, &pos);
    filp_close(f, NULL);
    if (ret <= 0) return;
    buf[ret] = 0;
    for (i = 0; i <= ret; i++) {
        if (buf[i] == '\n' || buf[i] == '\r' || buf[i] == 0) {
            int len = i - start;
            if (len > 0 && len < NOVA_CUSTOM_LEN) {
                char tmp[NOVA_CUSTOM_LEN];
                memcpy(tmp, buf + start, len);
                tmp[len] = 0;
                if (is_class) {
                    if (1) __ncfg_custom_class_add(tmp);
                } else {
                    if (1) __ncfg_custom_loot_add(tmp);
                }
            }
            start = i + 1;
        }
    }
}
/*    cfg64..71 -> Q16        (  /    ) */
static void __zq_sync_aim_profile(void)
{
    struct nova_aim_profile *p;
    if (0) return;
    p = __ncfg_aim_prof(1);   /*    */
    p->ease_k   = (__zq_cfg_get(68) * 30000) + 65536;
    p->max_step = (__zq_cfg_get(69) * 30000) + 65536;
    p->range_m  = __zq_cfg_get(71);
    p->fov_px   = (__zq_cfg_get(70) * 1280) / 100;
    p = __ncfg_aim_prof(0);   /*    */
    p->ease_k   = (__zq_cfg_get(64) * 30000) + 65536;
    p->max_step = (__zq_cfg_get(65) * 30000) + 65536;
    p->range_m  = __zq_cfg_get(67);
    p->fov_px   = (__zq_cfg_get(66) * 1280) / 100;
    __ncfg_mark_dirty();
}

static s32 __zq_cfg_get(u32 id)
{
    int i;
    /* VV virtual ids (>=10000): pure-kernel local config status / custom slot flags */
    if (id >= __NC_VV_VIRTUAL_BASE) {
        if (id >= __NC_VV_ST_MAGIC && id <= __NC_VV_ST_CLEAR)
            return __ncfg_vv_status(id);
        if (1) {
            u32 n = __ncfg_vv_custom_count(0);
            u32 m = __ncfg_vv_custom_count(1);
            if (id >= __NC_VV_CUSTOM0 + 1 && id <= __NC_VV_CUSTOM0 + 12)
                return (id - (__NC_VV_CUSTOM0 + 1)) < n ? 1 : 0;
            if (id >= __NC_VV_CUSTOMC0 + 1 && id <= __NC_VV_CUSTOMC0 + 12)
                return (id - (__NC_VV_CUSTOMC0 + 1)) < m ? 1 : 0;
        }
        if (id >= __NC_VV_CFGSLOT0 + 1 && id <= __NC_VV_CFGSLOT0 + 12)
            return (id - (__NC_VV_CFGSLOT0 + 1)) == 0 ? 1 : 0;
        return 0;
    }
    if (__ncfg_get_val)
        return __ncfg_get_val(id);
    for (i = 0; i < __ZQ_CFG_MAX; i++)
        if (__zq_cfg[i].id == id)
            return READ_ONCE(__zq_cfg[i].value);
    return 0;
}

static void __zq_cfg_set(u32 id, s32 v)
{
    int i;
    if (__ncfg_set_val) {
        __ncfg_set_val(id, v);          /*          +      */
        return;
    }
    for (i = 0; i < __ZQ_CFG_MAX; i++)
        if (__zq_cfg[i].id == id) {
            WRITE_ONCE(__zq_cfg[i].value, v);
            return;
        }
}

/* ------------------------------------------------------------------ */
/* VV-style multi-page / multi-row switch panel.                       */
/* Tabs on top; each page is a ROWS x COLS grid. Rows past the visible  */
/* window are reached by vertical swipe (scroll). Empty cells are drawn */
/* dim and RESERVED for future features.                                */
/* ------------------------------------------------------------------ */
/* Hand-tuned compact panel: left vertical category rail + right 3-column
 * rows, proportional capsule switches and full-width precision drag bars. */
#define __ZQ_PANEL_X    8
#define __ZQ_PANEL_Y    8
#define __ZQ_PANEL_W    520
#define __ZQ_PANEL_H    420

#define __ZQ_TAB_H      38
#define __ZQ_VTABS      __VV_RAILS
#define __ZQ_SIDE_W     82              /* left vertical category rail */
#define __ZQ_VISIBLE_ROWS 14
#define __ZQ_COLS         3
#define __ZQ_COL_W        ((__ZQ_PANEL_W - __ZQ_SIDE_W - 8) / __ZQ_COLS)
#define __ZQ_ROW_H        21
#define __ZQ_COL_X(c)     (__ZQ_PANEL_X + __ZQ_SIDE_W + 4 + (c) * __ZQ_COL_W)
#define __ZQ_GRID_X       (__ZQ_PANEL_X + __ZQ_SIDE_W + 4)
#define __ZQ_GRID_Y       (__ZQ_PANEL_Y + __ZQ_TAB_H + 6)
/* total rows per page (filled rows + EMPTY RESERVED rows, swipe to see) */
static u8 __zq_page_rows[__ZQ_VTABS] = { 7, 28, 14, 19, 28, 10, 8, 7 };
static u32 __zq_page;                 /* current tab index */
static u32 __zq_scroll;               /* row offset of visible window */

enum __ZQ_WIDGET_KIND {
    __ZQ_W_TOGGLE = 0,   /* tap -> value = !value */
    __ZQ_W_PLUS,         /* tap -> value++ */
    __ZQ_W_MINUS,        /* tap -> value-- */
    __ZQ_W_GROUP,        /* tap ->         (grp_id = cfg_id   ) */
    __ZQ_W_SLIDER,       /*  /    ,       +     (cfg_id       ) */
    __ZQ_W_SUBATT,       /*       :    +          */
    __ZQ_W_SUBAMMO,      /*       :    +          */
};

/*         . nova_aim.c   __na_game_id()         /  .
 *        tab   +    widget   ,              /    ,
 *        .      "    "  ,          ,
 *            __zq_widgets_<game>[]       ,      .
 *
 * id   nova_aim.c   : 1=PUBG   2=HOK   3=DFM    4=VCT  .
 * gid<=0(   /aim  )       1 (  ),         . */
struct __zq_widget {
    u32 kind;            /* enum __ZQ_WIDGET_KIND */
    u32 cfg_id;          /* config entry / group id */
    u8  page;            /* tab (   )          row/col    */
    u8  row;             /* absolute grid row (scrollable) */
    u8  col;             /* grid column */
    char label[24];      /*      (UTF-8,         ) */
};

/* ----    1:      (UE4)          (VV    +    ) ----
 * page 0 ESP (12 x4):   /  /  /   +   /  /  /   /  /KD/   /  
 *                       +     /  /     +   /  /  /  /   /   
 * page 1 AIM (8 x4) :   /  /     +   &       +   /  /   /   
 * page 2 RDR (12 x4):     /    /  /    +     /     
 *       nova_cfg.c       (    /    /     ). */
static const char *const __zq_tabs_pubg[__ZQ_VTABS] = { "绘制", "自瞄", "压枪" };
static struct __zq_widget __zq_widgets_pubg[] = {
    /*                 */
    { __ZQ_W_GROUP, 0, 0, 0, 0, "人物绘制" },
    { __ZQ_W_GROUP, 1, 0, 0, 1, "物资绘制" },
    { __ZQ_W_GROUP, 2, 0, 0, 2, "掐雷预警" },
    { __ZQ_W_GROUP, 3, 0, 1, 0, "投掷预测" },
    { __ZQ_W_GROUP, 4, 0, 1, 1, "灵动岛" },
    /*          VV            */
    { __ZQ_W_TOGGLE, 12, 1, 0, 0, "开启自瞄" },
    { __ZQ_W_TOGGLE, 127, 1, 0, 1, "自瞄控件" },
    { __ZQ_W_TOGGLE, 76, 1, 0, 2, "准星射线" },
    { __ZQ_W_TOGGLE, 77, 1, 1, 0, "隐藏自瞄范围" },
    { __ZQ_W_TOGGLE, 128, 1, 1, 1, "倒地不锁" },
    { __ZQ_W_TOGGLE, 72, 1, 1, 2, "狙击锁定" },
    { __ZQ_W_TOGGLE, 73, 1, 2, 0, "喷子锁定" },
    { __ZQ_W_TOGGLE, 74, 1, 2, 1, "载具不锁" },
    { __ZQ_W_TOGGLE, 75, 1, 2, 2, "框内锁定" },
    { __ZQ_W_SLIDER, 65, 1, 3, 0, "自瞄速度" },
    { __ZQ_W_SLIDER, 64, 1, 3, 1, "自瞄力度" },
    { __ZQ_W_SLIDER, 66, 1, 3, 2, "自瞄范围" },
    { __ZQ_W_SLIDER, 67, 1, 4, 0, "腰射距离" },
    { __ZQ_W_SLIDER, 69, 1, 4, 1, "开镜速度" },
    { __ZQ_W_SLIDER, 71, 1, 4, 2, "开镜距离" },
    { __ZQ_W_GROUP, 5, 1, 5, 0, "自瞄总控" },
    { __ZQ_W_GROUP, 6, 1, 5, 1, "腰射参数" },
    { __ZQ_W_GROUP, 7, 1, 5, 2, "开镜参数" },
    { __ZQ_W_GROUP, 8, 1, 6, 0, "陀螺仪" },
    { __ZQ_W_GROUP, 9, 1, 6, 1, "喷子闪镜" },
    /*          /     cfg */
    { __ZQ_W_GROUP, 10, 2, 0, 0, "雷达" },
    { __ZQ_W_TOGGLE, 13, 2, 0, 1, "压枪" },
    /* ----     0:      ---- */
    { __ZQ_W_TOGGLE, 1, 16, 0, 0, "骨骼" },
    { __ZQ_W_TOGGLE, 2, 16, 0, 1, "方框" },
    { __ZQ_W_TOGGLE, 3, 16, 0, 2, "血量" },
    { __ZQ_W_TOGGLE, 6, 16, 0, 3, "名字" },
    { __ZQ_W_TOGGLE, 7, 16, 1, 0, "距离" },
    { __ZQ_W_TOGGLE, 8, 16, 1, 1, "护甲" },
    { __ZQ_W_TOGGLE, 9, 16, 1, 2, "手持武器" },
    { __ZQ_W_TOGGLE, 10, 16, 1, 3, "队伍ID" },
    { __ZQ_W_TOGGLE, 11, 16, 2, 0, "准星" },
    { __ZQ_W_TOGGLE, 45, 16, 2, 1, "掩体变色" },
    { __ZQ_W_TOGGLE, 46, 16, 2, 2, "掩体漏打" },
    { __ZQ_W_TOGGLE, 47, 16, 2, 3, "背敌箭头" },
    { __ZQ_W_SLIDER, 48, 16, 3, 0, "背敌箭头大小" },
    { __ZQ_W_SLIDER, 49, 16, 3, 1, "背敌距离" },
    { __ZQ_W_SLIDER, 50, 16, 3, 2, "可见颜色" },
    { __ZQ_W_SLIDER, 51, 16, 3, 3, "掩体颜色" },
    { __ZQ_W_SLIDER, 52, 16, 4, 0, "背敌颜色" },
    { __ZQ_W_TOGGLE, 79, 16, 4, 1, "头盔等级" },
    { __ZQ_W_TOGGLE, 80, 16, 4, 2, "护甲等级" },
    { __ZQ_W_TOGGLE, 81, 16, 4, 3, "超体职业" },
    { __ZQ_W_TOGGLE, 82, 16, 5, 0, "武器图片" },
    { __ZQ_W_TOGGLE, 83, 16, 5, 1, "队伍分组" },
    { __ZQ_W_TOGGLE, 84, 16, 5, 2, "KD战绩" },
    { __ZQ_W_TOGGLE, 85, 16, 5, 3, "淘汰王" },
    { __ZQ_W_TOGGLE, 86, 16, 6, 0, "巡查预警" },
    { __ZQ_W_TOGGLE, 134, 16, 6, 1, "出掩体红增强" },
    /* ----     1:      ---- */
    { __ZQ_W_TOGGLE, 40, 17, 0, 0, "物资总开关" },
    { __ZQ_W_TOGGLE, 53, 17, 0, 1, "空投" },
    { __ZQ_W_TOGGLE, 54, 17, 0, 2, "淘汰盒子" },
    { __ZQ_W_TOGGLE, 55, 17, 0, 3, "金叉" },
    { __ZQ_W_TOGGLE, 56, 17, 1, 0, "信号枪" },
    { __ZQ_W_TOGGLE, 57, 17, 1, 1, "召回信号枪" },
    { __ZQ_W_TOGGLE, 58, 17, 1, 2, "自定义物资" },
    { __ZQ_W_SLIDER, 59, 17, 1, 3, "物资文字大小" },
    { __ZQ_W_SLIDER, 60, 17, 2, 0, "物资显示距离" },
    { __ZQ_W_SLIDER, 61, 17, 2, 1, "物资颜色" },
    { __ZQ_W_TOGGLE, 62, 17, 2, 2, "编辑自定义物资" },
    { __ZQ_W_SUBATT, 41, 17, 2, 3, "配件单独绘制" },
    { __ZQ_W_SUBAMMO, 42, 17, 3, 0, "子弹单独绘制" },
    { __ZQ_W_TOGGLE, 129, 17, 3, 1, "盒子空投预览" },
    { __ZQ_W_TOGGLE, 130, 17, 3, 2, "空投打开状态" },
    { __ZQ_W_TOGGLE, 131, 17, 3, 3, "金叉绘制线" },
    { __ZQ_W_TOGGLE, 132, 17, 4, 0, "载具绘制" },
    { __ZQ_W_TOGGLE, 135, 17, 4, 1, "珍贵物资列表" },
    { __ZQ_W_TOGGLE, 136, 17, 4, 2, "列表固定" },
    { __ZQ_W_SLIDER, 141, 17, 4, 3, "列表背景深度" },
    { __ZQ_W_TOGGLE, 142, 17, 5, 0, "屏幕标注" },
    { __ZQ_W_SLIDER, 143, 17, 5, 1, "列表距离上限" },
    { __ZQ_W_TOGGLE, 144, 17, 5, 2, "距离调试标尺" },
    /* ----     2:      ---- */
    { __ZQ_W_TOGGLE, 145, 18, 0, 0, "掐雷预警" },
    { __ZQ_W_TOGGLE, 146, 18, 0, 1, "显示动作文字" },
    { __ZQ_W_SLIDER, 147, 18, 0, 2, "预警距离" },
    { __ZQ_W_SLIDER, 148, 18, 0, 3, "预警配色" },
    { __ZQ_W_TOGGLE, 149, 18, 1, 0, "预警调试" },
    /* ----     3:      ---- */
    { __ZQ_W_TOGGLE, 102, 19, 0, 0, "手雷预测" },
    { __ZQ_W_TOGGLE, 119, 19, 0, 1, "投掷物数据源" },
    { __ZQ_W_SLIDER, 103, 19, 0, 2, "手雷爆炸半径" },
    { __ZQ_W_SLIDER, 104, 19, 0, 3, "轨迹采样点数" },
    { __ZQ_W_TOGGLE, 105, 19, 1, 0, "烟雾范围" },
    { __ZQ_W_SLIDER, 106, 19, 1, 1, "烟雾半径" },
    { __ZQ_W_SLIDER, 107, 19, 1, 2, "烟雾持续时间" },
    { __ZQ_W_TOGGLE, 108, 19, 1, 3, "燃烧瓶范围" },
    { __ZQ_W_SLIDER, 109, 19, 2, 0, "燃烧瓶半径" },
    { __ZQ_W_SLIDER, 110, 19, 2, 1, "燃烧瓶持续时间" },
    { __ZQ_W_TOGGLE, 111, 19, 2, 2, "铝热弹范围" },
    { __ZQ_W_SLIDER, 112, 19, 2, 3, "铝热弹半径" },
    { __ZQ_W_SLIDER, 113, 19, 3, 0, "铝热弹持续时间" },
    { __ZQ_W_SLIDER, 114, 19, 3, 1, "投掷物显示距离" },
    { __ZQ_W_SLIDER, 115, 19, 3, 2, "手雷轨迹颜色" },
    { __ZQ_W_SLIDER, 116, 19, 3, 3, "烟雾颜色" },
    { __ZQ_W_SLIDER, 117, 19, 4, 0, "燃烧瓶颜色" },
    { __ZQ_W_SLIDER, 118, 19, 4, 1, "铝热弹颜色" },
    { __ZQ_W_SLIDER, 120, 19, 4, 2, "预测初速" },
    { __ZQ_W_SLIDER, 121, 19, 4, 3, "预测仰角" },
    { __ZQ_W_SLIDER, 122, 19, 5, 0, "预测飞行时长" },
    { __ZQ_W_TOGGLE, 133, 19, 5, 1, "安全区预测" },
    /* ----     4:     ---- */
    { __ZQ_W_TOGGLE, 100, 20, 0, 0, "灵动岛" },
    { __ZQ_W_SLIDER, 101, 20, 0, 1, "灵动岛配色" },
    /* ----     5:      ---- */
    { __ZQ_W_TOGGLE, 12, 21, 0, 0, "自瞄总开关" },
    { __ZQ_W_TOGGLE, 13, 21, 0, 1, "压枪" },
    { __ZQ_W_TOGGLE, 76, 21, 0, 2, "开镜自动判定" },
    { __ZQ_W_TOGGLE, 72, 21, 0, 3, "狙击枪锁定" },
    { __ZQ_W_TOGGLE, 73, 21, 1, 0, "喷子锁定" },
    { __ZQ_W_TOGGLE, 74, 21, 1, 1, "龙息弹锁定" },
    { __ZQ_W_TOGGLE, 75, 21, 1, 2, "类名锁" },
    { __ZQ_W_TOGGLE, 63, 21, 1, 3, "编辑类名锁" },
    { __ZQ_W_TOGGLE, 77, 21, 2, 0, "自动保存" },
    { __ZQ_W_TOGGLE, 78, 21, 2, 1, "自动初始化" },
    { __ZQ_W_TOGGLE, 126, 21, 2, 2, "自动识别枪械配件" },
    { __ZQ_W_TOGGLE, 127, 21, 2, 3, "软锁速度" },
    { __ZQ_W_TOGGLE, 128, 21, 3, 0, "倒地不锁" },
    /* ----     6:      ---- */
    { __ZQ_W_SLIDER, 64, 22, 0, 0, "腰射平滑" },
    { __ZQ_W_SLIDER, 65, 22, 0, 1, "腰射速度" },
    { __ZQ_W_SLIDER, 66, 22, 0, 2, "腰射范围" },
    { __ZQ_W_SLIDER, 67, 22, 0, 3, "腰射距离" },
    /* ----     7:      ---- */
    { __ZQ_W_SLIDER, 68, 23, 0, 0, "开镜平滑" },
    { __ZQ_W_SLIDER, 69, 23, 0, 1, "开镜速度" },
    { __ZQ_W_SLIDER, 70, 23, 0, 2, "开镜范围" },
    { __ZQ_W_SLIDER, 71, 23, 0, 3, "开镜距离" },
    /* ----     8:     ---- */
    { __ZQ_W_TOGGLE, 123, 24, 0, 0, "陀螺仪辅助" },
    { __ZQ_W_SLIDER, 124, 24, 0, 1, "陀螺仪强度" },
    { __ZQ_W_TOGGLE, 125, 24, 0, 2, "陀螺仪自适应" },
    /* ----     9:      ---- */
    { __ZQ_W_TOGGLE, 90, 25, 0, 0, "喷子自动闪镜" },
    { __ZQ_W_TOGGLE, 91, 25, 0, 1, "抓取开镜键" },
    { __ZQ_W_TOGGLE, 95, 25, 0, 2, "抓取开火键" },
    { __ZQ_W_TOGGLE, 98, 25, 0, 3, "触摸区域可视化" },
    { __ZQ_W_SLIDER, 94, 25, 1, 0, "闪镜按住时长" },
    { __ZQ_W_SLIDER, 92, 25, 1, 1, "自定义开镜X" },
    { __ZQ_W_SLIDER, 93, 25, 1, 2, "自定义开镜Y" },
    { __ZQ_W_SLIDER, 96, 25, 1, 3, "自定义开火X" },
    { __ZQ_W_SLIDER, 97, 25, 2, 0, "自定义开火Y" },
    /* ----     10:    ---- */
    { __ZQ_W_TOGGLE, 5, 26, 0, 0, "共享雷达" },
    { __ZQ_W_TOGGLE, 87, 26, 0, 1, "共享雷达" },
    { __ZQ_W_TOGGLE, 14, 26, 0, 2, "本地雷达" },
    { __ZQ_W_TOGGLE, 19, 26, 0, 3, "雷达视野" },
    { __ZQ_W_TOGGLE, 20, 26, 1, 0, "雷达锁定" },
    { __ZQ_W_TOGGLE, 89, 26, 1, 1, "雷达数据源" },
    { __ZQ_W_TOGGLE, 28, 26, 1, 2, "复位雷达" },
    { __ZQ_W_SLIDER, 88, 26, 1, 3, "共享雷达半径" },
};

/* ----    2:      (Unity/IL2CPP)    XF 5.0.101         ----
 *     :      /      /      /      /      /        
 *          /       /      /      /      /     
 *      :        + DRM      ,    / hook/      .
 *    "   /  /    /    "        ,    ,
 *         ESP    (BONE/BOX/HP/NAME/DIST/SKILL).
 * tabs: RDR=    /    , ESP=  /  /  , SYS=  /  /   */
static const char *const __zq_tabs_hok[__ZQ_VTABS] = { "雷达", "透视", "系统" };
static struct __zq_widget __zq_widgets_hok[] = {
    /* RDR:      +      +        */
    { __ZQ_W_TOGGLE, 15, 0, 0, 0, "战局雷达" },
    { __ZQ_W_TOGGLE, 16, 0, 0, 1, "敌人" },
    { __ZQ_W_TOGGLE, 19, 0, 0, 2, "视野"   },
    { __ZQ_W_TOGGLE, 20, 0, 0, 3, "锁定"  },
    { __ZQ_W_PLUS,   21, 0, 1, 0, "比例+"  },
    { __ZQ_W_MINUS,  22, 0, 1, 1, "比例-"  },
    { __ZQ_W_TOGGLE, 28, 0, 1, 2, "复位"  },
    { __ZQ_W_TOGGLE, 17, 0, 1, 3, "阵营"},
    /* ESP:      +     (  ) +          */
    /* STAT =     (HP/ARMOR/  )     ;      CD   libil2cpp.so
     *       ,         CD   . */
    { __ZQ_W_TOGGLE, 18, 1, 0, 0, "状态"  },
    { __ZQ_W_TOGGLE,  2, 1, 0, 1, "方框"   },
    { __ZQ_W_TOGGLE,  3, 1, 0, 2, "血量"    },
    { __ZQ_W_TOGGLE,  6, 1, 0, 3, "名字"  },
    { __ZQ_W_TOGGLE,  7, 1, 1, 0, "距离"  },
    { __ZQ_W_TOGGLE,  1, 1, 1, 1, "骨架"  },
    { __ZQ_W_TOGGLE, 10, 1, 1, 2, "队伍"  },
    { __ZQ_W_TOGGLE, 11, 1, 1, 3, "准星" },
    /* MAIM(30): MOBA               ,       __na_gt()   
     * + nova_inject.c             ;       / hook/   
     *     .   FPS   __na_set_aim_en()          . */
    { __ZQ_W_TOGGLE, 30, 1, 2, 0, "技瞄"  },
    { __ZQ_W_TOGGLE, 35, 1, 2, 1, "虚拟触"  },
    { __ZQ_W_TOGGLE, 152, 1, 2, 2, "漏视野"  },
    { __ZQ_W_TOGGLE, 151, 1, 2, 3, "敌CD"   },
    /* SYS:     /    /    /    /      */
    { __ZQ_W_TOGGLE, 25, 2, 0, 0, "帧率"   },
    { __ZQ_W_TOGGLE, 26, 2, 0, 1, "温度"   },
    { __ZQ_W_TOGGLE, 27, 2, 0, 2, "省电"  },
    { __ZQ_W_TOGGLE, 23, 2, 0, 3, "穿透"   },
    { __ZQ_W_TOGGLE, 24, 2, 1, 0, "音量键"  },
    /* 1/2/3/4         :            ,         */
    { __ZQ_W_TOGGLE, 31, 2, 2, 0, "一技"    },
    { __ZQ_W_TOGGLE, 32, 2, 2, 1, "二技"    },
    { __ZQ_W_TOGGLE, 33, 2, 2, 2, "三技"    },
    { __ZQ_W_TOGGLE, 34, 2, 2, 3, "四技"    },
    { __ZQ_W_TOGGLE, 150, 2, 3, 0, "真视野"  },
};

/* ----    3:       (UE5)         (com.tencent.tmgp.dfm) ----
 *     UE4   :                  cfg 1..14,     .
 * tabs: ESP=UE5     (  /   /  /  /  /  /  )
 *       AIM=     /   (     __na_set_aim_en/__na_set_recoil_en)
 *       RDR=      /       (    +        )
 *         access_process_vm    + DRM      ,        . */
static const char *const __zq_tabs_dfm[__ZQ_VTABS] = { "透视", "自瞄", "雷达" };
static struct __zq_widget __zq_widgets_dfm[] = {
    /* ESP: UE5                __na_gt()    target    */
    { __ZQ_W_TOGGLE,  2, 0, 0, 0, "方框"   },
    { __ZQ_W_TOGGLE,  1, 0, 0, 1, "骨架"  },
    { __ZQ_W_TOGGLE,  3, 0, 0, 2, "血量"    },
    { __ZQ_W_TOGGLE,  8, 0, 0, 3, "护甲" },
    { __ZQ_W_TOGGLE,  6, 0, 1, 0, "名字"  },
    { __ZQ_W_TOGGLE,  9, 0, 1, 1, "武器"   },
    { __ZQ_W_TOGGLE,  7, 0, 1, 2, "距离"  },
    { __ZQ_W_TOGGLE, 10, 0, 1, 3, "队伍"  },
    { __ZQ_W_TOGGLE, 11, 0, 2, 0, "准星" },
    { __ZQ_W_TOGGLE,134, 0, 2, 1, "出掩红"  },  /*       +     */
    { __ZQ_W_TOGGLE,132, 0, 2, 2, "载具"   },  /*      */
    { __ZQ_W_TOGGLE,128, 0, 2, 3, "倒不锁"  },  /*      */
    /* AIM:      nova_aim.c     (      FPS     /  ) */
    { __ZQ_W_TOGGLE, 12, 1, 0, 0, "自瞄"   },
    { __ZQ_W_TOGGLE, 13, 1, 0, 1, "压枪"   },
    { __ZQ_W_TOGGLE,123, 1, 0, 2, "陀螺仪"  },  /*         */
    { __ZQ_W_TOGGLE,125, 1, 0, 3, "陀自适"  },  /*        */
    { __ZQ_W_TOGGLE,126, 1, 1, 0, "识枪械" },  /*       +   */
    { __ZQ_W_TOGGLE,127, 1, 1, 1, "软锁"  },  /*    */
    { __ZQ_W_PLUS,  124, 1, 1, 2, "陀强+"  },
    { __ZQ_W_MINUS, 124, 1, 1, 3, "陀强-"  },
    /* RDR:     (__nh_set_enabled)+    ,      ->      */
    { __ZQ_W_TOGGLE,  5, 2, 0, 0, "共享" },
    { __ZQ_W_TOGGLE, 14, 2, 0, 1, "本地" },
    { __ZQ_W_TOGGLE,133, 2, 0, 2, "安全区"  },  /*       */
};

/* ----    4:        (   FPS,        ) ---- */
static const char *const __zq_tabs_vct[__ZQ_VTABS] = { "透视", "自瞄", "雷达" };
static struct __zq_widget __zq_widgets_vct[] = {
    /* ESP:      +        +      */
    { __ZQ_W_TOGGLE,  2, 0, 0, 0, "方框"   },
    { __ZQ_W_TOGGLE,  1, 0, 0, 1, "骨架"  },
    { __ZQ_W_TOGGLE,  3, 0, 0, 2, "血量"    },
    { __ZQ_W_TOGGLE,  6, 0, 0, 3, "名字"  },
    { __ZQ_W_TOGGLE,  7, 0, 1, 0, "距离"  },
    { __ZQ_W_TOGGLE, 10, 0, 1, 1, "队伍"  },
    { __ZQ_W_TOGGLE, 11, 0, 1, 2, "准星" },
    { __ZQ_W_TOGGLE,134, 0, 1, 3, "出掩红"  },
    { __ZQ_W_TOGGLE,128, 0, 2, 0, "倒不锁"  },
    /* AIM:      /    +       /   +    */
    { __ZQ_W_TOGGLE, 12, 1, 0, 0, "自瞄"   },
    { __ZQ_W_TOGGLE, 13, 1, 0, 1, "压枪"   },
    { __ZQ_W_TOGGLE,123, 1, 0, 2, "陀螺仪"  },
    { __ZQ_W_TOGGLE,125, 1, 0, 3, "陀自适"  },
    { __ZQ_W_TOGGLE,126, 1, 1, 0, "识枪械" },
    { __ZQ_W_TOGGLE,127, 1, 1, 1, "软锁"  },
    { __ZQ_W_PLUS,  124, 1, 1, 2, "陀强+"  },
    { __ZQ_W_MINUS, 124, 1, 1, 3, "陀强-"  },
    /* RDR:    +    (      ) */
    { __ZQ_W_TOGGLE, 14, 2, 0, 0, "本地" },
    { __ZQ_W_TOGGLE,133, 2, 0, 1, "安全区"  },
};

/* widget           (VCT      -> 0,     dim   ,   "  "). */
#define __ZQ_WIDGET_N_PUBG (sizeof(__zq_widgets_pubg) / sizeof(__zq_widgets_pubg[0]))
#define __ZQ_WIDGET_N_HOK  (sizeof(__zq_widgets_hok)  / sizeof(__zq_widgets_hok[0]))
#define __ZQ_WIDGET_N_DFM  (sizeof(__zq_widgets_dfm)  / sizeof(__zq_widgets_dfm[0]))
#define __ZQ_WIDGET_N_VCT  (sizeof(__zq_widgets_vct)  / sizeof(__zq_widgets_vct[0]))

static struct __zq_widget *__zq_cur_widgets(int gid, u32 *out_n)
{
    switch (gid) {
    case 2: *out_n = __ZQ_WIDGET_N_HOK;  return __zq_widgets_hok;
    case 3: *out_n = __ZQ_WIDGET_N_DFM;  return __zq_widgets_dfm;
    case 4: *out_n = __ZQ_WIDGET_N_VCT;  return __zq_widgets_vct;
    case 1:
    default:*out_n = __ZQ_WIDGET_N_PUBG; return __zq_widgets_pubg;
    }
}

static u32 __zq_max_scroll(u32 page)
{
    u32 rows = page < __ZQ_VTABS ? __zq_page_rows[page] : 0;
    return rows > __ZQ_VISIBLE_ROWS ? rows - __ZQ_VISIBLE_ROWS : 0;
}

/* ------------------------------------------------------------------ */
/* 5x7 ASCII glyphs, columns [5], bit0 = top row. Covers 0x20..0x5F.  */
/* lowercase is folded to uppercase at draw time.                     */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/*       (XF Launcher 5.0.101    )            .  */
/*       cfg   ,    / hook/       .                   */
/* __zq_hok_sample/__zq_hok_status     __zq_font/__zq_draw_text/
 * __zq_num   ,       .                                        */
/* ------------------------------------------------------------------ */
static void __zq_hok_sample(void);
static void __zq_hok_status(struct iosys_map *map,
                            const struct drm_framebuffer *fb, u32 fourcc);
static void __zq_hok_cd_paint(struct iosys_map *map,
                              const struct drm_framebuffer *fb, u32 fourcc);
static void __zq_avtr_paint(struct iosys_map *map,
                            const struct drm_framebuffer *fb, u32 fourcc);
static s32 __zq_hok_radar_r;                  /* cfg 21/22      (      ) */
static s32 __zq_hok_radar_range;
static s32 __zq_hok_fps;                      /*      (     ) */
static s32 __zq_hok_temp_mc;                  /*      (milli-C,   ) */
static ktime_t __zq_hok_last;                 /* ktime     */
static u32  __zq_hok_frames;                  /*     */
static u32  __zq_hok_last_temp;               /*       jiffies */

static void __zq_hok_sample(void)
{
    ktime_t now = ktime_get();
    s64 us;
    struct thermal_zone_device *tz;
    int mc = 0;

    /*   : 1      paint    (     ,    /   sysfs) */
    if (!__zq_hok_last) {
        __zq_hok_last = now;
        return;
    }
    __zq_hok_frames++;
    us = ktime_us_delta(now, __zq_hok_last);
    if (us >= 1000000) {
        __zq_hok_fps = (s32)((__zq_hok_frames * 1000000LL + us / 2) / us);
        __zq_hok_frames = 0;
        __zq_hok_last = now;
    }
    /*   : thermal_zone_get_temp   ,         */
    if (time_after(jiffies, (unsigned long)__zq_hok_last_temp + HZ)) {
        __zq_hok_last_temp = (u32)jiffies;
        tz = thermal_zone_get_zone_by_name("soc");
        if (IS_ERR_OR_NULL(tz))
            tz = thermal_zone_get_zone_by_name("battery");
        if (!IS_ERR_OR_NULL(tz) && thermal_zone_get_temp(tz, &mc) == 0)
            __zq_hok_temp_mc = mc;
    }
}

static void __zq_hok_status(struct iosys_map *map,
                            const struct drm_framebuffer *fb, u32 fourcc)
{
    u32 x = __ZQ_PANEL_X + 6;
    u32 y = 4;
    u32 fc = __zq_pixel(0xff19f0c8, fourcc);

    if (__zq_cfg_get(25)) {   /* FPS:        */
        __zq_draw_text(map, fb, x, y, (const u8 *)"FPS", 3, fc, 1);
        __zq_num(map, fb, x + 24, y, __zq_hok_fps, fc, 1);
        x += 58;
    }
    if (__zq_cfg_get(26)) {   /* TMP:        (44 C    ) */
        __zq_draw_text(map, fb, x, y, (const u8 *)"T:C", 3, fc, 1);
        __zq_num(map, fb, x + 24, y, __zq_hok_temp_mc / 1000, fc, 1);
        x += 58;
    }
    if (__zq_cfg_get(27)) {   /* SAVE:          (      ) */
        const char *s = __na_game_alive && __na_game_alive() ? "ACT" : "IDL";
        __zq_draw_text(map, fb, x, y, (const u8 *)s, 3, fc, 1);
    }
}

/* HOK real-visibility gate + enemy cooldown readout.
 * Pixels are the ground truth: an enemy is "out of cover" only if the game
 * itself painted his box in VISIBLE_RED (cfg135). This publication feeds
 * __na_set_drm_vis() so MOBA skills refuse to fire on ESP-only targets.
 * Enemy CDs (1/2/3/4, summoner, active/passive equipment) are drawn only
 * when real dumped offsets are present; -1 => "--" (never fabricated). */
static u32 __zq_fbits_to_px(const void *p);

static void __zq_hok_cd_paint(struct iosys_map *map,
                              const struct drm_framebuffer *fb, u32 fourcc)
{
    u8 vis[NOVA_TARGET_MAX];
    int cnt = 0, i, n = 0;
    struct nova_target *tg;
    int gate, show_cd;
    u32 red, fc;

    if (0)
        return;
    gate = __zq_cfg_get(__NC_VGATE) ? 1 : 0;
    show_cd = __zq_cfg_get(__NC_HOKCD) ? 1 : 0;
    if (!gate && !show_cd)
        return;
    tg = __na_gt(&cnt);
    if (!tg || cnt <= 0)
        return;
    if (cnt > NOVA_TARGET_MAX)
        cnt = NOVA_TARGET_MAX;
    memset(vis, 0, sizeof(vis));
    red  = __zq_pixel(0xffff2020u, fourcc);
    fc   = __zq_pixel(0xffffffffu, fourcc);
    for (i = 0; i < cnt; i++) {
        const struct nova_target *t = &tg[i];
        int drawn_red = 0;
        if (t->visible &&
            __zq_cfg_get(134) &&
            __zq_fbits_to_px(&t->bx) < fb->width &&
            __zq_fbits_to_px(&t->by) < fb->height) {
            u32 px = __zq_fbits_to_px(&t->bx);
            u32 py = __zq_fbits_to_px(&t->by);
            u32 bwh = __zq_fbits_to_px(&t->w);
            u32 bhh = __zq_fbits_to_px(&t->h);
            if (bwh < 4) bwh = 16;
            if (bhh < 4) bhh = 24;
            s32 top = (s32)py - (s32)(bhh / 2);
            if (top < 0) top = 0;
            /* the VISIBLE_RED box writes (bx - bwh/2 - 2, top - 2) */
            if (px >= bwh / 2 + 2 && top >= 2 &&
                px - bwh / 2 - 2 < fb->width && (u32)(top - 2) < fb->height) {
                u32 c = __zq_get_pixel(map, fb,
                            px - bwh / 2 - 2, (u32)(top - 2));
                if (c == red)
                    drawn_red = 1;
            }
        }
        vis[i] = (u8)drawn_red;
        if (drawn_red)
            n++;
        if (show_cd) {
            u32 y = 26 + (u32)i * 18;
            int cds[7];
            int k;
            if (y + 16 >= fb->height)
                break;
            cds[0] = t->cd_s1; cds[1] = t->cd_s2;
            cds[2] = t->cd_s3; cds[3] = t->cd_s4;
            cds[4] = t->cd_sum; cds[5] = t->cd_act;
            cds[6] = t->cd_pas;
            for (k = 0; k < 7; k++) {
                u32 x = 6 + (u32)k * 48;
                if (x + 40 >= fb->width)
                    break;
                __zq_draw_text(map, fb, x, y,
                    (const u8 *)(k < 4 ? "1234" :
                                 k == 4 ? "SUM" : k == 5 ? "ACT" : "PAS"),
                    k < 4 ? 1 : 3, fc, 1);
                if (cds[k] < 0)
                    __zq_draw_text(map, fb, x + 20, y, (const u8 *)"--", 2, fc, 1);
                else
                    __zq_num(map, fb, x + 20, y, cds[k], fc, 1);
            }
        }
    }
    if (gate) {
        if (n > 0)
            __na_set_drm_vis(vis, (u32)cnt);
        else
            __na_set_drm_vis(NULL, 0);   /* nothing rendered => no skill */
    }
}

/*             (C         ,   /          ).
 *      __zq_avtr_paint_late            ,       . */
#define __ZQ_AVTR_MAX      8
#define __ZQ_AVTR_R        86
#define __ZQ_AVTR_HIT_R    54
#define __ZQ_AVTR_ICON_R   26
static int   __zq_avtr_on;           /* 1 =       */
static int   __zq_avtr_n;            /*         */
static int   __zq_avtr_cx, __zq_avtr_cy;
static int   __zq_avtr_slots[__ZQ_AVTR_MAX];   /*    __na_gt()    */
static int   __zq_avtr_x[__ZQ_AVTR_MAX];       /*      fb    */
static int   __zq_avtr_y[__ZQ_AVTR_MAX];
static int   __zq_avtr_sel = -1;     /*             */
static u32   __zq_moba_skills_mask = 0xf; /* 1/2/3/4          (    ) */
static int __zq_tgt_px(const struct nova_target *t, int is_y);
static void __zq_avtr_paint_late(struct iosys_map *map,
                                 const struct drm_framebuffer *fb, u32 fourcc);
static void __zq_avtr_paint(struct iosys_map *map,
                            const struct drm_framebuffer *fb, u32 fourcc)
{
    __zq_avtr_paint_late(map, fb, fourcc);
}
static const u8 __zq_font[64][5] = {
    {0x00,0x00,0x00,0x00,0x00}, /* space */
    {0x00,0x00,0x5f,0x00,0x00}, /* ! */
    {0x00,0x07,0x00,0x07,0x00}, /* " */
    {0x14,0x7f,0x14,0x7f,0x14}, /* # */
    {0x24,0x2a,0x7f,0x2a,0x12}, /* $ */
    {0x23,0x13,0x08,0x64,0x62}, /* % */
    {0x36,0x49,0x55,0x22,0x50}, /* & */
    {0x00,0x05,0x03,0x00,0x00}, /* ' */
    {0x00,0x1c,0x22,0x41,0x00}, /* ( */
    {0x00,0x41,0x22,0x1c,0x00}, /* ) */
    {0x14,0x08,0x3e,0x08,0x14}, /* * */
    {0x08,0x08,0x3e,0x08,0x08}, /* + */
    {0x00,0x50,0x30,0x00,0x00}, /* , */
    {0x08,0x08,0x08,0x08,0x08}, /* - */
    {0x00,0x60,0x60,0x00,0x00}, /* . */
    {0x20,0x10,0x08,0x04,0x02}, /* / */
    {0x3e,0x51,0x49,0x45,0x3e}, /* 0 */
    {0x00,0x42,0x7f,0x40,0x00}, /* 1 */
    {0x42,0x61,0x51,0x49,0x46}, /* 2 */
    {0x21,0x41,0x45,0x4b,0x31}, /* 3 */
    {0x18,0x14,0x12,0x7f,0x10}, /* 4 */
    {0x27,0x45,0x45,0x45,0x39}, /* 5 */
    {0x3c,0x4a,0x49,0x49,0x30}, /* 6 */
    {0x01,0x71,0x09,0x05,0x03}, /* 7 */
    {0x36,0x49,0x49,0x49,0x36}, /* 8 */
    {0x06,0x49,0x49,0x29,0x1e}, /* 9 */
    {0x00,0x36,0x36,0x00,0x00}, /* : */
    {0x00,0x56,0x36,0x00,0x00}, /* ; */
    {0x08,0x14,0x22,0x41,0x00}, /* < */
    {0x14,0x14,0x14,0x14,0x14}, /* = */
    {0x00,0x41,0x22,0x14,0x08}, /* > */
    {0x02,0x01,0x51,0x09,0x06}, /* ? */
    {0x32,0x49,0x79,0x41,0x3e}, /* @ */
    {0x7e,0x11,0x11,0x11,0x7e}, /* A */
    {0x7f,0x49,0x49,0x49,0x36}, /* B */
    {0x3e,0x41,0x41,0x41,0x22}, /* C */
    {0x7f,0x41,0x41,0x22,0x1c}, /* D */
    {0x7f,0x49,0x49,0x49,0x41}, /* E */
    {0x7f,0x09,0x09,0x09,0x01}, /* F */
    {0x3e,0x41,0x49,0x49,0x7a}, /* G */
    {0x7f,0x08,0x08,0x08,0x7f}, /* H */
    {0x00,0x41,0x7f,0x41,0x00}, /* I */
    {0x20,0x40,0x41,0x3f,0x01}, /* J */
    {0x7f,0x08,0x14,0x22,0x41}, /* K */
    {0x7f,0x40,0x40,0x40,0x40}, /* L */
    {0x7f,0x02,0x0c,0x02,0x7f}, /* M */
    {0x7f,0x04,0x08,0x10,0x7f}, /* N */
    {0x3e,0x41,0x41,0x41,0x3e}, /* O */
    {0x7f,0x09,0x09,0x09,0x06}, /* P */
    {0x3e,0x41,0x51,0x21,0x5e}, /* Q */
    {0x7f,0x09,0x19,0x29,0x46}, /* R */
    {0x46,0x49,0x49,0x49,0x31}, /* S */
    {0x01,0x01,0x7f,0x01,0x01}, /* T */
    {0x3f,0x40,0x40,0x40,0x3f}, /* U */
    {0x1f,0x20,0x40,0x20,0x1f}, /* V */
    {0x3f,0x40,0x38,0x40,0x3f}, /* W */
    {0x63,0x14,0x08,0x14,0x63}, /* X */
    {0x07,0x08,0x70,0x08,0x07}, /* Y */
    {0x61,0x51,0x49,0x45,0x43}, /* Z */
    {0x00,0x7f,0x41,0x41,0x00}, /* [ */
    {0x02,0x04,0x08,0x10,0x20}, /* \ */
    {0x00,0x41,0x41,0x7f,0x00}, /* ] */
    {0x04,0x02,0x01,0x02,0x04}, /* ^ */
    {0x40,0x40,0x40,0x40,0x40}, /* _ */
};

/* ------------------------------------------------------------------ */
/* pixel helpers -- linear buffers only; AFBC is skipped (see design) */
/* ------------------------------------------------------------------ */
static u32 __zq_pixel(u32 argb, u32 fourcc)
{
    u32 a = (argb >> 24) & 0xff, r = (argb >> 16) & 0xff;
    u32 g = (argb >> 8) & 0xff, b = argb & 0xff;

    switch (fourcc) {
    case DRM_FORMAT_ARGB8888:
        return argb;
    case DRM_FORMAT_XRGB8888:
        return (argb & 0x00ffffff);
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_RGBA8888:
        return (a << 24) | (b << 16) | (g << 8) | r;
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_BGRA8888:
        return (b << 16) | (g << 8) | r;
    default:
        return argb;
    }
}

static void __zq_put_pixel(struct iosys_map *map, const struct drm_framebuffer *fb,
                            u32 x, u32 y, u32 word)
{
    unsigned long off;

    if (x >= fb->width || y >= fb->height)
        return;
    off = (unsigned long)y * fb->pitches[0] + (unsigned long)x * fb->format->cpp[0];
    if (map->is_iomem)
        iowrite32(word, (void __iomem *)(map->vaddr_iomem + off));
    else
        *(u32 *)((u8 *)map->vaddr + off) = word;
}

/* integer sqrt (no FP: arm64 GKI -mgeneral-regs-only) */
static u32 __zq_isqrt(u32 v)
{
    u32 res = 0, bit = 1u << 30;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= res + bit) { v -= res + bit; res = (res >> 1) + bit; }
        else res >>= 1;
        bit >>= 2;
    }
    return res;
}

/* filled circle (floating ball), horizontal spans, no FP */
static void __zq_circle(struct iosys_map *map, const struct drm_framebuffer *fb,
                        u32 cx, u32 cy, u32 r, u32 word)
{
    s32 dy, span;
    u32 sx;
    for (dy = -(s32)r; dy <= (s32)r; dy++) {
        if ((u32)(dy * dy) > r * r)
            continue;
        span = (s32)__zq_isqrt(r * r - (u32)(dy * dy));
        for (sx = (u32)((s32)cx - span); sx <= cx + span; sx++)
            __zq_put_pixel(map, fb, sx, (u32)((s32)cy + dy), word);
    }
}

static void __zq_box(struct iosys_map *map, const struct drm_framebuffer *fb,
                      u32 x, u32 y, u32 w, u32 h, u32 word, u32 fill)
{
    u32 i, j;

    if (!w || !h)
        return;
    if (fill) {
        for (j = 0; j < h; j++)
            for (i = 0; i < w; i++)
                __zq_put_pixel(map, fb, x + i, y + j, word);
    } else {
        for (i = 0; i < w; i++) {
            __zq_put_pixel(map, fb, x + i, y, word);
            __zq_put_pixel(map, fb, x + i, y + h - 1, word);
        }
        for (j = 0; j < h; j++) {
            __zq_put_pixel(map, fb, x, y + j, word);
            __zq_put_pixel(map, fb, x + w - 1, y + j, word);
        }
    }
}

/* Read one 32-bit linear fb pixel. Same channel layout as __zq_put_pixel,
 * so alpha blending operates on matching byte lanes for every supported
 * fourcc without needing to know which channel is which. */
static u32 __zq_get_pixel(struct iosys_map *map, const struct drm_framebuffer *fb,
                          u32 x, u32 y)
{
    unsigned long off;

    if (x >= fb->width || y >= fb->height)
        return 0;
    off = (unsigned long)y * fb->pitches[0] + (unsigned long)x * fb->format->cpp[0];
    if (map->is_iomem)
        return ioread32((void __iomem *)(map->vaddr_iomem + off));
    return *(u32 *)((u8 *)map->vaddr + off);
}

/* VV-style rounded translucent glass card with a thin 1px tint edge.
 * All integer math (arm64 GKI -mgeneral-regs-only). alpha in 0..255. */
static void __zq_glass_card(struct iosys_map *map, const struct drm_framebuffer *fb,
                            u32 x, u32 y, u32 w, u32 h, u32 rad,
                            u32 fill, u32 alpha, u32 edge)
{
    u32 i, j, r = rad, ia = 255 - alpha;

    if (!w || !h)
        return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    for (j = 0; j < h; j++) {
        for (i = 0; i < w; i++) {
            u32 dx = 0, dy = 0, d2, col;
            if (i < r) dx = r - i;
            else if (i >= w - r) dx = i + 1 - (w - r);
            if (j < r) dy = r - j;
            else if (j >= h - r) dy = j + 1 - (h - r);
            d2 = dx * dx + dy * dy;
            if (r && d2 > r * r)
                continue;
            if (edge && (i == 0 || j == 0 || i == w - 1 || j == h - 1 ||
                         (r && d2 + 2 * r >= r * r))) {
                col = edge;
            } else {
                u32 bg = __zq_get_pixel(map, fb, x + i, y + j);
                u32 cr = (((fill & 0x00ff0000u) >> 16) * alpha +
                          ((bg   & 0x00ff0000u) >> 16) * ia) >> 8;
                u32 cg = (((fill & 0x0000ff00u) >> 8) * alpha +
                          ((bg   & 0x0000ff00u) >> 8) * ia) >> 8;
                u32 cb = ((fill & 0x000000ffu) * alpha +
                          (bg   & 0x000000ffu) * ia) >> 8;
                col = 0xff000000u | (cr << 16) | (cg << 8) | cb;
            }
            __zq_put_pixel(map, fb, x + i, y + j, col);
        }
    }
}

/* Muted field-tool palette (ARGB): deep slate-black panel, restrained olive
 * accent, soft warm-neutral labels; no neon, no glossy glass. */
#define __ZQ_VV_BG      0xf20d1011u   /* panel body: deep slate */
#define __ZQ_VV_EDGE    0xff20282au   /* hairline frame */
#define __ZQ_VV_SEP     0xff1d2526u   /* section divider */
#define __ZQ_VV_HEAD    0xff131b1au   /* header strip */
#define __ZQ_VV_TAB     0xff0b0e0fu   /* inactive tab */
#define __ZQ_VV_ON      0xff6d9b5au   /* switch on: muted olive */
#define __ZQ_VV_OFF     0xff2a3335u   /* switch off: slate */
#define __ZQ_VV_SLD     0xffb0d0e0u   /* slider / numeric */
#define __ZQ_VV_GRP     0xff141a1bu   /* group entry card */
#define __ZQ_VV_EMPTY   0x800d1011u   /* reserved empty cell */
#define __ZQ_VV_EXIT    0xffb86060u   /* soft red exit */
#define __ZQ_VV_TXT     0xffe4e8e6u   /* main label: warm off-white */
#define __ZQ_VV_SUB     0xff8c9894u   /* secondary label: neutral grey */
#define __ZQ_VV_VAL     0xff89b878u   /* olive accent: title / active / value */
#define __ZQ_VV_DOT_ON   0xffd8e8cfu   /* switch knob on */
#define __ZQ_VV_DOT_OFF  0xffaab4b0u   /* switch knob off */
#define __ZQ_VV_RAIL     0xff080b0cu   /* left vertical category rail */
#define __ZQ_VV_RAIL_SEL 0xff131b1au   /* active category */
#define __ZQ_VV_TITLE   0xff89b878u   /* title text: olive */
#define __ZQ_VV_CHECK   0xffd0a0a0u   /* check mark / slider knob */
#define __ZQ_VV_DDN     0xffa8b878u   /* dropdown arrow */
#define __ZQ_VV_CARD    0xff141a1bu   /* group card background */

/* IEEE754 binary32 -> unsigned pixel integer, PURE INTEGER (no FP register).
 * arm64 GKI builds with -mgeneral-regs-only: a float load/compare would fail
 * with "requires 'float' type support, but ABI 'aapcs' does not support it".
 * We reinterpret the 4 raw bytes as u32 and decode sign/exponent/mantissa with
 * shifts only. Negative or <1 values clamp to 0; oversize values are left
 * large and naturally rejected by __zq_put_pixel's bounds check. */
static u32 __zq_fbits_to_px(const void *p)
{
    u32 bits, exp, mant;
    memcpy(&bits, p, sizeof(bits));       /* raw bits, never a float lvalue */
    if (bits & 0x80000000u)               /* negative -> clamp 0 */
        return 0;
    exp = (bits >> 23) & 0xffu;
    if (exp == 0)                         /* zero / subnormal -> 0 */
        return 0;
    exp -= 127;                           /* unbiased exponent */
    mant = (bits & 0x7fffffu) | 0x800000u;/* 24-bit significand */
    if (exp >= 23)
        return exp > 54 ? 0x7fffffffu : (mant << (exp - 23));
    return mant >> (23 - exp);            /* value < 2^23 -> integer floor */
}

static void __zq_line(struct iosys_map *map, const struct drm_framebuffer *fb,
                       u32 x0, u32 y0, u32 x1, u32 y1, u32 word, u32 t)
{
    s32 dx = (s32)x1 - (s32)x0, dy = (s32)y1 - (s32)y0;
    s32 sx = dx > 0 ? 1 : -1, sy = dy > 0 ? 1 : -1;
    s32 err = dx - dy, e2;
    u32 k;

    if (!t) t = 1;
    for (;;) {
        for (k = 0; k < t; k++)
            __zq_put_pixel(map, fb, x0 + k, y0, word);
        if (x0 == x1 && y0 == y1)
            break;
        e2 = err * 2;
        if (e2 > -dy) { err -= dy; x0 = (u32)((s32)x0 + sx); }
        if (e2 <  dx) { err += dx; y0 = (u32)((s32)y0 + sy); }
    }
}

static void __zq_draw_text(struct iosys_map *map, const struct drm_framebuffer *fb,
                       u32 x, u32 y, const u8 *s, u32 n, u32 word, u32 scale)
{
    u32 i, c, col, row, k;

    if (!scale) scale = 1;
    for (i = 0; i < n && s[i]; i++) {
        c = s[i];
        if (c >= 'a' && c <= 'z') c -= 0x20;
        if (c < 0x20 || c > 0x5f) c = '?';
        c -= 0x20;
        for (col = 0; col < 5; col++) {
            u8 bits = __zq_font[c][col];
            for (row = 0; row < 7; row++) {
                if (!(bits & (1u << row)))
                    continue;
                for (k = 0; k < scale; k++)
                    __zq_put_pixel(map, fb, x + i * 6 * scale + col * scale + k,
                                   y + row * scale, word);
            }
        }
    }
}

/* draw one 16x16 CJK glyph looked up in the embedded bitmap font */
static void __zq_draw_cjk(struct iosys_map *map, const struct drm_framebuffer *fb,
                          u32 x, u32 y, u16 cp, u32 word)
{
    int gi = __zq_cjk_find(cp), row, col;
    if (gi < 0)
        return;                       /* glyph absent: skip, never crash */
    for (row = 0; row < 16; row++) {
        u8 hi = __zq_cjk_font[gi].b[row * 2];
        u8 lo = __zq_cjk_font[gi].b[row * 2 + 1];
        for (col = 0; col < 8; col++) {
            if (hi & (0x80 >> col))
                __zq_put_pixel(map, fb, x + col, y + row, word);
            if (lo & (0x80 >> col))
                __zq_put_pixel(map, fb, x + 8 + col, y + row, word);
        }
    }
}

/* draw one UTF-8 menu label: ASCII -> 5x7 scale2 (12px), CJK -> 16x16.
 *     ASCII       (cell 78x26,    4    = 64px). */
static void __zq_draw_menu_label(struct iosys_map *map, const struct drm_framebuffer *fb,
                                 u32 x, u32 y, const char *s, u32 word)
{
    u32 cx = x;
    while (*s) {
        u8 c = (u8)*s;
        if (c < 0x80) {
            if (!c) break;
            __zq_draw_text(map, fb, cx, y, &c, 1, word, 2);
            cx += 12;
            s++;
        } else if ((c & 0xe0) == 0xe0 && (u8)s[1] && (u8)s[2]) {
            u16 cp = (u16)(((u32)(c & 0x0f) << 12) |
                           ((u32)((u8)s[1] & 0x3f) << 6) |
                            ((u8)s[2] & 0x3f));
            __zq_draw_cjk(map, fb, cx, y - 2, cp, word);
            cx += 16;
            s += 3;
        } else {
            cx += 6;
            s++;
        }
        if (cx >= fb->width) break;
    }
}

/* menu label: ASCII 5x7 scale1 (6px advance), CJK 16x16 at 16px advance
 * (full glyph pitch, no crowding or overlap). */
static void __zq_draw_menu_small(struct iosys_map *map, const struct drm_framebuffer *fb,
                                 u32 x, u32 y, const char *s, u32 word)
{
    u32 cx = x;
    while (*s) {
        u8 c = (u8)*s;
        if (c < 0x80) {
            if (!c) break;
            __zq_draw_text(map, fb, cx, y, &c, 1, word, 1);
            cx += 6;
            s++;
        } else if ((c & 0xe0) == 0xe0 && (u8)s[1] && (u8)s[2]) {
            u16 cp = (u16)(((u32)(c & 0x0f) << 12) |
                           ((u32)((u8)s[1] & 0x3f) << 6) |
                           ((u32)((u8)s[2] & 0x3f)));
            __zq_draw_cjk(map, fb, cx, y - 2, cp, word);
            cx += 16;
            s += 3;
        } else {
            cx += 4;
            s++;
        }
        if (cx >= fb->width) break;
    }
}

/* draw a UTF-16LE string: ASCII -> 5x7 (6px advance), CJK -> 16x16.
 * bytes is an even count from the target struct; embedded NUL stops. */
static void __zq_draw_utf16(struct iosys_map *map, const struct drm_framebuffer *fb,
                            u32 x, u32 y, const char *s, int bytes, u32 word)
{
    int i;
    u32 cx = x;
    for (i = 0; i + 1 < bytes; i += 2) {
        u16 cp = (u16)(u8)s[i] | (u16)((u8)s[i + 1] << 8);
        if (!cp)
            break;
        if (cp >= 0x20 && cp < 0x7f) {
            __zq_draw_text(map, fb, cx, y, (const u8 *)&s[i], 1, word, 1);
            cx += 6;
        } else if (cp >= 0x4e00 && cp <= 0x9fff) {
            __zq_draw_cjk(map, fb, cx, y, cp, word);
            cx += 16;
        } else {
            cx += 6;                  /* unsupported: advance, skip */
        }
        if (cx >= fb->width)
            break;
    }
}

/*      (cm) -> fb     ,     Q16 (  nova_aim.c __na_w2s    ).
 *    1 =     , 0 =   /   .    ,      . */
static s32 __zq_f2q_d(const void *p)
{
    u32 bits, exp, mant;
    s32 q;
    memcpy(&bits, p, sizeof(bits));
    exp = (bits >> 23) & 0xffu;
    mant = bits & 0x7fffffu;
    if (exp == 0xffu) return 0;
    if (bits & 0x80000000u) {
        if (!exp && !mant) return 0;
        q = -((s32)((mant | 0x800000u) >> 7) << (exp ? (s32)exp - 150 : -149));
    } else {
        if (!exp) return 0;
        q = (s32)((mant | 0x800000u) >> 7) << ((s32)exp - 150);
    }
    return q;
}
static s32 __zq_qmul(s32 a, s32 b)
{
    return (s32)(((s64)a * b) >> 16);
}
static s32 __zq_qdiv(s32 a, s32 b)
{
    if (!b) return 0;
    return (s32)(((s64)a << 16) / b);
}
static int __zq_w2s_world(const u32 *m, const int wpos[3],
                          u32 sw, u32 sh, u32 *out_x, u32 *out_y)
{
    s32 mm[16], pp[3], x, y, w, half, swq, shq;
    int i;
    if (!m) return 0;
    for (i = 0; i < 16; i++) mm[i] = __zq_f2q_d(&m[i]);
    for (i = 0; i < 3; i++) pp[i] = wpos[i] << 16;  /* cm -> Q16 (cm < 32768) */
    x = __zq_qmul(mm[0], pp[0]) + __zq_qmul(mm[4], pp[1]) +
        __zq_qmul(mm[8], pp[2]) + mm[12];
    y = __zq_qmul(mm[1], pp[0]) + __zq_qmul(mm[5], pp[1]) +
        __zq_qmul(mm[9], pp[2]) + mm[13];
    w = __zq_qmul(mm[3], pp[0]) + __zq_qmul(mm[7], pp[1]) +
        __zq_qmul(mm[11], pp[2]) + mm[15];
    if (w <= 65) return 0;
    swq = (s32)(sw << 16); shq = (s32)(sh << 16);
    half = __zq_qmul(__zq_qdiv(x, w), 32768) + 32768;
    x = __zq_qmul(half, swq);
    half = __zq_qmul(__zq_qdiv(y, w), 32768) + 32768;
    y = __zq_qmul(65536 - half, shq);
    if (x < 0 || x > swq || y < 0 || y > shq) return 0;
    *out_x = (u32)(x >> 16);
    *out_y = (u32)(y >> 16);
    return 1;
}

/*     (      ):      /   +       .
 *      __na_get_island_snap()     ;       /     unknown,
 *      .                  . */
/*           (       0..100,     alpha   ,    ).
 *       fb    ,    /      ;   =0       . */
static void __zq_rl_fill(struct iosys_map *map, const struct drm_framebuffer *fb,
                         u32 x, u32 y, u32 w, u32 h, u32 depth, u32 fourcc)
{
    u32 j, i;
    if (depth == 0) return;
    if (depth > 100) depth = 100;
    (void)fourcc;
    for (j = y; j < y + h; j++) {
        if (j >= fb->height) break;
        for (i = x; i < x + w; i++) {
            unsigned long off;
            u32 old, r, g, b;
            if (i >= fb->width) break;
            off = (unsigned long)j * fb->pitches[0] +
                  (unsigned long)i * fb->format->cpp[0];
            if (map->is_iomem)
                old = ioread32((void __iomem *)(map->vaddr_iomem + off));
            else
                old = *(u32 *)((u8 *)map->vaddr + off);
            r = ((old >> 16) & 0xff) * (100 - depth) / 100;
            g = ((old >> 8) & 0xff) * (100 - depth) / 100;
            b = (old & 0xff) * (100 - depth) / 100;
            __zq_put_pixel(map, fb, i, j, (r << 16) | (g << 8) | b);
        }
    }
}

/*        :    (AWM/Mk14/Groza/M249/MG3/P90/AMR/M200) +
 *     (.300/.458) +    /   /     /  /   .
 *     __na_get_loot_snap()      (flags bit3),     ,     
 *    +   (m) +     .     /  /    /    . */
static void __zq_rare_list_paint(struct iosys_map *map,
                                 const struct drm_framebuffer *fb, u32 fourcc)
{
    struct nova_loot_snap *ls;
    int li, order[NOVA_LOOT_MAX], n = 0;
    u32 lx, ly, lw, lh;
    u32 depth, border, txt, dim;
    int row_h = 20, max_rows, r, head_h = 26;

    __zq_rl_geom(map, fb);
    lx = (u32)__zq_rl_x; ly = (u32)__zq_rl_y;
    lw = (u32)__zq_rl_w; lh = (u32)__zq_rl_h;
    depth = (u32)__zq_cfg_get(__NC_RLIST_BG);
    border = __zq_pixel(0xffff40c0u, fourcc);
    txt    = __zq_pixel(0xffffffffu, fourcc);
    dim    = __zq_pixel(0xffb0b0b0u, fourcc);

    __zq_rl_fill(map, fb, lx, ly, lw, lh, depth, fourcc);
    __zq_box(map, fb, lx, ly, lw, lh, border, 0);
    __zq_box(map, fb, lx, ly, lw, head_h, border, 0);
    __zq_cstr(map, fb, lx + 8, ly + 5, "RARE", border);
    __zq_cstr(map, fb, lx + 44, ly + 5, "M", dim);
    if (!__zq_cfg_get(__NC_RLIST_FX))
        __zq_cstr(map, fb, lx + lw - 56, ly + 5, "DRAG", dim);

    ls = __na_get_loot_snap();
    if (!ls || ls->n <= 0)
        return;
    for (li = 0; li < ls->n && li < NOVA_LOOT_MAX; li++)
        if (ls->item[li].flags & 8u)
            order[n++] = li;
    /*          (   ,         ) */
    for (li = 1; li < n; li++) {
        int key = order[li], k = li - 1;
        while (k >= 0 && ls->item[order[k]].dist_m > ls->item[key].dist_m) {
            order[k + 1] = order[k];
            k--;
        }
        order[k + 1] = key;
    }
    max_rows = (int)(lh > head_h + 4 ? (lh - head_h - 4) / (u32)row_h : 0);
    for (r = 0; r < max_rows && r < n; r++) {
        const struct nova_loot_item *it = &ls->item[order[r]];
        u32 ry = ly + head_h + (u32)r * (u32)row_h;
        u32 col = __zq_pixel(it->color, fourcc);
        int tx = (int)(lx + 8);
        __zq_box(map, fb, lx + 2, ry, 4, row_h - 2, col, 1);
        __zq_draw_text(map, fb, (u32)tx, ry + 4,
                       (const u8 *)it->name, strlen(it->name), col, 1);
        tx += 6 * (int)strlen(it->name) + 8;
        __zq_num(map, fb, (u32)tx, ry + 4, it->dist_m, txt, 1);
        tx += 42;
        if (it->flags & 1u)
            __zq_cstr(map, fb, (u32)tx, ry + 4, "OPEN",
                      __zq_pixel(0xffff8020u, fourcc));
        else if (it->flags & 2u)
            __zq_cstr(map, fb, (u32)tx, ry + 4, "GOLD",
                      __zq_pixel(0xffffd000u, fourcc));
    }
    if (!__zq_cfg_get(__NC_RLIST_FX))
        __zq_box(map, fb, lx + lw - 12, ly + lh - 12, 10, 10, border, 0);
}

static void __zq_island_paint(struct iosys_map *map,
                              const struct drm_framebuffer *fb, u32 fourcc)
{
    struct nova_island_snap *is;
    u32 cap_w = 420, cap_h = 44, cx, cy;
    u32 bg, border, txt, human, bot, dim;
    s32 ci = __zq_cfg_get(__NC_ISCOL);
    if (ci < 0 || ci >= 10) ci = 3;
    is = __na_get_island_snap();
    if (!is) return;
    cx = fb->width  > cap_w ? (fb->width  - cap_w) / 2 : 0;
    cy = fb->height > 80 ? 6 : 0;
    bg     = __zq_pixel(0xe8101014u, fourcc);
    border = __zq_pixel(__ncfg_palette ? __ncfg_palette[ci] : 0xff00e5ffu, fourcc);
    txt    = __zq_pixel(0xffffffffu, fourcc);
    human  = __zq_pixel(0xffff5050u, fourcc);
    bot    = __zq_pixel(0xff60c0ffu, fourcc);
    dim    = __zq_pixel(0xff909090u, fourcc);
    __zq_box(map, fb, cx, cy, cap_w, cap_h, bg, 1);
    __zq_box(map, fb, cx, cy, cap_w, cap_h, border, 0);
    /*   1  :       /   (             ) */
    __zq_cstr(map, fb, cx + 10, cy + 5, "视野", human);
    __zq_num(map, fb, cx + 46, cy + 7, (s32)(is->vis_human + is->unknown), human, 1);
    __zq_cstr(map, fb, cx + 66, cy + 5, "真人", txt);
    __zq_num(map, fb, cx + 102, cy + 7, (s32)is->vis_human, human, 1);
    __zq_cstr(map, fb, cx + 128, cy + 5, "人机", txt);
    __zq_num(map, fb, cx + 164, cy + 7, (s32)is->vis_bot, bot, 1);
    /*   2  :       X    Y |     */
    __zq_cstr(map, fb, cx + 10, cy + 25, "全图", dim);
    __zq_cstr(map, fb, cx + 46, cy + 25, "真人", txt);
    __zq_num(map, fb, cx + 82, cy + 27, (s32)is->total_human, human, 1);
    __zq_cstr(map, fb, cx + 108, cy + 25, "人机", txt);
    __zq_num(map, fb, cx + 144, cy + 27, (s32)is->total_bot, bot, 1);
    __zq_cstr(map, fb, cx + 176, cy + 25, "总", dim);
    __zq_num(map, fb, cx + 204, cy + 27,
             (s32)(is->total_human + is->total_bot + is->unknown), txt, 1);
    if (is->unknown)
        __zq_cstr(map, fb, cx + 232, cy + 25, "未校准", dim);
}

/*         :   " "   +         +      .
 *     __na_get_pin_snap() (       ,   hook/  );
 *        n=0,        .              . */
static void __zq_pin_warn_paint(struct iosys_map *map,
                                const struct drm_framebuffer *fb, u32 fourcc)
{
    struct nova_pin_snap *ps;
    int pi;
    s32 dist_lim;
    if (!__zq_cfg_get(__NC_PINWARN)) return;
    ps = __na_get_pin_snap();
    if (!ps || !ps->n) return;
    dist_lim = __zq_cfg_get(__NC_PINDIST);
    {
        u32 ci = __zq_cfg_get(__NC_PINC);
        u32 col = __zq_pixel(__ncfg_palette ? __ncfg_palette[ci < 10 ? ci : 0]
                                            : 0xffff2020u, fourcc);
        u32 warn = __zq_pixel(0xffff50f0u, fourcc);
    for (pi = 0; pi < (int)ps->n && pi < NOVA_PIN_MAX; pi++) {
        const struct nova_pin_item *it = &ps->item[pi];
        u32 x, y, left_s;
        const char *what;
        if (!it->state) continue;
        if (dist_lim > 0 && it->dist_m > dist_lim) continue;
        x = __zq_fbits_to_px(&it->bx);
        y = __zq_fbits_to_px(&it->by);
        /*     =       -     ; 0      */
        left_s = (it->fuse_ms > it->cook_ms)
               ? (it->fuse_ms - it->cook_ms + 999u) / 1000u : 0u;
        switch (it->kind) {
        case NOVA_PIN_SMOKE: what = "烟雾弹"; break;
        case NOVA_PIN_FIRE:  what = "燃烧瓶"; break;
        case NOVA_PIN_THERM: what = "铝热弹"; break;
        case NOVA_PIN_FLASH: what = "震爆弹"; break;
        case NOVA_PIN_STUN:  what = "闪光弹"; break;
        default:             what = "手雷";   break;
        }
        /*        :      + " "  +      +     */
        __zq_box(map, fb, x - 30, y - 56, 132, 22, col, 1);
        __zq_box(map, fb, x - 30, y - 56, 132, 22, warn, 0);
        __zq_cstr(map, fb, x - 24, y - 54, "掐", warn);
        if (__zq_cfg_get(__NC_PINTXT)) {
            __zq_cstr(map, fb, x - 4, y - 54, what, warn);
            if (left_s) {
                __zq_num(map, fb, x + 64, y - 54, (s32)left_s, warn, 1);
                __zq_cstr(map, fb, x + 84, y - 54, "秒", warn);
            }
        }
        if (__zq_cfg_get(__NC_PINCDBG)) {
            __zq_num(map, fb, x - 24, y - 32, (s32)it->cook_ms, col, 1);
            __zq_num(map, fb, x + 16, y - 32, (s32)it->fuse_ms, col, 1);
        }
    }
    }
}

/*      :      +      +     +        .
 *     __na_get_throw_snap() (           ),      . */
static void __zq_throw_paint(struct iosys_map *map,
                             const struct drm_framebuffer *fb, u32 fourcc)
{
    struct nova_throw_snap *ts;
    const u32 *mvp;
    int ti, k;
    u32 sw, sh;
    if (0) return;
    ts = __na_get_throw_snap();
    if (!ts || !ts->n) return;
    mvp = __na_get_mvp();
    sw = fb->width; sh = fb->height;
    for (ti = 0; ti < (int)ts->n && ti < NOVA_THROW_MAX; ti++) {
        const struct nova_throw_item *it = &ts->item[ti];
        u32 col, lx, ly, ci;
        s32 rad_q = 0, dur_s = 0;
        char tag[8];
        int tag_n = 0;
        switch (it->kind) {
        case NOVA_THROW_GRENADE:
            if (!__zq_cfg_get(__NC_THROW)) continue;
            ci = __zq_cfg_get(__NC_THRCOL); if (ci >= 10) ci = 0;
            col = __zq_pixel(__ncfg_palette ? __ncfg_palette[ci] : 0xffff2020u, fourcc);
            rad_q = __zq_cfg_get(__NC_GRNR);
            tag[0] = 'G'; tag[1] = 'R'; tag_n = 2;
            break;
        case NOVA_THROW_SMOKE:
            if (!__zq_cfg_get(__NC_SMOKE)) continue;
            ci = __zq_cfg_get(__NC_SMKCOL); if (ci >= 10) ci = 7;
            col = __zq_pixel(__ncfg_palette ? __ncfg_palette[ci] : 0xffffffffu, fourcc);
            rad_q = __zq_cfg_get(__NC_SMR);
            dur_s = (s32)(it->ttl_ms / 1000);
            tag[0] = 'S'; tag[1] = 'M'; tag_n = 2;
            break;
        case NOVA_THROW_FIRE:
            if (!__zq_cfg_get(__NC_FIRE)) continue;
            ci = __zq_cfg_get(__NC_FIRCOL); if (ci >= 10) ci = 5;
            col = __zq_pixel(__ncfg_palette ? __ncfg_palette[ci] : 0xffff9020u, fourcc);
            rad_q = __zq_cfg_get(__NC_FIR);
            dur_s = (s32)(it->ttl_ms / 1000);
            tag[0] = 'F'; tag[1] = 'I'; tag_n = 2;
            break;
        case NOVA_THROW_THERMITE:
            if (!__zq_cfg_get(__NC_THERM)) continue;
            ci = __zq_cfg_get(__NC_ALUCOL); if (ci >= 10) ci = 4;
            col = __zq_pixel(__ncfg_palette ? __ncfg_palette[ci] : 0xffff40c0u, fourcc);
            rad_q = __zq_cfg_get(__NC_ALUR);
            dur_s = (s32)(it->ttl_ms / 1000);
            tag[0] = 'A'; tag[1] = 'L'; tag_n = 2;
            break;
        default: continue;
        }
        /*   :           ,    ,        */
        for (k = 1; k < (int)it->ntrail; k += 2) {
            u32 x0, y0, x1, y1;
            if (it->trail[k][0] == 0 && it->trail[k][1] == 0 &&
                __zq_cfg_get(__NC_THSRC))
                continue;   /*     : trail[].y   0,          */
            if (__zq_w2s_world(mvp, it->trail[k - 1], sw, sh, &x0, &y0) &&
                __zq_w2s_world(mvp, it->trail[k], sw, sh, &x1, &y1))
                __zq_line(map, fb, x0, y0, x1, y1, col, 1);
        }
        if (__zq_w2s_world(mvp, it->landing, sw, sh, &lx, &ly)) {
            /*      +     */
            __zq_line(map, fb, lx - 10, ly, lx + 10, ly, col, 1);
            __zq_line(map, fb, lx, ly - 10, lx, ly + 10, col, 1);
            __zq_circle(map, fb, lx, ly, 4, col);
            /*    :    Q16   -> cm ->               */
            if (rad_q > 0) {
                int edge[3] = { it->landing[0] + (int)(rad_q / 65536) * 100,
                                it->landing[1], it->landing[2] };
                u32 ex, ey, rpx;
                if (__zq_w2s_world(mvp, edge, sw, sh, &ex, &ey)) {
                    s32 dx = (s32)ex - (s32)lx, dy = (s32)ey - (s32)ly;
                    rpx = (u32)__zq_isqrt((u32)(dx * dx + dy * dy));
                } else {
                    rpx = (u32)(rad_q >> 16) * 3; /*     : 3px/m      */
                }
                if (rpx > 900) rpx = 900;
                if (rpx >= 4)
                    __zq_radar_ring(map, fb, lx, ly, rpx, col);
                __zq_q16(map, fb, lx + rpx + 4, ly - 8, rad_q, col, 1);
            }
            __zq_draw_text(map, fb, lx - 16, ly - 24,
                           (const u8 *)tag, tag_n, col, 1);
            if (dur_s > 0) {
                __zq_num(map, fb, lx + 16, ly - 24, dur_s, col, 1);
                __zq_cstr(map, fb, lx + 36, ly - 24, "秒", col);
            }
        }
    }
}


/* draw a decimal signed number (small) */
static void __zq_num(struct iosys_map *map, const struct drm_framebuffer *fb,
                     u32 x, u32 y, s32 v, u32 word, u32 scale)
{
    char buf[16];
    u32 n = 0, i, tmp;
    u32 val;

    if (v < 0) { buf[n++] = '-'; val = (u32)(-(s64)v); }
    else val = (u32)v;
    tmp = val;
    do { buf[n++] = (char)('0' + tmp % 10); tmp /= 10; } while (tmp);
    for (i = 0; i < n; i++) {
        u8 c = (u8)buf[n - 1 - i];
        __zq_draw_text(map, fb, x + i * 6 * scale, y, &c, 1, word, scale);
    }
}

/*     : Q16         /    (  700 -> "7.0", 1500 -> "15.0") */
static void __zq_q16(struct iosys_map *map, const struct drm_framebuffer *fb,
                     u32 x, u32 y, s32 q, u32 word, u32 scale)
{
    s32 v = q / 65536, frac = ((q < 0 ? -q : q) % 65536) * 10 / 65536;
    char buf[16];
    u32 n = 0, i;
    u32 av;
    if (v < 0) { buf[n++] = '-'; av = (u32)(-(s64)v); }
    else av = (u32)v;
    if (!av) buf[n++] = '0';
    else {
        char tmp[12];
        u32 k = 0, t = av;
        while (t) { tmp[k++] = (char)('0' + t % 10); t /= 10; }
        while (k) buf[n++] = tmp[--k];
    }
    buf[n++] = '.';
    buf[n++] = (char)('0' + frac);
    buf[n] = 0;
    for (i = 0; i < n; i++)
        __zq_draw_text(map, fb, x + i * 6 * scale, y,
                       (const u8 *)&buf[i], 1, word, scale);
}

/* UTF-8       (  C          3     ,     16x16   ).
 *     ,    /  locale;          . */
static void __zq_cstr(struct iosys_map *map, const struct drm_framebuffer *fb,
                      u32 x, u32 y, const char *s, u32 word)
{
    u32 cx = x;
    const u8 *p = (const u8 *)s;
    while (*p) {
        u16 cp;
        if (*p < 0x80) {
            __zq_draw_text(map, fb, cx, y + 4, p, 1, word, 1);
            cx += 6;
            p++;
        } else if ((p[0] & 0xe0) == 0xe0 && p[1] && p[2]) {
            cp = (u16)(((u16)(p[0] & 0x0f) << 12) |
                       ((u16)(p[1] & 0x3f) << 6) | (u16)(p[2] & 0x3f));
            __zq_draw_cjk(map, fb, cx, y, cp, word);
            cx += 16;
            p += 3;
        } else {
            cx += 6;
            p++;
        }
        if (cx >= fb->width) break;
    }
}

/* ------------------------------------------------------------------ */
/* shared radar (      ) -- cfg id=5.                           */
/*          :   =    (  ),    peer            */
/*       ;  =    =  (     ).          .     */
/*   : peer.enemy.dx/dy      -  peer        ;            */
/*         self   __na_get_world_snap()  ;       peer     */
/*   peer.self - local_self              .               */
/*        (arm64 GKI -mgeneral-regs-only,    ).                */
/* ------------------------------------------------------------------ */
#define __ZQ_RADAR_R      110     /*      fb    */
#define __ZQ_RADAR_RANGE  12000   /*       ,      (120m) */

static void __zq_hok_radar_reset(void)
{
    __zq_hok_radar_r = __ZQ_RADAR_R;
    __zq_hok_radar_range = __ZQ_RADAR_RANGE;
}
#define __ZQ_RADAR_MARGIN 24

static void __zq_radar_ring(struct iosys_map *map, const struct drm_framebuffer *fb,
                             u32 cx, u32 cy, u32 r, u32 word)
{
    s32 x, y, d;
    /*       (  ),   4          */
    x = (s32)r; y = 0; d = 1 - (s32)r;
    while (x >= y) {
        __zq_put_pixel(map, fb, (u32)((s32)cx + x), (u32)((s32)cy + y), word);
        __zq_put_pixel(map, fb, (u32)((s32)cx + y), (u32)((s32)cy + x), word);
        __zq_put_pixel(map, fb, (u32)((s32)cx - y), (u32)((s32)cy + x), word);
        __zq_put_pixel(map, fb, (u32)((s32)cx - x), (u32)((s32)cy + y), word);
        __zq_put_pixel(map, fb, (u32)((s32)cx - x), (u32)((s32)cy - y), word);
        __zq_put_pixel(map, fb, (u32)((s32)cx - y), (u32)((s32)cy - x), word);
        __zq_put_pixel(map, fb, (u32)((s32)cx + y), (u32)((s32)cy - x), word);
        __zq_put_pixel(map, fb, (u32)((s32)cx + x), (u32)((s32)cy - y), word);
        y++;
        if (d < 0) d += 2 * y + 1;
        else { x--; d += 2 * (y - x) + 1; }
    }
}

static void __zq_radar(struct iosys_map *map, const struct drm_framebuffer *fb,
                        u32 fourcc)
{
    u32 cx, cy, ring, self_dot, enemy_v, enemy_c;
    u32 rr = __ZQ_RADAR_R;
    s32 rng = __ZQ_RADAR_RANGE;
    struct nova_net_peer peers[NOVA_NET_PEER_MAX];
    struct nova_world_snap *local;
    int n, i, j, lsx = 0, lsy = 0;

    /* cfg88          (25..200m),               */
    if (__ncfg_get_val) {
        s32 m = __ncfg_get_val(__NC_SHRNG);
        if (m >= 25 && m <= 200) {
            rng = m * 100;
            rr = (u32)((__ZQ_RADAR_R * m) / 120);
            if (rr < 48) rr = 48;
        }
    }
    cx = __ZQ_RADAR_MARGIN + rr;
    cy = fb->height - __ZQ_RADAR_MARGIN - rr;
    if (cx + rr >= fb->width || cy < rr)
        return;                        /* fb   ,    */
    ring     = __zq_pixel(0xff808080, fourcc);
    self_dot = __zq_pixel(0xffffffff, fourcc);
    enemy_v  = __zq_pixel(NOVA_COLOR_VISIBLE, fourcc);  /*     */
    enemy_c  = __zq_pixel(NOVA_COLOR_COVER, fourcc);    /*     */

    /*   +  +     */
    __zq_circle(map, fb, cx, cy, rr, __zq_pixel(0xff101010, fourcc));
    __zq_radar_ring(map, fb, cx, cy, rr, ring);
    __zq_radar_ring(map, fb, cx, cy, rr / 2, __zq_pixel(0xff303030, fourcc));
    __zq_line(map, fb, cx - rr, cy, cx + rr, cy, ring, 1);
    __zq_line(map, fb, cx, cy - rr, cx, cy + rr, ring, 1);

    /*     :      */
    __zq_circle(map, fb, cx, cy, 3, self_dot);

    /*     :      (cfg 15) +         (cfg 16) +   /    
     * (cfg 19) +       (cfg 20) +      (21/22) +      (cfg 18).
     *     __na_get_world_snap()   nova_aim.c    access_process_vm   ,
     *    /   /hook. */
    if (__zq_cfg_get(15) && __na_game_id() == 2) {
        struct nova_world_snap *w;
        s32 r = __zq_hok_radar_r;
        s32 rng = __zq_hok_radar_range;
        /* LOCK (20):      =    ;   =       */
        u32 cx2 = __zq_cfg_get(20)
                  ? __ZQ_RADAR_MARGIN + (u32)r
                  : fb->width - __ZQ_RADAR_MARGIN - (u32)r;
        u32 cy2 = __zq_cfg_get(20)
                  ? fb->height - __ZQ_RADAR_MARGIN - (u32)r
                  : __ZQ_RADAR_MARGIN + (u32)r + __ZQ_PANEL_H;
        if (r > 0 && cx2 + (u32)r < fb->width && cy2 >= (u32)r) {
            __zq_radar_ring(map, fb, cx2, cy2, (u32)r,
                            __zq_pixel(0xff19f0c8, fourcc));
            __zq_circle(map, fb, cx2, cy2, 3, self_dot);
            w = __na_get_world_snap();
            if (w && __zq_cfg_get(16)) {
                u32 ei, ne = READ_ONCE(w->n);
                u32 faction_on = __zq_cfg_get(17);
                if (ne > NOVA_WORLD_ENEMY_MAX) ne = NOVA_WORLD_ENEMY_MAX;
                for (ei = 0; ei < ne; ei++) {
                    int ex = READ_ONCE(w->e[ei].dx);
                    int ey = READ_ONCE(w->e[ei].dy);
                    s32 px, py;
                    u32 col;
                    /* FACTION (17):     /     (      ) */
                    if (faction_on) { ex = -ex; ey = -ey; }
                    px = (s32)cx2 + ((s64)ex * r) / rng;
                    py = (s32)cy2 - ((s64)ey * r) / rng;
                    col = __zq_pixel(
                        (__zq_cfg_get(19) &&
                         w->e[ei].color == NOVA_COLOR_COVER)
                        ? NOVA_COLOR_COVER : NOVA_COLOR_VISIBLE, fourcc);
                    if (px >= 0 && py >= 0 &&
                        (u32)px < fb->width && (u32)py < fb->height)
                        __zq_circle(map, fb, (u32)px, (u32)py, 3, col);
                }
            }
            /* STAT (18):              /      +      HP,
             *      __na_gt()     ,    CD       CD   . */
            if (__zq_cfg_get(18)) {
                int nt = 0, ti, nv = 0, nc = 0, hp = 0;
                struct nova_target *tg = __na_gt(&nt);
                u32 sc = __zq_pixel(0xff19f0c8, fourcc);
                if (tg) {
                    for (ti = 0; ti < nt; ti++) {
                        if (tg[ti].visible) nv++;
                        else nc++;
                        if (!hp && tg[ti].hp > 0) hp = tg[ti].hp;
                    }
                }
                __zq_draw_text(map, fb, cx2 - (u32)r,
                               cy2 - (u32)r - 22, (const u8 *)"V/C", 3, sc, 1);
                __zq_num(map, fb, cx2 - (u32)r + 24,
                         cy2 - (u32)r - 22, nv, sc, 1);
                __zq_num(map, fb, cx2 - (u32)r + 42,
                         cy2 - (u32)r - 22, nc, sc, 1);
                if (hp) {
                    __zq_draw_text(map, fb, cx2 - (u32)r,
                                   cy2 - (u32)r - 12, (const u8 *)"HP", 2, sc, 1);
                    __zq_num(map, fb, cx2 - (u32)r + 18,
                             cy2 - (u32)r - 12, hp, sc, 1);
                }
            }
        }
    }

    /* IPv6     :       ,             .
     *          http://[IPv6]:8080/        ,    /   . */
    {
        char url[96];
        int ulen = 0;
        if (1)
            ulen = __nh_get_url(url, sizeof(url));
        if (ulen > 0) {
            u32 uc = __zq_pixel(0xff19f0c8, fourcc);
            __zq_draw_text(map, fb, cx - rr,
                           cy - rr - 10, (const u8 *)url, ulen, uc, 1);
        }
    }

    /*    self      (             ) */
    if (1) {
        local = __na_get_world_snap();
        if (local) { lsx = READ_ONCE(local->self_x); lsy = READ_ONCE(local->self_y); }
    }

    n = __nk_get_peers(peers, NOVA_NET_PEER_MAX);
    if (n <= 0)
        return;
    for (i = 0; i < n; i++) {
        const struct nova_net_peer *p = &peers[i];
        int ox = p->self_x - lsx, oy = p->self_y - lsy;  /*          */
        int ne = (int)READ_ONCE(p->n_enemy);
        if (ne > NOVA_NET_PEER_ENEMY_MAX) ne = NOVA_NET_PEER_ENEMY_MAX;
        for (j = 0; j < ne; j++) {
            /*          = peer.self   +     peer   */
            int ex = ox + p->enemies[j].dx;
            int ey = oy + p->enemies[j].dy;
            /*      ->     : x   , y   (   y  ) */
            s32 px = (s32)cx + ((s64)ex * rr) / rng;
            s32 py = (s32)cy - ((s64)ey * rr) / rng;
            u32 col = (p->enemies[j].color == NOVA_COLOR_COVER) ? enemy_c : enemy_v;
            if (px < 0 || py < 0 || (u32)px >= fb->width || (u32)py >= fb->height)
                continue;
            __zq_circle(map, fb, (u32)px, (u32)py, 3, col);
        }
    }
}

/* ------------------------------------------------------------------ */
/*   /         (VV        , 39    + 7   ).          */
/*    ATT/AMMO      ,       ,       /     .       */
/*        .rodata     nova_loot_catalog.h,      .          */
/* ------------------------------------------------------------------ */
/* ---------- compact rows: proportional capsule switch / precision drag bar ---------- */
static void __zq_vv_row(struct iosys_map *map, const struct drm_framebuffer *fb,
                        u32 fourcc, u32 x, u32 y, u32 w, const char *label,
                        s32 kind, s32 val, u32 title_color)
{
    u32 sw = 30, sh = 14, sx = x + w - sw - 4, sy = y + 3;
    u32 txt = __zq_pixel(__ZQ_VV_TXT, fourcc);
    u32 chk = __zq_pixel(__ZQ_VV_CHECK, fourcc);
    __zq_draw_menu_small(map, fb, x + 2, y + 2, label,
                         title_color ? title_color : txt);
    if (kind == 2 || kind == 1) {
        u32 bg = (kind == 2) ? __zq_pixel(__ZQ_VV_ON, fourcc)
                             : __zq_pixel(__ZQ_VV_OFF, fourcc);
        u32 knob = (kind == 2) ? __zq_pixel(__ZQ_VV_DOT_ON, fourcc)
                               : __zq_pixel(__ZQ_VV_DOT_OFF, fourcc);
        __zq_glass_card(map, fb, sx, sy, sw, sh, 7, bg, 240, 0);
        __zq_glass_card(map, fb, sx + (kind == 2 ? 18 : 2), sy + 2,
                        10, 10, 5, knob, 250, 0);
        if (kind == 2) {
            __zq_box(map, fb, sx + 20, sy + 6, 2, 2, chk, 1);
            __zq_box(map, fb, sx + 22, sy + 7, 2, 2, chk, 1);
            __zq_box(map, fb, sx + 24, sy + 5, 2, 2, chk, 1);
        }
    } else if (kind == 3) {
        /* full-width precision bar on its own lower line; label and value on top */
        u32 bar_x = x + 4, bar_y = y + 15, bar_w = w - 8, bar_h = 3;
        s32 vmin = __zq_slider_min((u32)val);
        s32 vmax = __zq_slider_max((u32)val);
        u32 pct = 0, kx;
        u32 rail = __zq_pixel(__ZQ_VV_OFF, fourcc);
        u32 fill = __zq_pixel(__ZQ_VV_ON, fourcc);
        u32 knob = __zq_pixel(__ZQ_VV_CHECK, fourcc);
        s32 cv = __zq_cfg_get((u32)val);
        char vs[16];
        if (vmax > vmin)
            pct = (u32)(((s64)(cv - vmin) * 100) / (vmax - vmin));
        if (pct > 100) pct = 100;
        kx = bar_x + (bar_w * pct / 100);
        if (kx > bar_x + bar_w - 4) kx = bar_x + bar_w - 4;
        __zq_slider_val_str((u32)val, cv, vs, sizeof(vs));
        __zq_draw_text(map, fb, x + w - 6 - (u32)(strlen(vs) * 6), y + 2,
                       (const u8 *)vs, (int)strlen(vs),
                       __zq_pixel(__ZQ_VV_VAL, fourcc), 1);
        __zq_glass_card(map, fb, bar_x, bar_y, bar_w, bar_h, 1, rail, 240, 0);
        if (pct)
            __zq_glass_card(map, fb, bar_x, bar_y,
                            kx - bar_x, bar_h, 1, fill, 245, 0);
        __zq_glass_card(map, fb, kx - 3, bar_y - 2, 7, 7, 3, knob, 250, 0);
    }
}

#define __ZQ_SUB_ROWS 14
static const struct nova_loot_entry *__zq_sub_entry(u32 sub, u32 idx)
{
    u32 i, pos = 0;
    for (i = 0; i < NOVA_LOOT_CAT_N; i++) {
        const struct nova_loot_entry *e = &__na_loot_cat[i];
        u32 c = e->category;
        if (c != NOVA_LC_ATTACH && c != NOVA_LC_MAG && c != NOVA_LC_AMMO)
            continue;
        if (sub == __ZQ_SUB_AMMO) {
            if (c == NOVA_LC_AMMO) {
                if (pos == idx) return e;
                pos++;
            }
        } else {
            if (c != NOVA_LC_AMMO) {
                if (pos == idx) return e;
                pos++;
            }
        }
    }
    return NULL;
}
static u32 __zq_sub_count(u32 sub)
{
    return sub == __ZQ_SUB_AMMO ? NOVA_LOOT_AMMO_N : NOVA_LOOT_ATT_N;
}
static u32 __zq_sub_max_scroll(u32 sub)
{
    u32 n = __zq_sub_count(sub);
    return n > __ZQ_SUB_ROWS ? n - __ZQ_SUB_ROWS : 0;
}
static int __zq_sub_selected(u32 sub, u32 idx)
{
    const struct nova_loot_entry *e = __zq_sub_entry(sub, idx);
    if (!e) return 0;
    return sub == __ZQ_SUB_AMMO ? __na_lc_ammo_selected(e->item_id)
                                : __na_lc_att_selected(e->item_id);
}
static void __maybe_unused __zq_loot_paint_sub(struct iosys_map *map,
                                const struct drm_framebuffer *fb, u32 fourcc)
{
    u32 sub = READ_ONCE(__zq_sub);
    u32 scroll = READ_ONCE(__zq_sub_scroll);
    u32 edge     = __zq_pixel(__ZQ_VV_EDGE, fourcc);
    u32 sep      = __zq_pixel(__ZQ_VV_SEP, fourcc);
    u32 bg       = __zq_pixel(__ZQ_VV_BG, fourcc);
    u32 head     = __zq_pixel(__ZQ_VV_HEAD, fourcc);
    u32 txt      = __zq_pixel(__ZQ_VV_TXT, fourcc);
    u32 sub_clr  = __zq_pixel(__ZQ_VV_SUB, fourcc);
    u32 r, c, maxs = __zq_sub_max_scroll(sub);
    const char *title = (sub == __ZQ_SUB_AMMO) ? "子弹单独绘制" : "配件单独绘制";
    /* VV               +         */
    u32 cols = __ZQ_COLS, cellw = __ZQ_COL_W, gridx = __ZQ_GRID_X;

    if (scroll > maxs) { scroll = maxs; WRITE_ONCE(__zq_sub_scroll, maxs); }
    __zq_glass_card(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                    __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg, 220, edge);
    __zq_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                    __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, 6, head, 216, 0);
    __zq_box(map, fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + __ZQ_TAB_H,
             __ZQ_PANEL_W - 12, 1, sep, 1);
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + 8, __ZQ_PANEL_Y + 5,
                         title, __zq_pixel(__ZQ_VV_TITLE, fourcc));
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + __ZQ_PANEL_W - 72,
                         __ZQ_PANEL_Y + 5, "<返回", txt);

    for (r = 0; r < __ZQ_SUB_ROWS; r++) {
        for (c = 0; c < cols; c++) {
            u32 idx = (scroll + r) * cols + c;
            u32 cx = gridx + c * cellw;
            u32 cy = __ZQ_GRID_Y + r * __ZQ_ROW_H;
            const struct nova_loot_entry *e = __zq_sub_entry(sub, idx);
            if (!e) continue;
            __zq_vv_row(map, fb, fourcc, cx, cy, cellw,
                        e->zh ? e->zh : e->tag,
                        __zq_sub_selected(sub, idx) ? 2 : 1, 0, 0);
        }
    }
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + 6,
                         __ZQ_PANEL_Y + __ZQ_PANEL_H - 14, "第", sub_clr);
    __zq_num(map, fb, __ZQ_PANEL_X + 26,
             __ZQ_PANEL_Y + __ZQ_PANEL_H - 12, (s32)(scroll + 1), sub_clr, 1);
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + 38,
                         __ZQ_PANEL_Y + __ZQ_PANEL_H - 14, "页 上下滑", sub_clr);
}
static bool __maybe_unused __zq_loot_touch_sub(int x, int y, int dy)
{
    u32 sub = READ_ONCE(__zq_sub);
    u32 scroll = READ_ONCE(__zq_sub_scroll);
    u32 idx, c, r;
    const struct nova_loot_entry *e;

    /*   /     */
    if (dy > 24 || dy < -24) {
        if (dy < 0) {
            u32 mx = __zq_sub_max_scroll(sub);
            WRITE_ONCE(__zq_sub_scroll, scroll < mx ? scroll + 1 : mx);
        } else {
            WRITE_ONCE(__zq_sub_scroll, scroll ? scroll - 1 : 0);
        }
        return true;
    }
    /*           */
    if ((u32)y < __ZQ_PANEL_Y + __ZQ_TAB_H &&
        (u32)x >= __ZQ_PANEL_X && (u32)x <= __ZQ_PANEL_X + __ZQ_PANEL_W) {
        WRITE_ONCE(__zq_sub, __ZQ_SUB_GRP(1));
        WRITE_ONCE(__zq_sub_scroll, 0);
        return true;
    }
    if ((u32)y < __ZQ_GRID_Y ||
        (u32)y >= __ZQ_GRID_Y + __ZQ_SUB_ROWS * __ZQ_ROW_H ||
        (u32)x < __ZQ_GRID_X ||
        (u32)x >= __ZQ_GRID_X + __ZQ_COLS * __ZQ_COL_W)
        return false;
    c = (u32)(x - __ZQ_GRID_X) / __ZQ_COL_W;
    r = (u32)(y - __ZQ_GRID_Y) / __ZQ_ROW_H;
    if (c >= 2 || r >= __ZQ_SUB_ROWS)
        return false;
    idx = (scroll + r) * 2 + c;
    e = __zq_sub_entry(sub, idx);
    if (!e)
        return false;
    if (sub == __ZQ_SUB_AMMO) {
        __na_lc_ammo_toggle(idx);
        __zq_cfg_set(44, 1);
    } else {
        __na_lc_att_toggle(idx);
        __zq_cfg_set(43, 1);
    }
    return true;
}

/* ------------------------------------------------------------------ */
/*      :          ,                .       */
/* ------------------------------------------------------------------ */
static void __zq_slider_val_str(u32 cid, s32 v, char *out, u32 cap)
{
    u32 n = 0;
    int neg = 0;
    u32 av;
    if (v < 0) { neg = 1; av = (u32)(-v); } else av = (u32)v;
    /* Q16        (  /  /  ) */
    if (cid == 103 || cid == 106 || cid == 109 || cid == 112 ||
        cid == 120 || cid == 121 || cid == 122) {
        u32 ip = av / 65536u, fp = (av % 65536u) * 10u / 65536u;
        if (neg && n + 1 < cap) out[n++] = '-';
        while (ip >= 10 && n + 1 < cap) { out[n++] = (char)('0' + ip % 10); ip /= 10; }
        if (n + 1 < cap) out[n++] = (char)('0' + ip);
        if (n + 2 < cap) { out[n++] = '.'; out[n++] = (char)('0' + fp); }
    } else {
        if (neg && n + 1 < cap) out[n++] = '-';
        while (av >= 10 && n + 1 < cap) { out[n++] = (char)('0' + av % 10); av /= 10; }
        if (n + 1 < cap) out[n++] = (char)('0' + av);
    }
    out[n] = 0;
}

static s32 __zq_slider_min(u32 cid)
{
    if (cid == 59 || (cid >= 107 && cid <= 110 && cid != 108) || cid == 113)
        return 1;
    if ((cid >= 50 && cid <= 52) || cid == 61 || cid == 101 ||
        (cid >= 115 && cid <= 118))
        return 0;
    if (cid == 88) return 25;
    if (cid == 103 || cid == 106 || cid == 109 || cid == 112) return 1000;
    if (cid == 104) return 6;
    if (cid == 120 || cid == 121) return 5000;
    return 0;
}
static s32 __zq_slider_max(u32 cid)
{
    if (cid == 59) return 3;
    if ((cid >= 50 && cid <= 52) || cid == 61 || cid == 101 ||
        (cid >= 115 && cid <= 118))
        return 9;
    if (cid == 88) return 200;
    if (cid == 103 || cid == 106 || cid == 109 || cid == 112) return 3000;
    if (cid == 107 || cid == 110 || cid == 113) return 120;
    if (cid == 104) return NOVA_TRAIL_MAX;
    if (cid == 114 || cid == 124 || cid == 141 || cid == 147 ||
        (cid >= 64 && cid <= 71) || cid == 48 || cid == 49)
        return 100;
    if (cid == 143) return 1000;
    /* v9 VV tracking slider ranges (step=10, see __zq_slider_step_size) */
    if (cid >= 334 && cid <= 338) return 100;   /* hip/scope/sniper/sg/crossbow range % */
    if (cid >= 339 && cid <= 343) return 600;   /* range distance m */
    if (cid >= 344 && cid <= 349) return 100;   /* per-weapon hit probability % */
    if (cid >= 350 && cid <= 352) return 4;     /* aim part 0..4 */
    if (cid == 354) return 100;                 /* bow lead */
    if (cid == 364) return 100;                 /* tracking circle size % */
    if (cid == 367) return 100;                 /* soft lock prob % */
    if (cid == 368) return 100;                 /* soft lock step */
    if (cid == 369) return 4;                   /* tracking priority */
    if (cid == 120) return 600000;
    if (cid == 121) return 800000;
    if (cid == 122) return 100000;
    return 100;
}
static s32 __zq_slider_step_size(u32 cid)
{
    if (cid == 141 || cid == 143 || cid == 147 ||
        (cid >= 334 && cid <= 352) || cid == 354 || cid == 364 ||
        cid == 367 || cid == 368 || cid == 369) return 10;
    if (cid == 103 || cid == 106 || cid == 109 || cid == 112 ||
        cid == 120 || cid == 121 || cid == 122) return 1000; /* Q16 0.015 */
    return 1;
}
static void __zq_slider_set(u32 cid, s32 v)
{
    s32 lo = __zq_slider_min(cid), hi = __zq_slider_max(cid);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    __zq_cfg_set(cid, v);
    if (cid >= 64 && cid <= 71) __zq_sync_aim_profile();
}
static void __zq_slider_step(u32 cid, int dir)
{
    __zq_slider_set(cid, __zq_cfg_get(cid) + dir * __zq_slider_step_size(cid));
}

static u32 __zq_group_rows(u32 sub)
{
    u32 gid = sub - 1, n = 0, k;
    for (k = 0; k < __ZQ_WIDGET_N_PUBG; k++)
        if (__zq_widgets_pubg[k].page == (u8)(16 + gid)) n++;
    return (n + __ZQ_COLS - 1) / __ZQ_COLS;
}

static const struct __zq_widget *__zq_group_widget(u32 sub, u32 idx)
{
    u32 gid = sub - 1, pos = 0, k;
    for (k = 0; k < __ZQ_WIDGET_N_PUBG; k++) {
        if (__zq_widgets_pubg[k].page != (u8)(16 + gid)) continue;
        if (pos == idx) return &__zq_widgets_pubg[k];
        pos++;
    }
    return NULL;
}

static void __maybe_unused __zq_paint_group_sub(struct iosys_map *map,
                                 const struct drm_framebuffer *fb, u32 fourcc)
{
    u32 sub = READ_ONCE(__zq_sub);
    u32 scroll = READ_ONCE(__zq_sub_scroll);
    u32 maxs = __zq_group_rows(sub) > __ZQ_SUB_ROWS ?
               __zq_group_rows(sub) - __ZQ_SUB_ROWS : 0;
    u32 bg  = __zq_pixel(__ZQ_VV_BG, fourcc);
    u32 bd  = __zq_pixel(__ZQ_VV_EDGE, fourcc);
    u32 sep = __zq_pixel(__ZQ_VV_SEP, fourcc);
    u32 hd  = __zq_pixel(__ZQ_VV_HEAD, fourcc);
    u32 txt = __zq_pixel(__ZQ_VV_TXT, fourcc);
    u32 sub2 = __zq_pixel(__ZQ_VV_SUB, fourcc);
    u32 val = __zq_pixel(__ZQ_VV_VAL, fourcc);
    u32 r, c, gi = sub - 1;
    const char *title = "功能";
    for (gi = 0; gi < __ZQ_WIDGET_N_PUBG; gi++)
        if (__zq_widgets_pubg[gi].kind == __ZQ_W_GROUP &&
            __zq_widgets_pubg[gi].cfg_id == sub - 1) {
            title = __zq_widgets_pubg[gi].label;
            break;
        }
    if (scroll > maxs) { scroll = maxs; WRITE_ONCE(__zq_sub_scroll, maxs); }
    __zq_glass_card(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                    __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg, 220, bd);
    __zq_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                    __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, 6, hd, 216, 0);
    __zq_box(map, fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + __ZQ_TAB_H,
             __ZQ_PANEL_W - 12, 1, sep, 1);
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + 8, __ZQ_PANEL_Y + 5,
                         title, __zq_pixel(__ZQ_VV_TITLE, fourcc));
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + __ZQ_PANEL_W - 72,
                         __ZQ_PANEL_Y + 5, "<返回", txt);
    /* VV               +       /   */
    for (r = 0; r < __ZQ_SUB_ROWS; r++) {
        for (c = 0; c < __ZQ_COLS; c++) {
            u32 idx = (scroll + r) * __ZQ_COLS + c;
            u32 cx = __ZQ_COL_X(c);
            u32 cy = __ZQ_GRID_Y + r * __ZQ_ROW_H;
            const struct __zq_widget *w = __zq_group_widget(sub, idx);
            s32 v = 0;
            if (!w) continue;
            v = __zq_cfg_get(w->cfg_id);
            if (w->kind == __ZQ_W_SLIDER) {
                __zq_vv_row(map, fb, fourcc, cx, cy, __ZQ_COL_W, w->label,
                            3, (s32)w->cfg_id, 0);
            } else if (w->kind == __ZQ_W_TOGGLE || w->kind == __ZQ_W_SUBATT ||
                       w->kind == __ZQ_W_SUBAMMO) {
                __zq_vv_row(map, fb, fourcc, cx, cy, __ZQ_COL_W, w->label,
                            v ? 2 : 1, 0, 0);
            } else {
                __zq_vv_row(map, fb, fourcc, cx, cy, __ZQ_COL_W, w->label,
                            -1, 0, val);
            }
        }
    }
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + 6,
                         __ZQ_PANEL_Y + __ZQ_PANEL_H - 14, "第", sub2);
    __zq_num(map, fb, __ZQ_PANEL_X + 26,
             __ZQ_PANEL_Y + __ZQ_PANEL_H - 12, (s32)(scroll + 1), sub2, 1);
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + 38,
                         __ZQ_PANEL_Y + __ZQ_PANEL_H - 14, "页 上下滑", sub2);
}

static bool __maybe_unused __zq_touch_group_sub(int x, int y, int dy)
{
    u32 sub = READ_ONCE(__zq_sub);
    u32 scroll = READ_ONCE(__zq_sub_scroll);
    u32 idx, r, c, maxs;
    const struct __zq_widget *w;
    /*      */
    if ((u32)y < __ZQ_PANEL_Y + __ZQ_TAB_H &&
        (u32)x >= __ZQ_PANEL_X && (u32)x <= __ZQ_PANEL_X + __ZQ_PANEL_W) {
        WRITE_ONCE(__zq_sub, __ZQ_SUB_NONE);
        WRITE_ONCE(__zq_sub_scroll, 0);
        return true;
    }
    maxs = __zq_group_rows(sub) > __ZQ_SUB_ROWS ?
           __zq_group_rows(sub) - __ZQ_SUB_ROWS : 0;
    if (dy > 24 || dy < -24) {
        if (dy < 0) WRITE_ONCE(__zq_sub_scroll, scroll < maxs ? scroll + 1 : maxs);
        else        WRITE_ONCE(__zq_sub_scroll, scroll ? scroll - 1 : 0);
        return true;
    }
    if ((u32)y < __ZQ_GRID_Y ||
        (u32)y >= __ZQ_GRID_Y + __ZQ_SUB_ROWS * __ZQ_ROW_H ||
        (u32)x < __ZQ_GRID_X ||
        (u32)x >= __ZQ_GRID_X + __ZQ_COLS * __ZQ_COL_W) return false;
    c = (u32)(x - __ZQ_GRID_X) / __ZQ_COL_W;
    r = (u32)(y - __ZQ_GRID_Y) / __ZQ_ROW_H;
    if (c >= __ZQ_COLS || r >= __ZQ_SUB_ROWS) return false;
    idx = (scroll + r) * __ZQ_COLS + c;
    w = __zq_group_widget(sub, idx);
    if (!w) return false;
    if (w->kind == __ZQ_W_SLIDER) {
        /*                           */
        int half = (int)((u32)(x - __ZQ_GRID_X) % __ZQ_COL_W);
        __zq_slider_step(w->cfg_id, half >= __ZQ_COL_W / 2 ? 1 : -1);
        return true;
    }
    if (w->kind == __ZQ_W_SUBATT || w->kind == __ZQ_W_SUBAMMO) {
        int cid = (int)w->cfg_id;
        int nv = __zq_cfg_get(cid) ? 0 : 1;
        __zq_cfg_set(cid, nv);
        if (nv) {
            if (cid == 41) {
                if (!__na_lc_att_mode())
                    __na_lc_att_set_mode(1);
                WRITE_ONCE(__zq_sub, __ZQ_SUB_ATT);
            } else {
                if (!__na_lc_ammo_mode())
                    __na_lc_ammo_set_mode(1);
                WRITE_ONCE(__zq_sub, __ZQ_SUB_AMMO);
            }
            WRITE_ONCE(__zq_sub_scroll, 0);
            if (!__zq_cfg_get(40)) __zq_cfg_set(40, 1);
        } else {
            WRITE_ONCE(__zq_sub, __ZQ_SUB_NONE);
            if (cid == 41) {
                if (1) __na_lc_att_set_mode(0);
                if (1) __na_lc_att_select_all();
            } else {
                if (1) __na_lc_ammo_set_mode(0);
                if (1) __na_lc_ammo_select_all();
            }
        }
        return true;
    }
    /*     :             (   aim/  /    /    ) */
    {
        int cid = (int)w->cfg_id;
        int nv = __zq_cfg_get(cid) ? 0 : 1;
        __zq_cfg_set(cid, nv);
        if (cid == 5 || cid == 87) {
            __zq_cfg_set(5, nv); __zq_cfg_set(87, nv);
            if (1) __nh_set_enabled(nv);
        } else if (cid == 12) __na_set_aim_en(nv);
        else if (cid == 13) __na_set_recoil_en(nv);
        else if (cid == 40 && nv) {
            __na_lc_att_select_all(); __na_lc_ammo_select_all();
        } else if (cid == 62 || cid == 63)
            __zq_load_custom((cid == 62) ? 0 : 1);
        else if (cid >= 64 && cid <= 71)
            __zq_sync_aim_profile();
    }
    return true;
}

/* ----       :   /       +   360    +       ---- */
static void __zq_wicon(struct iosys_map *map, const struct drm_framebuffer *fb,
                       u32 x, u32 y, u32 id, u32 word)
{
    int i, j;
    if (id < 1 || id > NOVA_WICON_N) return;
    for (i = 0; i < NOVA_WICON_H; i++) {
        u8 hi = __na_wicons[id - 1].bits[i][0];
        u8 lo = __na_wicons[id - 1].bits[i][1];
        for (j = 0; j < 8; j++) {
            if (hi & (0x80u >> j))
                __zq_put_pixel(map, fb, x + j, y + i, word);
            if (lo & (0x80u >> j))
                __zq_put_pixel(map, fb, x + 8 + j, y + i, word);
        }
    }
}
/*       ,   Q16           (     ,    ) */
static void __zq_back_arrows(struct iosys_map *map,
                             const struct drm_framebuffer *fb, u32 fourcc,
                             const struct nova_target *tg, int nt)
{
    s32 cx = (s32)(READ_ONCE(__zq_fb_w) / 2) << 16;
    s32 cy = (s32)(READ_ONCE(__zq_fb_h) / 2) << 16;
    s32 rad = (s32)(__ncfg_get_val(__NC_BKSZ) * 24 + 50) << 16;
    s32 maxd = __ncfg_get_val(__NC_BKDS);
    if (maxd <= 0) maxd = 150;
    {
        int i;
        for (i = 0; i < nt; i++) {
            const struct nova_target *t = &tg[i];
            s32 ux, uy, ax, ay, px, py, tx, ty, dist;
            u32 col;
            if (!t->offscreen) continue;
            if (t->dist_m > maxd) continue;
            memcpy(&ux, &t->dir_x, sizeof(ux));
            memcpy(&uy, &t->dir_y, sizeof(uy));
            ax = cx + (s32)(((s64)rad * ux) >> 16);
            ay = cy + (s32)(((s64)rad * uy) >> 16);
            px = ax >> 16; py = ay >> 16;
            col = __zq_pixel(__ncfg_get()->color_back, fourcc);
            __zq_circle(map, fb, px, py, 3, col);
            /*     :          ,      (        ) */
            tx = -(ux * 8);
            ty = -(uy * 8);
            __zq_line(map, fb, px, py,
                      (u32)((s32)px + tx - (s32)ty / 3),
                      (u32)((s32)py + ty + (s32)tx / 3), col, 1);
            __zq_line(map, fb, px, py,
                      (u32)((s32)px + tx + (s32)ty / 3),
                      (u32)((s32)py + ty - (s32)tx / 3), col, 1);
            dist = t->dist_m;
            __zq_num(map, fb, px + 4, py + 4, dist, col, 1);
        }
    }
}

/* ------------------------------------------------------------------ */
/* core painter -- process context only (may sleep). fb must be held.  */
/* ------------------------------------------------------------------ */
/* ---- VV 9-rail x 3-card faithful layout (      9  ) ---- */
/* pure-kernel sub-popup: 0=none, 1=SMG, 2=gun, 3=attach, 4=ammo */
static void __zq_vv_set_msg(const char *s);
static u32 __zq_vv_sub_id;
static u32 __zq_vv_sub_scroll;
static u32 __zq_palette_open;
static u32 __zq_palette_target;
static u32 __zq_palette_custom_lk;   /* 0=cfg palette, 1=custom loot, 2=custom lock */
static u32 __zq_palette_custom_max;  /* bit31=all rows, else single row index+1 */
static char __zq_vv_cfg_msg[24] = "LOCAL CFG READY";

/* VV palette board: click a color item -> pop 10-swatch + RGB strip,
 * drag onto the wanted color, writes that item's cfg id directly (no slider). */
#define __ZQ_PAL_BX    (__ZQ_PANEL_X + 34)
#define __ZQ_PAL_BY    (__ZQ_PANEL_Y + 70)
#define __ZQ_PAL_BW    (__ZQ_PANEL_W - 68)
#define __ZQ_PAL_BH    186
#define __ZQ_PAL_SW     34
#define __ZQ_PAL_GAP    6
static void __zq_palette_paint(struct iosys_map *map,
                               const struct drm_framebuffer *fb, u32 fourcc)
{
    u32 x, i, cid = READ_ONCE(__zq_palette_target);
    u32 cmode = READ_ONCE(__zq_palette_custom_lk);
    const struct __vv_item *it = NULL;
    s32 cur = cmode ? cid : __zq_cfg_get(cid);
    __zq_glass_card(map, fb, __ZQ_PAL_BX, __ZQ_PAL_BY,
                    __ZQ_PAL_BW, __ZQ_PAL_BH, 8,
                    __zq_pixel(__ZQ_VV_BG, fourcc), 240,
                    __zq_pixel(__ZQ_VV_VAL, fourcc));
    /* find label of the targeted color item */
    for (i = 0; i < __VV_RAILS && !it && !cmode; i++) {
        u32 c;
        for (c = 0; c < 3 && !it; c++) {
            u32 k;
            for (k = 0; k < __vv_cards[i][c].n; k++) {
                const struct __vv_item *q = &__vv_cards[i][c].items[k];
                if (q->cfg_id == (u16)cid && q->kind == 3) { it = q; break; }
            }
        }
    }
    __zq_draw_menu_small(map, fb, __ZQ_PAL_BX + 8, __ZQ_PAL_BY + 8,
                         cmode ? "COLOR ALL ROWS" : (it ? it->label : "COLOR"),
                         __zq_pixel(__ZQ_VV_TXT, fourcc));
    /* row 1: 10 VV palette swatches */
    for (i = 0; i < NOVA_PALETTE_N && __ncfg_palette; i++) {
        u32 sx = __ZQ_PAL_BX + 10 + i * (__ZQ_PAL_SW + __ZQ_PAL_GAP);
        u32 p = __ncfg_palette[i];
        __zq_glass_card(map, fb, sx, __ZQ_PAL_BY + 34, __ZQ_PAL_SW, 34, 5,
                        __zq_pixel(p, fourcc), 255,
                        (s32)cur == (s32)i ? __zq_pixel(__ZQ_VV_CHECK, fourcc) : 0);
    }
    /* row 2: continuous RGB strip; drag onto any color to pick nearest palette entry */
    for (x = 0; x < __ZQ_PAL_BW - 20; x++) {
        u32 c = (x * 0xffffffu) / (__ZQ_PAL_BW - 20);
        u32 r = (c >> 16) & 0xffu, g = (c >> 8) & 0xffu, b = c & 0xffu;
        u32 px = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
        __zq_box(map, fb, __ZQ_PAL_BX + 10 + x, __ZQ_PAL_BY + 86,
                 1, 52, __zq_pixel(px, fourcc), 1);
    }
    __zq_draw_menu_small(map, fb, __ZQ_PAL_BX + 10, __ZQ_PAL_BY + 148,
                         "DRAG OR TAP COLOR", __zq_pixel(__ZQ_VV_VAL, fourcc));
}

static void __zq_palette_pick(u32 x, u32 y)
{
    u32 cid = READ_ONCE(__zq_palette_target), best = 0, bd = 0xffffffffu, j;
    u32 cmode = READ_ONCE(__zq_palette_custom_lk);
    u32 sw_from = __ZQ_PAL_BX + 10, sw_to = sw_from +
                  NOVA_PALETTE_N * (__ZQ_PAL_SW + __ZQ_PAL_GAP);
    u32 r, g, b;
    if (!__ncfg_palette) return;
    /* direct swatch tap */
    if ((u32)y >= __ZQ_PAL_BY + 34 && (u32)y < __ZQ_PAL_BY + 68 &&
        (u32)x >= sw_from && (u32)x < sw_to) {
        u32 i = ((u32)x - sw_from) / (__ZQ_PAL_SW + __ZQ_PAL_GAP);
        if (i < NOVA_PALETTE_N && (u32)x - sw_from <
            i * (__ZQ_PAL_SW + __ZQ_PAL_GAP) + __ZQ_PAL_SW) {
            if (cmode) {
                u32 max = READ_ONCE(__zq_palette_custom_max);
                int lk = (cmode == 2);
                if (max & 0x80000000u) {
                    u32 k, n = max & 0x7fffffffu;
                    for (k = 0; k < n; k++)
                        __ncfg_vv_custom_set_color(lk, k, i);
                } else if (max)
                    __ncfg_vv_custom_set_color(lk, max - 1, i);
            } else __zq_cfg_set(cid, (s32)i);
            __zq_vv_set_msg("COLOR SET");
        }
        return;
    }
    /* RGB strip drag */
    if ((u32)y < __ZQ_PAL_BY + 86 || (u32)y >= __ZQ_PAL_BY + 138 ||
        (u32)x < __ZQ_PAL_BX + 10 || (u32)x >= __ZQ_PAL_BX + __ZQ_PAL_BW - 10)
        return;
    {
        u32 c = (((u32)x - (__ZQ_PAL_BX + 10)) * 0xffffffu) /
                (__ZQ_PAL_BW - 20);
        r = (c >> 16) & 0xffu; g = (c >> 8) & 0xffu; b = c & 0xffu;
    }
    for (j = 0; j < NOVA_PALETTE_N; j++) {
        u32 p = __ncfg_palette[j];
        u32 pr = (p >> 16) & 0xffu, pg = (p >> 8) & 0xffu, pb = p & 0xffu;
        u32 d = (r > pr ? r - pr : pr - r) +
                (g > pg ? g - pg : pg - g) +
                (b > pb ? b - pb : pb - b);
        if (d < bd) { bd = d; best = j; }
    }
    if (cmode) {
        u32 max = READ_ONCE(__zq_palette_custom_max);
        int lk = (cmode == 2);
        if (max & 0x80000000u) {
            u32 k, n = max & 0x7fffffffu;
            for (k = 0; k < n; k++)
                __ncfg_vv_custom_set_color(lk, k, best);
        } else if (max)
            __ncfg_vv_custom_set_color(lk, max - 1, best);
    } else __zq_cfg_set(cid, (s32)best);
    __zq_vv_set_msg("COLOR SET");
}

static bool __zq_palette_touch(int x, int y, int dy)
{
    if (!READ_ONCE(__zq_palette_open)) return false;
    if ((u32)y < __ZQ_PAL_BY || (u32)y >= __ZQ_PAL_BY + __ZQ_PAL_BH ||
        (u32)x < __ZQ_PAL_BX || (u32)x >= __ZQ_PAL_BX + __ZQ_PAL_BW)
        WRITE_ONCE(__zq_palette_open, 0);
    else
        __zq_palette_pick((u32)x, (u32)y);
    return true;
}
static const char *const __zq_vv_sub_titles[11] = {
    "", "冲锋枪", "枪", "配件", "子弹", "绘制风格", "人物风格", "自定义物资", "自定义锁",
    "瞄准部位", "触发方式"
};
static const char *const __zq_vv_aim_part_opts[] = { "头", "胸", "腿", "脚", "准心最近" };
static const char *const __zq_vv_aim_trig_opts[] = { "开火自瞄", "开镜自瞄", "开火开镜自瞄" };
#define __NC_VV_AIM_PART_UI 10052
#define __NC_VV_AIM_TRIG_UI 10053
#define __ZQ_VV_STYLE_SUB_BEGIN 5
static const char *const *__zq_vv_style_list(u32 id, u32 *pn)
{
    if (id == 5) { *pn = __VV_STYLE_ITEMS_N;  return __vv_style_items; }
    if (id == 6) { *pn = __VV_PERSON_ITEMS_N; return __vv_person_items; }
    if (id == 9) { *pn = 5; return __zq_vv_aim_part_opts; }
    if (id == 10) { *pn = 3; return __zq_vv_aim_trig_opts; }
    *pn = 0; return NULL;
}
static u32 __zq_vv_style_cid(u32 id)
{
    if (id == 5) return 222u;
    if (id == 9) return 164u;
    if (id == 10) return __NC_AIM_TRIG;
    return 220u;
}
static const struct __vv_sub_item *__zq_vv_sub_table(u32 id, u32 *pn)
{
    switch (id) {
    case 1: *pn = __VV_SMG_ITEMS_N;  return __vv_smg_items;
    case 2: *pn = __VV_GUN_ITEMS_N;  return __vv_gun_items;
    case 3: *pn = __VV_ATT_ITEMS_N;  return __vv_att_items;
    case 4: *pn = __VV_AMMO_ITEMS_N; return __vv_ammo_items;
    default: *pn = 0; return NULL;
    }
}
/* built-in local name pools for the custom-loot / custom-class buttons */
static const char *const __zq_vv_loot_pool[] = {
    "M416", "M762", "AKM", "AWM", "Kar98K", "Groza", "P90", "UZI",
    "9毫米子弹", "5.56毫米子弹", "7.62毫米子弹", ".300马格南子弹",
    "三级头", "三级甲", "医疗箱", "肾上腺素", "急救包", "能量饮料",
    "8倍镜", "4倍镜", "红点瞄准镜", "消音器", "快速扩容弹匣"
};
static const char *const __zq_vv_class_pool[] = {
    "空投", "盒子", "枪械", "药品", "子弹", "配件", "倍镜", "载具"
};
static u32 __zq_vv_loot_cur, __zq_vv_class_cur;
#define __VV_TITLE_H    22
#define __VV_ROWS       14
#define __VV_STRIDE     28
#define __VV_CARD_TOP   (__ZQ_GRID_Y + __VV_TITLE_H)
#define __VV_CARD_GAP   4
#define __VV_CARD_W     ((__ZQ_PANEL_W - __ZQ_SIDE_W - 8 - 2 * __VV_CARD_GAP) / 3)
#define __VV_CARD_X(c)  (__ZQ_GRID_X + (c) * (__VV_CARD_W + __VV_CARD_GAP))

static const struct __vv_item *__vv_item_at(u32 rail, u32 card, u32 row)
{
    if (rail >= __VV_RAILS || card >= 3) return NULL;
    if (row >= __vv_cards[rail][card].n) return NULL;
    return &__vv_cards[rail][card].items[row];
}

static u32 __vv_max_scroll(u32 rail)
{
    u32 c, mx = 0;
    for (c = 0; c < 3; c++)
        if (__vv_cards[rail][c].n > mx) mx = __vv_cards[rail][c].n;
    return mx > __VV_ROWS ? mx - __VV_ROWS : 0;
}

static void __zq_vv_rail(struct iosys_map *map, const struct drm_framebuffer *fb,
                         u32 fourcc, u32 active)
{
    u32 y = __ZQ_GRID_Y, i;
    __zq_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + __ZQ_TAB_H,
                    __ZQ_SIDE_W - 2, __ZQ_PANEL_H - __ZQ_TAB_H - 4,
                    4, __zq_pixel(__ZQ_VV_RAIL, fourcc), 210, 0);
    for (i = 0; i < __VV_RAILS; i++) {
        u32 cy = y + i * __VV_STRIDE + 4;
        u32 sel = (i == active);
        u32 col = sel ? __zq_pixel(__ZQ_VV_TXT, fourcc)
                      : __zq_pixel(__ZQ_VV_SUB, fourcc);
        if (sel) {
            __zq_box(map, fb, __ZQ_PANEL_X + 4, cy - 2,
                     3, 20, __zq_pixel(__ZQ_VV_VAL, fourcc), 1);
            __zq_glass_card(map, fb, __ZQ_PANEL_X + 9, cy - 2,
                            __ZQ_SIDE_W - 14, 20, 3,
                            __zq_pixel(__ZQ_VV_RAIL_SEL, fourcc), 220, 0);
        }
        __zq_draw_menu_small(map, fb, __ZQ_PANEL_X + 16, cy + 1,
                             __vv_rail_names[i], col);
    }
    /* FPS readout at bottom-left, same as VV */
    {
        char fps[16];
        s32 f = __zq_hok_fps;
        u32 n = 0;
        if (f < 0) f = 0;
        if (f > 999) f = 999;
        memcpy(fps, "FPS: ", 5); n = 5;
        if (f >= 100) { fps[n++] = (char)('0' + f / 100); f %= 100; }
        if (f >= 10 || n > 5) { fps[n++] = (char)('0' + f / 10); f %= 10; }
        fps[n++] = (char)('0' + f);
        fps[n++] = '.';
        fps[n++] = (char)('0' + (f * 10) / 100);
        fps[n] = 0;
        __zq_draw_text(map, fb, __ZQ_PANEL_X + 8,
                       __ZQ_PANEL_Y + __ZQ_PANEL_H - 16,
                       (const u8 *)fps, (int)n,
                       __zq_pixel(__ZQ_VV_VAL, fourcc), 1);
    }
}

static void __zq_vv_paint_sub(struct iosys_map *map,
                              const struct drm_framebuffer *fb, u32 fourcc,
                              u32 sub, u32 scroll)
{
    const struct __vv_sub_item *tab;
    u32 n, vis, r, sx, sy, cx, sw, sh;
    u32 vscroll = scroll;
    u32 bg  = __zq_pixel(__ZQ_VV_BG, fourcc);
    u32 bd  = __zq_pixel(__ZQ_VV_EDGE, fourcc);
    u32 hd  = __zq_pixel(__ZQ_VV_HEAD, fourcc);
    u32 txt = __zq_pixel(__ZQ_VV_TXT, fourcc);
    u32 val = __zq_pixel(__ZQ_VV_VAL, fourcc);
    u32 sep = __zq_pixel(__ZQ_VV_SEP, fourcc);
    const char *const *slist = __zq_vv_style_list(sub, &n);
    if (sub == 7 || sub == 8) {
        /* VV custom list: file lines + toggle + color chip */
        int lk = (sub == 8) ? 1 : 0;
        u32 max = lk ? __vv_custom_lock_n : __vv_custom_loot_n;
        struct __vv_custom_row *arr = lk ? __vv_custom_lock : __vv_custom_loot;
        __zq_glass_card(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                        __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg, 232, bd);
        __zq_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                        __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, 6, hd, 220, 0);
        __zq_draw_menu_small(map, fb, __ZQ_PANEL_X + 12, __ZQ_PANEL_Y + 10,
                             __zq_vv_sub_titles[sub], val);
        __zq_draw_menu_small(map, fb, __ZQ_PANEL_X + 140, __ZQ_PANEL_Y + 10,
                             "返回  ←", txt);
        __zq_draw_menu_small(map, fb, __ZQ_PANEL_X + 300, __ZQ_PANEL_Y + 10,
                             "刷新列表", txt);
        __zq_box(map, fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + __ZQ_TAB_H,
                 __ZQ_PANEL_W - 12, 1, sep, 1);
        sx = __ZQ_PANEL_X + 10;
        sy = __ZQ_PANEL_Y + __ZQ_TAB_H + 8;
        sw = (__ZQ_PANEL_W - 24) / 2;
        sh = 24;
        vscroll = READ_ONCE(__zq_vv_sub_scroll);
        vis = max > vscroll ? max - vscroll : 0;
        if (vis > 28) vis = 28;
        for (r = 0; r < vis; r++) {
            u32 idx = vscroll + r, c = r / 14, row = r % 14;
            u32 col = __ncfg_vv_custom_color(lk, idx);
            cx = sx + c * sw;
            if (__ncfg_palette && col < NOVA_PALETTE_N)
                __zq_vv_row(map, fb, fourcc, cx, sy + row * sh, sw - 4,
                            arr[idx].name, arr[idx].on ? 2 : 1, 0,
                            __zq_pixel(__ncfg_palette[col], fourcc));
            else
                __zq_vv_row(map, fb, fourcc, cx, sy + row * sh, sw - 4,
                            arr[idx].name, arr[idx].on ? 2 : 1, 0, 0);
        }
        return;
    }
    if (sub >= __ZQ_VV_STYLE_SUB_BEGIN) {
        /* style single-choice list: same arrow popup look as VV */
        s32 cur = __zq_cfg_get(__zq_vv_style_cid(sub));
        if (!slist || !n) return;
        __zq_glass_card(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                        __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg, 232, bd);
        __zq_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                        __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, 6, hd, 220, 0);
        __zq_draw_menu_small(map, fb, __ZQ_PANEL_X + 12, __ZQ_PANEL_Y + 10,
                             __zq_vv_sub_titles[sub], val);
        __zq_draw_menu_small(map, fb, __ZQ_PANEL_X + 140, __ZQ_PANEL_Y + 10,
                             "返回  ←", txt);
        __zq_box(map, fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + __ZQ_TAB_H,
                 __ZQ_PANEL_W - 12, 1, sep, 1);
        sx = __ZQ_PANEL_X + 10;
        sy = __ZQ_PANEL_Y + __ZQ_TAB_H + 8;
        sw = (__ZQ_PANEL_W - 24) / 2;
        sh = 26;
        for (r = 0; r < n; r++) {
            u32 c = r / 6, row = r % 6;
            cx = sx + c * sw;
            __zq_vv_row(map, fb, fourcc, cx, sy + row * sh, sw - 4,
                        slist[r], (s32)r == cur ? 2 : 1, 0, 0);
        }
        return;
    }
    tab = __zq_vv_sub_table(sub, &n);
    if (!tab || !n) return;
    __zq_glass_card(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                    __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg, 232, bd);
    __zq_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                    __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, 6, hd, 220, 0);
    __zq_draw_menu_small(map, fb, __ZQ_PANEL_X + 12, __ZQ_PANEL_Y + 10,
                         __zq_vv_sub_titles[sub], val);
    __zq_draw_menu_small(map, fb, __ZQ_PANEL_X + 140, __ZQ_PANEL_Y + 10,
                         "返回  ←", txt);
    __zq_draw_menu_small(map, fb, __ZQ_PANEL_X + 300, __ZQ_PANEL_Y + 10,
                         "全选 / 清空", txt);
    __zq_box(map, fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + __ZQ_TAB_H,
             __ZQ_PANEL_W - 12, 1, sep, 1);
    /* 2 columns x 14 rows, matching the other sub-panels */
    sx = __ZQ_PANEL_X + 10;
    sy = __ZQ_PANEL_Y + __ZQ_TAB_H + 8;
    sw = (__ZQ_PANEL_W - 24) / 2;
    sh = 24;
    vis = n > scroll ? n - scroll : 0;
    if (vis > 28) vis = 28;
    for (r = 0; r < vis; r++) {
        u32 idx = scroll + r, c = r / 14, row = r % 14;
        const struct __vv_sub_item *it = &tab[idx];
        s32 on = __ncfg_vv_sub_get(sub - 1, it->bit);
        cx = sx + c * sw;
        __zq_vv_row(map, fb, fourcc, cx, sy + row * sh, sw - 4,
                    it->name, on ? 2 : 1, 0, 0);
    }
}

static void __zq_vv_paint_menu(struct iosys_map *map,
                               const struct drm_framebuffer *fb, u32 fourcc,
                               u32 page, u32 scroll)
{
    u32 c, r, bg, bd, hd, txt, val, sep;
    if (READ_ONCE(__zq_palette_open)) {
        __zq_palette_paint(map, fb, fourcc);
        return;
    }
    if (READ_ONCE(__zq_vv_sub_id)) {
        __zq_vv_paint_sub(map, fb, fourcc,
                          READ_ONCE(__zq_vv_sub_id), READ_ONCE(__zq_vv_sub_scroll));
        return;
    }
    bg  = __zq_pixel(__ZQ_VV_BG, fourcc);
    bd  = __zq_pixel(__ZQ_VV_EDGE, fourcc);
    hd  = __zq_pixel(__ZQ_VV_HEAD, fourcc);
    txt = __zq_pixel(__ZQ_VV_TXT, fourcc);
    val = __zq_pixel(__ZQ_VV_VAL, fourcc);
    sep = __zq_pixel(__ZQ_VV_SEP, fourcc);

    __zq_glass_card(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                    __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg, 224, bd);
    __zq_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                    __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, 6, hd, 218, 0);
    __zq_box(map, fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + __ZQ_TAB_H,
             __ZQ_PANEL_W - 12, 1, sep, 1);
    __zq_draw_menu_small(map, fb, __ZQ_PANEL_X + __ZQ_SIDE_W + 8,
                         __ZQ_PANEL_Y + 6, "VV 神力", val);
    __zq_draw_menu_small(map, fb, __ZQ_PANEL_X + __ZQ_SIDE_W + 96,
                         __ZQ_PANEL_Y + 6,
                         __zq_cfg_get(__NC_TRK_MODE) ? "危险模式" : "安全模式",
                         __zq_cfg_get(__NC_TRK_MODE) ?
                         __zq_pixel(__ZQ_VV_ON, fourcc) : txt);
    __zq_draw_menu_small(map, fb, __ZQ_PANEL_X + __ZQ_SIDE_W + 168,
                         __ZQ_PANEL_Y + 6, __vv_rail_names[page], txt);
    __zq_draw_menu_small(map, fb, __ZQ_PANEL_X + __ZQ_SIDE_W + 230,
                         __ZQ_PANEL_Y + 6, __zq_vv_cfg_msg, val);
    __zq_vv_rail(map, fb, fourcc, page);
    /* VV-style right scrollbar: thumb tracks __zq_scroll / __vv_max_scroll */
    {
        u32 sx = __ZQ_PANEL_X + __ZQ_PANEL_W - 5;
        u32 sy = __VV_CARD_TOP, sh = __VV_ROWS * __ZQ_ROW_H;
        u32 mx = __vv_max_scroll(page), th = 28;
        s32 ty = (s32)sy;
        if (mx) ty += (s32)((sh - th) * scroll) / (s32)mx;
        __zq_box(map, fb, sx, sy, 3, sh,
                 __zq_pixel(__ZQ_VV_RAIL, fourcc), 1);
        __zq_box(map, fb, sx - 1, (u32)ty, 5, th,
                 __zq_pixel(__ZQ_VV_VAL, fourcc), 1);
    }

    for (c = 0; c < 3; c++) {
        u32 cx = __VV_CARD_X(c);
        u32 n  = __vv_cards[page][c].n;
        u32 vis = n > scroll ? n - scroll : 0;
        if (vis > __VV_ROWS) vis = __VV_ROWS;
        if (!__vv_cards[page][c].title[0]) continue;
        __zq_glass_card(map, fb, cx, __ZQ_GRID_Y, __VV_CARD_W,
                        __VV_TITLE_H + vis * __ZQ_ROW_H + 4,
                        6, __zq_pixel(__ZQ_VV_CARD, fourcc), 228, 0);
        __zq_draw_menu_small(map, fb, cx + 6, __ZQ_GRID_Y + 3,
                             __vv_cards[page][c].title, val);
        __zq_box(map, fb, cx + 4, __ZQ_GRID_Y + __VV_TITLE_H - 2,
                 __VV_CARD_W - 8, 1, sep, 1);
        for (r = 0; r < vis; r++) {
            const struct __vv_item *it = __vv_item_at(page, c, scroll + r);
            s32 v;
            if (!it) continue;
            v = __zq_cfg_get(it->cfg_id);
            if (it->cfg_id == __NC_VV_SOFTLK_UI)
                v = __zq_cfg_get(__NC_SOFTLK);
            else if (it->cfg_id == __NC_VV_HUMANHAND_UI)
                v = __zq_cfg_get(__NC_HUMANHAND);
            if (it->kind == 3) {
                u32 ci = (v >= 0 && v < NOVA_PALETTE_N) ? (u32)v : 0u;
                __zq_vv_row(map, fb, fourcc, cx + 2,
                            __VV_CARD_TOP + r * __ZQ_ROW_H,
                            __VV_CARD_W - 4, it->label, 0, 0, 0);
                __zq_glass_card(map, fb, cx + __VV_CARD_W - 36,
                                __VV_CARD_TOP + r * __ZQ_ROW_H + 3,
                                30, 14, 5,
                                __zq_pixel(__ncfg_palette ?
                                           __ncfg_palette[ci] : 0xff00e5ffu,
                                           fourcc), 255, 0);
            } else if (it->kind == 2) {
                __zq_vv_row(map, fb, fourcc, cx + 2,
                            __VV_CARD_TOP + r * __ZQ_ROW_H,
                            __VV_CARD_W - 4, it->label, 0, 0,
                            __zq_pixel(__ZQ_VV_VAL, fourcc));
                __zq_draw_menu_small(map, fb, cx + __VV_CARD_W - 26,
                                     __VV_CARD_TOP + r * __ZQ_ROW_H + 2,
                                     ">", __zq_pixel(__ZQ_VV_VAL, fourcc));
            } else if (it->cfg_id == __NC_VV_SOFTLK_UI ||
                       it->cfg_id == __NC_VV_HUMANHAND_UI) {
                __zq_vv_row(map, fb, fourcc, cx + 2,
                            __VV_CARD_TOP + r * __ZQ_ROW_H,
                            __VV_CARD_W - 4, it->label, 2,
                            (s32)__zq_cfg_get(it->cfg_id == __NC_VV_SOFTLK_UI
                                              ? __NC_SOFTLK : __NC_HUMANHAND), 0);
            } else if (it->kind == 1)
                __zq_vv_row(map, fb, fourcc, cx + 2,
                            __VV_CARD_TOP + r * __ZQ_ROW_H,
                            __VV_CARD_W - 4, it->label, 3,
                            (s32)it->cfg_id, 0);
            else
                __zq_vv_row(map, fb, fourcc, cx + 2,
                            __VV_CARD_TOP + r * __ZQ_ROW_H,
                            __VV_CARD_W - 4, it->label,
                            (it->kind == 0 && v) ? 2 : 1, 0, 0);
        }
    }
}

static void __zq_vv_set_msg(const char *s)
{
    u32 i;
    for (i = 0; i < sizeof(__zq_vv_cfg_msg) - 1 && s[i]; i++)
        __zq_vv_cfg_msg[i] = s[i];
    __zq_vv_cfg_msg[i] = 0;
}

static bool __zq_vv_touch_sub(int x, int y, int dy)
{
    u32 sub = READ_ONCE(__zq_vv_sub_id), n, mx, scroll, r, c, idx;
    const struct __vv_sub_item *tab;
    u32 sx = __ZQ_PANEL_X + 10, sy = __ZQ_PANEL_Y + __ZQ_TAB_H + 8;
    u32 sw = (__ZQ_PANEL_W - 24) / 2, sh = 24;
    const char *const *slist = __zq_vv_style_list(sub, &n);
    if (sub == 7 || sub == 8) {
        int lk = (sub == 8) ? 1 : 0;
        u32 max = lk ? __vv_custom_lock_n : __vv_custom_loot_n;
        if ((u32)y < __ZQ_PANEL_Y + __ZQ_TAB_H) {
            if ((u32)x >= __ZQ_PANEL_X + 130 && (u32)x < __ZQ_PANEL_X + 240)
                WRITE_ONCE(__zq_vv_sub_id, 0);
            else if ((u32)x >= __ZQ_PANEL_X + 290 && (u32)x < __ZQ_PANEL_X + 380) {
                if (1) __ncfg_vv_custom_load();
                __zq_vv_set_msg("LIST REFRESHED");
            } else if ((u32)x >= __ZQ_PANEL_X + 380) {
                /* open palette for current visible row's color (or all-rows batch) */
                u32 col = (max)
                          ? __ncfg_vv_custom_color(lk, READ_ONCE(__zq_vv_sub_scroll)) : 0;
                if (col >= NOVA_PALETTE_N) col = 0;
                WRITE_ONCE(__zq_palette_custom_lk, lk ? 2u : 1u);
                WRITE_ONCE(__zq_palette_custom_max, max | 0x80000000u);
                WRITE_ONCE(__zq_palette_target, (s32)col);
                WRITE_ONCE(__zq_palette_open, 1);
            }
            return true;
        }
        if (dy > 24 || dy < -24) {
            u32 mx = max > 28 ? max - 28 : 0;
            scroll = READ_ONCE(__zq_vv_sub_scroll);
            WRITE_ONCE(__zq_vv_sub_scroll,
                       dy < 0 ? (scroll < mx ? scroll + 1 : mx)
                              : (scroll ? scroll - 1 : 0));
            return true;
        }
        if ((u32)x < sx || (u32)y < sy) return false;
        c = ((u32)x - sx) / sw;
        if (c >= 2) return false;
        r = ((u32)y - sy) / 24;
        if (r >= 14) return false;
        scroll = READ_ONCE(__zq_vv_sub_scroll);
        idx = scroll + c * 14 + r;
        if (idx >= max) return false;
        if ((u32)x >= sx + c * sw + sw - 44) {
            u32 col = (idx < max)
                      ? __ncfg_vv_custom_color(lk, idx) : 0;
            if (col >= NOVA_PALETTE_N) col = 0;
            WRITE_ONCE(__zq_palette_custom_lk, lk ? 2u : 1u);
            WRITE_ONCE(__zq_palette_custom_max, idx + 1); /* single-row target */
            WRITE_ONCE(__zq_palette_target, (s32)col);
            WRITE_ONCE(__zq_palette_open, 1);
            return true;
        }
        if (1) __ncfg_vv_custom_toggle(lk, idx);
        return true;
    }
    if (sub >= __ZQ_VV_STYLE_SUB_BEGIN) {
        /* style single choice: tap an option -> set cfg id, close popup */
        if ((u32)y < __ZQ_PANEL_Y + __ZQ_TAB_H) {
            if ((u32)x >= __ZQ_PANEL_X + 130 && (u32)x < __ZQ_PANEL_X + 240)
                WRITE_ONCE(__zq_vv_sub_id, 0);
            return true;
        }
        if (!slist || (u32)x < sx || (u32)y < sy) return false;
        c = ((u32)x - sx) / sw;
        if (c >= 2) return false;
        r = ((u32)y - sy) / 26;
        idx = c * 6 + r;
        if (r >= 6 || idx >= n) return false;
        __zq_cfg_set(__zq_vv_style_cid(sub), (s32)idx);
        __zq_vv_set_msg("STYLE SET");
        WRITE_ONCE(__zq_vv_sub_id, 0);
        return true;
    }
    tab = __zq_vv_sub_table(sub, &n);
    if (!tab || !n) return false;
    mx = n > 28 ? n - 28 : 0;
    scroll = READ_ONCE(__zq_vv_sub_scroll);
    if (dy > 24 || dy < -24) {
        u32 ns = dy < 0 ? (scroll < mx ? scroll + 1 : mx)
                        : (scroll ? scroll - 1 : 0);
        WRITE_ONCE(__zq_vv_sub_scroll, ns);
        return true;
    }
    if ((u32)y < __ZQ_PANEL_Y + __ZQ_TAB_H) {
        if ((u32)y >= __ZQ_PANEL_Y && (u32)x >= __ZQ_PANEL_X + 130 &&
            (u32)x < __ZQ_PANEL_X + 240) {
            WRITE_ONCE(__zq_vv_sub_id, 0);
            WRITE_ONCE(__zq_vv_sub_scroll, 0);
            return true;
        }
        if ((u32)y >= __ZQ_PANEL_Y && (u32)x >= __ZQ_PANEL_X + 290) {
            if (1) {
                __ncfg_vv_sub_all(sub - 1, 1);
                __zq_vv_set_msg("SUB ALL ON");
            }
            return true;
        }
        return true;
    }
    if ((u32)x < sx || (u32)y < sy) return false;
    c = ((u32)x - sx) / sw;
    if (c >= 2) return false;
    r = ((u32)y - sy) / sh;
    if (r >= 14) return false;
    idx = scroll + c * 14 + r;
    if (idx >= n) return false;
    if (1)
        __ncfg_vv_sub_toggle(sub - 1, tab[idx].bit);
    return true;
}

static bool __zq_vv_touch(int x, int y, int dy)
{
    u32 page, scroll, mx, c, r, cx, half, id;
    const struct __vv_item *it;
    if (READ_ONCE(__zq_palette_open)) {
        if ((u32)y < __ZQ_PAL_BY || (u32)y >= __ZQ_PAL_BY + __ZQ_PAL_BH ||
            (u32)x < __ZQ_PAL_BX || (u32)x >= __ZQ_PAL_BX + __ZQ_PAL_BW)
            WRITE_ONCE(__zq_palette_open, 0);
        else
            __zq_palette_touch(x, y, dy);
        return true;
    }
    if (READ_ONCE(__zq_vv_sub_id))
        return __zq_vv_touch_sub(x, y, dy);
    if ((u32)y < __ZQ_PANEL_Y + __ZQ_TAB_H) return false;
    /* left rail click -> switch category */
    if ((u32)x >= __ZQ_PANEL_X + 2 && (u32)x < __ZQ_PANEL_X + __ZQ_SIDE_W) {
        u32 t = (u32)(y - __ZQ_GRID_Y) / __VV_STRIDE;
        if (t < __VV_RAILS) {
            WRITE_ONCE(__zq_page, t);
            WRITE_ONCE(__zq_scroll, 0);
            return true;
        }
        return false;
    }
    page = READ_ONCE(__zq_page) % __VV_RAILS;
    mx = __vv_max_scroll(page);
    scroll = READ_ONCE(__zq_scroll);
    if (scroll > mx) scroll = mx;
    if (dy > 24 || dy < -24) {
        u32 ns = dy < 0 ? (scroll < mx ? scroll + 1 : mx) :
                          (scroll ? scroll - 1 : 0);
        WRITE_ONCE(__zq_scroll, ns);
        return true;
    }
    if ((u32)y < __VV_CARD_TOP ||
        (u32)x < __ZQ_GRID_X ||
        (u32)x >= __ZQ_GRID_X + 3 * (__VV_CARD_W + __VV_CARD_GAP))
        return false;
    c = ((u32)x - __ZQ_GRID_X) / (__VV_CARD_W + __VV_CARD_GAP);
    if (c >= 3) return false;
    cx = __VV_CARD_X(c);
    if ((u32)x >= cx + __VV_CARD_W) return false;
    r = (u32)(y - __VV_CARD_TOP) / __ZQ_ROW_H;
    if (r >= __VV_ROWS) return false;
    it = __vv_item_at(page, c, scroll + r);
    if (!it) return false;
    id = it->cfg_id;
    /* Virtual VV UI ids: pure-kernel local config / sub-panels, zero game memory */
    if (id >= __NC_VV_VIRTUAL_BASE) {
        /* status readouts 10030..10037 and slot indicators are display-only */
        if ((id >= 10030 && id <= 10037) ||
            (id >= __NC_VV_CUSTOM0 + 1 && id <= __NC_VV_CUSTOM0 + 12) ||
            (id >= __NC_VV_CUSTOMC0 + 1 && id <= __NC_VV_CUSTOMC0 + 12) ||
            (id >= __NC_VV_CFGSLOT0 + 1 && id <= __NC_VV_CFGSLOT0 + 12))
            return true;
        if (id >= __NC_VV_SUB_SMG && id <= __NC_VV_SUB_AMMO) {
            WRITE_ONCE(__zq_vv_sub_id, id - __NC_VV_SUB_SMG + 1);
            WRITE_ONCE(__zq_vv_sub_scroll, 0);
            return true;
        }
        if (id == __NC_VV_G_STYLE || id == __NC_VV_G_PERSON) {
            WRITE_ONCE(__zq_vv_sub_id, id == __NC_VV_G_STYLE ? 5 : 6);
            WRITE_ONCE(__zq_vv_sub_scroll, 0);
            return true;
        }
        if (id == __NC_VV_AIM_PART_UI) {
            WRITE_ONCE(__zq_vv_sub_id, 9);
            WRITE_ONCE(__zq_vv_sub_scroll, 0);
            return true;
        }
        if (id == __NC_VV_AIM_TRIG_UI) {
            WRITE_ONCE(__zq_vv_sub_id, 10);
            WRITE_ONCE(__zq_vv_sub_scroll, 0);
            return true;
        }
        if (id == __NC_VV_G_CSTM_LOOT || id == __NC_VV_G_CSTM_LOCK) {
            if (1) __ncfg_vv_custom_load();
            WRITE_ONCE(__zq_vv_sub_id, id == __NC_VV_G_CSTM_LOOT ? 7 : 8);
            WRITE_ONCE(__zq_vv_sub_scroll, 0);
            return true;
        }
        if (id == __NC_VV_CFG_READ) {
            __zq_vv_set_msg("LOCAL CFG READ");
            return true;
        }
        if (id == __NC_VV_CFG_VERIFY) {
            __zq_vv_set_msg((__ncfg_vv_status(__NC_VV_ST_CRC)) ? "CRC OK" : "CRC FAIL");
            return true;
        }
        if (id == __NC_VV_CFG_RELOAD) {
            if (1)
            __ncfg_load();
            __zq_vv_set_msg("CFG RELOADED");
            return true;
        }
        if (id == __NC_VV_CFG_SAVE) {
            if (1)
            __ncfg_save();
            __zq_vv_set_msg("CFG SAVED");
            return true;
        }
        if (id == __NC_VV_CFG_RESET) {
            __ncfg_reset_defaults();
            __zq_vv_set_msg("CFG RESET");
            return true;
        }
        if (id == __NC_VV_CFG_AUTO) {
            __zq_cfg_set(__NC_ASAVE, __zq_cfg_get(__NC_ASAVE) ? 0 : 1);
            __zq_vv_set_msg("AUTO SAVE TOGGLED");
            return true;
        }
        if (id == __NC_VV_CFG_INFO) {
            __zq_vv_set_msg("NO GAME MEM READ");
            return true;
        }
        if (id == __NC_VV_CSTM_EN) {
            __zq_vv_set_msg(__zq_cfg_get(58) ? "CSTM ON" : "CSTM OFF");
            return true;
        }
        if (id == __NC_VV_CSTM_SHOW) {
            char buf[24];
            u32 n = __ncfg_vv_custom_count(0);
            if (n)
                __ncfg_vv_custom_get((__zq_vv_loot_cur % n), 0, buf, sizeof(buf));
            else
                __zq_vv_set_msg("CSTM EMPTY");
            if (n) __zq_vv_set_msg(buf);
            return true;
        }
        if (id == __NC_VV_CSTM_ADD) {
            const char *s = __zq_vv_loot_pool[__zq_vv_loot_cur %
                            (sizeof(__zq_vv_loot_pool) / sizeof(__zq_vv_loot_pool[0]))];
            if (__ncfg_vv_custom_add(s))
                __zq_vv_set_msg("CSTM ADDED");
            __zq_vv_loot_cur++;
            return true;
        }
        if (id == __NC_VV_CSTM_DEL) {
            if (1) __ncfg_vv_custom_del(0);
            __zq_vv_set_msg("CSTM DEL");
            return true;
        }
        if (id == __NC_VV_CSTM_CLADD) {
            const char *s = __zq_vv_class_pool[__zq_vv_class_cur %
                            (sizeof(__zq_vv_class_pool) / sizeof(__zq_vv_class_pool[0]))];
            if (__ncfg_custom_class_add(s))
                __zq_vv_set_msg("CLASS ADDED");
            __zq_vv_class_cur++;
            return true;
        }
        if (id == __NC_VV_CSTM_CLDEL) {
            __ncfg_custom_class_del(0);
            __zq_vv_set_msg("CLASS DEL");
            return true;
        }
        if (id == __NC_VV_CSTM_CLEAR) {
            u32 n, m;
            n = __ncfg_vv_custom_count(0);
            while (n--) __ncfg_vv_custom_del(0);
            m = __ncfg_vv_custom_count(1);
            while (m--) __ncfg_custom_class_del(0);
            __zq_vv_set_msg("CSTM CLEARED");
            return true;
        }
        if (id == __NC_VV_ST_DUMP) {
            __zq_vv_set_msg("DUMP: LOCAL ONLY");
            return true;
        }
        if (id == __NC_VV_ST_CLEAR) {
            __zq_vv_set_msg("CACHE CLEARED");
            return true;
        }
        if (id == __NC_VV_DEC_FLASH) {
            __zq_vv_set_msg("FLASH DEC LOCAL");
            return true;
        }
        if (id == __NC_VV_DEC_ARRAY) {
            __zq_vv_set_msg("ARRAY DEC LOCAL");
            return true;
        }
        return true;
    }
    if (it->kind == 3) {
        WRITE_ONCE(__zq_palette_target, it->cfg_id);
        WRITE_ONCE(__zq_palette_open, 1);
        return true;
    }
    if (it->cfg_id == __NC_VV_AIM_PART_UI) {
        WRITE_ONCE(__zq_vv_sub_id, 9);
        WRITE_ONCE(__zq_vv_sub_scroll, 0);
        return true;
    }
    if (it->cfg_id == __NC_VV_SOFTLK_UI) {
        s32 nv = __zq_cfg_get(__NC_SOFTLK) ? 0 : 1;
        __zq_cfg_set(__NC_SOFTLK, nv);
        __zq_vv_set_msg(nv ? "SOFT LOCK ON" : "FAST LOCK");
        return true;
    }
    if (it->cfg_id == __NC_VV_HUMANHAND_UI) {
        s32 nv = __zq_cfg_get(__NC_HUMANHAND) ? 0 : 1;
        __zq_cfg_set(__NC_HUMANHAND, nv);
        __zq_vv_set_msg(nv ? "HUMAN HAND ON" : "HUMAN HAND OFF");
        return true;
    }
    if (it->cfg_id == __NC_TRK_MODE) {
        s32 nv = __zq_cfg_get(__NC_TRK_MODE) ? 0 : 1;
        __zq_cfg_set(__NC_TRK_MODE, nv);
        __zq_vv_set_msg(nv ? "SAFE MODE: NO TRACK" : "DANGER MODE: TRACK ON");
        return true;
    }
    /* Safe mode hard gate: tracking switches and sliders have no effect. */
    if (!__zq_cfg_get(__NC_TRK_MODE) &&
        it->cfg_id >= __NC_TRK_ENABLE && it->cfg_id <= __NC_TRK_PRI) {
        __zq_vv_set_msg("SAFE MODE: SWITCH TO DANGER");
        return true;
    }
    if (it->kind == 1) {
        half = (int)((u32)x - cx) % (int)__VV_CARD_W;
        __zq_slider_step(it->cfg_id, half >= (int)__VV_CARD_W / 2 ? 1 : -1);
    } else {
        s32 nv = __zq_cfg_get(it->cfg_id) ? 0 : 1;
        __zq_cfg_set(it->cfg_id, nv);
        if (it->cfg_id == 12) __na_set_aim_en(nv);
        else if (it->cfg_id == 13) __na_set_recoil_en(nv);
        else if (it->cfg_id == __NC_TRK_ENABLE)
            __zq_vv_set_msg(nv ? "TRACK ON" : "TRACK OFF");
    }
    return true;
}

static void __zq_paint_fb(struct drm_framebuffer *fb)
{
    struct iosys_map map[4] = {};
    char text[128];
    u32 text_len, fg, bg, border, on, off, btn;
    u32 fourcc;
    int ret, nplanes;

    if (!fb)
        return;
    WRITE_ONCE(__zq_fb_w, fb->width);
    WRITE_ONCE(__zq_fb_h, fb->height);
    if (fb->modifier && drm_is_afbc(fb->modifier))
        return;                     /* AFBC is compressed, no linear pixels */
    if (!drm_gem_fb_get_obj(fb, 0))
        return;
    nplanes = fb->format->num_planes;
    if (nplanes < 1 || nplanes > 4 || fb->format->cpp[0] != 4)
        return;

    ret = drm_gem_fb_vmap(fb, map, NULL);
    if (ret)
        return;
    ret = drm_gem_fb_begin_cpu_access(fb, DMA_BIDIRECTIONAL);
    if (ret) {
        drm_gem_fb_vunmap(fb, map);
        return;
    }

    mutex_lock(&__zq_lk);
    if (!READ_ONCE(__zq_en)) {
        mutex_unlock(&__zq_lk);
        goto done;
    }
    memcpy(text, __zq_text, sizeof(text));
    text_len = __zq_text_len;
    fg = __zq_color;
    mutex_unlock(&__zq_lk);

    if (text_len > sizeof(text))
        text_len = sizeof(text);
    text[sizeof(text) - 1] = '\0';

    fourcc = fb->format->format;
    bg     = __zq_pixel(__ZQ_VV_BG, fourcc);
    border = __zq_pixel(__ZQ_VV_EDGE, fourcc);
    on     = __zq_pixel(__ZQ_VV_ON, fourcc);
    off    = __zq_pixel(__ZQ_VV_OFF, fourcc);
    btn    = __zq_pixel(__ZQ_VV_EXIT, fourcc);

    if (READ_ONCE(__zq_menu_open)) {
        /*       :    ATT/AMMO            */
        if (READ_ONCE(__zq_sub) == __ZQ_SUB_ATT && !__zq_cfg_get(41))
            WRITE_ONCE(__zq_sub, __ZQ_SUB_GRP(1));
        if (READ_ONCE(__zq_sub) == __ZQ_SUB_AMMO && !__zq_cfg_get(42))
            WRITE_ONCE(__zq_sub, __ZQ_SUB_GRP(1));
    }
    if (READ_ONCE(__zq_menu_open)) {
        u32 page = READ_ONCE(__zq_page) % __VV_RAILS;
        u32 scroll = READ_ONCE(__zq_scroll), mx;
        int gid = __na_game_id();
        /* gid==1 uses VV 8-rail x 3-card layout; other games keep original */
        if (gid == 1) {
            mx = __vv_max_scroll(page);
            if (scroll > mx) {
                scroll = mx;
                WRITE_ONCE(__zq_scroll, mx);
            }
            __zq_vv_paint_menu(&map[0], fb, fourcc, page, scroll);
            goto after_menu;
        }
        {
            u32 c, r, rr, wn;
            struct __zq_widget *widgets = __zq_cur_widgets(gid, &wn);
            __zq_glass_card(&map[0], fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                            __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg, 220, border);
            __zq_glass_card(&map[0], fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                            __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, 6,
                            __zq_pixel(__ZQ_VV_HEAD, fourcc), 216, 0);
            __zq_box(&map[0], fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + __ZQ_TAB_H,
                     __ZQ_PANEL_W - 12, 1, __zq_pixel(__ZQ_VV_SEP, fourcc), 1);
            __zq_draw_menu_small(&map[0], fb, __ZQ_PANEL_X + __ZQ_SIDE_W + 8,
                                 __ZQ_PANEL_Y + 11, __zq_tabs_pubg[page],
                                 __zq_pixel(__ZQ_VV_TXT, fourcc));
            __zq_vv_rail(&map[0], fb, fourcc, page);
            for (r = 0; r < __ZQ_VISIBLE_ROWS; r++) {
                rr = scroll + r;
                for (c = 0; c < __ZQ_COLS; c++) {
                    u32 cx = __ZQ_COL_X(c);
                    u32 cy = __ZQ_GRID_Y + r * __ZQ_ROW_H;
                    int wi = -1, k;
                    for (k = 0; k < (int)wn; k++)
                        if (widgets[k].page == page &&
                            widgets[k].row == rr &&
                            widgets[k].col == c) { wi = k; break; }
                    if (wi < 0) continue;
                    {
                        const struct __zq_widget *w = &widgets[wi];
                        s32 v = __zq_cfg_get(w->cfg_id);
                        s32 kind = -1;
                        u32 hc = 0;
                        if (w->kind == __ZQ_W_TOGGLE) kind = v ? 2 : 1;
                        else if (w->kind == __ZQ_W_GROUP) {
                            hc = __zq_pixel(__ZQ_VV_VAL, fourcc);
                            kind = 2;
                        } else if (w->kind == __ZQ_W_SLIDER ||
                                   w->kind == __ZQ_W_PLUS ||
                                   w->kind == __ZQ_W_MINUS) {
                            kind = 3;
                        }
                        __zq_vv_row(&map[0], fb, fourcc, cx, cy, __ZQ_COL_W,
                                    w->label, kind,
                                    (kind == 3) ? (s32)w->cfg_id : v, hc);
                    }
                }
            }
            if (gid == 2) {
                __zq_hok_status(&map[0], fb, fourcc);
                __zq_hok_cd_paint(&map[0], fb, fourcc);
            }
        }
    } /* __zq_menu_open */
after_menu:

    /* ---- ESP features: each gated by its OWN cfg id (no duds) ---- */
    {
        int nt = 0;
        struct nova_target *tg = __na_gt(&nt);
        if (tg && nt > 0) {
            int ti, ei;
            for (ti = 0; ti < nt; ti++) {
                const struct nova_target *t = &tg[ti];
                u32 bw = __zq_pixel(t->color, fourcc);
                int nb = t->nbones;
                u32 bx = __zq_fbits_to_px(&t->bx);
                u32 by = __zq_fbits_to_px(&t->by);
                u32 bwpx = __zq_fbits_to_px(&t->w);
                u32 bhpx = __zq_fbits_to_px(&t->h);
                u32 top;

                if (nb > 14) nb = 14;
                top = (by > bhpx / 2) ? by - bhpx / 2 : by;

                /*      (cfg45 + VCOL/CCOL):   /       */
                if (__ncfg_get_val && __ncfg_get && __ncfg_get_val(__NC_COVC)) {
                    u32 argb = t->visible ? __ncfg_get()->color_visible
                                          : __ncfg_get()->color_cover;
                    if (__ncfg_get_val(__NC_VCOL) == 9 && t->visible)
                        argb = t->color;
                    bw = __zq_pixel(argb, fourcc);
                }

                /*           (cfg134):     ,        +
                 *                     (         ). */
                if (__ncfg_get_val && __ncfg_get_val(__NC_VISR) && t->visible) {
                    u32 red = __zq_pixel(0xffff2020, fourcc);
                    u32 hx = bx, hy = (nb > 0) ? __zq_fbits_to_px(&t->bones[0][1]) : top;
                    u32 bwh = bwpx >= 4 ? bwpx : 16;
                    u32 bhh = bhpx >= 4 ? bhpx : 24;
                    __zq_box(&map[0], fb, bx - bwh / 2, top, bwh, bhh, red, 1);
                    __zq_box(&map[0], fb, bx - bwh / 2 - 2, top - 2,
                             bwh + 4, bhh + 4, red, 0);
                    __zq_line(&map[0], fb, fb->width / 2, 0, hx, hy, red, 2);
                }

                /* BOX (id=2) : ##draw_box (VISR               ) */
                if (__zq_cfg_get(2) && bwpx >= 4 && bhpx >= 4 &&
                    !(__ncfg_get_val && __ncfg_get_val(__NC_VISR) && t->visible))
                    __zq_box(&map[0], fb, bx - bwpx / 2, top, bwpx, bhpx, bw, 0);

                /* SKELETON (id=1) : ##draw_bone (        ) */
                if (__zq_cfg_get(1) && nb >= 2 &&
                    !(__ncfg_get_val && __ncfg_get_val(__NC_VISR) && t->visible)) {
                    for (ei = 0; ei < 15; ei++) {
                        u8 a = __zq_bone_edges[ei][0];
                        u8 b = __zq_bone_edges[ei][1];
                        u32 x0, y0, x1, y1;
                        if (a >= nb || b >= nb)
                            continue;
                        x0 = __zq_fbits_to_px(&t->bones[a][0]);
                        y0 = __zq_fbits_to_px(&t->bones[a][1]);
                        x1 = __zq_fbits_to_px(&t->bones[b][0]);
                        y1 = __zq_fbits_to_px(&t->bones[b][1]);
                        __zq_line(&map[0], fb, x0, y0, x1, y1, bw, 1);
                    }
                }

                /* HP (id=3) : ##draw_hp, bar above box, green fill */
                if (__zq_cfg_get(3) && t->hp > 0) {
                    u32 full = bwpx ? bwpx : 40;
                    u32 hpfill = (t->hp >= 100) ? full : (full * (u32)t->hp) / 100;
                    u32 hy = (top > 8) ? top - 8 : top;
                    __zq_box(&map[0], fb, bx - full / 2, hy, full, 4,
                             __zq_pixel(0xff404040, fourcc), 1);
                    __zq_box(&map[0], fb, bx - full / 2, hy, hpfill, 4,
                             __zq_pixel(0xff00c000, fourcc), 1);
                }

                /* NAME (id=6) : ##draw_name (ASCII-folded FString) */
                if (__zq_cfg_get(6) && t->name[0])
                    __zq_draw_utf16(&map[0], fb, bx - 20,
                                (top > 20) ? top - 20 : top,
                                t->name, 24,
                                __zq_pixel(0xffffffff, fourcc));

                /* DIST (id=7) : ##draw_dis, rough metres from box height
                 * (near = big box). ref: 40px ~ 100m -> m = 4000/px. */
                if (__zq_cfg_get(7) && bhpx > 0)
                    __zq_num(&map[0], fb, bx - 8, by + bhpx / 2 + 2,
                             (s32)(4000u / bhpx),
                             __zq_pixel(0xffffff00, fourcc), 1);

                /* ARMOR (id=8) : ##draw_armor */
                if (__zq_cfg_get(8) && t->armor > 0)
                    __zq_num(&map[0], fb, bx + 6,
                             (top > 18) ? top - 18 : top, t->armor,
                             __zq_pixel(0xff00c0ff, fourcc), 1);

                /* WEAPON (id=9) :        (16x9   )  ,      .
                 *     id     ;          ,        . */
                if (__zq_cfg_get(9) && t->wimg_id)
                    __zq_wicon(&map[0], fb, bx - 8, by + bhpx / 2 + 12,
                               t->wimg_id, __zq_pixel(0xffffc000, fourcc));

                /* TEAM (id=10) : ##draw_team, small color dot above head */
                if (__zq_cfg_get(10))
                    __zq_circle(&map[0], fb, bx, (by > 6) ? by - 6 : by, 3,
                        (t->team & 1) ? __zq_pixel(0xffff00ff, fourcc)
                                      : __zq_pixel(0xff00ffff, fourcc));

                /*     :    /      /        /      / KD /     */
                if (__ncfg_get_val && __ncfg_get && __ncfg_palette) {
                if (__ncfg_get_val(__NC_HHEAD) && t->head_lv >= 0)
                    __zq_num(&map[0], fb, bx - 14, top > 28 ? top - 28 : top,
                             t->head_lv, __zq_pixel(0xffffff40, fourcc), 1);
                if (__ncfg_get_val(__NC_HVEST) && t->vest_lv >= 0)
                    __zq_num(&map[0], fb, bx + 8, top > 28 ? top - 28 : top,
                             t->vest_lv, __zq_pixel(0xff40c0ff, fourcc), 1);
                if (__ncfg_get_val(__NC_PROF) && t->prof_id) {
                    u32 pc = (t->prof_id & 0x7f) % 10;
                    __zq_num(&map[0], fb, bx - 22, top > 34 ? top - 34 : top,
                             (s32)(t->prof_id & 0x7f),
                             __ncfg_palette[pc], 1);
                }
                if (__ncfg_get_val(__NC_WIMG) && t->wimg_id)
                    __zq_wicon(&map[0], fb, bx - 8,
                               by + bhpx / 2 + 20,
                               t->wimg_id, __zq_pixel(0xff00ffff, fourcc));
                if (__ncfg_get_val(__NC_TEAMG)) {
                    u32 pid = (u32)(t->team & 0x7f) % 10;
                    __zq_circle(&map[0], fb, bx - bwpx / 2 - 6, top, 4,
                                __ncfg_palette[pid]);
                    __zq_num(&map[0], fb, bx - bwpx / 2 - 14, top,
                             (s32)(t->team & 0x7f), __ncfg_palette[pid], 1);
                }
                if (__ncfg_get_val(__NC_KD) && t->kills >= 0 && t->deaths >= 0) {
                    char kd[12];
                    s32 k = t->deaths > 0 ? ((t->kills * 100) / t->deaths) : (t->kills * 100);
                    kd[0] = 'K'; kd[1] = 'D';
                    kd[2] = (char)('0' + (k / 100) % 10);
                    kd[3] = '.';
                    kd[4] = (char)('0' + (k / 10) % 10);
                    kd[5] = (char)('0' + k % 10);
                    kd[6] = 0;
                    __zq_draw_text(&map[0], fb, bx - 16, top > 42 ? top - 42 : top,
                                   (const u8 *)kd, 6,
                                   __zq_pixel(0xff80ff80, fourcc), 1);
                }
                if (__ncfg_get_val(__NC_KING) && t->is_king)
                    __zq_draw_text(&map[0], fb, bx - 12, top > 50 ? top - 50 : top,
                                   (const u8 *)"KING", 4,
                                   __zq_pixel(0xffffd000, fourcc), 1);
                } /* __ncfg_get_val && __ncfg_get */
            }
            /*    360     (      ,    ,   ) */
            if (__ncfg_get_val && __ncfg_get && __ncfg_get_val(__NC_BACK))
                __zq_back_arrows(&map[0], fb, fourcc, tg, nt);
        }
        /* CROSS (id=11) : ##aim_circle, pure draw at screen center */
        if (__zq_cfg_get(11))
            __zq_radar_ring(&map[0], fb, READ_ONCE(__zq_fb_w) / 2,
                        READ_ONCE(__zq_fb_h) / 2, 12,
                        __zq_pixel(0xff00ff00, fourcc));
    }

    /* ---- VV      (cfg40    ; cfg41/42 +       ) ---- */
    if (__zq_cfg_get(40)) {
        struct nova_loot_snap *ls = __na_get_loot_snap();
        if (ls && ls->n > 0) {
            int li, pass;
            /*     : pass0     , pass1     .
             *       ,         ,            . */
            for (pass = 0; pass < 2; pass++)
            for (li = 0; li < ls->n && li < NOVA_LOOT_MAX; li++) {
                const struct nova_loot_item *it = &ls->item[li];
                u32 lx, ly;
                if (!!(it->flags & 8u) != pass)
                    continue;
                lx = __zq_fbits_to_px(&it->bx);
                ly = __zq_fbits_to_px(&it->by);
                if (!__na_lc_should_draw(it->item_id, it->category))
                    continue;
                /*            (cfg143, 0=  );      */
                if (it->flags & 8u) {
                    s32 rmax = __zq_cfg_get(__NC_RLIST_DIST);
                    if (rmax > 0 && it->dist_m > rmax) continue;
                }
                /*      100m,      ;        LSTD */
                if (it->category == NOVA_LC_BOX) {
                    if (it->dist_m > 100) continue;
                } else if (it->category != NOVA_LC_AIRDROP &&
                           !(it->flags & 8u) &&
                           __ncfg_get_val(__NC_LSTD) > 0 &&
                           it->dist_m > __ncfg_get_val(__NC_LSTD)) {
                    continue;
                }
                /*   /         (cfg129, bit2) */
                if (__ncfg_get_val && __ncfg_get_val(__NC_BPREV) &&
                    (it->flags & 4u)) {
                    u32 pc = __zq_pixel(0xffffd000, fourcc);
                    __zq_box(&map[0], fb, lx - 4, ly - 4, 10, 10, pc, 0);
                    if (it->name[0])
                        __zq_draw_text(&map[0], fb, lx + 8, ly - 10,
                                       (const u8 *)it->name, strlen(it->name),
                                       pc, 1);
                }
                __zq_box(&map[0], fb, lx - 2, ly - 2, 6, 6,
                         __zq_pixel(it->color, fourcc), 1);
                if (it->name[0])
                    __zq_draw_text(&map[0], fb, lx + 6, ly - 6,
                                   (const u8 *)it->name,
                                   strlen(it->name),
                                   __zq_pixel(it->color, fourcc),
                                   (u32)__ncfg_get_val(__NC_TXTZ));
                /*           :    +   (m) (cfg142,    ) */
                if ((it->flags & 8u) && __zq_cfg_get(__NC_RLIST_MK)) {
                    u32 mc = __zq_pixel(it->color, fourcc);
                    __zq_box(&map[0], fb, lx - 5, ly - 5, 12, 12, mc, 0);
                    __zq_num(&map[0], fb, lx + 6 + 6 * (u32)strlen(it->name) + 4,
                             ly - 6, it->dist_m, mc, 1);
                    if (__zq_cfg_get(__NC_RLIST_DBG)) {
                        __zq_cstr(&map[0], fb, lx + 6, ly + 12, "DIST", mc);
                        __zq_num(&map[0], fb, lx + 36, ly + 12,
                                 __zq_cfg_get(__NC_RLIST_DIST), mc, 1);
                    }
                }
                /*        /           (cfg130/131),       NO */
                if (__ncfg_get_val(__NC_AOPEN) &&
                    it->category == NOVA_LC_AIRDROP)
                    __zq_cstr(&map[0], fb, lx + 6, ly + 8,
                              (it->flags & 1u) ? "OPEN" : "NO",
                              __zq_pixel((it->flags & 1u) ? 0xffff8020 : 0xff80ff80,
                                         fourcc));
                if (__ncfg_get_val(__NC_GCROSS) &&
                    it->category == NOVA_LC_GOLD)
                    __zq_cstr(&map[0], fb, lx + 6, ly + 8,
                              (it->flags & 2u) ? "GOLD-OPEN" : "GOLD-NO",
                              __zq_pixel((it->flags & 2u) ? 0xffffd000 : 0xff80ff80,
                                         fourcc));
            }
        }
    }

    /* v4         (   /   /   /  /   ,        ) */
    if (__zq_cfg_get(__NC_RLIST))
        __zq_rare_list_paint(&map[0], fb, fourcc);

    /* v5         :     ,       /    ,      */
    __zq_pin_warn_paint(&map[0], fb, fourcc);

    /*                 (QSV=98    , QSB/QFB        ):
     *    =      (QSX/QSY),     =      (QFX/QFY);
     *      +    +     ,     fb  ,     . */
    if (__zq_cfg_get(98) || __zq_cfg_get(91) || __zq_cfg_get(95)) {
        s32 qx = __zq_cfg_get(92), qy = __zq_cfg_get(93);
        s32 fx = __zq_cfg_get(96), fy = __zq_cfg_get(97);
        u32 sc = __zq_pixel(0xff00e5ff, fourcc);   /*   :   */
        u32 fc = __zq_pixel(0xffff5020, fourcc);   /*   :    */
        u32 dim = __zq_pixel(0xff202020, fourcc);
        if (qx > 0 && qy > 0) {
            u32 cx = (u32)qx, cy = (u32)qy;
            if (cx >= 32 && cx + 80 < __zq_fb_w && cy >= 32 && cy + 32 < __zq_fb_h) {
                __zq_box(&map[0], fb, cx - 24, cy - 24, 48, 48, sc, 0);
                __zq_line(&map[0], fb, cx - 32, cy, cx + 32, cy, sc, 1);
                __zq_line(&map[0], fb, cx, cy - 32, cx, cy + 32, sc, 1);
                __zq_circle(&map[0], fb, cx, cy, 6, dim);
                __zq_circle(&map[0], fb, cx, cy, 3, sc);
                __zq_num(&map[0], fb, cx + 28, cy - 28, qx, sc, 1);
                __zq_num(&map[0], fb, cx + 28, cy - 18, qy, sc, 1);
            }
        }
        if (fx > 0 && fy > 0) {
            u32 cx = (u32)fx, cy = (u32)fy;
            if (cx >= 32 && cx + 80 < __zq_fb_w && cy >= 32 && cy + 32 < __zq_fb_h) {
                __zq_box(&map[0], fb, cx - 24, cy - 24, 48, 48, fc, 0);
                __zq_line(&map[0], fb, cx - 32, cy, cx + 32, cy, fc, 1);
                __zq_line(&map[0], fb, cx, cy - 32, cx, cy + 32, fc, 1);
                __zq_circle(&map[0], fb, cx, cy, 6, dim);
                __zq_circle(&map[0], fb, cx, cy, 3, fc);
                __zq_num(&map[0], fb, cx + 28, cy - 28, fx, fc, 1);
                __zq_num(&map[0], fb, cx + 28, cy - 18, fy, fc, 1);
            }
        }
    }

    /* LOCAL radar (id=14) : this device only, ring + self dot, no peers */
    if (__zq_cfg_get(14)) {
        u32 lcx = __ZQ_RADAR_MARGIN + __ZQ_RADAR_R;
        u32 lcy = fb->height - __ZQ_RADAR_MARGIN - __ZQ_RADAR_R;
        if (lcx + __ZQ_RADAR_R < fb->width && lcy >= __ZQ_RADAR_R) {
            __zq_circle(&map[0], fb, lcx, lcy, __ZQ_RADAR_R,
                        __zq_pixel(0xff101010, fourcc));
            __zq_radar_ring(&map[0], fb, lcx, lcy, __ZQ_RADAR_R,
                        __zq_pixel(0xff808080, fourcc));
            __zq_circle(&map[0], fb, lcx, lcy, 3,
                        __zq_pixel(0xffffffff, fourcc));
        }
    }

    /* SHARE radar (id=5 / cfg87) :        + IPv6 peer dots */
    if (__zq_cfg_get(5))
        __zq_radar(&map[0], fb, fourcc);

    /*     +       (      gid=1) */
    {
        int gid = __na_game_id();
        if (gid == 1) {
            if (__ncfg_get_val && __ncfg_get_val(__NC_ISLAND))
                __zq_island_paint(&map[0], fb, fourcc);
            if (__ncfg_get_val && __ncfg_get_val(__NC_THROW))
                __zq_throw_paint(&map[0], fb, fourcc);
        }
    }

    /* v3   :    /     /         (    cfg   ,      ) */
    if (__ncfg_get_val && __ncfg_get_val(__NC_VEH)) {
        struct nova_vehicle_snap *vs = __na_get_vehicle_snap();
        if (vs && vs->n > 0) {
            s32 cx = (s32)(fb->width / 2), cy = (s32)(fb->height / 2);
            int vi;
            for (vi = 0; vi < vs->n && vi < NOVA_VEHICLE_MAX; vi++) {
                const struct nova_vehicle_item *v = &vs->item[vi];
                u32 vx = __zq_fbits_to_px(&v->bx), vy = __zq_fbits_to_px(&v->by);
                s32 dd = cx - (s32)vx, ee = cy - (s32)vy;
                u32 near = (s32)(dd * dd + ee * ee) < 360000 ? 1u : 0u; /*   600px    */
                u32 col = __zq_pixel(0xff40e0ff, fourcc);
                u32 box = near ? 26u : 12u;
                u32 tx = vx + box / 2 + 4, sc = near ? 2 : 1;
                __zq_box(&map[0], fb, vx - box / 2, vy - box / 2, box, box, col, 0);
                if (v->name[0])
                    __zq_draw_text(&map[0], fb, tx, vy - 14,
                                   (const u8 *)v->name, strlen(v->name), col, sc);
                __zq_num(&map[0], fb, tx, vy - 2, v->dist_m, col, sc);
                __zq_cstr(&map[0], fb, tx, vy + 10, "HP", col);
                __zq_num(&map[0], fb, tx + 16, vy + 10, v->hp, col, 1);
                __zq_cstr(&map[0], fb, tx, vy + 22, "FUEL", col);
                __zq_num(&map[0], fb, tx + 32, vy + 22, v->fuel, col, 1);
            }
        }
    }
    if (__ncfg_get_val && __ncfg_get_val(__NC_ZONE)) {
        struct nova_zone_snap *zs = __na_get_zone_snap();
        if (zs && zs->n > 0) {
            int zi;
            for (zi = 0; zi < zs->n && zi < NOVA_ZONE_MAX; zi++) {
                const struct nova_zone_circle *c = &zs->c[zi];
                u32 col = __zq_pixel(c->phase ? 0xff00a0ff : 0xff2060ff, fourcc);
                /*            (   cm ->     ,        n=0) */
                u32 rpx = (u32)(c->r / 200);
                if (rpx > 4 && rpx < 400)
                    __zq_radar_ring(&map[0], fb, fb->width / 2, fb->height / 2,
                                    rpx, col);
            }
        }
    }
    if (__ncfg_get_val) {
        struct nova_extra_snap *ex = __na_get_extra_snap();
        if (ex && (__ncfg_get_val(__NC_AOPEN) || __ncfg_get_val(__NC_GCROSS))) {
            u32 ty = 34;
            if (__ncfg_get_val(__NC_AOPEN) && ex->airdrop_open)
                __zq_cstr(&map[0], fb, 16, ty, "AIRDROP OPEN",
                          __zq_pixel(0xffff8020, fourcc));
            if (__ncfg_get_val(__NC_GCROSS) && ex->gold_cross)
                __zq_cstr(&map[0], fb, 16, ty + 16, "GOLD OPEN",
                          __zq_pixel(0xffffd000, fourcc));
        }
    }

    /*      (cfg86):      ,       ,     */
    if (__ncfg_get_val && __ncfg_get_val(__NC_PATROL) && __na_patrol_alert)
        __zq_draw_text(&map[0], fb, 16, 8, (const u8 *)"PATROL!", 7,
                       __zq_pixel(0xffff2020, fourcc), 2);

    /*                (      ) */
    if (__zq_avtr_on)
        __zq_avtr_paint(&map[0], fb, fourcc);

done:
    drm_gem_fb_end_cpu_access(fb, DMA_BIDIRECTIONAL);
    drm_gem_fb_vunmap(fb, map);
}

/*          :    +      +       + HP  ,     .
 *           ,      __na_gt()           ,
 *   hook/      . */
static void __zq_avtr_paint_late(struct iosys_map *map,
                                 const struct drm_framebuffer *fb, u32 fourcc)
{
    struct nova_target *tg;
    int i;
    u32 ring = __zq_pixel(0xff40a0ff, fourcc);
    u32 sel  = __zq_pixel(0xffffff20, fourcc);
    u32 head = __zq_pixel(0xffe8e8e8, fourcc);
    u32 body = __zq_pixel(0xff909090, fourcc);

    if (!__zq_avtr_on)
        return;
    tg = __na_gt(NULL);
    if (!tg)
        return;
    /*            */
    __zq_radar_ring(map, fb, __zq_avtr_cx, __zq_avtr_cy, 18, ring);
    for (i = 0; i < __zq_avtr_n; i++) {
        int slot = __zq_avtr_slots[i];
        int ax = __zq_avtr_x[i], ay = __zq_avtr_y[i];
        u32 col = (i == __zq_avtr_sel) ? sel : ring;
        const struct nova_target *t = &tg[slot];

        /*      +        */
        __zq_circle(map, fb, ax, ay, __ZQ_AVTR_ICON_R, col);
        __zq_circle(map, fb, ax, ay, __ZQ_AVTR_ICON_R - 2,
                    __zq_pixel(0xff181818, fourcc));
        /*     :   +   (   ,         ) */
        __zq_circle(map, fb, ax, ay - 7, 6, head);
        __zq_box(map, fb, ax - 12, ay + 2, 24, 10, body, 1);
        /*         (  ) */
        if (t->name[0])
            __zq_draw_text(map, fb, ax - 3, ay + 13,
                           (const u8 *)&t->name[0], 1, col, 1);
        /*    */
        if (t->hp > 0) {
            u32 full = 36, hpfill = (t->hp >= 100) ? full : (full * (u32)t->hp) / 100;
            __zq_box(map, fb, ax - 18, ay + __ZQ_AVTR_ICON_R + 3,
                     full, 3, __zq_pixel(0xff404040, fourcc), 1);
            __zq_box(map, fb, ax - 18, ay + __ZQ_AVTR_ICON_R + 3,
                     hpfill, 3, __zq_pixel(0xff00c000, fourcc), 1);
        }
        /*             */
        __zq_line(map, fb, ax, ay,
                  __zq_tgt_px(t, 0), __zq_tgt_px(t, 1), col, 1);
    }
}

/* ------------------------------------------------------------------ */
/* HOOK-FREE paint trigger: hrtimer polls the active primary plane.     */
/*   - no kprobe/kretprobe  (no .text patch, no kprobe_table entry)     */
/*   - no ftrace ops        (nothing registered in the tracing subsys)  */
/*   - no source hook       (DRM/msm sources stay untouched)            */
/* The timer runs in softirq/atomic context: it only grabs an fb ref and
 * schedules work. vmap/mutex/dma_resv_wait happen in the workqueue.     */
/* ------------------------------------------------------------------ */
static struct work_struct __zq_work;
static unsigned long __zq_busy;

/* Locate the msm DRM device through the public platform-bus API. No hook,
 * no private symbol: msm_probe() stores the drm_device as driver_data. */
static int __zq_match_drm(struct device *dev, const void *data)
{
    const char *n = dev->driver ? dev->driver->name : NULL;
    (void)data;
    return n && !strcmp(n, "msm_drm");
}

static struct drm_framebuffer *__zq_active_fb(void)
{
    struct device *d;
    struct drm_device *drm;
    struct drm_crtc *crtc;
    struct drm_framebuffer *fb = NULL;

    d = bus_find_device(&platform_bus_type, NULL, NULL, __zq_match_drm);
    if (!d)
        return NULL;
    /* msm_probe() stores msm_drm_private whose FIRST member is
     * `struct drm_device *dev`; read it without pulling in msm_drv.h. */
    drm = *(struct drm_device **)dev_get_drvdata(d);
    if (drm) {
        list_for_each_entry(crtc, &drm->mode_config.crtc_list, head) {
            struct drm_plane *p = crtc->primary;
            if (crtc->state && crtc->state->active && p && p->state &&
                p->state->visible && p->state->fb) {
                fb = p->state->fb;
                drm_framebuffer_get(fb);
                break;
            }
        }
    }
    put_device(d);
    return fb;
}

static void __zq_work_fn(struct work_struct *w)
{
    struct drm_framebuffer *fb;
    int alive;

    (void)w;
    __zq_hok_sample();
    /* game lifecycle:            (   ).
     *         (__zq_rearm);        (__zq_do_exit).
     *  /         ,      . */
    alive = __na_game_alive();
    if (alive) {
        if (test_bit(0, &__zq_exited) || !READ_ONCE(__zq_en))
            __zq_rearm();                       /*    :      */
    } else if (!test_bit(0, &__zq_exited) && READ_ONCE(__zq_en)) {
        __zq_do_exit();                         /*    :      */
    }

    if (READ_ONCE(__zq_en)) {
        fb = __zq_active_fb();
        if (fb) {
            __zq_paint_fb(fb);
            drm_framebuffer_put(fb);
        }
    }
    clear_bit(0, &__zq_busy);
}

/* Jitter the poll period so there is no fixed-cadence signature (pure
 * integer, no FP: arm64 GKI builds with -mgeneral-regs-only). */
static u32 __zq_next_delay_ms(void)
{
    u32 j = (u32)jiffies ^ (u32)(jiffies >> 11);
    return 13 + (j % 7);   /* 13..19ms */
}

static struct hrtimer __zq_poll_timer;

static enum hrtimer_restart __zq_poll_fn(struct hrtimer *t)
{
    /*      :      (en=0)              */
    if (!test_and_set_bit(0, &__zq_busy))
        schedule_work(&__zq_work);
    hrtimer_forward_now(t, ms_to_ktime(__zq_next_delay_ms()));
    return HRTIMER_RESTART;
}

/* ------------------------------------------------------------------ */
/* exit logic: game process gone -> auto exit (idempotent)             */
/* ------------------------------------------------------------------ */
static void __zq_do_exit(void)
{
    if (test_and_set_bit(0, &__zq_exited))
        return;
    WRITE_ONCE(__zq_en, 0);
    WRITE_ONCE(__zq_gesture_locked, 1);
    WRITE_ONCE(__zq_menu_open, 0);
}

/*         :      +    HUD.  workqueue(     )  ;
 *    clear_bit/WRITE_ONCE     .          . */
static void __zq_rearm(void)
{
    clear_bit(0, &__zq_exited);
    WRITE_ONCE(__zq_gesture_locked, 0);
    WRITE_ONCE(__zq_en, 1);
    /* game restart: re-push panel switch states into the producers so the
     * UI stays the single source of truth (aim driver clears on game death). */
    if (1)
        __na_set_aim_en(__zq_cfg_get(12) ? 1 : 0);
    if (1)
        __na_set_recoil_en(__zq_cfg_get(13) ? 1 : 0);
    if (1)
        __nh_set_enabled(__zq_cfg_get(5) ? 1 : 0);
}

/* ------------------------------------------------------------------ */
/* touch tracking + coordinate mapping                                 */
/* ------------------------------------------------------------------ */
#define __ZQ_SLOTS 10
static int __zq_tx[__ZQ_SLOTS], __zq_ty[__ZQ_SLOTS];
static int __zq_slot;
static unsigned long __zq_touch_active;   /* bit0 = a finger is down */

/*           /      (       ,          ):
 * 0=   1=     2=      . __zq_rl_*   cfg137..140   . */
#define __ZQ_RL_MIN_W  240
#define __ZQ_RL_MIN_H  160
#define __ZQ_RL_EDGE   48
static int __zq_rl_drag;
static int __zq_rl_ox, __zq_rl_oy;

static void __zq_rl_geom(struct iosys_map *map, const struct drm_framebuffer *fb)
{
    u32 w = fb->width, h = fb->height;
    int x = __zq_cfg_get(__NC_RLIST_X);
    int y = __zq_cfg_get(__NC_RLIST_Y);
    int lw = __zq_cfg_get(__NC_RLIST_W);
    int lh = __zq_cfg_get(__NC_RLIST_H);
    (void)map;
    if (lw < __ZQ_RL_MIN_W) lw = (int)(w * 38 / 100);   /*      38%   */
    if (lw < __ZQ_RL_MIN_W) lw = __ZQ_RL_MIN_W;
    if (lw > (int)w - 16) lw = (int)w - 16;
    if (lh < __ZQ_RL_MIN_H) lh = (int)(h * 22 / 100);   /*        22%   */
    if (lh < __ZQ_RL_MIN_H) lh = __ZQ_RL_MIN_H;
    if (lh > (int)h - 60) lh = (int)h - 60;
    if (x <= 0) x = (int)w - lw - 12;                   /*      */
    if (x < 4) x = 4;
    if (x + lw > (int)w - 4) x = (int)w - lw - 4;
    if (y <= 0) y = 60;                                 /*         */
    if (y < 4) y = 4;
    if (y + lh > (int)h - 4) y = (int)h - lh - 4;
    __zq_rl_x = x; __zq_rl_y = y;
    __zq_rl_w = lw; __zq_rl_h = lh;
}

static int __zq_rl_begin(int x, int y)
{
    int mx, my;
    __zq_rl_drag = 0;
    if (!__zq_cfg_get(__NC_RLIST) || __zq_cfg_get(__NC_RLIST_FX))
        return 0;
    /*   fb                   */
    {
        u32 w = READ_ONCE(__zq_fb_w), h = READ_ONCE(__zq_fb_h);
        int lw = __zq_cfg_get(__NC_RLIST_W);
        int lh = __zq_cfg_get(__NC_RLIST_H);
        int gx = __zq_cfg_get(__NC_RLIST_X);
        int gy = __zq_cfg_get(__NC_RLIST_Y);
        if (w < 100 || h < 100) return 0;
        if (lw < __ZQ_RL_MIN_W) lw = (int)(w * 38 / 100);
        if (lw < __ZQ_RL_MIN_W) lw = __ZQ_RL_MIN_W;
        if (lw > (int)w - 16) lw = (int)w - 16;
        if (lh < __ZQ_RL_MIN_H) lh = (int)(h * 22 / 100);
        if (lh < __ZQ_RL_MIN_H) lh = __ZQ_RL_MIN_H;
        if (lh > (int)h - 60) lh = (int)h - 60;
        if (gx <= 0) gx = (int)w - lw - 12;
        if (gx < 4) gx = 4;
        if (gx + lw > (int)w - 4) gx = (int)w - lw - 4;
        if (gy <= 0) gy = 60;
        if (gy < 4) gy = 4;
        if (gy + lh > (int)h - 4) gy = (int)h - lh - 4;
        __zq_rl_x = gx; __zq_rl_y = gy;
        __zq_rl_w = lw; __zq_rl_h = lh;
    }
    mx = __zq_rl_x + __zq_rl_w;
    my = __zq_rl_y + __zq_rl_h;
    if (x >= mx - __ZQ_RL_EDGE && y >= my - __ZQ_RL_EDGE &&
        x <= mx + __ZQ_RL_EDGE && y <= my + __ZQ_RL_EDGE) {
        __zq_rl_drag = 2;                    /*     ->    */
    } else if (x >= __zq_rl_x && x <= mx &&
               y >= __zq_rl_y && y <= my) {
        __zq_rl_drag = 1;                    /*    ->    */
    } else {
        return 0;
    }
    __zq_rl_ox = x - __zq_rl_x;
    __zq_rl_oy = y - __zq_rl_y;
    return 1;
}

static void __zq_rl_move(int x, int y)
{
    int w = (int)READ_ONCE(__zq_fb_w), h = (int)READ_ONCE(__zq_fb_h);
    if (!__zq_rl_drag || __zq_cfg_get(__NC_RLIST_FX))
        return;
    if (__zq_rl_drag == 1) {
        int nx = x - __zq_rl_ox, ny = y - __zq_rl_oy;
        if (nx < 4) nx = 4;
        if (ny < 4) ny = 4;
        if (nx + __zq_rl_w > w - 4) nx = w - __zq_rl_w - 4;
        if (ny + __zq_rl_h > h - 4) ny = h - __zq_rl_h - 4;
        __zq_rl_x = nx; __zq_rl_y = ny;
    } else if (__zq_rl_drag == 2) {
        int nw = x - __zq_rl_x, nh = y - __zq_rl_y;
        if (nw < __ZQ_RL_MIN_W) nw = __ZQ_RL_MIN_W;
        if (nh < __ZQ_RL_MIN_H) nh = __ZQ_RL_MIN_H;
        if (__zq_rl_x + nw > w - 4) nw = w - 4 - __zq_rl_x;
        if (__zq_rl_y + nh > h - 4) nh = h - 4 - __zq_rl_y;
        __zq_rl_w = nw; __zq_rl_h = nh;
    }
}

static int __zq_rl_end(void)
{
    if (!__zq_rl_drag)
        return 0;
    __zq_cfg_set(__NC_RLIST_X, __zq_rl_x);
    __zq_cfg_set(__NC_RLIST_Y, __zq_rl_y);
    __zq_cfg_set(__NC_RLIST_W, __zq_rl_w);
    __zq_cfg_set(__NC_RLIST_H, __zq_rl_h);
    __zq_rl_drag = 0;
    return 1;
}

/* Map a raw touch coordinate into fb coordinates according to rotation.
 * Assumption: when rot==0 touch axes and fb axes coincide. Other rotations
 * are best-effort and MUST be verified on device (see design doc). */
static void __zq_map_touch(int *x, int *y)
{
    u32 w = READ_ONCE(__zq_fb_w), h = READ_ONCE(__zq_fb_h);
    int tx = *x, ty = *y;

    switch (READ_ONCE(__zq_rot) & 3) {
    case 1:
        *x = ty;
        *y = (int)w - 1 - tx;
        break;
    case 2:
        *x = (int)w - 1 - tx;
        *y = (int)h - 1 - ty;
        break;
    case 3:
        *x = (int)h - 1 - ty;
        *y = tx;
        break;
    default:
        break;
    }
}

/* down coords (recorded on first finger-down) for vertical-swipe detect */
static int __zq_dn_x, __zq_dn_y;
static u32 __zq_dn_valid;            /* origin captured for current gesture */
/* MOBA          (    :                 ,
 *              ).      60Hz         . */
static int __zq_moba_gesture;        /* 1 =            */
static int __zq_moba_sx, __zq_moba_sy, __zq_moba_ex, __zq_moba_ey;
static int __zq_moba_skill;          /*        1/2/3/4       (0..3) */

/*               ,              .
 *          ,        /  /    . */
/*        (Q16 px -> fb px), __na_gt()        */
static int __zq_tgt_px(const struct nova_target *t, int is_y)
{
    return __zq_fbits_to_px(is_y ? &t->by : &t->bx);
}
/*            (atomic   ,   sleep) */
static void __zq_avtr_clear(void)
{
    __zq_avtr_on = 0;
    __zq_avtr_n = 0;
    __zq_avtr_sel = -1;
}
static void __zq_avtr_build(int sx, int sy)
{
    struct nova_target *tg;
    int cnt = 0, i, n = 0;

    __zq_avtr_clear();
    if (!__zq_cfg_get(35))
        return;
    tg = __na_gt(&cnt);
    if (!tg || cnt <= 0)
        return;
    __zq_avtr_cx = sx;
    __zq_avtr_cy = sy;
    /*       ,           (   idx     ) */
    for (i = 0; i < cnt && n < __ZQ_AVTR_MAX; i++)
        if (tg[i].visible) n++;
    if (!n)
        return;
    {
        static const s32 cs[16][2] = {
            { 0, -65536 }, { 25179, -60508 }, { 46281, -46281 },
            { 60508, -25179 }, { 65536, 0 }, { 60508, 25179 },
            { 46281, 46281 }, { 25179, 60508 }, { 0, 65536 },
            { -25179, 60508 }, { -46281, 46281 }, { -60508, 25179 },
            { -65536, 0 }, { -60508, -25179 }, { -46281, -46281 },
            { -25179, -60508 }
        };
        int k = 0;
        for (i = 0; i < cnt && k < n; i++) {
            int dir = (k * 16) / n;
            if (!tg[i].visible)
                continue;
            __zq_avtr_slots[k] = i;
            __zq_avtr_x[k] = sx + (int)(((s64)cs[dir][0] * __ZQ_AVTR_R) >> 16);
            __zq_avtr_y[k] = sy + (int)(((s64)cs[dir][1] * __ZQ_AVTR_R) >> 16);
            k++;
        }
    }
    __zq_avtr_n = n;
    __zq_avtr_on = (n > 0);
}
/*          :       __na_gt()   , -1 =     */
static int __zq_avtr_hit(int x, int y)
{
    int i, best = -1;
    s64 bd = (s64)__ZQ_AVTR_HIT_R * __ZQ_AVTR_HIT_R;
    if (!__zq_avtr_on)
        return -1;
    for (i = 0; i < __zq_avtr_n; i++) {
        s64 dx = x - __zq_avtr_x[i], dy = y - __zq_avtr_y[i];
        s64 d = dx * dx + dy * dy;
        if (d <= bd) { bd = d; best = __zq_avtr_slots[i]; __zq_avtr_sel = i; }
    }
    return best;
}
/*        :                ,           */
static void __zq_avtr_move(int raw_x, int raw_y)
{
    struct nova_target *tg;
    int x = raw_x, y = raw_y, slot;

    if (!__zq_avtr_on)
        return;
    __zq_map_touch(&x, &y);
    slot = __zq_avtr_hit(x, y);
    if (slot < 0)
        return;
    tg = __na_gt(NULL);
    if (!tg || !tg[slot].visible)
        return;
    __zq_moba_gesture = 1;         /*                  */
    __ni_moba_select(slot, __zq_tgt_px(&tg[slot], 0),
                     __zq_tgt_px(&tg[slot], 1));
}

/* ----          (          :     +    ) ----
 *   : QSB=91             QSX/QSY(92/93);
 *       QFB=95             QFX/QFY(96/97).     .
 *   :      (__na_is_shotgun     ) + QSC=90   +         ,
 *                     (48px   )             QSD ms
 *            .              ,       /       .
 *      filter      sleep,     /    nova_inject.c       . */
static void __zq_qs_cal_move(int x, int y)
{
    if (READ_ONCE(__zq_menu_open) || x < 0 || y < 0)
        return;
    if (__zq_cfg_get(91)) {
        __zq_cfg_set(92, x);
        __zq_cfg_set(93, y);
    }
    if (__zq_cfg_get(95)) {
        __zq_cfg_set(96, x);
        __zq_cfg_set(97, y);
    }
}
static void __zq_qs_cal_done(void)
{
    if (__zq_cfg_get(91)) __zq_cfg_set(91, 0);   /*         */
    if (__zq_cfg_get(95)) __zq_cfg_set(95, 0);   /*         */
}
static void __zq_qs_on_fire(int x, int y)
{
    s32 qx, qy, fx, fy, hold, dx, dy;

    if (!__zq_cfg_get(90) || __zq_cfg_get(91) || __zq_cfg_get(95))
        return;
    if (!__na_is_shotgun())
        return;
    qx = __zq_cfg_get(92); qy = __zq_cfg_get(93);
    fx = __zq_cfg_get(96); fy = __zq_cfg_get(97);
    if (qx <= 0 || qy <= 0 || fx <= 0 || fy <= 0)
        return;
    /*            (48px   )      */
    dx = x - fx; if (dx < 0) dx = -dx;
    dy = y - fy; if (dy < 0) dy = -dy;
    if (dx > 48 || dy > 48)
        return;
    hold = __zq_cfg_get(94);
    if (hold < 20) hold = 20;
    if (hold > 200) hold = 200;
    __ni_qscope_tap(qx, qy, hold);
}

/* ---- VV numeric drag-bar: touch-down on a slider bar -> live drag ---- */
static void __zq_sld_geom(u32 cw, u32 *bx, u32 *bw)
{
    *bx = 4;
    *bw = cw - 8;
}
static const struct __zq_widget *__zq_sld_hit(int x, int y, u32 *bx, u32 *bw)
{
    u32 c, r, cx, cy, ox, ow, scroll, rows;
    const struct __zq_widget *w = NULL;
    u32 sub = READ_ONCE(__zq_sub);
    if (!READ_ONCE(__zq_menu_open)) return NULL;
    if ((u32)y < __ZQ_GRID_Y || (u32)x < __ZQ_GRID_X ||
        (u32)x >= __ZQ_GRID_X + __ZQ_COLS * __ZQ_COL_W) return NULL;
    c = (u32)(x - __ZQ_GRID_X) / __ZQ_COL_W;
    rows = (sub != __ZQ_SUB_NONE && __ZQ_SUB_IS_GRP(sub)) ?
           __ZQ_SUB_ROWS : __ZQ_VISIBLE_ROWS;
    if (c >= __ZQ_COLS || (u32)(y - __ZQ_GRID_Y) / __ZQ_ROW_H >= rows)
        return NULL;
    r = (u32)(y - __ZQ_GRID_Y) / __ZQ_ROW_H;
    cx = __ZQ_GRID_X + c * __ZQ_COL_W;
    cy = __ZQ_GRID_Y + r * __ZQ_ROW_H;
    __zq_sld_geom(__ZQ_COL_W, &ox, &ow);
    if ((u32)x < cx + ox - 4 || (u32)x > cx + ox + ow + 4 ||
        (u32)y < cy + 12 || (u32)y > cy + 20) return NULL;
    if (sub != __ZQ_SUB_NONE && __ZQ_SUB_IS_GRP(sub)) {
        scroll = READ_ONCE(__zq_sub_scroll);
        w = __zq_group_widget(sub, (scroll + r) * __ZQ_COLS + c);
    } else if (sub == __ZQ_SUB_NONE) {
        u32 gid = __na_game_id ? __na_game_id() : 1;
        struct __zq_widget *ws;
        u32 wn, k;
        scroll = READ_ONCE(__zq_scroll);
        ws = __zq_cur_widgets(gid, &wn);
        for (k = 0; k < wn; k++)
            if (ws[k].page == READ_ONCE(__zq_page) % __ZQ_VTABS &&
                ws[k].row == scroll + r && ws[k].col == c) {
                w = &ws[k]; break;
            }
    }
    if (!w || w->kind != __ZQ_W_SLIDER) return NULL;
    *bx = cx + ox; *bw = ow;
    return w;
}
static bool __zq_sld_begin(int x, int y)
{
    int rx = x, ry = y;
    u32 bx, bw, cid;
    const struct __zq_widget *w;
    __zq_map_touch(&rx, &ry);
    /* VV 3-card sliders use direct cfg-id geometry */
    if (__na_game_id() == 1) {
        u32 page, card, row;
        const struct __vv_item *it;
        if (!READ_ONCE(__zq_menu_open)) return false;
        if ((u32)ry < __VV_CARD_TOP || (u32)rx < __ZQ_GRID_X ||
            (u32)rx >= __ZQ_GRID_X + 3 * (__VV_CARD_W + __VV_CARD_GAP))
            return false;
        page = READ_ONCE(__zq_page) % __VV_RAILS;
        card = ((u32)rx - __ZQ_GRID_X) / (__VV_CARD_W + __VV_CARD_GAP);
        if (card >= 3) return false;
        bx = __VV_CARD_X(card);
        if ((u32)rx >= bx + __VV_CARD_W) return false;
        row = ((u32)ry - __VV_CARD_TOP) / __ZQ_ROW_H;
        if (row >= __VV_ROWS) return false;
        it = __vv_item_at(page, card, READ_ONCE(__zq_scroll) + row);
        if (!it || it->kind != 1) return false;
        if ((u32)ry < __VV_CARD_TOP + row * __ZQ_ROW_H + 12 ||
            (u32)ry > __VV_CARD_TOP + row * __ZQ_ROW_H + 20) return false;
        {
            u32 ox_loc;
            __zq_sld_geom(__VV_CARD_W - 4, &ox_loc, &bw);
            bx = bx + 2 + ox_loc;
        }
        {
            u32 bar_x = bx;
            if ((u32)rx < bar_x - 4 || (u32)rx > bar_x + bw + 4) return false;
            cid = it->cfg_id;
        }
        __zq_sld_drag = 1;
        {
            s32 lo = __zq_slider_min(cid), hi = __zq_slider_max(cid);
            s64 span = (s64)hi - (s64)lo;
            if (span > 0)
                __zq_sld_x0 = rx - (s32)(((s64)(__zq_cfg_get(cid) - lo) * (s64)bw) / span);
            else
                __zq_sld_x0 = rx;
        }
        __zq_sld_v0 = __zq_cfg_get(cid);
        __zq_sld_cid = cid;
        __zq_sld_bar_w = bw;
        __zq_sld_last_x = rx;
        __zq_sld_last_j = jiffies;
        return true;
    }
    w = __zq_sld_hit(rx, ry, &bx, &bw);
    if (!w) return false;
    cid = w->cfg_id;
    __zq_sld_drag = 1;
    {
        s32 lo = __zq_slider_min(cid), hi = __zq_slider_max(cid);
        s64 span = (s64)hi - (s64)lo;
        if (span > 0)
            __zq_sld_x0 = rx - (s32)(((s64)(__zq_cfg_get(w->cfg_id) - lo) * (s64)bw) / span);
        else
            __zq_sld_x0 = rx;
    }
    __zq_sld_v0 = __zq_cfg_get(cid);
    __zq_sld_cid = cid;
    __zq_sld_bar_w = bw;
    __zq_sld_last_x = rx;
    __zq_sld_last_j = jiffies;
    return true;
}
static void __zq_sld_move(int x, int y)
{
    int rx = x, ry = y;
    s32 vmin, vmax, step, dx, v;
    u32 now, dt;
    if (!__zq_sld_drag || !__zq_sld_bar_w) return;
    __zq_map_touch(&rx, &ry);
    dx = rx - (int)__zq_sld_last_x;
    if (!dx) return;
    now = jiffies;
    dt = now - __zq_sld_last_j;
    __zq_sld_last_x = (u32)rx;
    __zq_sld_last_j = now;
    vmin = __zq_slider_min(__zq_sld_cid);
    vmax = __zq_slider_max(__zq_sld_cid);
    step = __zq_slider_step_size(__zq_sld_cid);
    /* absolute-position drag: the knob follows the finger on the bar, so
     * every tap/drag is exact regardless of speed or event rate. */
    {
        u32 frac = 0;
        s64 target;
        if (rx <= (int)__zq_sld_x0)
            frac = 0;
        else if (rx >= (int)(__zq_sld_x0 + __zq_sld_bar_w))
            frac = 1000;
        else
            frac = (u32)(((s64)(rx - (int)__zq_sld_x0) * 1000) /
                         (s64)__zq_sld_bar_w);
        target = (s64)vmin + ((s64)(vmax - vmin) * (s64)frac) / 1000;
        v = (s32)(target - (s64)vmin);
        v = vmin + ((v + step / 2) / step) * step;
        (void)dt;
        __zq_slider_set(__zq_sld_cid, v);
    }
}
static bool __zq_sld_end(void)
{
    if (!__zq_sld_drag) return false;
    __zq_sld_drag = 0;
    WRITE_ONCE(__zq_dn_valid, 0);
    test_and_clear_bit(0, &__zq_touch_active);
    return true;
}

/* called on the FIRST complete X+Y pair of a gesture; atomic, no sleep.
 * Independent of touch_active (BTN_TOUCH may set that earlier). */
static void __zq_touch_down_mark(void)
{
    int x, y;
    if (READ_ONCE(__zq_dn_valid))
        return;                      /* already captured this gesture */
    x = __zq_tx[__zq_slot];
    y = __zq_ty[__zq_slot];
    __zq_map_touch(&x, &y);          /* down/up in the SAME coordinate system */
    __zq_dn_x = x;
    __zq_dn_y = y;
    WRITE_ONCE(__zq_dn_valid, 1);
    if (__zq_rl_begin(x, y))         /*       :   /   (    ) */
        return;
    if (__zq_sld_begin(__zq_tx[__zq_slot], __zq_ty[__zq_slot]))
        return;                      /* VV numeric drag-bar */
    __zq_qs_on_fire(x, y);           /*      ->          (  ) */

    /* MAIM:                       ,         ,
     *     .                   (      ).
     *             ,        . */
    __zq_moba_gesture = 0;
    __zq_moba_skill = -1;
    __zq_avtr_clear();
    if (__na_moba_enabled()) {
        int ex = x, ey = y, s;
        int in_menu = READ_ONCE(__zq_menu_open) &&
                      (u32)x >= __ZQ_PANEL_X &&
                      (u32)x <  __ZQ_PANEL_X + __ZQ_PANEL_W &&
                      (u32)y >= __ZQ_PANEL_Y &&
                      (u32)y <  __ZQ_PANEL_Y + __ZQ_PANEL_H;
        if (in_menu)
            return;
        /*        (   38%   )    1/2/3/4    ,   x      */
        s = -1;
        if (__zq_fb_h && (u32)y >= __zq_fb_h * 62 / 100 && __zq_fb_w) {
            int q = (int)(((s64)x * 4) / __zq_fb_w);
            if (q >= 0 && q <= 3)
                s = q;
        }
        __zq_moba_skill = s;
        if (s >= 0 && !__na_moba_skill_allowed(s))
            return;                    /*             ,     */
        if (__na_moba_snap(&ex, &ey)) {
            __zq_moba_sx = x; __zq_moba_sy = y;
            __zq_moba_ex = ex; __zq_moba_ey = ey;
            __zq_moba_gesture = 1;
            __ni_moba_press(x, y, ex, ey);  /*      ,          */
            __zq_avtr_build(x, y);          /*           */
        }
    }
}

/* resolve a tapped (x,y) on current page -> widget index into `widgets`;
 * -1 = empty reserved cell, -2 = outside grid (maybe tab bar). */
static int __zq_hit_at(int x, int y, u32 page, u32 scroll,
                       struct __zq_widget *widgets, u32 wn)
{
    u32 c, r;
    if ((u32)x >= __ZQ_GRID_X &&
        (u32)x < __ZQ_GRID_X + __ZQ_COLS * __ZQ_COL_W &&
        (u32)y >= __ZQ_GRID_Y &&
        (u32)y < __ZQ_GRID_Y + __ZQ_VISIBLE_ROWS * __ZQ_ROW_H) {
        c = (u32)(x - __ZQ_GRID_X) / __ZQ_COL_W;
        r = (u32)(y - __ZQ_GRID_Y) / __ZQ_ROW_H;
        if (c < __ZQ_COLS && r < __ZQ_VISIBLE_ROWS) {
            u32 rr = scroll + r, k;
            for (k = 0; k < (int)wn; k++)
                if (widgets[k].page == page &&
                    widgets[k].row == rr && widgets[k].col == c)
                    return (int)k;
        }
        return -1;
    }
    return -2;
}

/* touch-up: vertical swipe -> scroll rows; tap tab -> switch page and reset
 * scroll; tap occupied cell -> toggle that feature. Atomic context only. */
static bool __zq_on_touch_up(void)
{
    int x = __zq_tx[__zq_slot], y = __zq_ty[__zq_slot];
    int dx, dy, idx, gid;
    u32 page, scroll, wn;
    struct __zq_widget *widgets;
    gid = __na_game_id();
    widgets = __zq_cur_widgets(gid, &wn);

    if (!test_and_clear_bit(0, &__zq_touch_active))
        return false;
    if (!READ_ONCE(__zq_en) || READ_ONCE(__zq_gesture_locked))
        return false;
    /*              ,    (    ). */
    if (!READ_ONCE(__zq_menu_open))
        return false;

    __zq_map_touch(&x, &y);
    {
        int have_dn = READ_ONCE(__zq_dn_valid);
        WRITE_ONCE(__zq_dn_valid, 0);   /* consume gesture origin */
        dx = have_dn ? x - __zq_dn_x : 0;
        dy = have_dn ? y - __zq_dn_y : 0;
    }

    /* VV 8-rail x 3-card layout for PUBG; submenus retired */
    if (gid == 1)
        return __zq_vv_touch(x, y, dy);

    /* vertical swipe inside panel -> scroll one row per gesture */
    if ((dy > 24 || dy < -24) &&
        ((dy > 0 ? dy : -dy) > (dx > 0 ? dx : -dx))) {
        page = READ_ONCE(__zq_page) % __ZQ_VTABS;
        scroll = READ_ONCE(__zq_scroll);
        if (dy < 0) {                       /* finger up -> reveal lower rows */
            u32 mx = __zq_max_scroll(page);
            WRITE_ONCE(__zq_scroll, scroll < mx ? scroll + 1 : mx);
        } else {                            /* finger down -> upper rows */
            WRITE_ONCE(__zq_scroll, scroll ? scroll - 1 : 0);
        }
        return true;
    }

    /* tap on left vertical rail -> switch page */
    if ((u32)y >= __ZQ_GRID_Y &&
        (u32)y <  __ZQ_GRID_Y + __ZQ_VISIBLE_ROWS * __ZQ_ROW_H &&
        (u32)x >= __ZQ_PANEL_X + 2 &&
        (u32)x <  __ZQ_PANEL_X + __ZQ_SIDE_W) {
        u32 t = (u32)(y - __ZQ_GRID_Y) / 28;
        if (t < __ZQ_VTABS) {
            WRITE_ONCE(__zq_page, t);
            WRITE_ONCE(__zq_scroll, 0);
            return true;
        }
    }

    page = READ_ONCE(__zq_page) % __ZQ_VTABS;
    scroll = READ_ONCE(__zq_scroll);
    idx = __zq_hit_at(x, y, page, scroll, widgets, wn);
    if (idx < 0)
        return false;                       /* empty cell / outside: pass through */

    switch (widgets[idx].kind) {
    case __ZQ_W_GROUP: {
        u32 g = widgets[idx].cfg_id;
        WRITE_ONCE(__zq_sub, __ZQ_SUB_GRP(g));
        WRITE_ONCE(__zq_sub_scroll, 0);
        return true;
    }
    case __ZQ_W_TOGGLE: {
        int cid = (int)widgets[idx].cfg_id;
        int nv = __zq_cfg_get(cid) ? 0 : 1;
        __zq_cfg_set(cid, nv);
        if (cid == 5 || cid == 87) {
            /* SHARE(cfg5/87)   :      IPv6 peer +     */
            __zq_cfg_set(5, nv);
            __zq_cfg_set(87, nv);
            if (1) __nh_set_enabled(nv);
        }
        else if (cid == 30) {
            __na_set_moba_aim(nv);           /* MAIM -> MOBA        */
            if (!nv) __zq_avtr_clear();
        } else if (cid == __NC_HOKGT) {
            __na_set_moba_vis_gate(nv);      /* real-vis-only skill gate */
        } else if (cid >= 31 && cid <= 34) {
            /* 1/2/3/4        ->    mask   aim.c */
            u32 mask = READ_ONCE(__zq_moba_skills_mask);
            if (nv) mask |=  (1u << (cid - 31));
            else    mask &= ~(1u << (cid - 31));
            WRITE_ONCE(__zq_moba_skills_mask, mask);
            __na_set_moba_skills(mask);
        }
        else if (cid == 12)
            __na_set_aim_en(nv);             /* FPS AIM -> aim.c real switch */
        else if (cid == 13)
            __na_set_recoil_en(nv);          /* FPS REC -> aim.c real switch */
        else if (cid == 23)
            WRITE_ONCE(__zq_swallow_en, nv); /* PEN ->         */
        else if (cid == 24)
            WRITE_ONCE(__zq_vkey_en, nv);    /* VKEY =      /       */
        else if (cid == 28) {                /* HOME ->       /   */
            __zq_hok_radar_reset();
            __zq_cfg_set(20, 0);
        }
        else if (cid == 40 && nv) {          /* LOOT ->       */
            __na_lc_att_select_all();
            __na_lc_ammo_select_all();
        }
        /* cfg62/63:   /data/local/tmp/nova_cfg.txt        /      */
        else if (cid == 62 || cid == 63)
            __zq_load_custom((cid == 62) ? 0 : 1);
        /* cfg64..71:   /        ->     nova_aim_profile Q16 */
        else if (cid >= 64 && cid <= 71)
            __zq_sync_aim_profile();
        break;
    }
    case __ZQ_W_PLUS:
        __zq_cfg_set(widgets[idx].cfg_id,
                     __zq_cfg_get(widgets[idx].cfg_id) + 1);
        if (widgets[idx].cfg_id == 59) {          /* TXTZ 1..3 */
            s32 v = __zq_cfg_get(59);
            if (v > 3) __zq_cfg_set(59, 3);
        }
        if (widgets[idx].cfg_id == 124) {          /* GGN 0..100 */
            s32 v = __zq_cfg_get(124);
            if (v > 100) __zq_cfg_set(124, 100);
        }
        if (widgets[idx].cfg_id >= 50 && widgets[idx].cfg_id <= 52) {
            s32 v = __zq_cfg_get(widgets[idx].cfg_id);  /*    0..9 */
            if (v > 9) __zq_cfg_set(widgets[idx].cfg_id, 0);
        }
        if (widgets[idx].cfg_id == 101 ||
            (widgets[idx].cfg_id >= 115 && widgets[idx].cfg_id <= 118)) {
            s32 v = __zq_cfg_get(widgets[idx].cfg_id);  /*    /      0..9 */
            if (v > 9) __zq_cfg_set(widgets[idx].cfg_id, 0);
        }
        if (widgets[idx].cfg_id == 61) {          /* LCOL 0..9 (9=    ) */
            s32 v = __zq_cfg_get(61);
            if (v > 9) __zq_cfg_set(61, 0);
        }
        if (widgets[idx].cfg_id == 88) {          /*        25..200m */
            s32 v = __zq_cfg_get(88);
            if (v > 200) __zq_cfg_set(88, 200);
        }
        if (widgets[idx].cfg_id == 103 || widgets[idx].cfg_id == 106 ||
            widgets[idx].cfg_id == 109 || widgets[idx].cfg_id == 112) {
            s32 v = __zq_cfg_get(widgets[idx].cfg_id);  /*    Q16   1..30m */
            if (v > 3000) __zq_cfg_set(widgets[idx].cfg_id, 3000);
        }
        if (widgets[idx].cfg_id == 107 || widgets[idx].cfg_id == 110 ||
            widgets[idx].cfg_id == 113) {
            s32 v = __zq_cfg_get(widgets[idx].cfg_id);  /*      1..120 */
            if (v > 120) __zq_cfg_set(widgets[idx].cfg_id, 120);
        }
        if (widgets[idx].cfg_id == 104) {          /*       6..32 */
            s32 v = __zq_cfg_get(104);
            if (v > NOVA_TRAIL_MAX) __zq_cfg_set(104, NOVA_TRAIL_MAX);
        }
        if (widgets[idx].cfg_id == 114) {          /*         0..300m */
            s32 v = __zq_cfg_get(114);
            if (v > 300) __zq_cfg_set(114, 300);
        }
        if (widgets[idx].cfg_id == 120) {          /*      Q16 m/s 5..60 */
            s32 v = __zq_cfg_get(120);
            if (v > 600000) __zq_cfg_set(120, 600000);
        }
        if (widgets[idx].cfg_id == 121) {          /*      Q16   5..80 */
            s32 v = __zq_cfg_get(121);
            if (v > 800000) __zq_cfg_set(121, 800000);
        }
        if (widgets[idx].cfg_id == 122) {          /*        Q16   0.5..10 */
            s32 v = __zq_cfg_get(122);
            if (v > 100000) __zq_cfg_set(122, 100000);
        }
        if (widgets[idx].cfg_id == 141) {   /* RLBG      0..100 (  +10) */
            s32 v = __zq_cfg_get(141);
            v = (v / 10 + 1) * 10;
            if (v > 100) v = 0;
            __zq_cfg_set(141, v);
        }
        if (widgets[idx].cfg_id == 143) {   /* RLIST_DIST 0..1000m,   +10, 0=   */
            s32 v = __zq_cfg_get(143);
            v += 10;
            if (v > 1000) v = 0;
            __zq_cfg_set(143, v);
        }
        if (widgets[idx].cfg_id == 147) {   /*        0..300m,   +10, 0=   */
            s32 v = __zq_cfg_get(147);
            v += 10;
            if (v > 300) v = 0;
            __zq_cfg_set(147, v);
        }
        if (widgets[idx].cfg_id >= 64 && widgets[idx].cfg_id <= 71)
            __zq_sync_aim_profile();
        if (widgets[idx].cfg_id == 21) {     /* SCL+        */
            __zq_hok_radar_r += 12;
            if (__zq_hok_radar_r > 190) __zq_hok_radar_r = 190;
            __zq_hok_radar_range = __ZQ_RADAR_RANGE * __ZQ_RADAR_R
                                   / __zq_hok_radar_r;
        }
        break;
    case __ZQ_W_MINUS:
        __zq_cfg_set(widgets[idx].cfg_id,
                     __zq_cfg_get(widgets[idx].cfg_id) - 1);
        if (widgets[idx].cfg_id == 59 && __zq_cfg_get(59) < 1) __zq_cfg_set(59, 1);
        if (widgets[idx].cfg_id >= 50 && widgets[idx].cfg_id <= 52 &&
            __zq_cfg_get(widgets[idx].cfg_id) < 0)
            __zq_cfg_set(widgets[idx].cfg_id, 9);
        if (widgets[idx].cfg_id == 61 && __zq_cfg_get(61) < 0) __zq_cfg_set(61, 9);
        if (widgets[idx].cfg_id == 88 && __zq_cfg_get(88) < 25) __zq_cfg_set(88, 25);
        if (widgets[idx].cfg_id == 101 ||
            (widgets[idx].cfg_id >= 115 && widgets[idx].cfg_id <= 118)) {
            if (__zq_cfg_get(widgets[idx].cfg_id) < 0)
                __zq_cfg_set(widgets[idx].cfg_id, 9);
        }
        if (widgets[idx].cfg_id == 104 && __zq_cfg_get(104) < 6) __zq_cfg_set(104, 6);
        if (widgets[idx].cfg_id == 124 && __zq_cfg_get(124) < 0) __zq_cfg_set(124, 0);
        if (widgets[idx].cfg_id == 107 ||
            widgets[idx].cfg_id == 110 ||
            widgets[idx].cfg_id == 113)
            if (__zq_cfg_get(widgets[idx].cfg_id) < 1)
                __zq_cfg_set(widgets[idx].cfg_id, 1);
        if (widgets[idx].cfg_id == 141) {   /* RLBG      100..0 (  -10) */
            s32 v = __zq_cfg_get(141);
            v = ((v + 9) / 10 - 1) * 10;
            if (v < 0) v = 100;
            __zq_cfg_set(141, v);
        }
        if (widgets[idx].cfg_id == 143) {   /* RLIST_DIST 1000..0,   -10, 0=   */
            s32 v = __zq_cfg_get(143);
            v -= 10;
            if (v < 0) v = 1000;
            __zq_cfg_set(143, v);
        }
        if (widgets[idx].cfg_id == 147) {   /*        300..0,   -10, 0=   */
            s32 v = __zq_cfg_get(147);
            v -= 10;
            if (v < 0) v = 300;
            __zq_cfg_set(147, v);
        }
        if (widgets[idx].cfg_id >= 64 && widgets[idx].cfg_id <= 71)
            __zq_sync_aim_profile();
        if (widgets[idx].cfg_id == 22) {     /* SCL-        */
            __zq_hok_radar_r -= 12;
            if (__zq_hok_radar_r < 60) __zq_hok_radar_r = 60;
            __zq_hok_radar_range = __ZQ_RADAR_RANGE * __ZQ_RADAR_R
                                   / __zq_hok_radar_r;
        }
        break;
    default:
        break;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* input filter -- pass-through for volume/non-panel, swallow on widget */
/* ------------------------------------------------------------------ */
/*      269          (static u32 __zq_swallow_en, __zq_vkey_en;) */

static bool __zq_flt(struct input_handle *h, unsigned int type,
                     unsigned int code, int value)
{
    (void)h;

    if (type == EV_ABS) {
        if (code == ABS_MT_SLOT) {
            if (value >= 0 && value < __ZQ_SLOTS)
                __zq_slot = value;
            return false;
        }
        if (code == ABS_MT_POSITION_X || code == ABS_X) {
            if (__zq_slot >= 0 && __zq_slot < __ZQ_SLOTS) {
                __zq_tx[__zq_slot] = value;   /* wait for Y before marking */
                if (__zq_rl_drag)
                    __zq_rl_move(value, __zq_ty[__zq_slot]);
                else if (__zq_sld_drag)
                    __zq_sld_move(value, __zq_ty[__zq_slot]);
                else if (__zq_moba_gesture && __zq_avtr_on)
                    __zq_avtr_move(value, __zq_ty[__zq_slot]);
                else if (__zq_cfg_get(91) || __zq_cfg_get(95)) {
                    int cx = value, cy = __zq_ty[__zq_slot];
                    __zq_map_touch(&cx, &cy);
                    __zq_qs_cal_move(cx, cy);
                }
            }
            return false;
        }
        if (code == ABS_MT_POSITION_Y || code == ABS_Y) {
            if (__zq_slot >= 0 && __zq_slot < __ZQ_SLOTS) {
                __zq_ty[__zq_slot] = value;
                if (__zq_rl_drag)
                    __zq_rl_move(__zq_tx[__zq_slot], value);
                else if (__zq_sld_drag)
                    __zq_sld_move(__zq_tx[__zq_slot], value);
                else if (__zq_moba_gesture && __zq_avtr_on)
                    __zq_avtr_move(__zq_tx[__zq_slot], value);
                else if (__zq_cfg_get(91) || __zq_cfg_get(95)) {
                    int cx = __zq_tx[__zq_slot], cy = value;
                    __zq_map_touch(&cx, &cy);
                    __zq_qs_cal_move(cx, cy);
                } else
                    __zq_touch_down_mark();   /* X+Y fresh -> record gesture origin */
            }
            return false;
        }
        if (code == ABS_MT_TRACKING_ID && value < 0) {
            bool hit;
            if (__zq_rl_end())
                return true;            /*     /      ,       */
            if (__zq_sld_end())
                return true;            /* VV numeric drag-bar done */
            if (__zq_cfg_get(91) || __zq_cfg_get(95)) {
                __zq_qs_cal_done();
                return true;            /*       ,       */
            }
            if (__zq_moba_gesture) {
                __zq_moba_gesture = 0;
                __zq_avtr_clear();
                if (1)
                    __ni_moba_release();    /*                    */
                return true;                /*       ,           */
            }
            hit = __zq_on_touch_up();
            return (__zq_swallow_en && hit);
        }
        return false;
    }

    if (type == EV_KEY) {
        if (code == BTN_TOUCH) {
            if (value == 1) {
                /* origin already captured by first X+Y pair; do not overwrite */
                set_bit(0, &__zq_touch_active);
                /* PUBG/Delta/Valorant fire button is a touch-hold, not a key.
                 * Only real touch-down drives the aim fire gate; our own
                 * injected virtual device never enters this filter. */
                if (__na_set_fire && !__zq_menu_open)
                    __na_set_fire(1);
                return false;
            }
            {   /* value == 0 -> touch up */
                bool hit;
                if (__na_set_fire)
                    __na_set_fire(0);
                if (__zq_rl_end())
                    return true;
                if (__zq_sld_end())
                    return true;        /* VV numeric drag-bar done */
                if (__zq_cfg_get(91) || __zq_cfg_get(95)) {
                    __zq_qs_cal_done();
                    return true;
                }
                if (__zq_moba_gesture) {
                    __zq_moba_gesture = 0;
                    __zq_avtr_clear();
                    if (1)
                        __ni_moba_release(); /*                    */
                    return true;
                }
                hit = __zq_on_touch_up();
                return (__zq_swallow_en && hit);
            }
        }

        /*     (     ,    ,     ):
         *   =      ,  =      .         
         *       (       /       ),      .
         *         . */
        if (code == KEY_VOLUMEUP) {
            if (value == 1 && READ_ONCE(__zq_vkey_en))
                WRITE_ONCE(__zq_menu_open, 1);      /*        */
            return false;
        } else if (code == KEY_VOLUMEDOWN) {
            if (value == 1 && READ_ONCE(__zq_vkey_en))
                WRITE_ONCE(__zq_menu_open, 0);      /*        */
            return false;
        }

        if (READ_ONCE(__zq_gesture_locked))
            return false;
        /* Hardware fire hotkey (mouse / gamepad / keyboard mapped fire).
         * Value 1 = pressed, 0/2 = released or auto-repeat (do not re-count). */
        if (code == BTN_LEFT || code == BTN_RIGHT || code == BTN_MOUSE ||
            code == KEY_F || code == KEY_ENTER) {
            if (__na_set_fire && !__zq_menu_open)
                __na_set_fire(value == 1 ? 1 : 0);
            return false;
        }
        /* return false: other keys always pass through */
        return false;
    }

    return false;
}

static int __zq_iconn(struct input_handler *h, struct input_dev *dev,
                       const struct input_device_id *id)
{
    struct input_handle *handle;
    int err;

    (void)id;
    handle = kzalloc(sizeof(*handle), GFP_KERNEL);
    if (!handle)
        return -ENOMEM;
    handle->dev = dev;
    handle->handler = h;
    handle->name = "kbd";
    err = input_register_handle(handle);
    if (err)
        goto free;
    err = input_open_device(handle);
    if (err) {
        input_unregister_handle(handle);
        goto free;
    }
    return 0;
free:
    kfree(handle);
    return err;
}

static void __zq_idisc(struct input_handle *h)
{
    input_close_device(h);
    input_unregister_handle(h);
    kfree(h);
}

static const struct input_device_id __zq_ids[] = {
    { .driver_info = 1 },
    { },
};

static struct input_handler __zq_ih = {
    .filter     = __zq_flt,           /* filter, NOT event (mutually exclusive) */
    .connect    = __zq_iconn,
    .disconnect = __zq_idisc,
    .name       = "kbd",
    .id_table   = __zq_ids,
};

/* ------------------------------------------------------------------ */
/* misc device / ioctl                                                */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* init -- late_initcall, no module_exit, no MODULE_*                  */
/* ------------------------------------------------------------------ */
static int __init __zq_init(void)
{
    int ret;

    INIT_WORK(&__zq_work, __zq_work_fn);
    __zq_hok_radar_reset();
    clear_bit(0, &__zq_busy);
    clear_bit(0, &__zq_exited);
    clear_bit(0, &__zq_touch_active);
    WRITE_ONCE(__zq_dn_valid, 0);

    /* warn_unused_result: collect and explicitly discard (zero-log requirement) */
    ret = input_register_handler(&__zq_ih);   (void)ret;
    /* HOOK-FREE paint pump: no kretprobe, no source hook. */
    hrtimer_init(&__zq_poll_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    __zq_poll_timer.function = __zq_poll_fn;
    hrtimer_start(&__zq_poll_timer, ms_to_ktime(13), HRTIMER_MODE_REL);
    return 0;
}
late_initcall(__zq_init);
