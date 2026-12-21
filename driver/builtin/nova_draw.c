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

#include <drm/drm_atomic.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_plane.h>
#include <drm/drm_crtc.h>
#include <drm/drm_device.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_fourcc.h>

#include "nova_draw.h"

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
static u32  __zq_ready    = 1;              /* driver ready flag           */
static u32  __zq_color    = 0xff00ff00;     /* ARGB text/border color      */
static char __zq_text[128];                 /* HUD text (NUL-terminated)   */
static u32  __zq_text_len;                  /* valid bytes                 */
static u32  __zq_gesture_locked = 0;        /* 1 = gestures off            */
static unsigned long __zq_exited;           /* bit0 = exit already done    */

/* fb geometry cache (updated in painter, used by touch coordinate mapping) */
static u32 __zq_fb_w, __zq_fb_h;
static u32 __zq_rot;                        /* 0..3 = rotation quarters;待实测 */

/* Floating-ball / dynamic-island state (process-independent global).
 * The ball is ALWAYS painted; tapping it toggles the VV menu. No timer,
 * no auto-popup -- it only appears when the player taps the ball. */
static u32 __zq_menu_open;                  /* 1 = VV menu expanded */
#define __ZQ_BALL_R      36                 /* ball radius in fb pixels */
#define __ZQ_BALL_MARGIN 24                 /* distance from right/top edge */
static u32 __zq_ball_x, __zq_ball_y;        /* ball center, fb pixels */
static u32 __zq_ball_drag;                  /* 1 = finger grabbed the ball */
static u32 __zq_ball_moved;                 /* 1 = ball moved this sequence */
static u32 __zq_frame_down;                 /* 1 = DOWN seen in this input frame */

/* ------------------------------------------------------------------ */
/* extensible config: key/value array. Add entries only, no logic change. */
/* ------------------------------------------------------------------ */
struct __zq_cfg { u32 id; s32 value; };
#define __ZQ_CFG_MAX 16
static struct __zq_cfg __zq_cfg[__ZQ_CFG_MAX] = {
    { .id = 1, .value = 0  },   /* placeholder feature switch #1 (e.g. ESP) */
    { .id = 2, .value = 0  },   /* placeholder feature switch #2 (e.g. AIM) */
    { .id = 3, .value = 50 },   /* placeholder numeric param (e.g. recoil) */
    { .id = 4, .value = 0  },   /* FIX ball position: 1=locked, 0=draggable */
    { .id = 5, .value = 0  },   /* RAD shared radar: 1=on, 0=off */
};

static s32 __zq_cfg_get(u32 id)
{
    int i;
    for (i = 0; i < __ZQ_CFG_MAX; i++)
        if (__zq_cfg[i].id == id)
            return READ_ONCE(__zq_cfg[i].value);
    return 0;
}

static void __zq_cfg_set(u32 id, s32 v)
{
    int i;
    for (i = 0; i < __ZQ_CFG_MAX; i++)
        if (__zq_cfg[i].id == id) {
            WRITE_ONCE(__zq_cfg[i].value, v);
            return;
        }
}

/* FIX switch: is the ball locked at its current position? */
static int __zq_ball_locked(void)
{
    return __zq_cfg_get(4) != 0;
}

/* Does an fb-space point fall on the ball? (small slop margin) */
static bool __zq_ball_hit(int x, int y)
{
    int dx = x - (int)READ_ONCE(__zq_ball_x);
    int dy = y - (int)READ_ONCE(__zq_ball_y);
    int r = (int)__ZQ_BALL_R + 10;
    return (dx * dx + dy * dy) <= (r * r);
}

/* ------------------------------------------------------------------ */
/* HUD panel geometry (fb pixels, top-left origin)                     */
/* ------------------------------------------------------------------ */
#define __ZQ_PANEL_X    16
#define __ZQ_PANEL_Y    16
#define __ZQ_PANEL_W    320
#define __ZQ_PANEL_H    176

enum __ZQ_WIDGET_KIND {
    __ZQ_W_TOGGLE = 0,   /* tap -> value = !value */
    __ZQ_W_PLUS,         /* tap -> value++ */
    __ZQ_W_MINUS,        /* tap -> value-- */
    __ZQ_W_EXIT,         /* tap -> exit (same as long-press) */
};

