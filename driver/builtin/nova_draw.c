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
#endif

/* CJK font header is generated into driver/builtin and copied by the inject
 * step; include unconditionally (guarded inside the header). */
#include "nova_cjk_font.h"

/* weak: link succeeds even when nova_aim.c / nova_net.c are not built in. */
extern struct nova_target *__na_gt(int *out_count)
    __attribute__((weak));
extern struct nova_world_snap *__na_get_world_snap(void)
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
static void __zq_draw_text(struct iosys_map *map, const struct drm_framebuffer *fb,
                           u32 x, u32 y, const u8 *s, u32 n, u32 word, u32 scale);
static void __zq_num(struct iosys_map *map, const struct drm_framebuffer *fb,
                     u32 x, u32 y, s32 num, u32 word, u32 scale);
static void __zq_do_exit(void);
static void __zq_rearm(void);

/* 配件/子弹逐项单选子页: 子页用独立状态位, 不占用 __zq_page tab 槽 */
#define __ZQ_SUB_NONE  0
#define __ZQ_SUB_ATT   1     /* 配件逐项单选 (39 项) */
#define __ZQ_SUB_AMMO  2     /* 子弹逐项单选 (7 项) */
static u32 __zq_sub;
static u32 __zq_sub_scroll;
static void __zq_loot_paint_sub(struct iosys_map *map,
                                const struct drm_framebuffer *fb, u32 fourcc);
static bool __zq_loot_touch_sub(int x, int y, int dy);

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
#define __ZQ_PANEL_W    360
#define __ZQ_PANEL_H    244

#define __ZQ_TAB_H      22
#define __ZQ_VTABS      3
/* total rows per page (filled rows + EMPTY RESERVED rows, swipe to see) */
static const u8 __zq_page_rows[__ZQ_VTABS] = { 12, 8, 13 };
static u32 __zq_page;                 /* current tab index */
static u32 __zq_scroll;               /* row offset of visible window */

#define __ZQ_VISIBLE_ROWS 6
#define __ZQ_COLS         4
#define __ZQ_CELL_W       84
#define __ZQ_CELL_GAP     4
#define __ZQ_ROW_H        34
#define __ZQ_GRID_X       (__ZQ_PANEL_X + 6)
#define __ZQ_GRID_Y       (__ZQ_PANEL_Y + __ZQ_TAB_H + 8)

enum __ZQ_WIDGET_KIND {
    __ZQ_W_TOGGLE = 0,   /* tap -> value = !value */
    __ZQ_W_PLUS,         /* tap -> value++ */
    __ZQ_W_MINUS,        /* tap -> value-- */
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
    u32 cfg_id;          /* config entry; every id here has a real consumer */
    u8  page;            /* which tab */
    u8  row;             /* absolute grid row (scrollable) */
    u8  col;             /* grid column */
    char label[8];       /* short ASCII label drawn on the cell */
};

/* ---- 菜单 1: 和平精英 (UE4) —— 全功能菜单 (VV 移植 + 追加项) ----
 * page 0 ESP (12行x4): 骨骼/方框/血条/准星 + 身份/头甲/职业/武器图/队伍/KD/淘汰王/巡查
 *                       + 掩体变色/漏打/背敌箭头 + 物资/空投/盒子/金叉/信号枪/自定义
 * page 1 AIM (8行x4) : 自瞄/压枪/开镜判定 + 腰射&开镜独立参数 + 狙弩/喷子/龙息弹/类名锁
 * page 2 RDR (12行x4): 共享雷达/本地雷达/半径/数据源 + 自动保存/自动初始化
 * 所有数值由 nova_cfg.c 统一持久化 (自动保存/自动读取/自动初始化). */
