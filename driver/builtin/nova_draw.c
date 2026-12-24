/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Built-in scanout composition helper.
 *
 * Paints a configurable HUD directly into the framebuffer that the DRM
 * atomic commit is about to scan out. No SurfaceFlinger layer, no new
 * /dev/dri node, no game-process memory touch, no module object.
 *
 * All globals are static +代号 (__zq_*); no pr_* anywhere; no MODULE_*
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
#    include "nova_net.h"     /* 异地共享雷达 peer 结构 */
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
/* 房间号+密码文本: "R:XXXXXX P:XXXXXXXX", 供悬浮窗显示, 手动发给朋友 */
extern int __nk_get_room_text(char *buf, int cap)
    __attribute__((weak));
extern int __nk_set_enabled(int enable)
    __attribute__((weak));
extern int __nh_get_url(char *buf, int cap)
    __attribute__((weak));
extern int __nh_set_enabled(int enable)
    __attribute__((weak));
/* 游戏进程存活信号 (nova_aim.c): 生命周期联动总开关, 弱引用容错 */
extern int __na_game_alive(void)
    __attribute__((weak));
/* VV-panel master switches (nova_aim.c). Weak: links if aim driver absent. */
extern void __na_set_aim_en(int enable)
    __attribute__((weak));
extern void __na_set_recoil_en(int enable)
    __attribute__((weak));
/* 当前游戏 id (nova_aim.c, d_path 完整包名识别). Weak: aim 缺席时按"全游戏"显示. */
extern int __na_game_id(void)
    __attribute__((weak));
/* MOBA 技能落点吸附自瞄 (nova_aim.c 只读快照 + nova_inject.c 虚拟触摸执行端).
 * 全部弱引用, aim/inject 缺席时链接仍通过. */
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
extern void __ni_moba_press(int sx, int sy, int ex, int ey)
    __attribute__((weak));
extern void __ni_moba_select(int slot, int vx, int vy)
    __attribute__((weak));
extern void __ni_moba_release(void)
    __attribute__((weak));
/* 喷子开火自动闪镜：只读枪类判定来自 nova_aim.c，虚拟触摸执行端在 nova_inject.c */
extern int  __na_is_shotgun(void) __attribute__((weak));
extern void __ni_qscope_tap(int x, int y, int hold_ms)
    __attribute__((weak));
/* VV 物资逐项单选位图 (nova_loot.c, 独立 TU; weak 以兼容精简构建) */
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
/* 绘制/生命周期原语的前向声明 (C 要求先声明后使用) */
static u32  __zq_pixel(u32 argb, u32 fourcc);
static s32  __zq_cfg_get(u32 id);
static void __zq_cfg_set(u32 id, s32 v);
static void __zq_put_pixel(struct iosys_map *map, const struct drm_framebuffer *fb,
                           u32 x, u32 y, u32 word);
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

/* 配件/子弹逐项单选子页: 子页用独立状态位, 不占用 __zq_page tab 槽 */
#define __ZQ_SUB_NONE  0     /* 主菜单 */
/* 1..11 = 分组子界面 (group id + 1); 100 = 配件逐项勾选; 101 = 子弹逐项勾选 */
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
static void __zq_loot_paint_sub(struct iosys_map *map,
                                const struct drm_framebuffer *fb, u32 fourcc);
static const struct nova_loot_entry *__zq_sub_entry(u32 sub, u32 idx);
static u32 __zq_sub_max_scroll(u32 sub);
static int __zq_sub_selected(u32 sub, u32 idx);
static bool __zq_loot_touch_sub(int x, int y, int dy);
static void __zq_paint_group_sub(struct iosys_map *map,
                                 const struct drm_framebuffer *fb, u32 fourcc);
static bool __zq_touch_group_sub(int x, int y, int dy);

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
static u32 __zq_rot;                        /* 0..3 = rotation quarters;待实测 */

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
 *  15..28 = 王者荣耀专属菜单 (XF Launcher 5.0.101 公益版功能表, 纯内核只读改写):
 *  15 RADAR / 16 ENEMY / 17 FACTION / 18 SKILL / 19 VIS / 20 LOCK /
 *  21 SCL+ / 22 SCL- / 23 PEN / 24 VKEY / 25 FPS / 26 TMP / 27 SAVE /
 *  28 HOME. 每一个 id 都有真实消费端, 无空开关.
 *  王者是 MOBA 无陀螺仪视角, XF 公益版也无自瞄项 -> 不设 AIM/REC. */
static struct __zq_cfg __zq_cfg[__ZQ_CFG_MAX] = {
    { .id = 1,  .value = 0 },  /* BONE  骨骼         target.bones[][] */
    { .id = 2,  .value = 0 },  /* BOX   方框         target.bx/by/w/h */
    { .id = 3,  .value = 0 },  /* HP    血条         target.hp */
    { .id = 5,  .value = 0 },  /* SHARE 共享雷达     __nh_set_enabled */
    { .id = 6,  .value = 0 },  /* NAME  名字         target.name */
    { .id = 7,  .value = 0 },  /* DIST  距离         target.bx/by */
    { .id = 8,  .value = 0 },  /* ARMOR 护甲         target.armor */
    { .id = 9,  .value = 0 },  /* WPN   武器         target.weapon */
    { .id = 10, .value = 0 },  /* TEAM  队伍         target.team */
    { .id = 11, .value = 0 },  /* CROSS 准星圈       pure draw */
    { .id = 12, .value = 0 },  /* AIM   自瞄         __na_set_aim_en */
    { .id = 13, .value = 0 },  /* REC   压枪         __na_set_recoil_en */
    { .id = 14, .value = 0 },  /* LOCAL 本地雷达     draw-only */
    { .id = 15, .value = 0 },  /* RADAR 战局雷达     __na_get_world_snap (只读) */
    { .id = 16, .value = 0 },  /* ENEMY 雷达敌人点   世界快照 e[] (只读) */
    { .id = 17, .value = 0 },  /* FACTION 阵营视角   按 team 过滤 (只读) */
    { .id = 18, .value = 0 },  /* STAT  对方状态摘要   __na_gt() (只读) */
    { .id = 19, .value = 0 },  /* VIS   可见/遮挡着色  t->visible (只读) */
    { .id = 20, .value = 0 },  /* LOCK  防误触锁定   雷达圆盘定位锁 */
    { .id = 21, .value = 0 },  /* SCL+  地图比例放大  __zq_radar_r */
    { .id = 22, .value = 0 },  /* SCL-  地图比例缩小  __zq_radar_r */
    { .id = 23, .value = 0 },  /* PEN   触控穿透     __zq_swallow_en */
    { .id = 24, .value = 0 },  /* VKEY  音量键切换触控 __zq_flt */
    { .id = 25, .value = 0 },  /* FPS   帧率显示     ktime 帧计数 (只读) */
    { .id = 26, .value = 0 },  /* TMP   温控状态     thermal_zone (只读) */
    { .id = 27, .value = 0 },  /* SAVE  离场待机省电  进程生命周期状态 */
    { .id = 28, .value = 0 },  /* HOME  重置地图位置 复位半径/锁 */
    { .id = 30, .value = 0 },  /* MAIM  王者MOBA技能落点吸附自瞄 (只读快照+虚拟触摸) */
    { .id = 31, .value = 1 },  /* S1    1技能自瞄开关 (1/0) */
    { .id = 32, .value = 1 },  /* S2    2技能自瞄开关 */
    { .id = 33, .value = 1 },  /* S3    3技能自瞄开关 */
    { .id = 34, .value = 1 },  /* S4    4技能自瞄开关 */
    { .id = 35, .value = 1 },  /* AVTR  按下技能弹出敌方英雄头像环 (滑选精准锁) */
    /* 40..44 = VV 物资绘制 + 配件/子弹逐项单选 (和平菜单专属, 纯只读快照) */
    { .id = 40, .value = 0 },  /* LOOT  物资绘制总开关 */
    { .id = 41, .value = 0 },  /* ATT   配件类别总开关 (打开后可逐项单选) */
    { .id = 42, .value = 0 },  /* AMMO  子弹类别总开关 (打开后可逐项单选) */
    { .id = 43, .value = 0 },  /* ATSEL 配件逐项单选模式 (0=全选 1=逐项) */
    { .id = 44, .value = 0 },  /* AMSEL 子弹逐项单选模式 (0=全选 1=逐项) */
};

extern s32  __ncfg_get_val(u32 id) __attribute__((weak));
extern void __ncfg_set_val(u32 id, s32 v) __attribute__((weak));
extern const u32 __ncfg_palette[10] __attribute__((weak));
extern struct nova_cfg_store *__ncfg_get(void) __attribute__((weak));
extern struct nova_aim_profile *__ncfg_aim_prof(int scope) __attribute__((weak));
extern int __ncfg_custom_class_add(const char *s) __attribute__((weak));
extern int __ncfg_custom_loot_add(const char *s) __attribute__((weak));
extern u32 __na_patrol_alert;

/* 自定义物资/类名锁列表加载: /data/local/tmp/nova_loot.txt, nova_class.txt
 * 每行一个 ASCII 类名子串, 只写自己的配置, 自动保存; 无文件则不改动. */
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
                    if (__ncfg_custom_class_add) __ncfg_custom_class_add(tmp);
                } else {
                    if (__ncfg_custom_loot_add) __ncfg_custom_loot_add(tmp);
                }
            }
            start = i + 1;
        }
    }
}
/* 菜单 cfg64..71 -> Q16 自瞄档位映射 (腰射/开镜独立) */
static void __zq_sync_aim_profile(void)
{
    struct nova_aim_profile *p;
    if (!__ncfg_aim_prof) return;
    p = __ncfg_aim_prof(1);   /* 开镜 */
    p->ease_k   = (__zq_cfg_get(68) * 30000) + 65536;
    p->max_step = (__zq_cfg_get(69) * 30000) + 65536;
    p->range_m  = __zq_cfg_get(71);
    p->fov_px   = (__zq_cfg_get(70) * 1280) / 100;
    p = __ncfg_aim_prof(0);   /* 腰射 */
    p->ease_k   = (__zq_cfg_get(64) * 30000) + 65536;
    p->max_step = (__zq_cfg_get(65) * 30000) + 65536;
    p->range_m  = __zq_cfg_get(67);
    p->fov_px   = (__zq_cfg_get(66) * 1280) / 100;
    __ncfg_mark_dirty();
}