struct __zq_rect { u32 x, y, w, h; };
struct __zq_widget {
    u32 kind;            /* enum __ZQ_WIDGET_KIND */
    u32 cfg_id;          /* which config entry */
    struct __zq_rect r;  /* absolute fb coordinates */
    char label[6];       /* short ASCII label drawn on the block */
};

/* Widgets laid out inside the panel; all absolute fb coords. */
static struct __zq_widget __zq_widgets[] = {
    { __ZQ_W_TOGGLE, 1, { __ZQ_PANEL_X + 4,   __ZQ_PANEL_Y + 44, 60, 36 }, "S1" },
    { __ZQ_W_TOGGLE, 2, { __ZQ_PANEL_X + 70,  __ZQ_PANEL_Y + 44, 60, 36 }, "S2" },
    { __ZQ_W_PLUS,   3, { __ZQ_PANEL_X + 136, __ZQ_PANEL_Y + 44, 50, 36 }, "+"  },
    { __ZQ_W_MINUS,  3, { __ZQ_PANEL_X + 192, __ZQ_PANEL_Y + 44, 50, 36 }, "-"  },
    { __ZQ_W_TOGGLE, 4, { __ZQ_PANEL_X + 4,   __ZQ_PANEL_Y + 84, 120, 36 }, "FIX" },
    { __ZQ_W_TOGGLE, 5, { __ZQ_PANEL_X + 248, __ZQ_PANEL_Y + 44, 60, 36 }, "RAD" },
    { __ZQ_W_EXIT,   0, { __ZQ_PANEL_X + 4,   __ZQ_PANEL_Y + 132,292, 36 }, "EXIT" },
};
#define __ZQ_WIDGET_N (sizeof(__zq_widgets) / sizeof(__zq_widgets[0]))