static const char *const __zq_tabs_pubg[__ZQ_VTABS] = { "ESP", "AIM", "RDR" };
static struct __zq_widget __zq_widgets_pubg[] = {
    /* ESP row0 */
    { __ZQ_W_TOGGLE, 1,  0, 0, 0, "BONE"  },
    { __ZQ_W_TOGGLE, 2,  0, 0, 1, "BOX"   },
    { __ZQ_W_TOGGLE, 3,  0, 0, 2, "HP"    },
    { __ZQ_W_TOGGLE, 11, 0, 0, 3, "CROSS" },
    /* ESP row1 */
    { __ZQ_W_TOGGLE, 6,  0, 1, 0, "NAME"  },
    { __ZQ_W_TOGGLE, 7,  0, 1, 1, "DIST"  },
    { __ZQ_W_TOGGLE, 8,  0, 1, 2, "ARMOR" },
    { __ZQ_W_TOGGLE, 9,  0, 1, 3, "WPN"   },
    /* ESP row2: 掩体 + 背敌 */
    { __ZQ_W_TOGGLE, 10, 0, 2, 0, "TEAM"  },
    { __ZQ_W_TOGGLE, 45, 0, 2, 1, "COVC"  },
    { __ZQ_W_TOGGLE, 46, 0, 2, 2, "COVH"  },
    { __ZQ_W_TOGGLE, 47, 0, 2, 3, "BACK"  },
    /* ESP row3: 头甲/超体职业/武器图/队伍分组 */
    { __ZQ_W_TOGGLE, 79, 0, 3, 0, "HHEAD" },
    { __ZQ_W_TOGGLE, 80, 0, 3, 1, "HVEST" },
    { __ZQ_W_TOGGLE, 81, 0, 3, 2, "PROF"  },
    { __ZQ_W_TOGGLE, 82, 0, 3, 3, "WIMG"  },
    /* ESP row4: 队伍/KD/淘汰王/巡查预警 */
    { __ZQ_W_TOGGLE, 83, 0, 4, 0, "TEAMG" },
    { __ZQ_W_TOGGLE, 84, 0, 4, 1, "KD"    },
    { __ZQ_W_TOGGLE, 85, 0, 4, 2, "KING"  },
    { __ZQ_W_TOGGLE, 86, 0, 4, 3, "PATROL"},
    /* ESP row5: 背敌大小/距离 + 可见/掩体颜色 */
    { __ZQ_W_PLUS,   48, 0, 5, 0, "BKSZ+" },
    { __ZQ_W_MINUS,  48, 0, 5, 1, "BKSZ-" },
    { __ZQ_W_PLUS,   50, 0, 5, 2, "VCOL+" },
    { __ZQ_W_PLUS,   51, 0, 5, 3, "CCOL+" },
    /* ESP row6: 背敌色 + 物资文字/距离/颜色 */
    { __ZQ_W_PLUS,   52, 0, 6, 0, "BCOL+" },
    { __ZQ_W_PLUS,   59, 0, 6, 1, "TXTZ+" },
    { __ZQ_W_PLUS,   60, 0, 6, 2, "LSTD+" },
    { __ZQ_W_PLUS,   61, 0, 6, 3, "LCOL+" },
    /* ESP row7: 物资总开关 + 空投/盒子/金叉 */
    { __ZQ_W_TOGGLE, 40, 0, 7, 0, "LOOT"  },
    { __ZQ_W_TOGGLE, 53, 0, 7, 1, "AIRD"  },
    { __ZQ_W_TOGGLE, 54, 0, 7, 2, "BOXIT" },
    { __ZQ_W_TOGGLE, 55, 0, 7, 3, "GOLD"  },
    /* ESP row8: 信号枪/召唤信号枪/自定义物资/自定义编辑 */
    { __ZQ_W_TOGGLE, 56, 0, 8, 0, "FLAR"  },
    { __ZQ_W_TOGGLE, 57, 0, 8, 1, "SFLR"  },
    { __ZQ_W_TOGGLE, 58, 0, 8, 2, "CSTM"  },
    { __ZQ_W_TOGGLE, 62, 0, 8, 3, "LLOAD" },
    /* ESP row9: 配件/子弹逐项单选 */
    { __ZQ_W_TOGGLE, 41, 0, 9, 0, "ATT"   },
    { __ZQ_W_TOGGLE, 42, 0, 9, 1, "AMMO"  },
    /* AIM row0 */
    { __ZQ_W_TOGGLE, 12, 1, 0, 0, "AIM"   },
    { __ZQ_W_TOGGLE, 13, 1, 0, 1, "REC"   },
    { __ZQ_W_TOGGLE, 76, 1, 0, 2, "SCOPE" },
    { __ZQ_W_TOGGLE, 77, 1, 0, 3, "ASAVE" },
    /* AIM row1: 腰射 平滑/速度 */
    { __ZQ_W_PLUS,   64, 1, 1, 0, "HSML+" },
    { __ZQ_W_MINUS,  64, 1, 1, 1, "HSML-" },
    { __ZQ_W_PLUS,   65, 1, 1, 2, "HSPD+" },
    { __ZQ_W_MINUS,  65, 1, 1, 3, "HSPD-" },
    /* AIM row2: 腰射 范围/距离 */
    { __ZQ_W_PLUS,   66, 1, 2, 0, "HRNG+" },
    { __ZQ_W_MINUS,  66, 1, 2, 1, "HRNG-" },
    { __ZQ_W_PLUS,   67, 1, 2, 2, "HDST+" },
    { __ZQ_W_MINUS,  67, 1, 2, 3, "HDST-" },
    /* AIM row3: 开镜 平滑/速度 */
    { __ZQ_W_PLUS,   68, 1, 3, 0, "SSML+" },
    { __ZQ_W_MINUS,  68, 1, 3, 1, "SSML-" },
    { __ZQ_W_PLUS,   69, 1, 3, 2, "SSPD+" },
    { __ZQ_W_MINUS,  69, 1, 3, 3, "SSPD-" },
    /* AIM row4: 开镜 范围/距离 */
    { __ZQ_W_PLUS,   70, 1, 4, 0, "SRNG+" },
    { __ZQ_W_MINUS,  70, 1, 4, 1, "SRNG-" },
    { __ZQ_W_PLUS,   71, 1, 4, 2, "SDST+" },
    { __ZQ_W_MINUS,  71, 1, 4, 3, "SDST-" },
    /* AIM row5: 枪类锁/类名锁 */
    { __ZQ_W_TOGGLE, 72, 1, 5, 0, "SNIP"  },
    { __ZQ_W_TOGGLE, 73, 1, 5, 1, "SHOT"  },
    { __ZQ_W_TOGGLE, 74, 1, 5, 2, "DRAG"  },
    { __ZQ_W_TOGGLE, 75, 1, 5, 3, "CLSL"  },
    /* AIM row6: 类名加载 + 自动初始化 */
    { __ZQ_W_TOGGLE, 63, 1, 6, 0, "KLOAD" },
    { __ZQ_W_TOGGLE, 78, 1, 6, 1, "AINIT" },
    /* RDR row0: 共享雷达 + 本地雷达 + 半径 */
    { __ZQ_W_TOGGLE, 5,  2, 0, 0, "SHARE" },
    { __ZQ_W_TOGGLE, 14, 2, 0, 1, "LOCAL" },
    { __ZQ_W_PLUS,   88, 2, 0, 2, "RNG+"  },
    { __ZQ_W_MINUS,  88, 2, 0, 3, "RNG-"  },
    /* RDR row1: 数据源 + 自动保存/自动初始化 */
    { __ZQ_W_TOGGLE, 89, 2, 1, 0, "SRC"   },
    { __ZQ_W_TOGGLE, 77, 2, 1, 1, "ASAVE" },
    { __ZQ_W_TOGGLE, 78, 2, 1, 2, "AINIT" },
    /* RDR row2: 喷子开火自动闪镜 (两个自定义触摸区: 开镜键 + 开火键) */
    { __ZQ_W_TOGGLE, 90, 2, 2, 0, "QSC"   },  /* 闪镜总开关 */
    { __ZQ_W_TOGGLE, 91, 2, 2, 1, "QSB"   },  /* 抓/微调 开镜键坐标 */
    { __ZQ_W_TOGGLE, 95, 2, 2, 2, "QFB"   },  /* 抓/微调 开火键坐标 */
    { __ZQ_W_TOGGLE, 98, 2, 2, 3, "QSV"   },  /* 触摸区域可视化 */
    /* RDR row3: 闪镜按住时长 */
    { __ZQ_W_PLUS,   94, 2, 3, 0, "QSD+"  },
    { __ZQ_W_MINUS,  94, 2, 3, 1, "QSD-"  },
};