static s32 __zq_cfg_get(u32 id)
{
    int i;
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
        __ncfg_set_val(id, v);          /* 写入统一配置中心 + 自动保存 */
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
#define __ZQ_PANEL_X    16
#define __ZQ_PANEL_Y    16
#define __ZQ_PANEL_W    344
#define __ZQ_PANEL_H    236

#define __ZQ_TAB_H      22
#define __ZQ_VTABS      3
/* total rows per page (filled rows + EMPTY RESERVED rows, swipe to see) */
static const u8 __zq_page_rows[__ZQ_VTABS] = { 14, 8, 17 };
static u32 __zq_page;                 /* current tab index */
static u32 __zq_scroll;               /* row offset of visible window */

#define __ZQ_VISIBLE_ROWS 6
#define __ZQ_COLS         4
#define __ZQ_CELL_W       78
#define __ZQ_CELL_GAP     4
#define __ZQ_ROW_H        30
#define __ZQ_GRID_X       (__ZQ_PANEL_X + 6)
#define __ZQ_GRID_Y       (__ZQ_PANEL_Y + __ZQ_TAB_H + 8)

enum __ZQ_WIDGET_KIND {
    __ZQ_W_TOGGLE = 0,   /* tap -> value = !value */
    __ZQ_W_PLUS,         /* tap -> value++ */
    __ZQ_W_MINUS,        /* tap -> value-- */
    __ZQ_W_GROUP,        /* tap -> 弹出分组子界面 (grp_id = cfg_id 字段) */
    __ZQ_W_SLIDER,       /* 拖/点调数值, 显示中文名 + 当前值 (cfg_id 为真实配置键) */
    __ZQ_W_SUBATT,       /* 配件单独绘制: 开关 + 弹出全配件勾选页 */
    __ZQ_W_SUBAMMO,      /* 子弹单独绘制: 开关 + 弹出全子弹勾选页 */
};

/* 四套游戏专属菜单. nova_aim.c 的 __na_game_id() 决定按哪一套渲染/响应.
 * 每套菜单独立 tab 名 + 独立 widget 列表, 互不干扰 —— 四游戏引擎/功能不同,
 * 绝不共用一张表. 当前只落地"和平精英"菜单, 其余三套先留空骨架,
 * 爸爸想好功能后往对应 __zq_widgets_<game>[] 里加条目即可, 逻辑零改动.
 *
 * id 与 nova_aim.c 对齐: 1=PUBG和平 2=HOK王者 3=DFM三角洲 4=VCT无畏.
 * gid<=0(未识别/aim缺席) 默认回落到 1 (和平), 保证面板永远可用. */
struct __zq_widget {
    u32 kind;            /* enum __ZQ_WIDGET_KIND */
    u32 cfg_id;          /* config entry / group id */
    u8  page;            /* tab (主菜单) 或子界面内行号由 row/col 决定 */
    u8  row;             /* absolute grid row (scrollable) */
    u8  col;             /* grid column */
    char label[24];      /* 中文全名 (UTF-8, 可拖动数值显示名) */
};

/* ---- 菜单 1: 和平精英 (UE4) —— 全功能菜单 (VV 移植 + 追加项) ----
 * page 0 ESP (12行x4): 骨骼/方框/血条/准星 + 身份/头甲/职业/武器图/队伍/KD/淘汰王/巡查
 *                       + 掩体变色/漏打/背敌箭头 + 物资/空投/盒子/金叉/信号枪/自定义
 * page 1 AIM (8行x4) : 自瞄/压枪/开镜判定 + 腰射&开镜独立参数 + 狙弩/喷子/龙息弹/类名锁
 * page 2 RDR (12行x4): 共享雷达/本地雷达/半径/数据源 + 自动保存/自动初始化
 * 所有数值由 nova_cfg.c 统一持久化 (自动保存/自动读取/自动初始化). */
static const char *const __zq_tabs_pubg[__ZQ_VTABS] = { "绘制", "自瞄", "雷达" };
static struct __zq_widget __zq_widgets_pubg[] = {
    /* 主界面: 点功能名称弹出子界面 (绘制 / 自瞄 / 雷达 三大类) */
    { __ZQ_W_GROUP, 0, 0, 0, 0, 0, "人物绘制" },
    { __ZQ_W_GROUP, 1, 0, 0, 1, 0, "物资绘制" },
    { __ZQ_W_GROUP, 2, 0, 0, 2, 0, "掐雷预警" },
    { __ZQ_W_GROUP, 3, 0, 0, 3, 0, "投掷预测" },
    { __ZQ_W_GROUP, 4, 0, 0, 4, 0, "灵动岛" },
    { __ZQ_W_GROUP, 5, 0, 1, 0, 0, "自瞄总控" },
    { __ZQ_W_GROUP, 6, 0, 1, 1, 0, "腰射参数" },
    { __ZQ_W_GROUP, 7, 0, 1, 2, 0, "开镜参数" },
    { __ZQ_W_GROUP, 8, 0, 1, 3, 0, "陀螺仪" },
    { __ZQ_W_GROUP, 9, 0, 1, 4, 0, "喷子闪镜" },
    { __ZQ_W_GROUP, 10, 0, 2, 0, 0, "雷达" },
    /* ---- 子界面 0: 人物绘制 ---- */
    { __ZQ_W_TOGGLE, 1, 0, 16, 0, 0, "骨骼" },
    { __ZQ_W_TOGGLE, 2, 0, 16, 0, 1, "方框" },
    { __ZQ_W_TOGGLE, 3, 0, 16, 0, 2, "血量" },
    { __ZQ_W_TOGGLE, 6, 0, 16, 0, 3, "名字" },
    { __ZQ_W_TOGGLE, 7, 0, 16, 1, 0, "距离" },
    { __ZQ_W_TOGGLE, 8, 0, 16, 1, 1, "护甲" },
    { __ZQ_W_TOGGLE, 9, 0, 16, 1, 2, "手持武器" },
    { __ZQ_W_TOGGLE, 10, 0, 16, 1, 3, "队伍ID" },
    { __ZQ_W_TOGGLE, 11, 0, 16, 2, 0, "准星" },
    { __ZQ_W_TOGGLE, 45, 0, 16, 2, 1, "掩体变色" },
    { __ZQ_W_TOGGLE, 46, 0, 16, 2, 2, "掩体漏打" },
    { __ZQ_W_TOGGLE, 47, 0, 16, 2, 3, "背敌箭头" },
    { __ZQ_W_SLIDER, 48, 0, 16, 3, 0, "背敌箭头大小" },
    { __ZQ_W_SLIDER, 49, 0, 16, 3, 1, "背敌距离" },
    { __ZQ_W_SLIDER, 50, 0, 16, 3, 2, "可见颜色" },
    { __ZQ_W_SLIDER, 51, 0, 16, 3, 3, "掩体颜色" },
    { __ZQ_W_SLIDER, 52, 0, 16, 4, 0, "背敌颜色" },
    { __ZQ_W_TOGGLE, 79, 0, 16, 4, 1, "头盔等级" },
    { __ZQ_W_TOGGLE, 80, 0, 16, 4, 2, "护甲等级" },
    { __ZQ_W_TOGGLE, 81, 0, 16, 4, 3, "超体职业" },
    { __ZQ_W_TOGGLE, 82, 0, 16, 5, 0, "武器图片" },
    { __ZQ_W_TOGGLE, 83, 0, 16, 5, 1, "队伍分组" },
    { __ZQ_W_TOGGLE, 84, 0, 16, 5, 2, "KD战绩" },
    { __ZQ_W_TOGGLE, 85, 0, 16, 5, 3, "淘汰王" },
    { __ZQ_W_TOGGLE, 86, 0, 16, 6, 0, "巡查预警" },
    { __ZQ_W_TOGGLE, 134, 0, 16, 6, 1, "出掩体红增强" },
    /* ---- 子界面 1: 物资绘制 ---- */
    { __ZQ_W_TOGGLE, 40, 0, 17, 0, 0, "物资总开关" },
    { __ZQ_W_TOGGLE, 53, 0, 17, 0, 1, "空投" },
    { __ZQ_W_TOGGLE, 54, 0, 17, 0, 2, "淘汰盒子" },
    { __ZQ_W_TOGGLE, 55, 0, 17, 0, 3, "金叉" },
    { __ZQ_W_TOGGLE, 56, 0, 17, 1, 0, "信号枪" },
    { __ZQ_W_TOGGLE, 57, 0, 17, 1, 1, "召回信号枪" },
    { __ZQ_W_TOGGLE, 58, 0, 17, 1, 2, "自定义物资" },
    { __ZQ_W_SLIDER, 59, 0, 17, 1, 3, "物资文字大小" },
    { __ZQ_W_SLIDER, 60, 0, 17, 2, 0, "物资显示距离" },
    { __ZQ_W_SLIDER, 61, 0, 17, 2, 1, "物资颜色" },
    { __ZQ_W_TOGGLE, 62, 0, 17, 2, 2, "编辑自定义物资" },
    { __ZQ_W_SUBATT, 41, 0, 17, 2, 3, "配件单独绘制" },
    { __ZQ_W_SUBAMMO, 42, 0, 17, 3, 0, "子弹单独绘制" },
    { __ZQ_W_TOGGLE, 129, 0, 17, 3, 1, "盒子空投预览" },
    { __ZQ_W_TOGGLE, 130, 0, 17, 3, 2, "空投打开状态" },
    { __ZQ_W_TOGGLE, 131, 0, 17, 3, 3, "金叉绘制线" },
    { __ZQ_W_TOGGLE, 132, 0, 17, 4, 0, "载具绘制" },
    { __ZQ_W_TOGGLE, 135, 0, 17, 4, 1, "珍贵物资列表" },
    { __ZQ_W_TOGGLE, 136, 0, 17, 4, 2, "列表固定" },
    { __ZQ_W_SLIDER, 141, 0, 17, 4, 3, "列表背景深度" },
    { __ZQ_W_TOGGLE, 142, 0, 17, 5, 0, "屏幕标注" },
    { __ZQ_W_SLIDER, 143, 0, 17, 5, 1, "列表距离上限" },
    { __ZQ_W_TOGGLE, 144, 0, 17, 5, 2, "距离调试标尺" },
    /* ---- 子界面 2: 掐雷预警 ---- */
    { __ZQ_W_TOGGLE, 145, 0, 18, 0, 0, "掐雷预警" },
    { __ZQ_W_TOGGLE, 146, 0, 18, 0, 1, "显示动作文字" },
    { __ZQ_W_SLIDER, 147, 0, 18, 0, 2, "预警距离" },
    { __ZQ_W_SLIDER, 148, 0, 18, 0, 3, "预警配色" },
    { __ZQ_W_TOGGLE, 149, 0, 18, 1, 0, "预警调试" },
    /* ---- 子界面 3: 投掷预测 ---- */
    { __ZQ_W_TOGGLE, 102, 0, 19, 0, 0, "手雷预测" },
    { __ZQ_W_TOGGLE, 119, 0, 19, 0, 1, "投掷物数据源" },
    { __ZQ_W_SLIDER, 103, 0, 19, 0, 2, "手雷爆炸半径" },
    { __ZQ_W_SLIDER, 104, 0, 19, 0, 3, "轨迹采样点数" },
    { __ZQ_W_TOGGLE, 105, 0, 19, 1, 0, "烟雾范围" },
    { __ZQ_W_SLIDER, 106, 0, 19, 1, 1, "烟雾半径" },
    { __ZQ_W_SLIDER, 107, 0, 19, 1, 2, "烟雾持续时间" },
    { __ZQ_W_TOGGLE, 108, 0, 19, 1, 3, "燃烧瓶范围" },
    { __ZQ_W_SLIDER, 109, 0, 19, 2, 0, "燃烧瓶半径" },
    { __ZQ_W_SLIDER, 110, 0, 19, 2, 1, "燃烧瓶持续时间" },
    { __ZQ_W_TOGGLE, 111, 0, 19, 2, 2, "铝热弹范围" },
    { __ZQ_W_SLIDER, 112, 0, 19, 2, 3, "铝热弹半径" },
    { __ZQ_W_SLIDER, 113, 0, 19, 3, 0, "铝热弹持续时间" },
    { __ZQ_W_SLIDER, 114, 0, 19, 3, 1, "投掷物显示距离" },
    { __ZQ_W_SLIDER, 115, 0, 19, 3, 2, "手雷轨迹颜色" },
    { __ZQ_W_SLIDER, 116, 0, 19, 3, 3, "烟雾颜色" },
    { __ZQ_W_SLIDER, 117, 0, 19, 4, 0, "燃烧瓶颜色" },
    { __ZQ_W_SLIDER, 118, 0, 19, 4, 1, "铝热弹颜色" },
    { __ZQ_W_SLIDER, 120, 0, 19, 4, 2, "预测初速" },
    { __ZQ_W_SLIDER, 121, 0, 19, 4, 3, "预测仰角" },
    { __ZQ_W_SLIDER, 122, 0, 19, 5, 0, "预测飞行时长" },
    { __ZQ_W_TOGGLE, 133, 0, 19, 5, 1, "安全区预测" },
    /* ---- 子界面 4: 灵动岛 ---- */
    { __ZQ_W_TOGGLE, 100, 0, 20, 0, 0, "灵动岛" },
    { __ZQ_W_SLIDER, 101, 0, 20, 0, 1, "灵动岛配色" },
    /* ---- 子界面 5: 自瞄总控 ---- */
    { __ZQ_W_TOGGLE, 12, 0, 21, 0, 0, "自瞄总开关" },
    { __ZQ_W_TOGGLE, 13, 0, 21, 0, 1, "压枪" },
    { __ZQ_W_TOGGLE, 76, 0, 21, 0, 2, "开镜自动判定" },
    { __ZQ_W_TOGGLE, 72, 0, 21, 0, 3, "狙击枪锁定" },
    { __ZQ_W_TOGGLE, 73, 0, 21, 1, 0, "喷子锁定" },
    { __ZQ_W_TOGGLE, 74, 0, 21, 1, 1, "龙息弹锁定" },
    { __ZQ_W_TOGGLE, 75, 0, 21, 1, 2, "类名锁" },
    { __ZQ_W_TOGGLE, 63, 0, 21, 1, 3, "编辑类名锁" },
    { __ZQ_W_TOGGLE, 77, 0, 21, 2, 0, "自动保存" },
    { __ZQ_W_TOGGLE, 78, 0, 21, 2, 1, "自动初始化" },
    { __ZQ_W_TOGGLE, 126, 0, 21, 2, 2, "自动识别枪械配件" },
    { __ZQ_W_TOGGLE, 127, 0, 21, 2, 3, "软锁速度" },
    { __ZQ_W_TOGGLE, 128, 0, 21, 3, 0, "倒地不锁" },
    /* ---- 子界面 6: 腰射参数 ---- */
    { __ZQ_W_SLIDER, 64, 0, 22, 0, 0, "腰射平滑" },
    { __ZQ_W_SLIDER, 65, 0, 22, 0, 1, "腰射速度" },
    { __ZQ_W_SLIDER, 66, 0, 22, 0, 2, "腰射范围" },
    { __ZQ_W_SLIDER, 67, 0, 22, 0, 3, "腰射距离" },
    /* ---- 子界面 7: 开镜参数 ---- */
    { __ZQ_W_SLIDER, 68, 0, 23, 0, 0, "开镜平滑" },
    { __ZQ_W_SLIDER, 69, 0, 23, 0, 1, "开镜速度" },
    { __ZQ_W_SLIDER, 70, 0, 23, 0, 2, "开镜范围" },
    { __ZQ_W_SLIDER, 71, 0, 23, 0, 3, "开镜距离" },
    /* ---- 子界面 8: 陀螺仪 ---- */
    { __ZQ_W_TOGGLE, 123, 0, 24, 0, 0, "陀螺仪辅助" },
    { __ZQ_W_SLIDER, 124, 0, 24, 0, 1, "陀螺仪强度" },
    { __ZQ_W_TOGGLE, 125, 0, 24, 0, 2, "陀螺仪自适应" },
    /* ---- 子界面 9: 喷子闪镜 ---- */
    { __ZQ_W_TOGGLE, 90, 0, 25, 0, 0, "喷子自动闪镜" },
    { __ZQ_W_TOGGLE, 91, 0, 25, 0, 1, "抓取开镜键" },
    { __ZQ_W_TOGGLE, 95, 0, 25, 0, 2, "抓取开火键" },
    { __ZQ_W_TOGGLE, 98, 0, 25, 0, 3, "触摸区域可视化" },
    { __ZQ_W_SLIDER, 94, 0, 25, 1, 0, "闪镜按住时长" },
    { __ZQ_W_SLIDER, 92, 0, 25, 1, 1, "自定义开镜X" },
    { __ZQ_W_SLIDER, 93, 0, 25, 1, 2, "自定义开镜Y" },
    { __ZQ_W_SLIDER, 96, 0, 25, 1, 3, "自定义开火X" },
    { __ZQ_W_SLIDER, 97, 0, 25, 2, 0, "自定义开火Y" },
    /* ---- 子界面 10: 雷达 ---- */
    { __ZQ_W_TOGGLE, 5, 0, 26, 0, 0, "共享雷达" },
    { __ZQ_W_TOGGLE, 87, 0, 26, 0, 1, "共享雷达" },
    { __ZQ_W_TOGGLE, 14, 0, 26, 0, 2, "本地雷达" },
    { __ZQ_W_TOGGLE, 19, 0, 26, 0, 3, "雷达视野" },
    { __ZQ_W_TOGGLE, 20, 0, 26, 1, 0, "雷达锁定" },
    { __ZQ_W_TOGGLE, 89, 0, 26, 1, 1, "雷达数据源" },
    { __ZQ_W_TOGGLE, 28, 0, 26, 1, 2, "复位雷达" },
    { __ZQ_W_SLIDER, 88, 0, 26, 1, 3, "共享雷达半径" },
};

/* ---- 菜单 2: 王者荣耀 (Unity/IL2CPP) —— XF 5.0.101 公益版菜单移植 ----
 * 原版菜单: 战局雷达 / 实时视野 / 技能状态 / 阵营视角 / 触控穿透 / 音量键切换触控
 *          / 防误触锁定 / 地图比例 / 重置位置 / 稳帧档位 / 离场省电
 * 纯内核改写: 全部只读内存 + DRM 帧缓冲直画, 无注入/无hook/无写游戏内存.
 * 赞助版"改血量/等级/装备掉落/反向注入"违反不动内存约束, 已剔除,
 * 改为对应的只读 ESP 显示 (BONE/BOX/HP/NAME/DIST/SKILL).
 * tabs: RDR=战局雷达/实时视野, ESP=阵营/技能/显示, SYS=帧率/温控/触控 */
static const char *const __zq_tabs_hok[__ZQ_VTABS] = { "雷达", "透视", "系统" };
static struct __zq_widget __zq_widgets_hok[] = {
    /* RDR: 战局雷达 + 实时视野 + 地图显示内容 */
    { __ZQ_W_TOGGLE, 15, 0, 0, 0, 0, "战局雷达" },
    { __ZQ_W_TOGGLE, 16, 0, 0, 0, 1, "敌人" },
    { __ZQ_W_TOGGLE, 19, 0, 0, 0, 2, "视野"   },
    { __ZQ_W_TOGGLE, 20, 0, 0, 0, 3, "锁定"  },
    { __ZQ_W_PLUS,   21, 0, 0, 1, 0, "比例+"  },
    { __ZQ_W_MINUS,  22, 0, 0, 1, 1, "比例-"  },
    { __ZQ_W_TOGGLE, 28, 0, 0, 1, 2, "复位"  },
    { __ZQ_W_TOGGLE, 17, 0, 0, 1, 3, "阵营"},
    /* ESP: 阵营视角 + 技能状态(只读) + 原公益版只读显示 */
    /* STAT = 对方状态(HP/ARMOR/名字) 只读摘要; 技能冷却 CD 需 libil2cpp.so
     * 真机偏移校准, 无偏移前不伪造 CD 数字. */
    { __ZQ_W_TOGGLE, 18, 1, 0, 0, 0, "状态"  },
    { __ZQ_W_TOGGLE,  2, 1, 0, 0, 1, "方框"   },
    { __ZQ_W_TOGGLE,  3, 1, 0, 0, 2, "血量"    },
    { __ZQ_W_TOGGLE,  6, 1, 0, 0, 3, "名字"  },
    { __ZQ_W_TOGGLE,  7, 1, 0, 1, 0, "距离"  },
    { __ZQ_W_TOGGLE,  1, 1, 0, 1, 1, "骨架"  },
    { __ZQ_W_TOGGLE, 10, 1, 0, 1, 2, "队伍"  },
    { __ZQ_W_TOGGLE, 11, 1, 0, 1, 3, "准星" },
    /* MAIM(30): MOBA 技能落点吸附自瞄 —— 自研, 纯内核只读 __na_gt() 快照
     * + nova_inject.c 虚拟触摸设备修正技能落点; 不写游戏内存/不hook/不注入
     * 用户进程. 与 FPS 的 __na_set_aim_en() 角速度通道完全独立. */
    { __ZQ_W_TOGGLE, 30, 1, 0, 2, 0, "技瞄"  },
    { __ZQ_W_TOGGLE, 35, 1, 0, 2, 1, "虚拟触"  },
    /* SYS: 稳帧显示/温控只读/离场省电/触控穿透/音量键切换 */
    { __ZQ_W_TOGGLE, 25, 2, 0, 0, 0, "帧率"   },
    { __ZQ_W_TOGGLE, 26, 2, 0, 0, 1, "温度"   },
    { __ZQ_W_TOGGLE, 27, 2, 0, 0, 2, "省电"  },
    { __ZQ_W_TOGGLE, 23, 2, 0, 0, 3, "穿透"   },
    { __ZQ_W_TOGGLE, 24, 2, 0, 1, 0, "音量键"  },
    /* 1/2/3/4 技能独立自瞄开关: 关掉的技能按下直接直通, 不吸附不吞手势 */
    { __ZQ_W_TOGGLE, 31, 2, 0, 2, 0, "一技"    },
    { __ZQ_W_TOGGLE, 32, 2, 0, 2, 1, "二技"    },
    { __ZQ_W_TOGGLE, 33, 2, 0, 2, 2, "三技"    },
    { __ZQ_W_TOGGLE, 34, 2, 0, 2, 3, "四技"    },
};

/* ---- 菜单 3: 三角洲行动 (UE5) —— 战术射击 (com.tencent.tmgp.dfm) ----
 * 与和平 UE4 同族: 复用已落地且各有真实只读消费端的 cfg 1..14, 无空开关.
 * tabs: ESP=UE5 角色透视(骨骼/包围盒/血甲/身份/测距/阵营/准星)
 *       AIM=陀螺仪自瞄/压枪 (直接驱动 __na_set_aim_en/__na_set_recoil_en)
 *       RDR=异地共享雷达/本机战术雷达 (共享盘 + 本地盘双叠显示)
 * 全部纯内核只读 access_process_vm 快照 + DRM 帧缓冲直画, 零游戏内存写入. */
static const char *const __zq_tabs_dfm[__ZQ_VTABS] = { "透视", "自瞄", "雷达" };
static struct __zq_widget __zq_widgets_dfm[] = {
    /* ESP: UE5 战术接触信息 —— 全部来自 __na_gt() 只读 target 快照 */
    { __ZQ_W_TOGGLE,  2, 0, 0, 0, 0, "方框"   },
    { __ZQ_W_TOGGLE,  1, 0, 0, 0, 1, "骨架"  },
    { __ZQ_W_TOGGLE,  3, 0, 0, 0, 2, "血量"    },
    { __ZQ_W_TOGGLE,  8, 0, 0, 0, 3, "护甲" },
    { __ZQ_W_TOGGLE,  6, 0, 0, 1, 0, "名字"  },
    { __ZQ_W_TOGGLE,  9, 0, 0, 1, 1, "武器"   },
    { __ZQ_W_TOGGLE,  7, 0, 0, 1, 2, "距离"  },
    { __ZQ_W_TOGGLE, 10, 0, 0, 1, 3, "队伍"  },
    { __ZQ_W_TOGGLE, 11, 0, 0, 2, 0, "准星" },
    { __ZQ_W_TOGGLE,134, 0, 0, 2, 1, "出掩红"  },  /* 出掩体红增强+顶部射线 */
    { __ZQ_W_TOGGLE,132, 0, 0, 2, 2, "载具"   },  /* 载具绘制 */
    { __ZQ_W_TOGGLE,128, 0, 0, 2, 3, "倒不锁"  },  /* 倒地不锁 */
    /* AIM: 直接推入 nova_aim.c 主开关 (与和平同族 FPS 触控自瞄/压枪) */
    { __ZQ_W_TOGGLE, 12, 1, 0, 0, 0, "自瞄"   },
    { __ZQ_W_TOGGLE, 13, 1, 0, 0, 1, "压枪"   },
    { __ZQ_W_TOGGLE,123, 1, 0, 0, 2, "陀螺仪"  },  /* 陀螺仪辅助微调 */
    { __ZQ_W_TOGGLE,125, 1, 0, 0, 3, "陀自适"  },  /* 陀螺仪自适应 */
    { __ZQ_W_TOGGLE,126, 1, 0, 1, 0, "识枪械" },  /* 自动识别枪械+配件 */
    { __ZQ_W_TOGGLE,127, 1, 0, 1, 1, "软锁"  },  /* 软锁 */
    { __ZQ_W_PLUS,  124, 1, 0, 1, 2, "陀强+"  },
    { __ZQ_W_MINUS, 124, 1, 0, 1, 3, "陀强-"  },
    /* RDR: 共享雷达(__nh_set_enabled)+本机雷达, 世界厘米 -> 雷达像素 */
    { __ZQ_W_TOGGLE,  5, 2, 0, 0, 0, "共享" },
    { __ZQ_W_TOGGLE, 14, 2, 0, 0, 1, "本地" },
    { __ZQ_W_TOGGLE,133, 2, 0, 0, 2, "安全区"  },  /* 安全区预测 */
};

/* ---- 菜单 4: 无畏契约手游 (自研 FPS, 技能投掷物体系) ---- */
static const char *const __zq_tabs_vct[__ZQ_VTABS] = { "透视", "自瞄", "雷达" };
static struct __zq_widget __zq_widgets_vct[] = {
    /* ESP: 角色透视 + 出掩体红增强 + 顶部射线 */
    { __ZQ_W_TOGGLE,  2, 0, 0, 0, 0, "方框"   },
    { __ZQ_W_TOGGLE,  1, 0, 0, 0, 1, "骨架"  },
    { __ZQ_W_TOGGLE,  3, 0, 0, 0, 2, "血量"    },
    { __ZQ_W_TOGGLE,  6, 0, 0, 0, 3, "名字"  },
    { __ZQ_W_TOGGLE,  7, 0, 0, 1, 0, "距离"  },
    { __ZQ_W_TOGGLE, 10, 0, 0, 1, 1, "队伍"  },
    { __ZQ_W_TOGGLE, 11, 0, 0, 1, 2, "准星" },
    { __ZQ_W_TOGGLE,134, 0, 0, 1, 3, "出掩红"  },
    { __ZQ_W_TOGGLE,128, 0, 0, 2, 0, "倒不锁"  },
    /* AIM: 陀螺仪辅助/自适应 + 自动识别枪械/配件 + 软锁 */
    { __ZQ_W_TOGGLE, 12, 1, 0, 0, 0, "自瞄"   },
    { __ZQ_W_TOGGLE, 13, 1, 0, 0, 1, "压枪"   },
    { __ZQ_W_TOGGLE,123, 1, 0, 0, 2, "陀螺仪"  },
    { __ZQ_W_TOGGLE,125, 1, 0, 0, 3, "陀自适"  },
    { __ZQ_W_TOGGLE,126, 1, 0, 1, 0, "识枪械" },
    { __ZQ_W_TOGGLE,127, 1, 0, 1, 1, "软锁"  },
    { __ZQ_W_PLUS,  124, 1, 0, 1, 2, "陀强+"  },
    { __ZQ_W_MINUS, 124, 1, 0, 1, 3, "陀强-"  },
    /* RDR: 雷达 + 安全区(竞技地图预测) */
    { __ZQ_W_TOGGLE, 14, 2, 0, 0, 0, "本地" },
    { __ZQ_W_TOGGLE,133, 2, 0, 0, 1, "安全区"  },
};

/* widget 数按各菜单表长计算 (VCT 骨架为空 -> 0, 渲染全 dim 空格, 符合"待填"). */
#define __ZQ_WIDGET_N_PUBG (sizeof(__zq_widgets_pubg) / sizeof(__zq_widgets_pubg[0]))
#define __ZQ_WIDGET_N_HOK  (sizeof(__zq_widgets_hok)  / sizeof(__zq_widgets_hok[0]))
#define __ZQ_WIDGET_N_DFM  (sizeof(__zq_widgets_dfm)  / sizeof(__zq_widgets_dfm[0]))
#define __ZQ_WIDGET_N_VCT  (sizeof(__zq_widgets_vct)  / sizeof(__zq_widgets_vct[0]))

/* 按游戏 id 取出当前菜单 (1..4; 越界/未识别回落 1=和平). */
static const char *const *__zq_cur_tabs(int gid)
{
    switch (gid) {
    case 2: return __zq_tabs_hok;
    case 3: return __zq_tabs_dfm;
    case 4: return __zq_tabs_vct;
    case 1:
    default: return __zq_tabs_pubg;
    }
}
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
/* 王者荣耀专属（XF Launcher 5.0.101 公益版）纯内核只读状态与绘制参数。  */
/* 全部由菜单 cfg 驱动, 无注入/无hook/无游戏内存写入.                   */
/* __zq_hok_sample/__zq_hok_status 定义在 __zq_font/__zq_draw_text/
 * __zq_num 之后, 此处先给原型.                                        */
/* ------------------------------------------------------------------ */
static void __zq_hok_sample(void);
static void __zq_hok_status(struct iosys_map *map,
                            const struct drm_framebuffer *fb, u32 fourcc);
static void __zq_avtr_paint(struct iosys_map *map,
                            const struct drm_framebuffer *fb, u32 fourcc);
static s32 __zq_hok_radar_r;                  /* cfg 21/22 地图比例 (零点后取默认) */
static s32 __zq_hok_radar_range;
static s32 __zq_hok_fps;                      /* 实测帧率 (只读帧计数) */
static s32 __zq_hok_temp_mc;                  /* 温控读数 (milli-C, 只读) */
static ktime_t __zq_hok_last;                 /* ktime 帧计时 */
static u32  __zq_hok_frames;                  /* 帧计数 */
static u32  __zq_hok_last_temp;               /* 上次读温度 jiffies */

static void __zq_hok_sample(void)
{
    ktime_t now = ktime_get();
    s64 us;
    struct thermal_zone_device *tz;
    int mc = 0;

    /* 帧率: 1 秒窗口内 paint 次数 (纯只读计数, 不调频/不写 sysfs) */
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
    /* 温控: thermal_zone_get_temp 只读, 失败保留上次值 */
    if (time_after((u32)jiffies, __zq_hok_last_temp + HZ)) {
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

    if (__zq_cfg_get(25)) {   /* FPS: 只读帧率显示 */
        __zq_draw_text(map, fb, x, y, (const u8 *)"FPS", 3, fc, 1);
        __zq_num(map, fb, x + 24, y, __zq_hok_fps, fc, 1);
        x += 58;
    }
    if (__zq_cfg_get(26)) {   /* TMP: 只读温控状态 (44°C 档参考) */
        __zq_draw_text(map, fb, x, y, (const u8 *)"T:C", 3, fc, 1);
        __zq_num(map, fb, x + 24, y, __zq_hok_temp_mc / 1000, fc, 1);
        x += 58;
    }
    if (__zq_cfg_get(27)) {   /* SAVE: 离场待机省电状态 (只读生命周期) */
        const char *s = __na_game_alive && __na_game_alive() ? "ACT" : "IDL";
        __zq_draw_text(map, fb, x, y, (const u8 *)s, 3, fc, 1);
    }
}

/* 敌方英雄头像环状态与宏 (C 要求先定义后使用, 绘制/触摸链都在后半段引用).
 * 绘制函数 __zq_avtr_paint_late 定义在全部绘图原语之后, 此处仅留原型. */
#define __ZQ_AVTR_MAX      8
#define __ZQ_AVTR_R        86
#define __ZQ_AVTR_HIT_R    54
#define __ZQ_AVTR_ICON_R   26
static int   __zq_avtr_on;           /* 1 = 头像环激活 */
static int   __zq_avtr_n;            /* 当前环上头像数 */
static int   __zq_avtr_cx, __zq_avtr_cy;
static int   __zq_avtr_slots[__ZQ_AVTR_MAX];   /* 对应 __na_gt() 槽位 */
static int   __zq_avtr_x[__ZQ_AVTR_MAX];       /* 头像中心 fb 坐标 */
static int   __zq_avtr_y[__ZQ_AVTR_MAX];
static int   __zq_avtr_sel = -1;     /* 当前手指选中的环上序号 */
static u32   __zq_moba_skills_mask = 0xf; /* 1/2/3/4 技能自瞄开关位图 (默认全开) */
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
 * 汉字与 ASCII 混排不越格 (cell 78x26, 最多 4 汉字 = 64px). */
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

/* 世界坐标 (cm) -> fb 像素投影, 纯整数 Q16 (与 nova_aim.c __na_w2s 同公式).
 * 返回 1 = 在屏幕内, 0 = 背后/屏幕外. 全整数, 无浮点指令. */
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

/* 灵动岛 (顶部中央胶囊): 视野内真人/人机 + 全图人数汇总.
 * 全部来自 __na_get_island_snap() 只读快照; 未校准的真人/人机保持 unknown,
 * 不伪造数字. 当宽度超出屏幕时整体左移保证不裁切. */
/* 珍贵物资半透明背景 (背景颜色深度 0..100, 纯整数 alpha 混合, 无浮点).
 * 逐像素读回 fb 原像素, 与深灰/黑按深度混合; 深度=0 完全透明不写. */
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

/* 珍贵物资竖列表: 空投枪(AWM/Mk14/Groza/M249/MG3/P90/AMR/M200) +
 * 特殊子弹(.300/.458) + 信号枪/信号弹/召唤信号枪/金叉/空投箱.
 * 数据源 __na_get_loot_snap() 只读快照 (flags bit3), 距离升序, 竖排显示
 * 名称 + 距离(m) + 打开状态. 支持拖动/缩放/背景深度/固定开关. */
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

    ls = __na_get_loot_snap ? __na_get_loot_snap() : NULL;
    if (!ls || ls->n <= 0)
        return;
    for (li = 0; li < ls->n && li < NOVA_LOOT_MAX; li++)
        if (ls->item[li].flags & 8u)
            order[n++] = li;
    /* 距离升序插入排序 (小数组, 无动态分配无浮点) */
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
    is = __na_get_island_snap ? __na_get_island_snap() : NULL;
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
    /* 第 1 行: 视野内 真人/人机 (未知计入真人栏位外单独提示) */
    __zq_cstr(map, fb, cx + 10, cy + 5, "视野", human);
    __zq_num(map, fb, cx + 46, cy + 7, (s32)(is->vis_human + is->unknown), human, 1);
    __zq_cstr(map, fb, cx + 66, cy + 5, "真人", txt);
    __zq_num(map, fb, cx + 102, cy + 7, (s32)is->vis_human, human, 1);
    __zq_cstr(map, fb, cx + 128, cy + 5, "人机", txt);
    __zq_num(map, fb, cx + 164, cy + 7, (s32)is->vis_bot, bot, 1);
    /* 第 2 行: 全图 真人 X 人机 Y | 总人数 */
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

/* 敌人掐投掷物预警: 显示"掐"动作 + 投掷物种类文字 + 引信倒计时.
 * 数据源 __na_get_pin_snap() (纯只读状态快照, 无 hook/注入);
 * 偏移未校准时 n=0, 绝不伪造倒计时. 绘制层级与稀有物资同级靠后. */
static void __zq_pin_warn_paint(struct iosys_map *map,
                                const struct drm_framebuffer *fb, u32 fourcc)
{
    struct nova_pin_snap *ps;
    int pi;
    s32 dist_lim;
    if (!__na_get_pin_snap || !__zq_cfg_get(__NC_PINWARN)) return;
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
        /* 倒计时 = 引信总时长 - 已掐时长; 0 表示未知 */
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
        /* 掐的动作提示框: 闪烁边框 + "掐"字 + 种类文字 + 倒计时 */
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

/* 投掷物预测: 轨迹虚线 + 落点十字 + 范围圈 + 持续时间倒计时.
 * 数据源 __na_get_throw_snap() (真实只读快照或预测模式), 全整数投影. */
static void __zq_throw_paint(struct iosys_map *map,
                             const struct drm_framebuffer *fb, u32 fourcc)
{
    struct nova_throw_snap *ts;
    const u32 *mvp;
    int ti, k;
    u32 sw, sh;
    if (!__na_get_throw_snap) return;
    ts = __na_get_throw_snap();
    if (!ts || !ts->n) return;
    mvp = __na_get_mvp ? __na_get_mvp() : NULL;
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
        /* 轨迹: 每隔一个点连一段虚线, 纯整数, 不写游戏内存 */
        for (k = 1; k < (int)it->ntrail; k += 2) {
            u32 x0, y0, x1, y1;
            if (it->trail[k][0] == 0 && it->trail[k][1] == 0 &&
                __zq_cfg_get(__NC_THSRC))
                continue;   /* 预测模式: trail[].y 恒 0, 跳过投影以省算力 */
            if (__zq_w2s_world(mvp, it->trail[k - 1], sw, sh, &x0, &y0) &&
                __zq_w2s_world(mvp, it->trail[k], sw, sh, &x1, &y1))
                __zq_line(map, fb, x0, y0, x1, y1, col, 1);
        }
        if (__zq_w2s_world(mvp, it->landing, sw, sh, &lx, &ly)) {
            /* 落点十字 + 中心圈 */
            __zq_line(map, fb, lx - 10, ly, lx + 10, ly, col, 1);
            __zq_line(map, fb, lx, ly - 10, lx, ly + 10, col, 1);
            __zq_circle(map, fb, lx, ly, 4, col);
            /* 范围圈: 半径 Q16 米 -> cm -> 透视投影差得到真实像素半径 */
            if (rad_q > 0) {
                int edge[3] = { it->landing[0] + (int)(rad_q / 65536) * 100,
                                it->landing[1], it->landing[2] };
                u32 ex, ey, rpx;
                if (__zq_w2s_world(mvp, edge, sw, sh, &ex, &ey)) {
                    s32 dx = (s32)ex - (s32)lx, dy = (s32)ey - (s32)ly;
                    rpx = (u32)__zq_isqrt((u32)(dx * dx + dy * dy));
                } else {
                    rpx = (u32)(rad_q >> 16) * 3; /* 投影退化: 3px/m 粗略回退 */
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

/* 王者荣耀专属（XF Launcher 5.0.101 公益版）纯内核只读状态与绘制参数。 */
static void __zq_hok_radar_reset(void)
{
    __zq_hok_radar_r = __ZQ_RADAR_R;
    __zq_hok_radar_range = __ZQ_RADAR_RANGE;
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

/* 整数显示: Q16 定点值的小数点前/后一位 (如 700 -> "7.0", 1500 -> "15.0") */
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

/* UTF-8 中文串绘制 (从 C 源码字面量直接取 3 字节码点, 查内嵌 16x16 字库).
 * 只用整数, 无浮点/无 locale; 字库缺字时静默跳过. */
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
/* shared radar (异地共享雷达) -- cfg id=5.                           */
/* 圆盘画在屏幕左下角: 中心=本地玩家(箭头), 每个 peer 的敌人在盘上按    */
/* 相对坐标打点; 红=可见 绿=遮挡(与骨骼一致). 队友用不同亮度区分。     */
/* 坐标: peer.enemy.dx/dy 是「敌人 - 该peer自己」的世界厘米;            */
/* 接收端本地玩家 self 从 __na_get_world_snap() 取; 若本端也有 peer 快照  */
/* 则 peer.self - local_self 把队友整体平移到本端坐标系.               */
/* 全部整数运算 (arm64 GKI -mgeneral-regs-only, 无浮点).                */
/* ------------------------------------------------------------------ */
#define __ZQ_RADAR_R      110     /* 雷达半径 fb 像素 */
#define __ZQ_RADAR_RANGE  12000   /* 雷达覆盖半径, 世界厘米 (120m) */
#define __ZQ_RADAR_MARGIN 24

static void __zq_radar_ring(struct iosys_map *map, const struct drm_framebuffer *fb,
                             u32 cx, u32 cy, u32 r, u32 word)
{
    s32 x, y, d;
    /* 中点圆算法 (整数), 画 4 个象限的圆环像素 */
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

    /* cfg88 共享雷达显示半径 (25..200m), 依此缩放圆盘半径与覆盖米数 */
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
        return;                        /* fb 太小, 不画 */
    ring     = __zq_pixel(0xff808080, fourcc);
    self_dot = __zq_pixel(0xffffffff, fourcc);
    enemy_v  = __zq_pixel(NOVA_COLOR_VISIBLE, fourcc);  /* 可见红 */
    enemy_c  = __zq_pixel(NOVA_COLOR_COVER, fourcc);    /* 遮挡绿 */

    /* 背景+外圈+十字准线 */
    __zq_circle(map, fb, cx, cy, rr, __zq_pixel(0xff101010, fourcc));
    __zq_radar_ring(map, fb, cx, cy, rr, ring);
    __zq_radar_ring(map, fb, cx, cy, rr / 2, __zq_pixel(0xff303030, fourcc));
    __zq_line(map, fb, cx - rr, cy, cx + rr, cy, ring, 1);
    __zq_line(map, fb, cx, cy - rr, cx, cy + rr, ring, 1);

    /* 本地玩家: 中心白点 */
    __zq_circle(map, fb, cx, cy, 3, self_dot);

    /* 王者专属: 战局雷达 (cfg 15) + 实时视野敌人点 (cfg 16) + 可见/遮挡着色
     * (cfg 19) + 防误触锁定 (cfg 20) + 地图比例 (21/22) + 技能状态 (cfg 18).
     * 数据源 __na_get_world_snap() 为 nova_aim.c 只读 access_process_vm 快照,
     * 零写入/零注入/hook. */
    if (__zq_cfg_get(15) && __na_game_id && __na_game_id() == 2) {
        struct nova_world_snap *w;
        s32 r = __zq_hok_radar_r;
        s32 rng = __zq_hok_radar_range;
        /* LOCK (20): 防误触锁定=左下固定; 解锁=右上可移动区 */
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
            w = __na_get_world_snap ? __na_get_world_snap() : NULL;
            if (w && __zq_cfg_get(16)) {
                u32 ei, ne = READ_ONCE(w->n);
                u32 faction_on = __zq_cfg_get(17);
                if (ne > NOVA_WORLD_ENEMY_MAX) ne = NOVA_WORLD_ENEMY_MAX;
                for (ei = 0; ei < ne; ei++) {
                    int ex = READ_ONCE(w->e[ei].dx);
                    int ey = READ_ONCE(w->e[ei].dy);
                    s32 px, py;
                    u32 col;
                    /* FACTION (17): 阵营视角/镜像翻转 (只读坐标变换) */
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
            /* STAT (18): 对方状态只读摘要 — 可见/遮挡敌人数 + 最近敌人 HP,
             * 全部来自 __na_gt() 只读快照, 无技能CD偏移时不伪造 CD 数字。 */
            if (__zq_cfg_get(18)) {
                int nt = 0, ti, nv = 0, nc = 0, hp = 0;
                struct nova_target *tg = __na_gt ? __na_gt(&nt) : NULL;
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

    /* IPv6 直连链接: 画在雷达上方, 玩家肉眼读出手动发给朋友。
     * 朋友用浏览器打开 http://[IPv6]:8080/ 直接连到本手机, 零中转/零进程。 */
    {
        char url[96];
        int ulen = 0;
        if (__nh_get_url)
            ulen = __nh_get_url(url, sizeof(url));
        if (ulen > 0) {
            u32 uc = __zq_pixel(0xff19f0c8, fourcc);
            __zq_draw_text(map, fb, cx - rr,
                           cy - rr - 10, (const u8 *)url, ulen, uc, 1);
        }
    }

    /* 本端 self 世界坐标 (用于把队友平移到本端坐标系) */
    if (__na_get_world_snap) {
        local = __na_get_world_snap();
        if (local) { lsx = READ_ONCE(local->self_x); lsy = READ_ONCE(local->self_y); }
    }

    if (!__nk_get_peers)
        return;                        /* net 驱动未编入: 只画空雷达 */
    n = __nk_get_peers(peers, NOVA_NET_PEER_MAX);
    if (n <= 0)
        return;
    for (i = 0; i < n; i++) {
        const struct nova_net_peer *p = &peers[i];
        int ox = p->self_x - lsx, oy = p->self_y - lsy;  /* 队友相对本端偏移 */
        int ne = (int)READ_ONCE(p->n_enemy);
        if (ne > NOVA_NET_PEER_ENEMY_MAX) ne = NOVA_NET_PEER_ENEMY_MAX;
        for (j = 0; j < ne; j++) {
            /* 敌人在本端坐标系 = peer.self偏移 + 敌人相对peer偏移 */
            int ex = ox + p->enemies[j].dx;
            int ey = oy + p->enemies[j].dy;
            /* 世界厘米 -> 雷达像素: x右为正, y上为正(故屏幕y取负) */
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
/* 配件/子弹逐项单选子页 (VV 物品目录单选池, 39 配件 + 7 子弹).          */
/* 打开 ATT/AMMO 后进入子页, 每个格子一项, 点按独立勾选/取消并记住.       */
/* 全部数据来自 .rodata 静态表 nova_loot_catalog.h, 无动态分配.          */
/* ------------------------------------------------------------------ */
#define __ZQ_SUB_ROWS 6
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
static void __zq_loot_paint_sub(struct iosys_map *map,
                                const struct drm_framebuffer *fb, u32 fourcc)
{
    u32 sub = READ_ONCE(__zq_sub);
    u32 scroll = READ_ONCE(__zq_sub_scroll);
    u32 fill_on  = __zq_pixel(0xff00c000, fourcc);
    u32 fill_off = __zq_pixel(0xff404040, fourcc);
    u32 border   = __zq_pixel(0xffffffff, fourcc);
    u32 bg       = __zq_pixel(0xff000000, fourcc);
    u32 r, c, maxs = __zq_sub_max_scroll(sub);
    const char *title = (sub == __ZQ_SUB_AMMO) ? "子弹单独绘制" : "配件单独绘制";
    /* 2 列 x 6 行: 每格 162px 宽, 可完整显示 8 个汉字中文名 */
    u32 cols = 2, cellw = 162, gap = 4, gridx = __ZQ_PANEL_X + 6;

    if (scroll > maxs) { scroll = maxs; WRITE_ONCE(__zq_sub_scroll, maxs); }
    __zq_box(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
             __ZQ_PANEL_W, __ZQ_PANEL_H, bg, 1);
    __zq_box(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
             __ZQ_PANEL_W, __ZQ_PANEL_H, border, 0);
    __zq_box(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
             __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, __zq_pixel(0xff3040c0, fourcc), 1);
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + 8, __ZQ_PANEL_Y + 5,
                         title, __zq_pixel(0xffffff00, fourcc));
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + __ZQ_PANEL_W - 72,
                         __ZQ_PANEL_Y + 5, "<返回", __zq_pixel(0xffffffff, fourcc));

    for (r = 0; r < __ZQ_SUB_ROWS; r++) {
        for (c = 0; c < cols; c++) {
            u32 idx = (scroll + r) * cols + c;
            u32 cx = gridx + c * (cellw + gap);
            u32 cy = __ZQ_GRID_Y + r * __ZQ_ROW_H;
            const struct nova_loot_entry *e = __zq_sub_entry(sub, idx);
            u32 col = fill_off;
            if (e) {
                if (__zq_sub_selected(sub, idx))
                    col = fill_on;
                __zq_box(map, fb, cx, cy, cellw, __ZQ_ROW_H - 4, col, 1);
                __zq_box(map, fb, cx, cy, cellw, __ZQ_ROW_H - 4, border, 0);
                __zq_draw_menu_label(map, fb, cx + 5, cy + 5,
                                     e->zh ? e->zh : e->tag,
                                     __zq_pixel(0xffffffff, fourcc));
            } else {
                __zq_box(map, fb, cx, cy, cellw, __ZQ_ROW_H - 4,
                         __zq_pixel(0xff181818, fourcc), 1);
            }
        }
    }
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + 6,
                         __ZQ_PANEL_Y + __ZQ_PANEL_H - 14, "第",
                         __zq_pixel(0xff808080, fourcc));
    __zq_num(map, fb, __ZQ_PANEL_X + 26,
             __ZQ_PANEL_Y + __ZQ_PANEL_H - 12, (s32)(scroll + 1),
             __zq_pixel(0xff808080, fourcc), 1);
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + 38,
                         __ZQ_PANEL_Y + __ZQ_PANEL_H - 14, "页 上下滑",
                         __zq_pixel(0xff808080, fourcc));
}
static bool __zq_loot_touch_sub(int x, int y, int dy)
{
    u32 sub = READ_ONCE(__zq_sub);
    u32 scroll = READ_ONCE(__zq_sub_scroll);
    u32 idx, c, r;
    const struct nova_loot_entry *e;

    /* 上滑/下滑翻页 */
    if (dy > 24 || dy < -24) {
        if (dy < 0) {
            u32 mx = __zq_sub_max_scroll(sub);
            WRITE_ONCE(__zq_sub_scroll, scroll < mx ? scroll + 1 : mx);
        } else {
            WRITE_ONCE(__zq_sub_scroll, scroll ? scroll - 1 : 0);
        }
        return true;
    }
    /* 点标题区返回主菜单 */
    if ((u32)y < __ZQ_PANEL_Y + __ZQ_TAB_H &&
        (u32)x >= __ZQ_PANEL_X && (u32)x <= __ZQ_PANEL_X + __ZQ_PANEL_W) {
        WRITE_ONCE(__zq_sub, __ZQ_SUB_GRP(1));
        WRITE_ONCE(__zq_sub_scroll, 0);
        return true;
    }
    if ((u32)y < __ZQ_GRID_Y ||
        (u32)y >= __ZQ_GRID_Y + __ZQ_SUB_ROWS * __ZQ_ROW_H)
        return false;
    if ((u32)x < __ZQ_GRID_X)
        return false;
    c = (u32)(x - __ZQ_GRID_X) / (162 + 4);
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
/* 分组子界面: 点主菜单功能名弹出, 内含完整开关与带数值的拖动滑条.       */
/* ------------------------------------------------------------------ */
static void __zq_slider_val_str(u32 cid, s32 v, char *out, u32 cap)
{
    u32 n = 0;
    int neg = 0;
    u32 av;
    if (v < 0) { neg = 1; av = (u32)(-v); } else av = (u32)v;
    /* Q16 值转小数显示 (初速/仰角/半径) */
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

static void __zq_slider_step(u32 cid, int dir)
{
    s32 v = __zq_cfg_get(cid);
    s32 step = 1;
    if (cid == 141 || cid == 143 || cid == 147) step = 10;
    else if (cid == 103 || cid == 106 || cid == 109 || cid == 112 ||
             cid == 120 || cid == 121 || cid == 122) step = 1000; /* Q16 0.015 */
    v += dir * step;
    if (cid == 59) { if (v < 1) v = 1; if (v > 3) v = 3; }
    else if ((cid >= 50 && cid <= 52) || cid == 61 || cid == 101 ||
             (cid >= 115 && cid <= 118)) { if (v < 0) v = 9; if (v > 9) v = 0; }
    else if (cid == 88) { if (v < 25) v = 25; if (v > 200) v = 200; }
    else if (cid == 103 || cid == 106 || cid == 109 || cid == 112) {
        if (v < 1000) v = 1000; if (v > 3000) v = 3000;
    }
    else if (cid == 107 || cid == 110 || cid == 113) {
        if (v < 1) v = 1; if (v > 120) v = 120;
    }
    else if (cid == 104) { if (v < 6) v = 6; if (v > NOVA_TRAIL_MAX) v = NOVA_TRAIL_MAX; }
    else if (cid == 114) { if (v < 0) v = 0; if (v > 300) v = 300; }
    else if (cid == 120) { if (v < 5000) v = 5000; if (v > 600000) v = 600000; }
    else if (cid == 121) { if (v < 5000) v = 5000; if (v > 800000) v = 800000; }
    else if (cid == 122) { if (v < 0) v = 0; if (v > 100000) v = 100000; }
    else if (cid == 124) { if (v < 0) v = 0; if (v > 100) v = 100; }
    else if (cid == 141) { if (v < 0) v = 0; if (v > 100) v = 100; }
    else if (cid == 143) { if (v < 0) v = 0; if (v > 1000) v = 1000; }
    else if (cid == 147) { if (v < 0) v = 0; if (v > 300) v = 300; }
    else if ((cid >= 64 && cid <= 71) || cid == 48 || cid == 49) {
        if (v < 0) v = 0; if (v > 100) v = 100;
    }
    __zq_cfg_set(cid, v);
    if (cid >= 64 && cid <= 71) __zq_sync_aim_profile();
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

static void __zq_paint_group_sub(struct iosys_map *map,
                                 const struct drm_framebuffer *fb, u32 fourcc)
{
    u32 sub = READ_ONCE(__zq_sub);
    u32 scroll = READ_ONCE(__zq_sub_scroll);
    u32 maxs = __zq_group_rows(sub) > __ZQ_SUB_ROWS ?
               __zq_group_rows(sub) - __ZQ_SUB_ROWS : 0;
    u32 on  = __zq_pixel(0xff00a000, fourcc);
    u32 off = __zq_pixel(0xff303038, fourcc);
    u32 sld = __zq_pixel(0xff3040a0, fourcc);
    u32 bg  = __zq_pixel(0xff000000, fourcc);
    u32 bd  = __zq_pixel(0xffffffff, fourcc);
    u32 r, c, gi = sub - 1;
    const char *title = "功能";
    for (gi = 0; gi < __ZQ_WIDGET_N_PUBG; gi++)
        if (__zq_widgets_pubg[gi].kind == __ZQ_W_GROUP &&
            __zq_widgets_pubg[gi].cfg_id == sub - 1) {
            title = __zq_widgets_pubg[gi].label;
            break;
        }
    if (scroll > maxs) { scroll = maxs; WRITE_ONCE(__zq_sub_scroll, maxs); }
    __zq_box(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
             __ZQ_PANEL_W, __ZQ_PANEL_H, bg, 1);
    __zq_box(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
             __ZQ_PANEL_W, __ZQ_PANEL_H, bd, 0);
    /* 顶栏: 分组中文名 + <返回 */
    __zq_box(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
             __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, __zq_pixel(0xff3040c0, fourcc), 1);
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + 8, __ZQ_PANEL_Y + 5,
                         title, __zq_pixel(0xffffff00, fourcc));
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + __ZQ_PANEL_W - 72,
                         __ZQ_PANEL_Y + 5, "<返回", __zq_pixel(0xffffffff, fourcc));
    for (r = 0; r < __ZQ_SUB_ROWS; r++) {
        for (c = 0; c < __ZQ_COLS; c++) {
            u32 idx = (scroll + r) * __ZQ_COLS + c;
            u32 cx = __ZQ_GRID_X + c * (__ZQ_CELL_W + __ZQ_CELL_GAP);
            u32 cy = __ZQ_GRID_Y + r * __ZQ_ROW_H;
            const struct __zq_widget *w = __zq_group_widget(sub, idx);
            u32 fill = off;
            s32 v = 0;
            if (!w) {
                __zq_box(map, fb, cx, cy, __ZQ_CELL_W, __ZQ_ROW_H - 4,
                         __zq_pixel(0xff181818, fourcc), 1);
                continue;
            }
            v = __zq_cfg_get(w->cfg_id);
            if (w->kind == __ZQ_W_TOGGLE || w->kind == __ZQ_W_SUBATT ||
                w->kind == __ZQ_W_SUBAMMO)
                fill = v ? on : off;
            else if (w->kind == __ZQ_W_SLIDER)
                fill = sld;
            __zq_box(map, fb, cx, cy, __ZQ_CELL_W, __ZQ_ROW_H - 4, fill, 1);
            __zq_box(map, fb, cx, cy, __ZQ_CELL_W, __ZQ_ROW_H - 4, bd, 0);
            if (w->kind == __ZQ_W_SLIDER) {
                char vs[16];
                __zq_slider_val_str(w->cfg_id, v, vs, sizeof(vs));
                __zq_draw_menu_label(map, fb, cx + 3, cy + 1, w->label,
                                     __zq_pixel(0xffffffff, fourcc));
                __zq_cstr(map, fb, cx + 3, cy + 13, vs,
                          __zq_pixel(0xffffff00, fourcc));
            } else {
                __zq_draw_menu_label(map, fb, cx + 4, cy + 5, w->label,
                                     __zq_pixel(0xffffffff, fourcc));
            }
        }
    }
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + 6,
                         __ZQ_PANEL_Y + __ZQ_PANEL_H - 14, "第",
                         __zq_pixel(0xff808080, fourcc));
    __zq_num(map, fb, __ZQ_PANEL_X + 26,
             __ZQ_PANEL_Y + __ZQ_PANEL_H - 12, (s32)(scroll + 1),
             __zq_pixel(0xff808080, fourcc), 1);
    __zq_draw_menu_label(map, fb, __ZQ_PANEL_X + 38,
                         __ZQ_PANEL_Y + __ZQ_PANEL_H - 14, "页 上下滑",
                         __zq_pixel(0xff808080, fourcc));
}

static bool __zq_touch_group_sub(int x, int y, int dy)
{
    u32 sub = READ_ONCE(__zq_sub);
    u32 scroll = READ_ONCE(__zq_sub_scroll);
    u32 idx, r, c, maxs;
    const struct __zq_widget *w;
    /* 顶栏返回 */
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
        (u32)x < __ZQ_GRID_X) return false;
    c = (u32)(x - __ZQ_GRID_X) / (__ZQ_CELL_W + __ZQ_CELL_GAP);
    r = (u32)(y - __ZQ_GRID_Y) / __ZQ_ROW_H;
    if (c >= __ZQ_COLS || r >= __ZQ_SUB_ROWS) return false;
    idx = (scroll + r) * __ZQ_COLS + c;
    w = __zq_group_widget(sub, idx);
    if (!w) return false;
    if (w->kind == __ZQ_W_SLIDER) {
        /* 格子左半减、右半加; 若支持横向拖动以后可接入 */
        int half = (int)((u32)(x - __ZQ_GRID_X) % (__ZQ_CELL_W + __ZQ_CELL_GAP));
        __zq_slider_step(w->cfg_id, half >= __ZQ_CELL_W / 2 ? 1 : -1);
        return true;
    }
    if (w->kind == __ZQ_W_SUBATT || w->kind == __ZQ_W_SUBAMMO) {
        int cid = (int)w->cfg_id;
        int nv = __zq_cfg_get(cid) ? 0 : 1;
        __zq_cfg_set(cid, nv);
        if (nv) {
            if (cid == 41) {
                if (__na_lc_att_set_mode && !__na_lc_att_mode())
                    __na_lc_att_set_mode(1);
                WRITE_ONCE(__zq_sub, __ZQ_SUB_ATT);
            } else {
                if (__na_lc_ammo_set_mode && !__na_lc_ammo_mode())
                    __na_lc_ammo_set_mode(1);
                WRITE_ONCE(__zq_sub, __ZQ_SUB_AMMO);
            }
            WRITE_ONCE(__zq_sub_scroll, 0);
            if (!__zq_cfg_get(40)) __zq_cfg_set(40, 1);
        } else {
            WRITE_ONCE(__zq_sub, __ZQ_SUB_NONE);
            if (cid == 41) {
                if (__na_lc_att_set_mode) __na_lc_att_set_mode(0);
                if (__na_lc_att_select_all) __na_lc_att_select_all();
            } else {
                if (__na_lc_ammo_set_mode) __na_lc_ammo_set_mode(0);
                if (__na_lc_ammo_select_all) __na_lc_ammo_select_all();
            }
        }
        return true;
    }
    /* 普通开关: 复用主菜单同一套副作用 (同步 aim/共享/自定义表/同步参数) */
    {
        int cid = (int)w->cfg_id;
        int nv = __zq_cfg_get(cid) ? 0 : 1;
        __zq_cfg_set(cid, nv);
        if (cid == 5 || cid == 87) {
            __zq_cfg_set(5, nv); __zq_cfg_set(87, nv);
            if (__nh_set_enabled) __nh_set_enabled(nv);
        } else if (cid == 12 && __na_set_aim_en) __na_set_aim_en(nv);
        else if (cid == 13 && __na_set_recoil_en) __na_set_recoil_en(nv);
        else if (cid == 40 && nv) {
            __na_lc_att_select_all(); __na_lc_ammo_select_all();
        } else if (cid == 62 || cid == 63)
            __zq_load_custom((cid == 62) ? 0 : 1);
        else if (cid >= 64 && cid <= 71)
            __zq_sync_aim_profile();
    }
    return true;
}

/* ---- 追加绘制原语: 武器/职业图标位图 + 背敌360°箭头 + 巡查预警条 ---- */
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
/* 以准星为中心, 按 Q16 方向向量画背敌箭头 (带距离数字, 会变色) */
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
            ux = (s32)__na_f2q(__na_ldf(&t->dir_x));
            uy = (s32)__na_f2q(__na_ldf(&t->dir_y));
            ax = cx + __na_mul(rad, ux);
            ay = cy + __na_mul(rad, uy);
            px = ax >> 16; py = ay >> 16;
            col = __zq_pixel(__ncfg_get()->color_back, fourcc);
            __zq_circle(map, fb, px, py, 3, col);
            /* 箭头两翼: 从圆点向内后方张开, 指向外侧 (全无符号像素坐标) */
            tx = -(__na_mul(ux, 8 << 16) >> 16);
            ty = -(__na_mul(uy, 8 << 16) >> 16);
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
static void __zq_paint_fb(struct drm_framebuffer *fb)
{
    struct iosys_map map[4] = {};
    char text[128];
    u32 text_len, fg, bg, border, on, off, btn;
    u32 fourcc;
    int ret, nplanes, i;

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
    bg     = __zq_pixel(0xff000000, fourcc);
    border = __zq_pixel(fg, fourcc);
    on     = __zq_pixel(0xff00c000, fourcc);   /* green = on */
    off    = __zq_pixel(0xff404040, fourcc);   /* gray  = off */
    btn    = __zq_pixel(0xffc00000, fourcc);   /* red   = exit */

    if (READ_ONCE(__zq_menu_open)) {
        /* 子页退出条件: 关掉 ATT/AMMO 总开关自动退回主菜单 */
        if (READ_ONCE(__zq_sub) == __ZQ_SUB_ATT && !__zq_cfg_get(41))
            WRITE_ONCE(__zq_sub, __ZQ_SUB_GRP(1));
        if (READ_ONCE(__zq_sub) == __ZQ_SUB_AMMO && !__zq_cfg_get(42))
            WRITE_ONCE(__zq_sub, __ZQ_SUB_GRP(1));
    }
    if (READ_ONCE(__zq_menu_open)) {
        u32 page = READ_ONCE(__zq_page) % __ZQ_VTABS;
        u32 scroll = READ_ONCE(__zq_scroll);
        u32 tabw, t, c, r, rr;
        /* 当前游戏专属菜单: aim 缺席/未识别回落 1(和平). */
        int gid = __na_game_id ? __na_game_id() : 1;
        const char *const *tabs = __zq_cur_tabs(gid);
        struct __zq_widget *widgets;
        u32 wn;
        widgets = __zq_cur_widgets(gid, &wn);

        /* 配件/子弹勾选页 / 功能分组子页优先于主菜单绘制 (仅和平) */
        if (gid == 1 && READ_ONCE(__zq_sub) != __ZQ_SUB_NONE) {
            if (__ZQ_SUB_IS_GRP(READ_ONCE(__zq_sub)))
                __zq_paint_group_sub(&map[0], fb, fourcc);
            else
                __zq_loot_paint_sub(&map[0], fb, fourcc);
            goto after_menu;
        }

        __zq_box(&map[0], fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                 __ZQ_PANEL_W, __ZQ_PANEL_H, bg, 1);
        __zq_box(&map[0], fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                 __ZQ_PANEL_W, __ZQ_PANEL_H, border, 0);

        /* tab bar: active tab highlighted */
        tabw = (__ZQ_PANEL_W - 12) / __ZQ_VTABS;
        for (t = 0; t < __ZQ_VTABS; t++) {
            u32 tx = __ZQ_PANEL_X + 6 + t * tabw;
            u32 ty = __ZQ_PANEL_Y + 2;
            u32 fill = (t == page) ? __zq_pixel(0xff3040c0, fourcc)
                                   : __zq_pixel(0xff202020, fourcc);
            __zq_box(&map[0], fb, tx, ty, tabw - 4, __ZQ_TAB_H - 2, fill, 1);
            __zq_box(&map[0], fb, tx, ty, tabw - 4, __ZQ_TAB_H - 2, border, 0);
            __zq_draw_menu_label(&map[0], fb, tx + 6, ty + 4,
                                 tabs[t], __zq_pixel(0xffffffff, fourcc));
        }

        /* grid: draw ALL visible cells (occupied bright / empty dim) so
         * reserved slots are visible and the window can be swiped down. */
        for (r = 0; r < __ZQ_VISIBLE_ROWS; r++) {
            rr = scroll + r;
            for (c = 0; c < __ZQ_COLS; c++) {
                u32 cx = __ZQ_GRID_X + c * (__ZQ_CELL_W + __ZQ_CELL_GAP);
                u32 cy = __ZQ_GRID_Y + r * __ZQ_ROW_H;
                int wi = -1, k;
                for (k = 0; k < (int)wn; k++)
                    if (widgets[k].page == page &&
                        widgets[k].row == rr &&
                        widgets[k].col == c) { wi = k; break; }
                if (wi < 0) {
                    __zq_box(&map[0], fb, cx, cy, __ZQ_CELL_W, __ZQ_ROW_H - 4,
                             __zq_pixel(0xff181818, fourcc), 1);
                    __zq_box(&map[0], fb, cx, cy, __ZQ_CELL_W, __ZQ_ROW_H - 4,
                             __zq_pixel(0xff303030, fourcc), 0);
                    continue;
                }
                {
                    const struct __zq_widget *w = &widgets[wi];
                    u32 fill = btn;
                    s32 v = __zq_cfg_get(w->cfg_id);
                    if (w->kind == __ZQ_W_TOGGLE)
                        fill = v ? on : off;
                    else if (w->kind == __ZQ_W_PLUS || w->kind == __ZQ_W_MINUS ||
                             w->kind == __ZQ_W_SLIDER)
                        fill = __zq_pixel(0xff3030a0, fourcc);
                    else if (w->kind == __ZQ_W_GROUP)
                        fill = __zq_pixel(0xff4040a0, fourcc);
                    __zq_box(&map[0], fb, cx, cy, __ZQ_CELL_W, __ZQ_ROW_H - 4, fill, 1);
                    __zq_box(&map[0], fb, cx, cy, __ZQ_CELL_W, __ZQ_ROW_H - 4, border, 0);
                    __zq_draw_menu_label(&map[0], fb, cx + 6, cy + 6,
                                         w->label, __zq_pixel(0xffffffff, fourcc));
                }
            }
        }

        /* scroll position hint at bottom: "ROW n" */
        if (gid == 2)
            __zq_hok_status(&map[0], fb, fourcc);
        __zq_draw_text(&map[0], fb, __ZQ_PANEL_X + 6,
                   __ZQ_PANEL_Y + __ZQ_PANEL_H - 12,
                   (const u8 *)"ROW", 3, __zq_pixel(0xff808080, fourcc), 1);
        __zq_num(&map[0], fb, __ZQ_PANEL_X + 30,
             __ZQ_PANEL_Y + __ZQ_PANEL_H - 12, (s32)(scroll + 1),
             __zq_pixel(0xff808080, fourcc), 1);
    } /* __zq_menu_open */
after_menu:

    /* ---- ESP features: each gated by its OWN cfg id (no duds) ---- */
    {
        int nt = 0;
        struct nova_target *tg = __na_gt ? __na_gt(&nt) : NULL;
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

                /* 掩体变色 (cfg45 + VCOL/CCOL): 可见/遮挡两套颜色 */
                if (__ncfg_get_val && __ncfg_get && __ncfg_get_val(__NC_COVC)) {
                    u32 argb = t->visible ? __ncfg_get()->color_visible
                                          : __ncfg_get()->color_cover;
                    if (__ncfg_get_val(__NC_VCOL) == 9 && t->visible)
                        argb = t->color;
                    bw = __zq_pixel(argb, fourcc);
                }

                /* 出掩体红色颜色增强 (cfg134): 不画骨骼, 红色填充增强 +
                 * 从屏幕顶部中央延伸到敌人头部的红色射线 (横屏以屏幕中心为准). */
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

                /* BOX (id=2) : ##draw_box (VISR 开启且出掩体时让位给红增强框) */
                if (__zq_cfg_get(2) && bwpx >= 4 && bhpx >= 4 &&
                    !(__ncfg_get_val && __ncfg_get_val(__NC_VISR) && t->visible))
                    __zq_box(&map[0], fb, bx - bwpx / 2, top, bwpx, bhpx, bw, 0);

                /* SKELETON (id=1) : ##draw_bone (出掩体时不画骨骼) */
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

                /* WEAPON (id=9) : 手持武器用图片(16x9 剪影)显示, 不显示文字.
                 * 有图标 id 时画图标; 未识别武器不画文字, 保持纯图片语义. */
                if (__zq_cfg_get(9) && t->wimg_id)
                    __zq_wicon(&map[0], fb, bx - 8, by + bhpx / 2 + 12,
                               t->wimg_id, __zq_pixel(0xffffc000, fourcc));

                /* TEAM (id=10) : ##draw_team, small color dot above head */
                if (__zq_cfg_get(10))
                    __zq_circle(&map[0], fb, bx, (by > 6) ? by - 6 : by, 3,
                        (t->team & 1) ? __zq_pixel(0xffff00ff, fourcc)
                                      : __zq_pixel(0xff00ffff, fourcc));

                /* 追加绘制: 头甲 / 超体职业 / 手持武器图片 / 队伍分组 / KD / 淘汰王 */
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
            /* 背敌 360° 箭头 (以准星为中心, 带距离, 变色) */
            if (__ncfg_get_val && __ncfg_get && __ncfg_get_val(__NC_BACK))
                __zq_back_arrows(&map[0], fb, fourcc, tg, nt);
        }
        /* CROSS (id=11) : ##aim_circle, pure draw at screen center */
        if (__zq_cfg_get(11))
            __zq_radar_ring(&map[0], fb, READ_ONCE(__zq_fb_w) / 2,
                        READ_ONCE(__zq_fb_h) / 2, 12,
                        __zq_pixel(0xff00ff00, fourcc));
    }

    /* ---- VV 物资绘制 (cfg40 总开关; cfg41/42 + 逐项位图过滤) ---- */
    if (__na_get_loot_snap && __na_lc_should_draw && __zq_cfg_get(40)) {
        struct nova_loot_snap *ls = __na_get_loot_snap();
        if (ls && ls->n > 0) {
            int li, pass;
            /* 两遍绘制: pass0 普通物资, pass1 珍贵物资.
             * 珍贵物资后画, 层级高于普通物资, 重叠时不被普通物资遮挡. */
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
                /* 珍贵物资独立距离上限 (cfg143, 0=不限); 调试可调 */
                if (it->flags & 8u) {
                    s32 rmax = __zq_cfg_get(__NC_RLIST_DIST);
                    if (rmax > 0 && it->dist_m > rmax) continue;
                }
                /* 盒子最远 100m, 空投无限制; 其余沿用全局 LSTD */
                if (it->category == NOVA_LC_BOX) {
                    if (it->dist_m > 100) continue;
                } else if (it->category != NOVA_LC_AIRDROP &&
                           !(it->flags & 8u) &&
                           __ncfg_get_val(__NC_LSTD) > 0 &&
                           it->dist_m > __ncfg_get_val(__NC_LSTD)) {
                    continue;
                }
                /* 盒子/空投物资远程预览 (cfg129, bit2) */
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
                /* 珍贵物资屏幕位置标注: 名称 + 距离(m) (cfg142, 默认开) */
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
                /* 空投打开状态 / 超体金叉是否已打开 (cfg130/131), 未打开显示 NO */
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

    /* v4 珍贵物资竖列表 (空投枪/特殊弹/信号枪/金叉/空投箱, 安在物资绘制里) */
    if (__zq_cfg_get(__NC_RLIST) && __na_get_loot_snap)
        __zq_rare_list_paint(&map[0], fb, fourcc);

    /* v5 敌人掐投掷物预警: 最后绘制, 层级高于普通/稀有物资, 不被遮挡 */
    __zq_pin_warn_paint(&map[0], fb, fourcc);

    /* 喷子闪镜两个自定义触摸区可视化 (QSV=98 默认开, QSB/QFB 抓取时实时跟随):
     * 青色 = 开镜键区 (QSX/QSY), 橙红色 = 开火键区 (QFX/QFY);
     * 十字准星 + 方框 + 坐标数字, 只画在 fb 上, 不吞触摸。 */
    if (__zq_cfg_get(98) || __zq_cfg_get(91) || __zq_cfg_get(95)) {
        s32 qx = __zq_cfg_get(92), qy = __zq_cfg_get(93);
        s32 fx = __zq_cfg_get(96), fy = __zq_cfg_get(97);
        u32 sc = __zq_pixel(0xff00e5ff, fourcc);   /* 开镜: 青 */
        u32 fc = __zq_pixel(0xffff5020, fourcc);   /* 开火: 橙红 */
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

    /* SHARE radar (id=5 / cfg87) : 异地共享雷达 + IPv6 peer dots */
    if (__zq_cfg_get(5))
        __zq_radar(&map[0], fb, fourcc);

    /* 灵动岛 + 投掷物预测 (仅和平精英 gid=1) */
    {
        int gid = __na_game_id ? __na_game_id() : 1;
        if (gid == 1) {
            if (__ncfg_get_val && __ncfg_get_val(__NC_ISLAND))
                __zq_island_paint(&map[0], fb, fourcc);
            if (__ncfg_get_val && __ncfg_get_val(__NC_THROW))
                __zq_throw_paint(&map[0], fb, fourcc);
        }
    }

    /* v3 绘制: 载具 / 安全区 / 空投与金叉状态 (按各自 cfg 开关, 零偏移不画) */
    if (__ncfg_get_val && __ncfg_get_val(__NC_VEH) && __na_get_vehicle_snap) {
        struct nova_vehicle_snap *vs = __na_get_vehicle_snap();
        if (vs && vs->n > 0) {
            s32 cx = (s32)(fb->width / 2), cy = (s32)(fb->height / 2);
            int vi;
            for (vi = 0; vi < vs->n && vi < NOVA_VEHICLE_MAX; vi++) {
                const struct nova_vehicle_item *v = &vs->item[vi];
                u32 vx = __zq_fbits_to_px(&v->bx), vy = __zq_fbits_to_px(&v->by);
                s32 dd = cx - (s32)vx, ee = cy - (s32)vy;
                u32 near = (s32)(dd * dd + ee * ee) < 360000 ? 1u : 0u; /* 准星600px内放大 */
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
    if (__ncfg_get_val && __ncfg_get_val(__NC_ZONE) && __na_get_zone_snap) {
        struct nova_zone_snap *zs = __na_get_zone_snap();
        if (zs && zs->n > 0) {
            int zi;
            for (zi = 0; zi < zs->n && zi < NOVA_ZONE_MAX; zi++) {
                const struct nova_zone_circle *c = &zs->c[zi];
                u32 col = __zq_pixel(c->phase ? 0xff00a0ff : 0xff2060ff, fourcc);
                /* 相对雷达中心按比例画圈(世界 cm -> 雷达像素, 无偏移校准时 n=0) */
                u32 rpx = (u32)(c->r / 200);
                if (rpx > 4 && rpx < 400)
                    __zq_radar_ring(&map[0], fb, fb->width / 2, fb->height / 2,
                                    rpx, col);
            }
        }
    }
    if (__ncfg_get_val && __na_get_extra_snap) {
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

    /* 巡查预警 (cfg86): 只读启发式, 顶部黄条提示, 零日志 */
    if (__ncfg_get_val && __ncfg_get_val(__NC_PATROL) && __na_patrol_alert)
        __zq_draw_text(&map[0], fb, 16, 8, (const u8 *)"PATROL!", 7,
                       __zq_pixel(0xffff2020, fourcc), 2);

    /* 按下技能弹出的敌方英雄头像环 (滑选精准锁定) */
    if (__zq_avtr_on)
        __zq_avtr_paint(&map[0], fb, fourcc);

done:
    drm_gem_fb_end_cpu_access(fb, DMA_BIDIRECTIONAL);
    drm_gem_fb_vunmap(fb, map);
}

/* 敌方英雄头像环绘制: 圆环 + 头像剪影 + 名字首字符 + HP 条, 选中高亮.
 * 位于全部绘图原语之后, 全部来自 __na_gt() 只读快照的纯整数绘制,
 * 零 hook/零写游戏内存. */
static void __zq_avtr_paint_late(struct iosys_map *map,
                                 const struct drm_framebuffer *fb, u32 fourcc)
{
    struct nova_target *tg;
    int i;
    u32 ring = __zq_pixel(0xff40a0ff, fourcc);
    u32 sel  = __zq_pixel(0xffffff20, fourcc);
    u32 head = __zq_pixel(0xffe8e8e8, fourcc);
    u32 body = __zq_pixel(0xff909090, fourcc);

    if (!__zq_avtr_on || !__na_gt)
        return;
    tg = __na_gt(NULL);
    if (!tg)
        return;
    /* 中心细环表示技能原点 */
    __zq_radar_ring(map, fb, __zq_avtr_cx, __zq_avtr_cy, 18, ring);
    for (i = 0; i < __zq_avtr_n; i++) {
        int slot = __zq_avtr_slots[i];
        int ax = __zq_avtr_x[i], ay = __zq_avtr_y[i];
        u32 col = (i == __zq_avtr_sel) ? sel : ring;
        const struct nova_target *t = &tg[slot];

        /* 头像外圈 + 选中加亮内圈 */
        __zq_circle(map, fb, ax, ay, __ZQ_AVTR_ICON_R, col);
        __zq_circle(map, fb, ax, ay, __ZQ_AVTR_ICON_R - 2,
                    __zq_pixel(0xff181818, fourcc));
        /* 英雄剪影: 头 + 肩 (纯几何, 无需真机头像资源) */
        __zq_circle(map, fb, ax, ay - 7, 6, head);
        __zq_box(map, fb, ax - 12, ay + 2, 24, 10, body, 1);
        /* 敌方名字首字符 (若有) */
        if (t->name[0])
            __zq_draw_text(map, fb, ax - 3, ay + 13,
                           (const u8 *)&t->name[0], 1, col, 1);
        /* 血条 */
        if (t->hp > 0) {
            u32 full = 36, hpfill = (t->hp >= 100) ? full : (full * (u32)t->hp) / 100;
            __zq_box(map, fb, ax - 18, ay + __ZQ_AVTR_ICON_R + 3,
                     full, 3, __zq_pixel(0xff404040, fourcc), 1);
            __zq_box(map, fb, ax - 18, ay + __ZQ_AVTR_ICON_R + 3,
                     hpfill, 3, __zq_pixel(0xff00c000, fourcc), 1);
        }
        /* 指向目标真实位置的细线 */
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
static int __zq_match_drm(struct device *dev, void *data)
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
    /* game lifecycle：游戏进程是唯一功能总开关（爸爸定）。
     * 开游戏→自动连接(__zq_rearm)；关游戏→自动退出(__zq_do_exit)。
     * 上/下键只控制菜单显隐，不碰功能开关。 */
    alive = __na_game_alive ? __na_game_alive() : 0;
    if (alive) {
        if (test_bit(0, &__zq_exited) || !READ_ONCE(__zq_en))
            __zq_rearm();                       /* 开游戏: 自动连接 */
    } else if (!test_bit(0, &__zq_exited) && READ_ONCE(__zq_en)) {
        __zq_do_exit();                         /* 关游戏: 自动退出 */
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
    /* 无条件调度：即使游戏未开(en=0)也要低功耗探测游戏何时启动 */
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

/* 游戏开→自动连接：清掉退出锁 + 打开 HUD。由 workqueue(进程上下文)调用；
 * 只用 clear_bit/WRITE_ONCE 原子原语。按键不再控制功能开关。 */
static void __zq_rearm(void)
{
    clear_bit(0, &__zq_exited);
    WRITE_ONCE(__zq_gesture_locked, 0);
    WRITE_ONCE(__zq_en, 1);
    /* game restart: re-push panel switch states into the producers so the
     * UI stays the single source of truth (aim driver clears on game death). */
    if (__na_set_aim_en)
        __na_set_aim_en(__zq_cfg_get(12) ? 1 : 0);
    if (__na_set_recoil_en)
        __na_set_recoil_en(__zq_cfg_get(13) ? 1 : 0);
    if (__nh_set_enabled)
        __nh_set_enabled(__zq_cfg_get(5) ? 1 : 0);
}

/* ------------------------------------------------------------------ */
/* touch tracking + coordinate mapping                                 */
/* ------------------------------------------------------------------ */
#define __ZQ_SLOTS 10
static int __zq_tx[__ZQ_SLOTS], __zq_ty[__ZQ_SLOTS];
static int __zq_slot;
static unsigned long __zq_touch_active;   /* bit0 = a finger is down */

/* 珍贵物资竖列表的拖拽/缩放编辑态 (仅未固定时生效, 固定后完全透传游戏):
 * 0=空闲 1=拖动整体 2=右下角拖大小. __zq_rl_* 与 cfg137..140 同步. */
#define __ZQ_RL_MIN_W  240
#define __ZQ_RL_MIN_H  160
#define __ZQ_RL_EDGE   48
static int __zq_rl_drag;
static int __zq_rl_ox, __zq_rl_oy;
static int __zq_rl_x, __zq_rl_y;
static int __zq_rl_w, __zq_rl_h;

static void __zq_rl_geom(struct iosys_map *map, const struct drm_framebuffer *fb)
{
    u32 w = fb->width, h = fb->height;
    int x = __zq_cfg_get(__NC_RLIST_X);
    int y = __zq_cfg_get(__NC_RLIST_Y);
    int lw = __zq_cfg_get(__NC_RLIST_W);
    int lh = __zq_cfg_get(__NC_RLIST_H);
    (void)map;
    if (lw < __ZQ_RL_MIN_W) lw = (int)(w * 38 / 100);   /* 默认右侧 38% 宽 */
    if (lw < __ZQ_RL_MIN_W) lw = __ZQ_RL_MIN_W;
    if (lw > (int)w - 16) lw = (int)w - 16;
    if (lh < __ZQ_RL_MIN_H) lh = (int)(h * 22 / 100);   /* 默认顶部下方 22% 高 */
    if (lh < __ZQ_RL_MIN_H) lh = __ZQ_RL_MIN_H;
    if (lh > (int)h - 60) lh = (int)h - 60;
    if (x <= 0) x = (int)w - lw - 12;                   /* 默认靠右 */
    if (x < 4) x = 4;
    if (x + lw > (int)w - 4) x = (int)w - lw - 4;
    if (y <= 0) y = 60;                                 /* 默认灵动岛下方 */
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
    /* 无 fb 上下文时按当前屏幕尺寸推算默认几何 */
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
        __zq_rl_drag = 2;                    /* 右下角 -> 缩放 */
    } else if (x >= __zq_rl_x && x <= mx &&
               y >= __zq_rl_y && y <= my) {
        __zq_rl_drag = 1;                    /* 框内 -> 拖动 */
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
/* MOBA 落点吸附手势状态 (爸爸定义: 按下技能→虚拟触摸按下并拖向敌人,
 * 松手→抬起虚拟触点释放技能). 按住期间 60Hz 实时跟随预判落点. */
static int __zq_moba_gesture;        /* 1 = 当前技能按住态已接管 */
static int __zq_moba_sx, __zq_moba_sy, __zq_moba_ex, __zq_moba_ey;
static int __zq_moba_skill;          /* 当前按下的是 1/2/3/4 哪个技能槽 (0..3) */

/* 按下技能时弹出敌方英雄头像环, 手指滑到哪颗头像就精准锁谁.
 * 状态与宏见文件前部, 此处仅实现布局/命中/滑选逻辑. */
/* 敌人屏幕坐标 (Q16 px -> fb px), __na_gt() 冻结快照只读 */
static int __zq_tgt_px(const struct nova_target *t, int is_y)
{
    return __zq_fbits_to_px(is_y ? &t->by : &t->bx);
}
/* 按按下点算头像环布局 (atomic 可用, 无 sleep) */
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
    if (!__zq_cfg_get(35) || !__na_gt)
        return;
    tg = __na_gt(&cnt);
    if (!tg || cnt <= 0)
        return;
    __zq_avtr_cx = sx;
    __zq_avtr_cy = sy;
    /* 先数可见敌人, 再按可见数均匀排布 (避免 idx 大留空位) */
    for (i = 0; i < cnt && n < __ZQ_AVTR_MAX; i++)
        if (tg[i].visible) n++;
    if (!n)
        return;
    {
        static const s16 cs[16][2] = {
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
/* 手指滑动命中头像环: 返回命中的 __na_gt() 槽位, -1 = 未命中 */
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
/* 滑动中实时判定: 滑到头像 → 立即精准锁该敌人, 虚拟触点零延迟跟进 */
static void __zq_avtr_move(int raw_x, int raw_y)
{
    struct nova_target *tg;
    int x = raw_x, y = raw_y, slot;

    if (!__zq_avtr_on || !__na_gt)
        return;
    __zq_map_touch(&x, &y);
    slot = __zq_avtr_hit(x, y);
    if (slot < 0 || !__ni_moba_select)
        return;
    tg = __na_gt(NULL);
    if (!tg || !tg[slot].visible)
        return;
    __zq_moba_gesture = 1;         /* 已锁定 → 松手仍走虚拟触点释放 */
    __ni_moba_select(slot, __zq_tgt_px(&tg[slot], 0),
                     __zq_tgt_px(&tg[slot], 1));
}

/* ---- 喷子开火自动闪镜 (两个可拖自定义触摸区: 开镜键 + 开火键) ----
 * 校准: QSB=91 拖到开镜键 → 定格到 QSX/QSY(92/93);
 *       QFB=95 拖到开火键 → 定格到 QFX/QFY(96/97). 自动保存。
 * 触发: 手持喷子 (__na_is_shotgun 只读判定) + QSC=90 开 + 两个坐标均已校准,
 *      真手指按下落在自定义开火区内 (48px 半径) → 虚拟触点短点开镜键 QSD ms
 *      → 闪镜效果. 手指离开开火区立即恢复腰射, 不猜开火区域/不扫描枪口火焰.
 * 全程原子 filter 上下文无 sleep, 实际按下/抬起由 nova_inject.c 工作队列执行. */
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
    if (__zq_cfg_get(91)) __zq_cfg_set(91, 0);   /* 定格开镜键坐标 */
    if (__zq_cfg_get(95)) __zq_cfg_set(95, 0);   /* 定格开火键坐标 */
}
static void __zq_qs_on_fire(int x, int y)
{
    s32 qx, qy, fx, fy, hold, dx, dy;

    if (!__zq_cfg_get(90) || __zq_cfg_get(91) || __zq_cfg_get(95))
        return;
    if (!__na_is_shotgun || !__na_is_shotgun())
        return;
    if (!__ni_qscope_tap)
        return;
    qx = __zq_cfg_get(92); qy = __zq_cfg_get(93);
    fx = __zq_cfg_get(96); fy = __zq_cfg_get(97);
    if (qx <= 0 || qy <= 0 || fx <= 0 || fy <= 0)
        return;
    /* 精确命中自定义开火区 (48px 半径) 才算开火 */
    dx = x - fx; if (dx < 0) dx = -dx;
    dy = y - fy; if (dy < 0) dy = -dy;
    if (dx > 48 || dy > 48)
        return;
    hold = __zq_cfg_get(94);
    if (hold < 20) hold = 20;
    if (hold > 200) hold = 200;
    __ni_qscope_tap(qx, qy, hold);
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
    if (__zq_rl_begin(x, y))         /* 珍贵物资列表: 拖动/缩放 (未固定时) */
        return;
    __zq_qs_on_fire(x, y);           /* 喷子开火 -> 虚拟点一下开镜键 (闪镜) */

    /* MAIM: 按下技能键即零延迟吸附到最近可见预判敌人坐标, 按住期间实时跟随,
     * 松手释放. 菜单展开时落在面板内的手势一律直通 (不抢菜单操作).
     * 该技能独立开关关闭时直通, 不吸附不吞手势. */
    __zq_moba_gesture = 0;
    __zq_moba_skill = -1;
    __zq_avtr_clear();
    if (__na_moba_enabled && __na_moba_enabled() &&
        __na_moba_snap && __ni_moba_press && __na_moba_skill_allowed) {
        int ex = x, ey = y, s;
        int in_menu = READ_ONCE(__zq_menu_open) &&
                      (u32)x >= __ZQ_PANEL_X &&
                      (u32)x <  __ZQ_PANEL_X + __ZQ_PANEL_W &&
                      (u32)y >= __ZQ_PANEL_Y &&
                      (u32)y <  __ZQ_PANEL_Y + __ZQ_PANEL_H;
        if (in_menu)
            return;
        /* 仅底部技能栏 (约下 38% 屏幕) 识别 1/2/3/4 技能槽, 按 x 均分四份 */
        s = -1;
        if (__zq_fb_h && (u32)y >= __zq_fb_h * 62 / 100 && __zq_fb_w) {
            int q = (int)(((s64)x * 4) / __zq_fb_w);
            if (q >= 0 && q <= 3)
                s = q;
        }
        __zq_moba_skill = s;
        if (s >= 0 && !__na_moba_skill_allowed(s))
            return;                    /* 该技能关了 → 完全直通, 无自瞄 */
        if (__na_moba_snap(&ex, &ey)) {
            __zq_moba_sx = x; __zq_moba_sy = y;
            __zq_moba_ex = ex; __zq_moba_ey = ey;
            __zq_moba_gesture = 1;
            __ni_moba_press(x, y, ex, ey);  /* 按下技能键, 零延迟跳到预判点 */
            __zq_avtr_build(x, y);          /* 弹出敌方英雄头像环 */
        }
    }
}

/* resolve a tapped (x,y) on current page -> widget index into `widgets`;
 * -1 = empty reserved cell, -2 = outside grid (maybe tab bar). */
static int __zq_hit_at(int x, int y, u32 page, u32 scroll,
                       struct __zq_widget *widgets, u32 wn)
{
    u32 c, r;
    if ((u32)y >= __ZQ_GRID_Y &&
        (u32)y < __ZQ_GRID_Y + __ZQ_VISIBLE_ROWS * __ZQ_ROW_H) {
        c = (u32)(x - __ZQ_GRID_X) / (__ZQ_CELL_W + __ZQ_CELL_GAP);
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
    gid = __na_game_id ? __na_game_id() : 1;
    widgets = __zq_cur_widgets(gid, &wn);

    if (!test_and_clear_bit(0, &__zq_touch_active))
        return false;
    if (!READ_ONCE(__zq_en) || READ_ONCE(__zq_gesture_locked))
        return false;
    /* 菜单隐藏时整屏触摸直通游戏，绝不吞 (爸爸铁律)。 */
    if (!READ_ONCE(__zq_menu_open))
        return false;

    __zq_map_touch(&x, &y);
    {
        int have_dn = READ_ONCE(__zq_dn_valid);
        WRITE_ONCE(__zq_dn_valid, 0);   /* consume gesture origin */
        dx = have_dn ? x - __zq_dn_x : 0;
        dy = have_dn ? y - __zq_dn_y : 0;
    }

    /* 子界面优先接管触摸: 分组子界面 vs 配件/子弹逐项勾选页 */
    if (gid == 1 && READ_ONCE(__zq_sub) != __ZQ_SUB_NONE) {
        if (__ZQ_SUB_IS_GRP(READ_ONCE(__zq_sub)))
            return __zq_touch_group_sub(x, y, dy);
        return __zq_loot_touch_sub(x, y, dy);
    }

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

    /* tap on tab bar -> switch page */
    if ((u32)y >= __ZQ_PANEL_Y + 2 &&
        (u32)y <  __ZQ_PANEL_Y + __ZQ_TAB_H &&
        (u32)x >= __ZQ_PANEL_X + 6 &&
        (u32)x <  __ZQ_PANEL_X + 6 +
                  ((__ZQ_PANEL_W - 12) / __ZQ_VTABS) * __ZQ_VTABS) {
        u32 tabw = (__ZQ_PANEL_W - 12) / __ZQ_VTABS;
        u32 t = (u32)(x - (__ZQ_PANEL_X + 6)) / tabw;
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
            /* SHARE(cfg5/87) 同步: 共享雷达 IPv6 peer + 持久化 */
            __zq_cfg_set(5, nv);
            __zq_cfg_set(87, nv);
            if (__nh_set_enabled) __nh_set_enabled(nv);
        }
        else if (cid == 30 && __na_set_moba_aim) {
            __na_set_moba_aim(nv);           /* MAIM -> MOBA 落点吸附自瞄 */
            if (!nv) __zq_avtr_clear();
        } else if (cid >= 31 && cid <= 34 && __na_set_moba_skills) {
            /* 1/2/3/4 技能独立开关 -> 同步 mask 到 aim.c */
            u32 mask = READ_ONCE(__zq_moba_skills_mask);
            if (nv) mask |=  (1u << (cid - 31));
            else    mask &= ~(1u << (cid - 31));
            WRITE_ONCE(__zq_moba_skills_mask, mask);
            __na_set_moba_skills(mask);
        }
        else if (cid == 12 && __na_set_aim_en)
            __na_set_aim_en(nv);             /* FPS AIM -> aim.c real switch */
        else if (cid == 13 && __na_set_recoil_en)
            __na_set_recoil_en(nv);          /* FPS REC -> aim.c real switch */
        else if (cid == 23)
            WRITE_ONCE(__zq_swallow_en, nv); /* PEN -> 触控穿透状态位 */
        else if (cid == 24)
            WRITE_ONCE(__zq_vkey_en, nv);    /* VKEY = 音量键呼出/隐藏菜单使能 */
        else if (cid == 28) {                /* HOME -> 重置雷达位置/比例 */
            __zq_hok_radar_reset();
            __zq_cfg_set(20, 0);
        }
        else if (cid == 40 && nv) {          /* LOOT -> 物资总开关 */
            __na_lc_att_select_all();
            __na_lc_ammo_select_all();
        }
        /* cfg62/63: 从 /data/local/tmp/nova_cfg.txt 加载自定义物资/类名锁列表 */
        else if (cid == 62 || cid == 63)
            __zq_load_custom((cid == 62) ? 0 : 1);
        /* cfg64..71: 腰射/开镜自定义参数 -> 映射到 nova_aim_profile Q16 */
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
            s32 v = __zq_cfg_get(widgets[idx].cfg_id);  /* 颜色 0..9 */
            if (v > 9) __zq_cfg_set(widgets[idx].cfg_id, 0);
        }
        if (widgets[idx].cfg_id == 101 ||
            (widgets[idx].cfg_id >= 115 && widgets[idx].cfg_id <= 118)) {
            s32 v = __zq_cfg_get(widgets[idx].cfg_id);  /* 灵动岛/投掷物配色 0..9 */
            if (v > 9) __zq_cfg_set(widgets[idx].cfg_id, 0);
        }
        if (widgets[idx].cfg_id == 61) {          /* LCOL 0..9 (9=物品原色) */
            s32 v = __zq_cfg_get(61);
            if (v > 9) __zq_cfg_set(61, 0);
        }
        if (widgets[idx].cfg_id == 88) {          /* 共享雷达半径 25..200m */
            s32 v = __zq_cfg_get(88);
            if (v > 200) __zq_cfg_set(88, 200);
        }
        if (widgets[idx].cfg_id == 103 || widgets[idx].cfg_id == 106 ||
            widgets[idx].cfg_id == 109 || widgets[idx].cfg_id == 112) {
            s32 v = __zq_cfg_get(widgets[idx].cfg_id);  /* 半径 Q16 米 1..30m */
            if (v > 3000) __zq_cfg_set(widgets[idx].cfg_id, 3000);
        }
        if (widgets[idx].cfg_id == 107 || widgets[idx].cfg_id == 110 ||
            widgets[idx].cfg_id == 113) {
            s32 v = __zq_cfg_get(widgets[idx].cfg_id);  /* 持续秒数 1..120 */
            if (v > 120) __zq_cfg_set(widgets[idx].cfg_id, 120);
        }
        if (widgets[idx].cfg_id == 104) {          /* 轨迹采样点 6..32 */
            s32 v = __zq_cfg_get(104);
            if (v > NOVA_TRAIL_MAX) __zq_cfg_set(104, NOVA_TRAIL_MAX);
        }
        if (widgets[idx].cfg_id == 114) {          /* 投掷物显示距离 0..300m */
            s32 v = __zq_cfg_get(114);
            if (v > 300) __zq_cfg_set(114, 300);
        }
        if (widgets[idx].cfg_id == 120) {          /* 预测初速 Q16 m/s 5..60 */
            s32 v = __zq_cfg_get(120);
            if (v > 600000) __zq_cfg_set(120, 600000);
        }
        if (widgets[idx].cfg_id == 121) {          /* 预测仰角 Q16 度 5..80 */
            s32 v = __zq_cfg_get(121);
            if (v > 800000) __zq_cfg_set(121, 800000);
        }
        if (widgets[idx].cfg_id == 122) {          /* 预测飞行时长 Q16 秒 0.5..10 */
            s32 v = __zq_cfg_get(122);
            if (v > 100000) __zq_cfg_set(122, 100000);
        }
        if (widgets[idx].cfg_id == 141) {   /* RLBG 背景深度 0..100 (每次+10) */
            s32 v = __zq_cfg_get(141);
            v = (v / 10 + 1) * 10;
            if (v > 100) v = 0;
            __zq_cfg_set(141, v);
        }
        if (widgets[idx].cfg_id == 143) {   /* RLIST_DIST 0..1000m, 每次+10, 0=不限 */
            s32 v = __zq_cfg_get(143);
            v += 10;
            if (v > 1000) v = 0;
            __zq_cfg_set(143, v);
        }
        if (widgets[idx].cfg_id == 147) {   /* 掐雷预警距离 0..300m, 每次+10, 0=不限 */
            s32 v = __zq_cfg_get(147);
            v += 10;
            if (v > 300) v = 0;
            __zq_cfg_set(147, v);
        }
        if (widgets[idx].cfg_id >= 64 && widgets[idx].cfg_id <= 71)
            __zq_sync_aim_profile();
        if (widgets[idx].cfg_id == 21) {     /* SCL+ 地图比例放大 */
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
        if (widgets[idx].cfg_id == 141) {   /* RLBG 背景深度 100..0 (每次-10) */
            s32 v = __zq_cfg_get(141);
            v = ((v + 9) / 10 - 1) * 10;
            if (v < 0) v = 100;
            __zq_cfg_set(141, v);
        }
        if (widgets[idx].cfg_id == 143) {   /* RLIST_DIST 1000..0, 每次-10, 0=不限 */
            s32 v = __zq_cfg_get(143);
            v -= 10;
            if (v < 0) v = 1000;
            __zq_cfg_set(143, v);
        }
        if (widgets[idx].cfg_id == 147) {   /* 掐雷预警距离 300..0, 每次-10, 0=不限 */
            s32 v = __zq_cfg_get(147);
            v -= 10;
            if (v < 0) v = 300;
            __zq_cfg_set(147, v);
        }
        if (widgets[idx].cfg_id >= 64 && widgets[idx].cfg_id <= 71)
            __zq_sync_aim_profile();
        if (widgets[idx].cfg_id == 22) {     /* SCL- 地图比例缩小 */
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
static u32 __zq_swallow_en = 0;              /* default PASS; enable after 实测 */
static u32 __zq_vkey_en = 1;                 /* VKEY 开关: 音量键呼出/隐藏菜单 */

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
                return true;            /* 列表拖动/缩放手势吞掉, 不误触游戏 */
            if (__zq_cfg_get(91) || __zq_cfg_get(95)) {
                __zq_qs_cal_done();
                return true;            /* 校准手势吞掉, 不误触游戏 */
            }
            if (__zq_moba_gesture) {
                __zq_moba_gesture = 0;
                __zq_avtr_clear();
                if (__ni_moba_release)
                    __ni_moba_release();    /* 松手 → 抬起虚拟触点 → 技能释放 */
                return true;                /* 吞掉原始手势, 游戏只见到一次施法 */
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
                return false;
            }
            {   /* value == 0 -> touch up */
                bool hit;
                if (__zq_rl_end())
                    return true;
                if (__zq_cfg_get(91) || __zq_cfg_get(95)) {
                    __zq_qs_cal_done();
                    return true;
                }
                if (__zq_moba_gesture) {
                    __zq_moba_gesture = 0;
                    __zq_avtr_clear();
                    if (__ni_moba_release)
                        __ni_moba_release(); /* 松手 → 抬起虚拟触点 → 技能释放 */
                    return true;
                }
                hit = __zq_on_touch_up();
                return (__zq_swallow_en && hit);
            }
        }

        /* 音量键对（纯按键交互，无悬浮球，无手动退出）：
         * 上键=呼出功能菜单，下键=隐藏功能菜单。功能开关由游戏进程
         * 生命周期决定（开游戏自动连接/关游戏自动退出），按键只管菜单。
         * 系统音量照常透传。 */
        if (code == KEY_VOLUMEUP) {
            if (value == 1 && READ_ONCE(__zq_vkey_en))
                WRITE_ONCE(__zq_menu_open, 1);      /* 呼出功能菜单 */
            return false;
        } else if (code == KEY_VOLUMEDOWN) {
            if (value == 1 && READ_ONCE(__zq_vkey_en))
                WRITE_ONCE(__zq_menu_open, 0);      /* 隐藏功能菜单 */
            return false;
        }

        if (READ_ONCE(__zq_gesture_locked))
            return false;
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