/* ------------------------------------------------------------------ */
/* 5x7 ASCII glyphs, columns [5], bit0 = top row. Covers 0x20..0x5F.  */
/* lowercase is folded to uppercase at draw time.                     */
/* ------------------------------------------------------------------ */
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
    struct nova_net_peer peers[NOVA_NET_PEER_MAX];
    struct nova_world_snap *local;
    int n, i, j, lsx = 0, lsy = 0;

    cx = __ZQ_RADAR_MARGIN + __ZQ_RADAR_R;
    cy = fb->height - __ZQ_RADAR_MARGIN - __ZQ_RADAR_R;
    if (cx + __ZQ_RADAR_R >= fb->width || cy < __ZQ_RADAR_R)
        return;                        /* fb 太小, 不画 */
    ring     = __zq_pixel(0xff808080, fourcc);
    self_dot = __zq_pixel(0xffffffff, fourcc);
    enemy_v  = __zq_pixel(NOVA_COLOR_VISIBLE, fourcc);  /* 可见红 */
    enemy_c  = __zq_pixel(NOVA_COLOR_COVER, fourcc);    /* 遮挡绿 */

    /* 背景+外圈+十字准线 */
    __zq_circle(map, fb, cx, cy, __ZQ_RADAR_R, __zq_pixel(0xff101010, fourcc));
    __zq_radar_ring(map, fb, cx, cy, __ZQ_RADAR_R, ring);
    __zq_radar_ring(map, fb, cx, cy, __ZQ_RADAR_R / 2, __zq_pixel(0xff303030, fourcc));
    __zq_line(map, fb, cx - __ZQ_RADAR_R, cy, cx + __ZQ_RADAR_R, cy, ring, 1);
    __zq_line(map, fb, cx, cy - __ZQ_RADAR_R, cx, cy + __ZQ_RADAR_R, ring, 1);

    /* 本地玩家: 中心白点 */
    __zq_circle(map, fb, cx, cy, 3, self_dot);

    /* IPv6 直连链接: 画在雷达上方, 玩家肉眼读出手动发给朋友。
     * 朋友用浏览器打开 http://[IPv6]:8080/ 直接连到本手机, 零中转/零进程。 */
    {
        char url[96];
        int ulen = 0;
        if (__nh_get_url)
            ulen = __nh_get_url(url, sizeof(url));
        if (ulen > 0) {
            u32 uc = __zq_pixel(0xff19f0c8, fourcc);
            __zq_draw_text(map, fb, cx - __ZQ_RADAR_R,
                           cy - __ZQ_RADAR_R - 10, (const u8 *)url, ulen, uc, 1);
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
            s32 px = (s32)cx + ((s64)ex * __ZQ_RADAR_R) / __ZQ_RADAR_RANGE;
            s32 py = (s32)cy - ((s64)ey * __ZQ_RADAR_R) / __ZQ_RADAR_RANGE;
            u32 col = (p->enemies[j].color == NOVA_COLOR_COVER) ? enemy_c : enemy_v;
            if (px < 0 || py < 0 || (u32)px >= fb->width || (u32)py >= fb->height)
                continue;
            __zq_circle(map, fb, (u32)px, (u32)py, 3, col);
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
    u32 fourcc, ball_x, ball_y;
    int ret, nplanes, i;

    if (!fb)
        return;
    WRITE_ONCE(__zq_fb_w, fb->width);
    WRITE_ONCE(__zq_fb_h, fb->height);
    /* first frame: place ball at top-right */
    if (!READ_ONCE(__zq_ball_x) && !READ_ONCE(__zq_ball_y)) {
        WRITE_ONCE(__zq_ball_x, fb->width - __ZQ_BALL_MARGIN - __ZQ_BALL_R);
        WRITE_ONCE(__zq_ball_y, __ZQ_BALL_MARGIN + __ZQ_BALL_R);
    }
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

    /* floating ball: ALWAYS painted; tap toggles menu, drag repositions
     * unless cfg id=4 (FIX) is on. Locked ball is drawn red. */
    ball_x = READ_ONCE(__zq_ball_x);
    ball_y = READ_ONCE(__zq_ball_y);
    __zq_circle(&map[0], fb, ball_x, ball_y, __ZQ_BALL_R,
                __zq_ball_locked() ? btn : border);

    if (READ_ONCE(__zq_menu_open)) {
    /* panel background + border */
    __zq_box(&map[0], fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
             __ZQ_PANEL_W, __ZQ_PANEL_H, bg, 1);
    __zq_box(&map[0], fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
             __ZQ_PANEL_W, __ZQ_PANEL_H, border, 0);

    /* title text */
    __zq_draw_text(&map[0], fb, __ZQ_PANEL_X + 4, __ZQ_PANEL_Y + 4,
              (const u8 *)text, text_len, fg, 2);

    /* numeric param current value */
    __zq_num(&map[0], fb, __ZQ_PANEL_X + 136, __ZQ_PANEL_Y + 88,
             __zq_cfg_get(3), fg, 2);

    /* widgets */
    for (i = 0; i < (int)__ZQ_WIDGET_N; i++) {
        const struct __zq_widget *w = &__zq_widgets[i];
        u32 fill = btn, tcolor = __zq_pixel(0xffffffff, fourcc);
        s32 v = __zq_cfg_get(w->cfg_id);

        if (w->kind == __ZQ_W_TOGGLE)
            fill = v ? on : off;
        else if (w->kind == __ZQ_W_PLUS || w->kind == __ZQ_W_MINUS)
            fill = __zq_pixel(0xff3030a0, fourcc);

        __zq_box(&map[0], fb, w->r.x, w->r.y, w->r.w, w->r.h, fill, 1);
        __zq_box(&map[0], fb, w->r.x, w->r.y, w->r.w, w->r.h, border, 0);
        __zq_draw_text(&map[0], fb, w->r.x + 6, w->r.y + 10,
                  (const u8 *)w->label, strlen(w->label), tcolor, 2);
    }

    } /* __zq_menu_open */

    /* enemy skeletons (ESP) -- gated by config id=1 (S1 toggle).
     * Targets/color come from nova_aim.c. weak symbol: if that driver is
     * not built in, __na_gt is NULL and nothing is drawn. */
    if (__zq_cfg_get(1)) {
        int nt = 0;
        struct nova_target *tg = __na_gt ? __na_gt(&nt) : NULL;
        if (tg && nt > 0) {
            int ti, ei;
            for (ti = 0; ti < nt; ti++) {
                const struct nova_target *t = &tg[ti];
                u32 bw = __zq_pixel(t->color, fourcc);
                int nb = t->nbones;

                if (nb > 14) nb = 14;
                if (nb < 2)
                    continue;
                for (ei = 0; ei < 15; ei++) {
                    u8 a = __zq_bone_edges[ei][0];
                    u8 b = __zq_bone_edges[ei][1];
                    u32 x0, y0, x1, y1;
                    if (a >= nb || b >= nb)
                        continue;
                    /* bones[][] holds IEEE754 float fb-pixel coords. arm64 GKI
                     * uses soft-float aapcs: reading a float field into an FP
                     * register is forbidden. Reinterpret the 4 raw bytes as a
                     * u32 bit pattern and convert with a pure-integer helper
                     * (no FP instructions). */
                    x0 = __zq_fbits_to_px(&t->bones[a][0]);
                    y0 = __zq_fbits_to_px(&t->bones[a][1]);
                    x1 = __zq_fbits_to_px(&t->bones[b][0]);
                    y1 = __zq_fbits_to_px(&t->bones[b][1]);
                    __zq_line(&map[0], fb, x0, y0, x1, y1, bw, 1);
                }
            }
        }
    }

    /* 异地共享雷达 (cfg id=5 RAD toggle). 与 ESP 独立开关. */
    if (__zq_cfg_get(5))
        __zq_radar(&map[0], fb, fourcc);

done:
    drm_gem_fb_end_cpu_access(fb, DMA_BIDIRECTIONAL);
    drm_gem_fb_vunmap(fb, map);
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

    (void)w;
    fb = __zq_active_fb();
    if (fb) {
        __zq_paint_fb(fb);
        drm_framebuffer_put(fb);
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
    if (READ_ONCE(__zq_en) && !test_and_set_bit(0, &__zq_busy))
        schedule_work(&__zq_work);
    hrtimer_forward_now(t, ms_to_ktime(__zq_next_delay_ms()));
    return HRTIMER_RESTART;
}

/* ------------------------------------------------------------------ */
/* exit logic (shared by EXIT ioctl / long-press / panel exit button)  */
/* ------------------------------------------------------------------ */
static struct work_struct __zq_exit_work;

static void __zq_do_exit(void)
{
    if (test_and_set_bit(0, &__zq_exited))
        return;
    WRITE_ONCE(__zq_en, 0);
    WRITE_ONCE(__zq_gesture_locked, 1);
}

static void __zq_exit_work_fn(struct work_struct *w)
{
    (void)w;
    __zq_do_exit();
}

static void __zq_rearm(void)
{
    clear_bit(0, &__zq_exited);
    WRITE_ONCE(__zq_gesture_locked, 0);
    WRITE_ONCE(__zq_en, 1);
}

/* volume-down long-press hrtimer (also a fallback if key-up is lost) */
static struct hrtimer __zq_vdn_timer;
static u32 __zq_vdn_timeout;

static enum hrtimer_restart __zq_vdn_timer_fn(struct hrtimer *t)
{
    (void)t;
    WRITE_ONCE(__zq_vdn_timeout, 1);
    schedule_work(&__zq_exit_work);
    return HRTIMER_NORESTART;
}

#define __ZQ_LONG_PRESS_MS   1500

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

static int __zq_hit_widget(int x, int y)
{
    int i;
    for (i = 0; i < (int)__ZQ_WIDGET_N; i++) {
        const struct __zq_rect *r = &__zq_widgets[i].r;
        if ((u32)x >= r->x && (u32)x < r->x + r->w &&
            (u32)y >= r->y && (u32)y < r->y + r->h)
            return i;
    }
    return -1;
}

/* DOWN edge (at SYN_REPORT with the frame's final coords): did the finger
 * grab the ball? MOVE frames then drag it unless FIX is on. */
static void __zq_on_touch_down(void)
{
    int x = __zq_tx[__zq_slot], y = __zq_ty[__zq_slot];
    WRITE_ONCE(__zq_ball_moved, 0);
    if (!READ_ONCE(__zq_en) || READ_ONCE(__zq_gesture_locked)) {
        WRITE_ONCE(__zq_ball_drag, 0);
        return;
    }
    __zq_map_touch(&x, &y);
    WRITE_ONCE(__zq_ball_drag, __zq_ball_hit(x, y) ? 1 : 0);
}

/* Called on touch-up (BTN_TOUCH=0 or TRACKING_ID<0). Atomic context:
 * only WRITE_ONCE / schedule_work. Returns whether this touch hit a widget. */
static bool __zq_on_touch_up(void)
{
    int x = __zq_tx[__zq_slot], y = __zq_ty[__zq_slot];
    int idx;

    if (!test_and_clear_bit(0, &__zq_touch_active))
        return false;
    if (!READ_ONCE(__zq_en) || READ_ONCE(__zq_gesture_locked))
        return false;

    /* ball takes priority over widgets */
    if (READ_ONCE(__zq_ball_drag)) {
        WRITE_ONCE(__zq_ball_drag, 0);
        if (!READ_ONCE(__zq_ball_moved))
            WRITE_ONCE(__zq_menu_open, !READ_ONCE(__zq_menu_open));
        return true;
    }

    __zq_map_touch(&x, &y);
    idx = __zq_hit_widget(x, y);
    if (idx < 0)
        return false;                       /* not on a widget: pass through */

    switch (__zq_widgets[idx].kind) {
    case __ZQ_W_TOGGLE: {
        int cid = (int)__zq_widgets[idx].cfg_id;
        int nv = __zq_cfg_get(cid) ? 0 : 1;
        __zq_cfg_set(cid, nv);
        /* RAD(id=5): 联动内核 IPv6 直连 HTTP 服务 -> 打开即生成链接并供朋友访问 */
        if (cid == 5 && __nh_set_enabled)
            __nh_set_enabled(nv);
        break;
    }
    case __ZQ_W_PLUS:
        __zq_cfg_set(__zq_widgets[idx].cfg_id,
                     __zq_cfg_get(__zq_widgets[idx].cfg_id) + 1);
        break;
    case __ZQ_W_MINUS:
        __zq_cfg_set(__zq_widgets[idx].cfg_id,
                     __zq_cfg_get(__zq_widgets[idx].cfg_id) - 1);
        break;
    case __ZQ_W_EXIT:
        schedule_work(&__zq_exit_work);
        break;
    default:
        break;
    }
    return true;                            /* hit: swallow if enabled */
}

/* ------------------------------------------------------------------ */
/* input filter -- pass-through for volume/non-panel, swallow on widget */
/* ------------------------------------------------------------------ */
static unsigned long __zq_vdn_j;
static unsigned long __zq_vdn_held;
static u32 __zq_swallow_en = 0;              /* default PASS; enable after 实测 */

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
                __zq_tx[__zq_slot] = value;
                set_bit(0, &__zq_touch_active);
            }
            return false;
        }
        if (code == ABS_MT_POSITION_Y || code == ABS_Y) {
            if (__zq_slot >= 0 && __zq_slot < __ZQ_SLOTS) {
                __zq_ty[__zq_slot] = value;
                set_bit(0, &__zq_touch_active);
            }
            return false;
        }
        if (code == ABS_MT_TRACKING_ID && value >= 0)
            WRITE_ONCE(__zq_frame_down, 1);
        if (code == ABS_MT_TRACKING_ID && value < 0) {
            bool hit = __zq_on_touch_up();
            return (__zq_swallow_en && hit);
        }
        return false;
    }

    if (type == EV_KEY) {
        if (code == BTN_TOUCH) {
            if (value == 1) {
                set_bit(0, &__zq_touch_active);
                WRITE_ONCE(__zq_frame_down, 1);
                return false;
            }
            {   /* value == 0 -> touch up */
                bool hit = __zq_on_touch_up();
                return (__zq_swallow_en && hit);
            }
        }

        if (READ_ONCE(__zq_gesture_locked))
            return false;

        if (code == KEY_VOLUMEUP) {
            if (value == 1)
                WRITE_ONCE(__zq_en, 1);
        } else if (code == KEY_VOLUMEDOWN) {
            if (value == 1) {
                if (!test_and_set_bit(0, &__zq_vdn_held)) {
                    __zq_vdn_j = jiffies;
                    WRITE_ONCE(__zq_vdn_timeout, 0);
                    hrtimer_start(&__zq_vdn_timer,
                                  ms_to_ktime(__ZQ_LONG_PRESS_MS),
                                  HRTIMER_MODE_REL);
                }
            } else if (value == 0) {
                if (test_and_clear_bit(0, &__zq_vdn_held)) {
                    hrtimer_try_to_cancel(&__zq_vdn_timer);
                    if (READ_ONCE(__zq_vdn_timeout) ||
                        time_after_eq(jiffies,
                                      __zq_vdn_j + msecs_to_jiffies(__ZQ_LONG_PRESS_MS)))
                        schedule_work(&__zq_exit_work);
                    else
                        WRITE_ONCE(__zq_en, 0);
                }
            }
        }
        /* return false: volume keys always pass through */
        return false;
    }

    /* EV_SYN / SYN_REPORT frame boundary: resolve DOWN (grab test) or drag. */
    if (type == EV_SYN && code == SYN_REPORT) {
        if (READ_ONCE(__zq_frame_down)) {
            WRITE_ONCE(__zq_frame_down, 0);
            __zq_on_touch_down();
        } else if (READ_ONCE(__zq_ball_drag) && !__zq_ball_locked()) {
            int x = __zq_tx[__zq_slot], y = __zq_ty[__zq_slot];
            __zq_map_touch(&x, &y);
            if (x >= 0 && y >= 0) {
                WRITE_ONCE(__zq_ball_x, (u32)x);
                WRITE_ONCE(__zq_ball_y, (u32)y);
                WRITE_ONCE(__zq_ball_moved, 1);
            }
        }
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
static int __zq_op(struct inode *i, struct file *f)
{
    (void)i; (void)f;
    return 0;
}

static int __zq_rl(struct inode *i, struct file *f)
{
    (void)i; (void)f;
    return 0;
}

static long __zq_ctl(struct file *f, unsigned int cmd, unsigned long arg)
{
    int ret = 0;

    (void)f;
    switch (cmd) {
    case NOVA_DRAW_SET_ENABLE: {
        int v;
        if (copy_from_user(&v, (void __user *)arg, sizeof(v)))
            return -EFAULT;
        if (v)
            __zq_rearm();
        else
            WRITE_ONCE(__zq_en, 0);
        break;
    }
    case NOVA_DRAW_SET_TEXT: {
        struct nova_draw_text t;
        if (copy_from_user(&t, (void __user *)arg, sizeof(t)))
            return -EFAULT;
        if (t.len > sizeof(__zq_text))
            return -EINVAL;
        mutex_lock(&__zq_lk);
        memset(__zq_text, 0, sizeof(__zq_text));
        memcpy(__zq_text, t.text, t.len);
        __zq_text_len = t.len;
        mutex_unlock(&__zq_lk);
        break;
    }
    case NOVA_DRAW_SET_COLOR: {
        u32 c;
        if (copy_from_user(&c, (void __user *)arg, sizeof(c)))
            return -EFAULT;
        WRITE_ONCE(__zq_color, c);
        break;
    }
    case NOVA_DRAW_GET_STATUS: {
        struct nova_draw_status s;
        memset(&s, 0, sizeof(s));
        s.ready   = READ_ONCE(__zq_ready);
        s.enabled = READ_ONCE(__zq_en);
        s.color   = READ_ONCE(__zq_color);
        if (copy_to_user((void __user *)arg, &s, sizeof(s)))
            return -EFAULT;
        break;
    }
    case NOVA_DRAW_EXIT:
        schedule_work(&__zq_exit_work);
        break;
    default:
        return -ENOTTY;
    }
    return ret;
}

static const struct file_operations __zq_fops = {
    .open           = __zq_op,
    .release        = __zq_rl,
    .unlocked_ioctl = __zq_ctl,
    .compat_ioctl   = __zq_ctl,
};

static struct miscdevice __zq_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name  = "kdisp0",   /* 代号化，真机调试用；无 nova/draw 语义 */
    .fops  = &__zq_fops,
    .mode  = 0666,
};

/* ------------------------------------------------------------------ */
/* init -- late_initcall, no module_exit, no MODULE_*                  */
/* ------------------------------------------------------------------ */
static int __init __zq_init(void)
{
    int ret;

    INIT_WORK(&__zq_work, __zq_work_fn);
    INIT_WORK(&__zq_exit_work, __zq_exit_work_fn);
    clear_bit(0, &__zq_busy);
    clear_bit(0, &__zq_exited);
    clear_bit(0, &__zq_vdn_held);
    clear_bit(0, &__zq_touch_active);

    hrtimer_init(&__zq_vdn_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    __zq_vdn_timer.function = __zq_vdn_timer_fn;

    /* warn_unused_result: collect and explicitly discard (zero-log requirement) */
    ret = input_register_handler(&__zq_ih);   (void)ret;
    /* HOOK-FREE paint pump: no kretprobe, no source hook. */
    hrtimer_init(&__zq_poll_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    __zq_poll_timer.function = __zq_poll_fn;
    hrtimer_start(&__zq_poll_timer, ms_to_ktime(13), HRTIMER_MODE_REL);
    return misc_register(&__zq_misc);
}
late_initcall(__zq_init);