/* ---- 菜单 2: 王者荣耀 (Unity/IL2CPP) —— XF 5.0.101 公益版菜单移植 ----
 * 原版菜单: 战局雷达 / 实时视野 / 技能状态 / 阵营视角 / 触控穿透 / 音量键切换触控
 *          / 防误触锁定 / 地图比例 / 重置位置 / 稳帧档位 / 离场省电
 * 纯内核改写: 全部只读内存 + DRM 帧缓冲直画, 无注入/无hook/无写游戏内存.
 * 赞助版"改血量/等级/装备掉落/反向注入"违反不动内存约束, 已剔除,
 * 改为对应的只读 ESP 显示 (BONE/BOX/HP/NAME/DIST/SKILL).
 * tabs: RDR=战局雷达/实时视野, ESP=阵营/技能/显示, SYS=帧率/温控/触控 */
static const char *const __zq_tabs_hok[__ZQ_VTABS] = { "RDR", "ESP", "SYS" };
static struct __zq_widget __zq_widgets_hok[] = {
    /* RDR: 战局雷达 + 实时视野 + 地图显示内容 */
    { __ZQ_W_TOGGLE, 15, 0, 0, 0, "RADAR" },
    { __ZQ_W_TOGGLE, 16, 0, 0, 1, "ENEMY" },
    { __ZQ_W_TOGGLE, 19, 0, 0, 2, "VIS"   },
    { __ZQ_W_TOGGLE, 20, 0, 0, 3, "LOCK"  },
    { __ZQ_W_PLUS,   21, 0, 1, 0, "SCL+"  },
    { __ZQ_W_MINUS,  22, 0, 1, 1, "SCL-"  },
    { __ZQ_W_TOGGLE, 28, 0, 1, 2, "HOME"  },
    { __ZQ_W_TOGGLE, 17, 0, 1, 3, "FACTION"},
    /* ESP: 阵营视角 + 技能状态(只读) + 原公益版只读显示 */
    /* STAT = 对方状态(HP/ARMOR/名字) 只读摘要; 技能冷却 CD 需 libil2cpp.so
     * 真机偏移校准, 无偏移前不伪造 CD 数字. */
    { __ZQ_W_TOGGLE, 18, 1, 0, 0, "STAT"  },
    { __ZQ_W_TOGGLE,  2, 1, 0, 1, "BOX"   },
    { __ZQ_W_TOGGLE,  3, 1, 0, 2, "HP"    },
    { __ZQ_W_TOGGLE,  6, 1, 0, 3, "NAME"  },
    { __ZQ_W_TOGGLE,  7, 1, 1, 0, "DIST"  },
    { __ZQ_W_TOGGLE,  1, 1, 1, 1, "BONE"  },
    { __ZQ_W_TOGGLE, 10, 1, 1, 2, "TEAM"  },
    { __ZQ_W_TOGGLE, 11, 1, 1, 3, "CROSS" },
    /* MAIM(30): MOBA 技能落点吸附自瞄 —— 自研, 纯内核只读 __na_gt() 快照
     * + nova_inject.c 虚拟触摸设备修正技能落点; 不写游戏内存/不hook/不注入
     * 用户进程. 与 FPS 的 __na_set_aim_en() 角速度通道完全独立. */
    { __ZQ_W_TOGGLE, 30, 1, 2, 0, "MAIM"  },
    { __ZQ_W_TOGGLE, 35, 1, 2, 1, "AVTR"  },
    /* SYS: 稳帧显示/温控只读/离场省电/触控穿透/音量键切换 */
    { __ZQ_W_TOGGLE, 25, 2, 0, 0, "FPS"   },
    { __ZQ_W_TOGGLE, 26, 2, 0, 1, "TMP"   },
    { __ZQ_W_TOGGLE, 27, 2, 0, 2, "SAVE"  },
    { __ZQ_W_TOGGLE, 23, 2, 0, 3, "PEN"   },
    { __ZQ_W_TOGGLE, 24, 2, 1, 0, "VKEY"  },
    /* 1/2/3/4 技能独立自瞄开关: 关掉的技能按下直接直通, 不吸附不吞手势 */
    { __ZQ_W_TOGGLE, 31, 2, 2, 0, "S1"    },
    { __ZQ_W_TOGGLE, 32, 2, 2, 1, "S2"    },
    { __ZQ_W_TOGGLE, 33, 2, 2, 2, "S3"    },
    { __ZQ_W_TOGGLE, 34, 2, 2, 3, "S4"    },
};

/* ---- 菜单 3: 三角洲行动 (UE5) —— 战术射击 (com.tencent.tmgp.dfm) ----
 * 与和平 UE4 同族: 复用已落地且各有真实只读消费端的 cfg 1..14, 无空开关.
 * tabs: ESP=UE5 角色透视(骨骼/包围盒/血甲/身份/测距/阵营/准星)
 *       AIM=陀螺仪自瞄/压枪 (直接驱动 __na_set_aim_en/__na_set_recoil_en)
 *       RDR=异地共享雷达/本机战术雷达 (共享盘 + 本地盘双叠显示)
 * 全部纯内核只读 access_process_vm 快照 + DRM 帧缓冲直画, 零游戏内存写入. */
static const char *const __zq_tabs_dfm[__ZQ_VTABS] = { "ESP", "AIM", "RDR" };
static struct __zq_widget __zq_widgets_dfm[] = {
    /* ESP: UE5 战术接触信息 —— 全部来自 __na_gt() 只读 target 快照 */
    { __ZQ_W_TOGGLE,  2, 0, 0, 0, "BOX"   },  /* UE5 角色包围盒 bx/by/w/h */
    { __ZQ_W_TOGGLE,  1, 0, 0, 1, "BONE"  },  /* UE5 14 点骨骼 bones[][] */
    { __ZQ_W_TOGGLE,  3, 0, 0, 2, "HP"    },  /* 生命值条 target.hp */
    { __ZQ_W_TOGGLE,  8, 0, 0, 3, "ARMOR" },  /* 护甲/头盔值 target.armor */
    { __ZQ_W_TOGGLE,  6, 0, 1, 0, "NAME"  },  /* 干员 ID target.name */
    { __ZQ_W_TOGGLE,  9, 0, 1, 1, "WPN"   },  /* 当前武器 target.weapon */
    { __ZQ_W_TOGGLE,  7, 0, 1, 2, "DIST"  },  /* 战术测距( boxes -> m ) */
    { __ZQ_W_TOGGLE, 10, 0, 1, 3, "TEAM"  },  /* 阵营识别 target.team */
    { __ZQ_W_TOGGLE, 11, 0, 2, 0, "CROSS" },  /* 中心准星圈 pure draw */
    /* AIM: 直接推入 nova_aim.c 主开关 (与和平同族 FPS 触控自瞄/压枪) */
    { __ZQ_W_TOGGLE, 12, 1, 0, 0, "AIM"   },  /* __na_set_aim_en(nv) */
    { __ZQ_W_TOGGLE, 13, 1, 0, 1, "REC"   },  /* __na_set_recoil_en(nv) */
    /* RDR: 共享雷达(__nh_set_enabled)+本机雷达, 世界厘米 -> 雷达像素 */
    { __ZQ_W_TOGGLE,  5, 2, 0, 0, "SHARE" },  /* __zq_radar() IPv6 peer */
    { __ZQ_W_TOGGLE, 14, 2, 0, 1, "LOCAL" },  /* 本机圆盘 pure draw */
};

/* ---- 菜单 4: 无畏契约手游 (自研) —— 骨架, 待爸爸定功能 ---- */
static const char *const __zq_tabs_vct[__ZQ_VTABS] = { "ESP", "AIM", "RDR" };
static struct __zq_widget __zq_widgets_vct[] = { /* 待填: 包名/功能待真机确认 */ };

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
    const char *title = (sub == __ZQ_SUB_AMMO) ? "AMMO SEL" : "ATT SEL";

    if (scroll > maxs) { scroll = maxs; WRITE_ONCE(__zq_sub_scroll, maxs); }
    __zq_box(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
             __ZQ_PANEL_W, __ZQ_PANEL_H, bg, 1);
    __zq_box(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
             __ZQ_PANEL_W, __ZQ_PANEL_H, border, 0);
    __zq_draw_text(map, fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + 5,
                   (const u8 *)title, strlen(title),
                   __zq_pixel(0xffffff00, fourcc), 2);
    /* 顶栏右侧: ALL / BACK 说明 */
    __zq_draw_text(map, fb, __ZQ_PANEL_X + 230, __ZQ_PANEL_Y + 6,
                   (const u8 *)"SWIPE+BK", 8, border, 1);

    for (r = 0; r < __ZQ_SUB_ROWS; r++) {
        for (c = 0; c < __ZQ_COLS; c++) {
            u32 idx = (scroll + r) * __ZQ_COLS + c;
            u32 cx = __ZQ_GRID_X + c * (__ZQ_CELL_W + __ZQ_CELL_GAP);
            u32 cy = __ZQ_GRID_Y + r * __ZQ_ROW_H;
            const struct nova_loot_entry *e = __zq_sub_entry(sub, idx);
            u32 col = fill_off;
            if (e) {
                if (__zq_sub_selected(sub, idx))
                    col = fill_on;
                __zq_box(map, fb, cx, cy, __ZQ_CELL_W, __ZQ_ROW_H - 4, col, 1);
                __zq_box(map, fb, cx, cy, __ZQ_CELL_W, __ZQ_ROW_H - 4, border, 0);
                __zq_draw_text(map, fb, cx + 5, cy + 11,
                               (const u8 *)e->tag, strlen(e->tag),
                               __zq_pixel(0xffffffff, fourcc), 2);
            } else {
                __zq_box(map, fb, cx, cy, __ZQ_CELL_W, __ZQ_ROW_H - 4,
                         __zq_pixel(0xff181818, fourcc), 1);
            }
        }
    }
    __zq_draw_text(map, fb, __ZQ_PANEL_X + 6,
                   __ZQ_PANEL_Y + __ZQ_PANEL_H - 12,
                   (const u8 *)"ROW", 3, __zq_pixel(0xff808080, fourcc), 1);
    __zq_num(map, fb, __ZQ_PANEL_X + 30,
             __ZQ_PANEL_Y + __ZQ_PANEL_H - 12, (s32)(scroll + 1),
             __zq_pixel(0xff808080, fourcc), 1);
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
        WRITE_ONCE(__zq_sub, __ZQ_SUB_NONE);
        WRITE_ONCE(__zq_sub_scroll, 0);
        return true;
    }
    if ((u32)y < __ZQ_GRID_Y ||
        (u32)y >= __ZQ_GRID_Y + __ZQ_SUB_ROWS * __ZQ_ROW_H)
        return false;
    if ((u32)x < __ZQ_GRID_X)
        return false;
    c = (u32)(x - __ZQ_GRID_X) / (__ZQ_CELL_W + __ZQ_CELL_GAP);
    r = (u32)(y - __ZQ_GRID_Y) / __ZQ_ROW_H;
    if (c >= __ZQ_COLS || r >= __ZQ_SUB_ROWS)
        return false;
    idx = (scroll + r) * __ZQ_COLS + c;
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
            WRITE_ONCE(__zq_sub, __ZQ_SUB_NONE);
        if (READ_ONCE(__zq_sub) == __ZQ_SUB_AMMO && !__zq_cfg_get(42))
            WRITE_ONCE(__zq_sub, __ZQ_SUB_NONE);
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

        /* 配件/子弹逐项单选子页优先于主菜单绘制 (仅和平) */
        if (gid == 1 && READ_ONCE(__zq_sub) != __ZQ_SUB_NONE) {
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
            __zq_draw_text(&map[0], fb, tx + 6, ty + 6,
                       (const u8 *)tabs[t],
                       strlen(tabs[t]),
                       __zq_pixel(0xffffffff, fourcc), 1);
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
                    else if (w->kind == __ZQ_W_PLUS || w->kind == __ZQ_W_MINUS)
                        fill = __zq_pixel(0xff3030a0, fourcc);
                    __zq_box(&map[0], fb, cx, cy, __ZQ_CELL_W, __ZQ_ROW_H - 4, fill, 1);
                    __zq_box(&map[0], fb, cx, cy, __ZQ_CELL_W, __ZQ_ROW_H - 4, border, 0);
                    __zq_draw_text(&map[0], fb, cx + 6, cy + 12,
                               (const u8 *)w->label, strlen(w->label),
                               __zq_pixel(0xffffffff, fourcc), 2);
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

                /* BOX (id=2) : ##draw_box */
                if (__zq_cfg_get(2) && bwpx >= 4 && bhpx >= 4)
                    __zq_box(&map[0], fb, bx - bwpx / 2, top, bwpx, bhpx, bw, 0);

                /* SKELETON (id=1) : ##draw_bone (raw float bits -> int px) */
                if (__zq_cfg_get(1) && nb >= 2) {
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

                /* WEAPON (id=9) : ##draw_weapon_txt */
                if (__zq_cfg_get(9) && t->weapon[0])
                    __zq_draw_utf16(&map[0], fb, bx - 20, by + bhpx / 2 + 12,
                                t->weapon, 24,
                                __zq_pixel(0xffffc000, fourcc));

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
            int li;
            for (li = 0; li < ls->n && li < NOVA_LOOT_MAX; li++) {
                const struct nova_loot_item *it = &ls->item[li];
                u32 lx = __zq_fbits_to_px(&it->bx);
                u32 ly = __zq_fbits_to_px(&it->by);
                if (!__na_lc_should_draw(it->item_id, it->category))
                    continue;
                if (__ncfg_get_val(__NC_LSTD) > 0 &&
                    it->dist_m > __ncfg_get_val(__NC_LSTD))
                    continue;
                __zq_box(&map[0], fb, lx - 2, ly - 2, 6, 6,
                         __zq_pixel(it->color, fourcc), 1);
                if (it->name[0])
                    __zq_draw_text(&map[0], fb, lx + 6, ly - 6,
                                   (const u8 *)it->name,
                                   strlen(it->name),
                                   __zq_pixel(it->color, fourcc),
                                   (u32)__ncfg_get_val(__NC_TXTZ));
            }
        }
    }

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

    /* 配件/子弹逐项单选子页优先接管触摸 */
    if (gid == 1 && READ_ONCE(__zq_sub) != __ZQ_SUB_NONE)
        return __zq_loot_touch_sub(x, y, dy);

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
        else if (cid == 41) {                /* ATT -> 配件类别 -> 逐项单选子页 */
            if (nv && __na_lc_att_set_mode) {
                if (!__na_lc_att_mode()) __na_lc_att_set_mode(1);
                WRITE_ONCE(__zq_sub, __ZQ_SUB_ATT);
                WRITE_ONCE(__zq_sub_scroll, 0);
                if (!__zq_cfg_get(40)) __zq_cfg_set(40, 1);
            } else if (!nv) {
                WRITE_ONCE(__zq_sub, __ZQ_SUB_NONE);
                if (__na_lc_att_set_mode) __na_lc_att_set_mode(0);
                if (__na_lc_att_select_all) __na_lc_att_select_all();
            }
        }
        else if (cid == 42) {                /* AMMO -> 子弹类别 -> 逐项单选子页 */
            if (nv && __na_lc_ammo_set_mode) {
                if (!__na_lc_ammo_mode()) __na_lc_ammo_set_mode(1);
                WRITE_ONCE(__zq_sub, __ZQ_SUB_AMMO);
                WRITE_ONCE(__zq_sub_scroll, 0);
                if (!__zq_cfg_get(40)) __zq_cfg_set(40, 1);
            } else if (!nv) {
                WRITE_ONCE(__zq_sub, __ZQ_SUB_NONE);
                if (__na_lc_ammo_set_mode) __na_lc_ammo_set_mode(0);
                if (__na_lc_ammo_select_all) __na_lc_ammo_select_all();
            }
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
        if (widgets[idx].cfg_id >= 50 && widgets[idx].cfg_id <= 52) {
            s32 v = __zq_cfg_get(widgets[idx].cfg_id);  /* 颜色 0..9 */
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
                if (__zq_moba_gesture && __zq_avtr_on)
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
                if (__zq_moba_gesture && __zq_avtr_on)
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
