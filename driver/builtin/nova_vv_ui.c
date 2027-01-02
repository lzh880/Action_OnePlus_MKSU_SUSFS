// SPDX-License-Identifier: GPL-2.0
/*
 * nova_vv_ui - VV menu: 9-rail x 3-card layout, sub popups, palette board,
 * slider range table and virtual UI action/toggle tables.
 * Decoupled from nova_draw.c.
 */
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/string.h>
#include <linux/iosys-map.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_fourcc.h>

#include "nova_cfg.h"
#include "nova_vv_cfg.h"
#include "nova_vv_layout.h"
#include "nova_vv_sub_items.h"
#include "nova_vv_style_items.h"
#include "nova_vv_custom.h"
#include "nova_cfg_access.h"
#include "nova_gfx.h"
#include "nova_vv_ui.h"
#include "nova_dec.h"
#define __VV_SLD_F_AIMPROF 1u

u32 __vv_lay_w = 520;
u32 __vv_lay_h = 420;
u32 __vv_lay_row_h = 21;
u32 __vv_font_scale = 1;

void __vv_lay_update(void)
{
    s32 sz = __gfx_cfg_get(__VV_HOME_SIZE);
    s32 lb = __gfx_cfg_get(__VV_CM_LIST_BIG);
    s32 fs = __gfx_cfg_get(__VV_CM_FONT);

    if (sz < 0) sz = 0;
    if (sz > 100) sz = 100;
    __vv_lay_w = 400u + (u32)sz * 12u / 10u;
    __vv_lay_h = 320u + (u32)sz;
    __vv_lay_row_h = lb ? 30u : 21u;
    __vv_font_scale = (fs >= 50) ? 2u : 1u;
}

/* v16: menu row view-model -- build (cfg -> view) is split from draw (pixels). */
enum {
    __VV_VM_SWITCH_OFF = 0,
    __VV_VM_SWITCH_ON  = 1,
    __VV_VM_SLIDER     = 2,
    __VV_VM_SELECT     = 3,
    __VV_VM_COLOR      = 4,
};

/* v16: virtual VV UI action table (id -> act/arg/msg). Adding a virtual
 * button = one row here; touch code stays generic. */
enum {
    __VV_ACT_MSG = 1,    /* show msg */
    __VV_ACT_SUB,        /* open sub panel (arg) */
    __VV_ACT_SUB_LOAD,   /* reload custom list then open sub panel (arg) */
    __VV_ACT_CFG_LOAD,   /* __cfg_load() + msg */
    __VV_ACT_CFG_SAVE,   /* __cfg_save() + msg */
    __VV_ACT_CFG_RESET,  /* __cfg_reset_defaults() + msg */
    __VV_ACT_CFG_AUTO,   /* toggle __NC_ASAVE + msg */
    __VV_ACT_CRC,        /* show CRC OK / FAIL */
    __VV_ACT_CSTM_EN,    /* show cfg58 CSTM ON/OFF */
    __VV_ACT_CSTM_SHOW,  /* show next custom item name */
    __VV_ACT_CSTM_ADD,   /* add next loot pool item */
    __VV_ACT_CSTM_DEL,   /* delete first custom loot */
    __VV_ACT_CSTM_CLADD, /* add next class pool item */
    __VV_ACT_CSTM_CLDEL, /* delete first custom class */
    __VV_ACT_CSTM_CLEAR, /* clear both custom lists */
    __VV_ACT_DEC_FLASH,  /* toggle __NC_DEC_FLASH + msg */
    __VV_ACT_DEC_ARRAY,  /* toggle __NC_DEC_ARRAY + msg */
};


/* v16: switch side-effect table (id -> callback/msg); one row per switch. */
enum {
    __VV_TGL_AIM_EN = 1,
    __VV_TGL_RECOIL_EN,
    __VV_TGL_MSG,
};

extern int  __aux_game_alive(void);
extern void __aux_set_aim_en(int enable);
extern void __aux_set_recoil_en(int enable);

void __gfx_vv_row(struct iosys_map *map, const struct drm_framebuffer *fb,
                        u32 fourcc, u32 x, u32 y, u32 w, const char *label,
                        s32 kind, s32 val, u32 title_color)
{
    u32 sw = 30, sh = 14, sx = x + w - sw - 4, sy = y + 3;
    u32 txt = __gfx_pixel(__ZQ_VV_TXT, fourcc);
    u32 chk = __gfx_pixel(__ZQ_VV_CHECK, fourcc);
    __gfx_draw_menu_small(map, fb, x + 2, y + 2, label,
                         title_color ? title_color : txt);
    if (kind == 2 || kind == 1) {
        u32 bg = (kind == 2) ? __gfx_pixel(__ZQ_VV_ON, fourcc)
                             : __gfx_pixel(__ZQ_VV_OFF, fourcc);
        u32 knob = (kind == 2) ? __gfx_pixel(__ZQ_VV_DOT_ON, fourcc)
                               : __gfx_pixel(__ZQ_VV_DOT_OFF, fourcc);
        __gfx_glass_card(map, fb, sx, sy, sw, sh, 7, bg, 240, 0);
        __gfx_glass_card(map, fb, sx + (kind == 2 ? 18 : 2), sy + 2,
                        10, 10, 5, knob, 250, 0);
        if (kind == 2) {
            __gfx_box(map, fb, sx + 20, sy + 6, 2, 2, chk, 1);
            __gfx_box(map, fb, sx + 22, sy + 7, 2, 2, chk, 1);
            __gfx_box(map, fb, sx + 24, sy + 5, 2, 2, chk, 1);
        }
    } else if (kind == 3) {
        /* full-width precision bar on its own lower line; label and value on top */
        u32 bar_x = x + 4, bar_y = y + 15, bar_w = w - 8, bar_h = 3;
        s32 vmin = __gfx_slider_min((u32)val);
        s32 vmax = __gfx_slider_max((u32)val);
        u32 pct = 0, kx;
        u32 rail = __gfx_pixel(__ZQ_VV_OFF, fourcc);
        u32 fill = __gfx_pixel(__ZQ_VV_ON, fourcc);
        u32 knob = __gfx_pixel(__ZQ_VV_CHECK, fourcc);
        s32 cv = __gfx_cfg_get((u32)val);
        char vs[16];
        if (vmax > vmin)
            pct = (u32)(((s64)(cv - vmin) * 100) / (vmax - vmin));
        if (pct > 100) pct = 100;
        kx = bar_x + (bar_w * pct / 100);
        if (kx > bar_x + bar_w - 4) kx = bar_x + bar_w - 4;
        __gfx_slider_val_str((u32)val, cv, vs, sizeof(vs));
        __gfx_draw_text(map, fb, x + w - 6 - (u32)(strlen(vs) * 6), y + 2,
                       (const u8 *)vs, (int)strlen(vs),
                       __gfx_pixel(__ZQ_VV_VAL, fourcc), 1);
        __gfx_glass_card(map, fb, bar_x, bar_y, bar_w, bar_h, 1, rail, 240, 0);
        if (pct)
            __gfx_glass_card(map, fb, bar_x, bar_y,
                            kx - bar_x, bar_h, 1, fill, 245, 0);
        __gfx_glass_card(map, fb, kx - 3, bar_y - 2, 7, 7, 3, knob, 250, 0);
    }
}

void __gfx_slider_val_str(u32 cid, s32 v, char *out, u32 cap)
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

struct __vv_sld_def {
    u16 id;
    u16 flags;
    s32 min;
    s32 max;
    s32 step;
};

const struct __vv_sld_def __vv_sld_defs[] = {
    { 48, 0, 0, 100, 1 },
    { 49, 0, 0, 100, 1 },
    { 50, 0, 0, 9, 1 },
    { 51, 0, 0, 9, 1 },
    { 52, 0, 0, 9, 1 },
    { 59, 0, 1, 3, 1 },
    { 61, 0, 0, 9, 1 },
    { 64, __VV_SLD_F_AIMPROF, 0, 100, 1 },
    { 65, __VV_SLD_F_AIMPROF, 0, 100, 1 },
    { 66, __VV_SLD_F_AIMPROF, 0, 100, 1 },
    { 67, __VV_SLD_F_AIMPROF, 0, 100, 1 },
    { 68, __VV_SLD_F_AIMPROF, 0, 100, 1 },
    { 69, __VV_SLD_F_AIMPROF, 0, 100, 1 },
    { 70, __VV_SLD_F_AIMPROF, 0, 100, 1 },
    { 71, __VV_SLD_F_AIMPROF, 0, 100, 1 },
    { 88, 0, 25, 200, 1 },
    { 101, 0, 0, 9, 1 },
    { 103, 0, 1000, 3000, 1000 },
    { 104, 0, 6, NOVA_TRAIL_MAX, 1 },
    { 106, 0, 1000, 3000, 1000 },
    { 107, 0, 1, 120, 1 },
    { 109, 0, 1, 3000, 1000 },
    { 110, 0, 1, 120, 1 },
    { 112, 0, 1000, 3000, 1000 },
    { 113, 0, 1, 120, 1 },
    { 114, 0, 0, 100, 1 },
    { 115, 0, 0, 9, 1 },
    { 116, 0, 0, 9, 1 },
    { 117, 0, 0, 9, 1 },
    { 118, 0, 0, 9, 1 },
    { 120, 0, 5000, 600000, 1000 },
    { 121, 0, 5000, 800000, 1000 },
    { 122, 0, 0, 100000, 1000 },
    { 124, 0, 0, 100, 1 },
    { 141, 0, 0, 100, 100 },
    { 143, 0, 0, 1000, 100 },
    { 147, 0, 0, 100, 100 },
    { 334, 0, 0, 100, 100 },
    { 335, 0, 0, 100, 100 },
    { 336, 0, 0, 100, 100 },
    { 337, 0, 0, 100, 100 },
    { 338, 0, 0, 100, 100 },
    { 339, 0, 0, 600, 100 },
    { 340, 0, 0, 600, 100 },
    { 341, 0, 0, 600, 100 },
    { 342, 0, 0, 600, 100 },
    { 343, 0, 0, 600, 100 },
    { 344, 0, 0, 100, 100 },
    { 345, 0, 0, 100, 100 },
    { 346, 0, 0, 100, 100 },
    { 347, 0, 0, 100, 100 },
    { 348, 0, 0, 100, 100 },
    { 349, 0, 0, 100, 100 },
    { 350, 0, 0, 4, 100 },
    { 351, 0, 0, 4, 100 },
    { 352, 0, 0, 4, 100 },
    { 354, 0, 0, 100, 100 },
    { 364, 0, 0, 100, 100 },
    { 367, 0, 0, 100, 100 },
    { 368, 0, 0, 100, 100 },
    { 369, 0, 0, 4, 100 },
    { 371, 0, 0, 9, 1 },
    { 372, 0, 0, 9, 1 },
    { 373, 0, 0, 4000, 100 },
    { 374, 0, 0, 8000, 100 },
    { 375, 0, 0, 10000, 100 },
    { 376, 0, 0, 9, 1 },
    { 377, 0, 0, 1, 1 },
    { 394, 0, 0, 100, 1 },
    { 395, 0, 0, 100, 1 },
};

const struct __vv_sld_def *__gfx_sld_def(u32 cid)
{
    u32 i;

    for (i = 0; i < sizeof(__vv_sld_defs) / sizeof(__vv_sld_defs[0]); i++)
        if (__vv_sld_defs[i].id == (u16)cid)
            return &__vv_sld_defs[i];
    return NULL;
}

s32 __gfx_slider_min(u32 cid)
{
    const struct __vv_sld_def *d = __gfx_sld_def(cid);

    return d ? d->min : 0;
}
s32 __gfx_slider_max(u32 cid)
{
    const struct __vv_sld_def *d = __gfx_sld_def(cid);

    return d ? d->max : 100;
}
s32 __gfx_slider_step_size(u32 cid)
{
    const struct __vv_sld_def *d = __gfx_sld_def(cid);

    return d ? d->step : 1;
}
void __gfx_slider_set(u32 cid, s32 v)
{
    const struct __vv_sld_def *d = __gfx_sld_def(cid);
    s32 lo = __gfx_slider_min(cid), hi = __gfx_slider_max(cid);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    __gfx_cfg_set(cid, v);
    if (d && (d->flags & __VV_SLD_F_AIMPROF)) __gfx_sync_aim_profile();
}

/* ---- VV 9-rail x 3-card faithful layout (      9  ) ---- */
/* pure-kernel sub-popup: 0=none, 1=SMG, 2=gun, 3=attach, 4=ammo */
void __gfx_vv_set_msg(const char *s);
u32 __gfx_vv_sub_id;
u32 __gfx_vv_sub_scroll;
u32 __gfx_palette_open;
u32 __gfx_palette_target;
u32 __gfx_palette_custom_lk;   /* 0=cfg palette, 1=custom loot, 2=custom lock */
u32 __gfx_palette_custom_max;  /* bit31=all rows, else single row index+1 */
char __gfx_vv_cfg_msg[24] = "LOCAL CFG READY";

/* VV palette board: click a color item -> pop 10-swatch + RGB strip,
 * drag onto the wanted color, writes that item's cfg id directly (no slider). */
#define __ZQ_PAL_BX    (__ZQ_PANEL_X + 34)
#define __ZQ_PAL_BY    (__ZQ_PANEL_Y + 70)
#define __ZQ_PAL_BW    (__ZQ_PANEL_W - 68)
#define __ZQ_PAL_BH    186
#define __ZQ_PAL_SW     34
#define __ZQ_PAL_GAP    6
void __gfx_palette_paint(struct iosys_map *map,
                               const struct drm_framebuffer *fb, u32 fourcc)
{
    u32 x, i, cid = READ_ONCE(__gfx_palette_target);
    u32 cmode = READ_ONCE(__gfx_palette_custom_lk);
    const struct __vv_item *it = NULL;
    s32 cur = cmode ? cid : __gfx_cfg_get(cid);
    __gfx_glass_card(map, fb, __ZQ_PAL_BX, __ZQ_PAL_BY,
                    __ZQ_PAL_BW, __ZQ_PAL_BH, 8,
                    __gfx_pixel(__ZQ_VV_BG, fourcc), 240,
                    __gfx_pixel(__ZQ_VV_VAL, fourcc));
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
    __gfx_draw_menu_small(map, fb, __ZQ_PAL_BX + 8, __ZQ_PAL_BY + 8,
                         cmode ? "COLOR ALL ROWS" : (it ? it->label : "COLOR"),
                         __gfx_pixel(__ZQ_VV_TXT, fourcc));
    /* row 1: 10 VV palette swatches */
    for (i = 0; i < NOVA_PALETTE_N && __cfg_palette; i++) {
        u32 sx = __ZQ_PAL_BX + 10 + i * (__ZQ_PAL_SW + __ZQ_PAL_GAP);
        u32 p = __cfg_palette[i];
        __gfx_glass_card(map, fb, sx, __ZQ_PAL_BY + 34, __ZQ_PAL_SW, 34, 5,
                        __gfx_pixel(p, fourcc), 255,
                        (s32)cur == (s32)i ? __gfx_pixel(__ZQ_VV_CHECK, fourcc) : 0);
    }
    /* row 2: continuous RGB strip; drag onto any color to pick nearest palette entry */
    for (x = 0; x < __ZQ_PAL_BW - 20; x++) {
        u32 c = (x * 0xffffffu) / (__ZQ_PAL_BW - 20);
        u32 r = (c >> 16) & 0xffu, g = (c >> 8) & 0xffu, b = c & 0xffu;
        u32 px = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
        __gfx_box(map, fb, __ZQ_PAL_BX + 10 + x, __ZQ_PAL_BY + 86,
                 1, 52, __gfx_pixel(px, fourcc), 1);
    }
    __gfx_draw_menu_small(map, fb, __ZQ_PAL_BX + 10, __ZQ_PAL_BY + 148,
                         "DRAG OR TAP COLOR", __gfx_pixel(__ZQ_VV_VAL, fourcc));
}

void __gfx_palette_pick(u32 x, u32 y)
{
    u32 cid = READ_ONCE(__gfx_palette_target), best = 0, bd = 0xffffffffu, j;
    u32 cmode = READ_ONCE(__gfx_palette_custom_lk);
    u32 sw_from = __ZQ_PAL_BX + 10, sw_to = sw_from +
                  NOVA_PALETTE_N * (__ZQ_PAL_SW + __ZQ_PAL_GAP);
    u32 r, g, b;
    if (!__cfg_palette) return;
    /* direct swatch tap */
    if ((u32)y >= __ZQ_PAL_BY + 34 && (u32)y < __ZQ_PAL_BY + 68 &&
        (u32)x >= sw_from && (u32)x < sw_to) {
        u32 i = ((u32)x - sw_from) / (__ZQ_PAL_SW + __ZQ_PAL_GAP);
        if (i < NOVA_PALETTE_N && (u32)x - sw_from <
            i * (__ZQ_PAL_SW + __ZQ_PAL_GAP) + __ZQ_PAL_SW) {
            if (cmode) {
                u32 max = READ_ONCE(__gfx_palette_custom_max);
                int lk = (cmode == 2);
                if (max & 0x80000000u) {
                    u32 k, n = max & 0x7fffffffu;
                    for (k = 0; k < n; k++)
                        __cfg_vv_custom_set_color(lk, k, i);
                } else if (max)
                    __cfg_vv_custom_set_color(lk, max - 1, i);
            } else __gfx_cfg_set(cid, (s32)i);
            __gfx_vv_set_msg("COLOR SET");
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
        u32 p = __cfg_palette[j];
        u32 pr = (p >> 16) & 0xffu, pg = (p >> 8) & 0xffu, pb = p & 0xffu;
        u32 d = (r > pr ? r - pr : pr - r) +
                (g > pg ? g - pg : pg - g) +
                (b > pb ? b - pb : pb - b);
        if (d < bd) { bd = d; best = j; }
    }
    if (cmode) {
        u32 max = READ_ONCE(__gfx_palette_custom_max);
        int lk = (cmode == 2);
        if (max & 0x80000000u) {
            u32 k, n = max & 0x7fffffffu;
            for (k = 0; k < n; k++)
                __cfg_vv_custom_set_color(lk, k, best);
        } else if (max)
            __cfg_vv_custom_set_color(lk, max - 1, best);
    } else __gfx_cfg_set(cid, (s32)best);
    __gfx_vv_set_msg("COLOR SET");
}

bool __gfx_palette_touch(int x, int y, int dy)
{
    if (!READ_ONCE(__gfx_palette_open)) return false;
    if ((u32)y < __ZQ_PAL_BY || (u32)y >= __ZQ_PAL_BY + __ZQ_PAL_BH ||
        (u32)x < __ZQ_PAL_BX || (u32)x >= __ZQ_PAL_BX + __ZQ_PAL_BW)
        WRITE_ONCE(__gfx_palette_open, 0);
    else
        __gfx_palette_pick((u32)x, (u32)y);
    return true;
}

const char *const __gfx_vv_sub_titles[11] = {
    "", "冲锋枪", "枪", "配件", "子弹", "绘制风格", "人物风格", "自定义物资", "自定义锁",
    "瞄准部位", "触发方式"
};
const char *const __gfx_vv_aim_part_opts[] = { "头", "胸", "腿", "脚", "准心最近" };
const char *const __gfx_vv_aim_trig_opts[] = { "开火自瞄", "开镜自瞄", "开火开镜自瞄" };
#define __NC_VV_AIM_PART_UI 10052
#define __NC_VV_AIM_TRIG_UI 10053
#define __ZQ_VV_STYLE_SUB_BEGIN 5
const char *const *__gfx_vv_style_list(u32 id, u32 *pn)
{
    if (id == 5) { *pn = __VV_STYLE_ITEMS_N;  return __vv_style_items; }
    if (id == 6) { *pn = __VV_PERSON_ITEMS_N; return __vv_person_items; }
    if (id == 9) { *pn = 5; return __gfx_vv_aim_part_opts; }
    if (id == 10) { *pn = 3; return __gfx_vv_aim_trig_opts; }
    *pn = 0; return NULL;
}
u32 __gfx_vv_style_cid(u32 id)
{
    if (id == 5) return 222u;
    if (id == 9) return 164u;
    if (id == 10) return __NC_AIM_TRIG;
    return 220u;
}
const struct __vv_sub_item *__gfx_vv_sub_table(u32 id, u32 *pn)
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
const char *const __gfx_vv_loot_pool[] = {
    "M416", "M762", "AKM", "AWM", "Kar98K", "Groza", "P90", "UZI",
    "9毫米子弹", "5.56毫米子弹", "7.62毫米子弹", ".300马格南子弹",
    "三级头", "三级甲", "医疗箱", "肾上腺素", "急救包", "能量饮料",
    "8倍镜", "4倍镜", "红点瞄准镜", "消音器", "快速扩容弹匣"
};
const char *const __gfx_vv_class_pool[] = {
    "空投", "盒子", "枪械", "药品", "子弹", "配件", "倍镜", "载具"
};
u32 __gfx_vv_loot_cur, __gfx_vv_class_cur;
#define __VV_TITLE_H    22
#define __VV_ROWS       14
#define __VV_STRIDE     28
#define __VV_CARD_TOP   (__ZQ_GRID_Y + __VV_TITLE_H)
#define __VV_CARD_GAP   4
#define __VV_CARD_W     ((__ZQ_PANEL_W - __ZQ_SIDE_W - 8 - 2 * __VV_CARD_GAP) / 3)
#define __VV_CARD_X(c)  (__ZQ_GRID_X + (c) * (__VV_CARD_W + __VV_CARD_GAP))

const struct __vv_item *__vv_item_at(u32 rail, u32 card, u32 row)
{
    if (rail >= __VV_RAILS || card >= 3) return NULL;
    if (row >= __vv_cards[rail][card].n) return NULL;
    return &__vv_cards[rail][card].items[row];
}

u32 __vv_max_scroll(u32 rail)
{
    u32 c, mx = 0;
    for (c = 0; c < 3; c++)
        if (__vv_cards[rail][c].n > mx) mx = __vv_cards[rail][c].n;
    return mx > __VV_ROWS ? mx - __VV_ROWS : 0;
}

void __gfx_vv_rail(struct iosys_map *map, const struct drm_framebuffer *fb,
                         u32 fourcc, u32 active)
{
    u32 y = __ZQ_GRID_Y, i;
    __gfx_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + __ZQ_TAB_H,
                    __ZQ_SIDE_W - 2, __ZQ_PANEL_H - __ZQ_TAB_H - 4,
                    4, __gfx_pixel(__ZQ_VV_RAIL, fourcc), 210, 0);
    for (i = 0; i < __VV_RAILS; i++) {
        u32 cy = y + i * __VV_STRIDE + 4;
        u32 sel = (i == active);
        u32 col = sel ? __gfx_pixel(__ZQ_VV_TXT, fourcc)
                      : __gfx_pixel(__ZQ_VV_SUB, fourcc);
        if (sel) {
            __gfx_box(map, fb, __ZQ_PANEL_X + 4, cy - 2,
                     3, 20, __gfx_pixel(__ZQ_VV_VAL, fourcc), 1);
            __gfx_glass_card(map, fb, __ZQ_PANEL_X + 9, cy - 2,
                            __ZQ_SIDE_W - 14, 20, 3,
                            __gfx_pixel(__ZQ_VV_RAIL_SEL, fourcc), 220, 0);
        }
        __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + 16, cy + 1,
                             __vv_rail_names[i], col);
    }
    /* status readout at rail bottom-left (shared by all games):
     * FPS / temp / game-alive, 3 stacked mini lines */
    {
        char l1[16], l2[16], l3[16];
        s32 f = __gfx_hok_fps;
        s32 t = __gfx_hok_temp_mc / 1000;
        u32 n1 = 0, n2 = 0, n3 = 0;
        u32 cy = __ZQ_PANEL_Y + __ZQ_PANEL_H - 52;
        if (f < 0) f = 0;
        if (f > 999) f = 999;
        memcpy(l1, "FPS ", 4); n1 = 4;
        if (f >= 100) { l1[n1++] = (char)('0' + f / 100); f %= 100; }
        if (f >= 10 || n1 > 4) { l1[n1++] = (char)('0' + f / 10); f %= 10; }
        l1[n1++] = (char)('0' + f);
        l1[n1] = 0;
        if (t < 0) t = 0;
        if (t > 999) t = 999;
        memcpy(l2, "TMP ", 4); n2 = 4;
        if (t >= 100) { l2[n2++] = (char)('0' + t / 100); t %= 100; }
        if (t >= 10 || n2 > 4) { l2[n2++] = (char)('0' + t / 10); t %= 10; }
        l2[n2++] = (char)('0' + t);
        l2[n2++] = 'C';
        l2[n2] = 0;
        memcpy(l3, __aux_game_alive && __aux_game_alive() ? "ACT" : "IDL", 3);
        n3 = 3;
        l3[n3] = 0;
        __gfx_draw_text(map, fb, __ZQ_PANEL_X + 8, cy,
                       (const u8 *)l1, (int)n1,
                       __gfx_pixel(__ZQ_VV_VAL, fourcc), 1);
        __gfx_draw_text(map, fb, __ZQ_PANEL_X + 8, cy + 14,
                       (const u8 *)l2, (int)n2,
                       __gfx_pixel(__ZQ_VV_VAL, fourcc), 1);
        __gfx_draw_text(map, fb, __ZQ_PANEL_X + 8, cy + 28,
                       (const u8 *)l3, (int)n3,
                       __aux_game_alive && __aux_game_alive() ?
                           __gfx_pixel(0xff19f0c8, fourcc) :
                           __gfx_pixel(0xffff5050, fourcc), 1);
    }
}

void __gfx_vv_paint_sub(struct iosys_map *map,
                              const struct drm_framebuffer *fb, u32 fourcc,
                              u32 sub, u32 scroll)
{
    const struct __vv_sub_item *tab;
    u32 n, vis, r, sx, sy, cx, sw, sh;
    u32 vscroll = scroll;
    u32 bg  = __gfx_pixel(__ZQ_VV_BG, fourcc);
    u32 bd  = __gfx_pixel(__ZQ_VV_EDGE, fourcc);
    u32 hd  = __gfx_pixel(__ZQ_VV_HEAD, fourcc);
    u32 txt = __gfx_pixel(__ZQ_VV_TXT, fourcc);
    u32 val = __gfx_pixel(__ZQ_VV_VAL, fourcc);
    u32 sep = __gfx_pixel(__ZQ_VV_SEP, fourcc);
    const char *const *slist = __gfx_vv_style_list(sub, &n);
    if (sub == 7 || sub == 8) {
        /* VV custom list: file lines + toggle + color chip */
        int lk = (sub == 8) ? 1 : 0;
        u32 max = lk ? __vv_custom_lock_n : __vv_custom_loot_n;
        struct __vv_custom_row *arr = lk ? __vv_custom_lock : __vv_custom_loot;
        __gfx_glass_card(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                        __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg, 232, bd);
        __gfx_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                        __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, 6, hd, 220, 0);
        __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + 12, __ZQ_PANEL_Y + 10,
                             __gfx_vv_sub_titles[sub], val);
        __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + 140, __ZQ_PANEL_Y + 10,
                             "返回  ←", txt);
        __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + 300, __ZQ_PANEL_Y + 10,
                             "刷新列表", txt);
        __gfx_box(map, fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + __ZQ_TAB_H,
                 __ZQ_PANEL_W - 12, 1, sep, 1);
        sx = __ZQ_PANEL_X + 10;
        sy = __ZQ_PANEL_Y + __ZQ_TAB_H + 8;
        sw = (__ZQ_PANEL_W - 24) / 2;
        sh = 24;
        vscroll = READ_ONCE(__gfx_vv_sub_scroll);
        vis = max > vscroll ? max - vscroll : 0;
        if (vis > 28) vis = 28;
        for (r = 0; r < vis; r++) {
            u32 idx = vscroll + r, c = r / 14, row = r % 14;
            u32 col = __cfg_vv_custom_color(lk, idx);
            cx = sx + c * sw;
            if (__cfg_palette && col < NOVA_PALETTE_N)
                __gfx_vv_row(map, fb, fourcc, cx, sy + row * sh, sw - 4,
                            arr[idx].name, arr[idx].on ? 2 : 1, 0,
                            __gfx_pixel(__cfg_palette[col], fourcc));
            else
                __gfx_vv_row(map, fb, fourcc, cx, sy + row * sh, sw - 4,
                            arr[idx].name, arr[idx].on ? 2 : 1, 0, 0);
        }
        return;
    }
    if (sub >= __ZQ_VV_STYLE_SUB_BEGIN) {
        /* style single-choice list: same arrow popup look as VV */
        s32 cur = __gfx_cfg_get(__gfx_vv_style_cid(sub));
        if (!slist || !n) return;
        __gfx_glass_card(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                        __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg, 232, bd);
        __gfx_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                        __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, 6, hd, 220, 0);
        __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + 12, __ZQ_PANEL_Y + 10,
                             __gfx_vv_sub_titles[sub], val);
        __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + 140, __ZQ_PANEL_Y + 10,
                             "返回  ←", txt);
        __gfx_box(map, fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + __ZQ_TAB_H,
                 __ZQ_PANEL_W - 12, 1, sep, 1);
        sx = __ZQ_PANEL_X + 10;
        sy = __ZQ_PANEL_Y + __ZQ_TAB_H + 8;
        sw = (__ZQ_PANEL_W - 24) / 2;
        sh = 26;
        for (r = 0; r < n; r++) {
            u32 c = r / 6, row = r % 6;
            cx = sx + c * sw;
            __gfx_vv_row(map, fb, fourcc, cx, sy + row * sh, sw - 4,
                        slist[r], (s32)r == cur ? 2 : 1, 0, 0);
        }
        return;
    }
    tab = __gfx_vv_sub_table(sub, &n);
    if (!tab || !n) return;
    __gfx_glass_card(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                    __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg, 232, bd);
    __gfx_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                    __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, 6, hd, 220, 0);
    __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + 12, __ZQ_PANEL_Y + 10,
                         __gfx_vv_sub_titles[sub], val);
    __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + 140, __ZQ_PANEL_Y + 10,
                         "返回  ←", txt);
    __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + 300, __ZQ_PANEL_Y + 10,
                         "全选 / 清空", txt);
    __gfx_box(map, fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + __ZQ_TAB_H,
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
        s32 on = __cfg_vv_sub_get(sub - 1, it->bit);
        cx = sx + c * sw;
        __gfx_vv_row(map, fb, fourcc, cx, sy + row * sh, sw - 4,
                    it->name, on ? 2 : 1, 0, 0);
    }
}

struct __vv_row_vm {
    const char *label;
    u8 mode;
    u16 cfg_id;
    s32 val;
};

void __gfx_vv_build_row(const struct __vv_item *it, struct __vv_row_vm *vm)
{
    s32 v = __gfx_cfg_get(it->cfg_id);

    vm->label = it->label;
    vm->cfg_id = it->cfg_id;
    vm->val = v;
    if (it->kind == 3) {
        vm->mode = __VV_VM_COLOR;
        vm->val = (v >= 0 && v < NOVA_PALETTE_N) ? v : 0;
    } else if (it->kind == 2) {
        vm->mode = __VV_VM_SELECT;
    } else if (it->cfg_id == __NC_VV_SOFTLK_UI ||
               it->cfg_id == __NC_VV_HUMANHAND_UI) {
        vm->mode = __VV_VM_SWITCH_ON;
        vm->val = (s32)__gfx_cfg_get(it->cfg_id == __NC_VV_SOFTLK_UI
                                     ? __NC_SOFTLK : __NC_HUMANHAND);
    } else if (it->kind == 1) {
        vm->mode = __VV_VM_SLIDER;
    } else {
        vm->mode = (it->kind == 0 && v) ? __VV_VM_SWITCH_ON : __VV_VM_SWITCH_OFF;
    }
}

void __gfx_vv_draw_row(struct iosys_map *map, const struct drm_framebuffer *fb,
                              u32 fourcc, u32 x, u32 y, u32 w,
                              const struct __vv_row_vm *vm)
{
    if (vm->mode == __VV_VM_COLOR) {
        u32 ci = (vm->val >= 0 && vm->val < NOVA_PALETTE_N) ? (u32)vm->val : 0u;
        __gfx_vv_row(map, fb, fourcc, x, y, w, vm->label, 0, 0, 0);
        __gfx_glass_card(map, fb, x + w - 34, y + 3, 30, 14, 5,
                         __gfx_pixel(__cfg_palette ? __cfg_palette[ci] : 0xff00e5ffu,
                                     fourcc), 255, 0);
    } else if (vm->mode == __VV_VM_SELECT) {
        __gfx_vv_row(map, fb, fourcc, x, y, w, vm->label, 0, 0,
                     __gfx_pixel(__ZQ_VV_VAL, fourcc));
        __gfx_draw_menu_small(map, fb, x + w - 24, y + 2, ">",
                              __gfx_pixel(__ZQ_VV_VAL, fourcc));
    } else if (vm->mode == __VV_VM_SLIDER) {
        __gfx_vv_row(map, fb, fourcc, x, y, w, vm->label, 3, (s32)vm->cfg_id, 0);
    } else if (vm->mode == __VV_VM_SWITCH_ON) {
        __gfx_vv_row(map, fb, fourcc, x, y, w, vm->label, 2, 0, 0);
    } else {
        __gfx_vv_row(map, fb, fourcc, x, y, w, vm->label, 1, 0, 0);
    }
}

void __gfx_vv_paint_menu(struct iosys_map *map,
                               const struct drm_framebuffer *fb, u32 fourcc,
                               u32 page, u32 scroll)
{
    __vv_lay_update();
    u32 c, r, bg, bd, hd, txt, val, sep;
    if (READ_ONCE(__gfx_palette_open)) {
        __gfx_palette_paint(map, fb, fourcc);
        return;
    }
    if (READ_ONCE(__gfx_vv_sub_id)) {
        __gfx_vv_paint_sub(map, fb, fourcc,
                          READ_ONCE(__gfx_vv_sub_id), READ_ONCE(__gfx_vv_sub_scroll));
        return;
    }
    {
        u32 a_bg = __ZQ_VV_BG, a_bd = __ZQ_VV_EDGE, a_hd = __ZQ_VV_HEAD;
        u32 a_txt = __ZQ_VV_TXT, a_val = __ZQ_VV_VAL, a_sep = __ZQ_VV_SEP;
        int th = __gfx_cfg_get(__VV_HOME_THEME);
        int tone = __gfx_cfg_get(__VV_HOME_TONE);
        /* v15: cfg246 theme (1 light / 2 blue / 3 red) + cfg247 tone
         * (RGB channel rotation on the accents). 0 = stock slate. */
        if (th == 1) {
            a_bg = 0xf0e6e2d8u; a_bd = 0xffb0a898u; a_hd = 0xffd8d2c4u;
            a_txt = 0xff202428u; a_val = 0xff5a4020u; a_sep = 0xffc4bcacu;
        } else if (th == 2) {
            a_bg = 0xf00c1420u; a_bd = 0xff263a5au; a_hd = 0xff14223au;
            a_txt = 0xffe2ecf8u; a_val = 0xff62a4e6u; a_sep = 0xff1a2a44u;
        } else if (th == 3) {
            a_bg = 0xf0180c0cu; a_bd = 0xff4a2020u; a_hd = 0xff2c1414u;
            a_txt = 0xfff2e2e2u; a_val = 0xffe28262u; a_sep = 0xff321818u;
        }
        if (tone) {
            a_bd = __gfx_tone_rot(a_bd, tone);
            a_val = __gfx_tone_rot(a_val, tone);
            a_sep = __gfx_tone_rot(a_sep, tone);
        }
        bg  = __gfx_pixel(a_bg, fourcc);
        bd  = __gfx_pixel(a_bd, fourcc);
        hd  = __gfx_pixel(a_hd, fourcc);
        txt = __gfx_pixel(a_txt, fourcc);
        val = __gfx_pixel(a_val, fourcc);
        sep = __gfx_pixel(a_sep, fourcc);
    }

    /* v15: cfg244 plate switch -- 1 drops the panel body fill (transparent). */
    __gfx_glass_card(map, fb, __ZQ_PANEL_X, __ZQ_PANEL_Y,
                    __ZQ_PANEL_W, __ZQ_PANEL_H, 10, bg,
                    __gfx_cfg_get(__VV_HOME_PLATE) ? 0u : 224u, bd);
    __gfx_glass_card(map, fb, __ZQ_PANEL_X + 2, __ZQ_PANEL_Y + 2,
                    __ZQ_PANEL_W - 4, __ZQ_TAB_H - 2, 6, hd, 218, 0);
    __gfx_box(map, fb, __ZQ_PANEL_X + 6, __ZQ_PANEL_Y + __ZQ_TAB_H,
             __ZQ_PANEL_W - 12, 1, sep, 1);
    __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + __ZQ_SIDE_W + 8,
                         __ZQ_PANEL_Y + 6, "VV 神力", val);
    __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + __ZQ_SIDE_W + 96,
                         __ZQ_PANEL_Y + 6,
                         __gfx_cfg_get(__NC_TRK_MODE) ? "危险模式" : "安全模式",
                         __gfx_cfg_get(__NC_TRK_MODE) ?
                         __gfx_pixel(__ZQ_VV_ON, fourcc) : txt);
    __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + __ZQ_SIDE_W + 168,
                         __ZQ_PANEL_Y + 6, __vv_rail_names[page], txt);
    __gfx_draw_menu_small(map, fb, __ZQ_PANEL_X + __ZQ_SIDE_W + 230,
                         __ZQ_PANEL_Y + 6, __gfx_vv_cfg_msg, val);
    /* v15: cfg153 VV corner badge; cfg240 hide-badge gate. */
    if (__gfx_cfg_get(__VV_VV_MENU_BADGE) && !__gfx_cfg_get(__VV_HOME_HIDE_BADGE)) {
        u32 vbx = __ZQ_PANEL_X + __ZQ_PANEL_W - 34;
        u32 vby = __ZQ_PANEL_Y + 5;
        __gfx_glass_card(map, fb, vbx, vby, 28, 16, 5, val, 235, 0);
        __gfx_draw_menu_small(map, fb, vbx + 9, vby + 4, "VV", bg);
    }
    __gfx_vv_rail(map, fb, fourcc, page);
    /* VV-style right scrollbar: thumb tracks __gfx_scroll / __vv_max_scroll */
    {
        u32 sx = __ZQ_PANEL_X + __ZQ_PANEL_W - 5;
        u32 sy = __VV_CARD_TOP, sh = __VV_ROWS * __ZQ_ROW_H;
        u32 mx = __vv_max_scroll(page), th = 28;
        s32 ty = (s32)sy;
        if (mx) ty += (s32)((sh - th) * scroll) / (s32)mx;
        __gfx_box(map, fb, sx, sy, 3, sh,
                 __gfx_pixel(__ZQ_VV_RAIL, fourcc), 1);
        __gfx_box(map, fb, sx - 1, (u32)ty, 5, th,
                 __gfx_pixel(__ZQ_VV_VAL, fourcc), 1);
    }

    for (c = 0; c < 3; c++) {
        u32 cx = __VV_CARD_X(c);
        u32 n  = __vv_cards[page][c].n;
        u32 vis = n > scroll ? n - scroll : 0;
        if (vis > __VV_ROWS) vis = __VV_ROWS;
        if (!__vv_cards[page][c].title[0]) continue;
        __gfx_glass_card(map, fb, cx, __ZQ_GRID_Y, __VV_CARD_W,
                        __VV_TITLE_H + vis * __ZQ_ROW_H + 4,
                        6, __gfx_pixel(__ZQ_VV_CARD, fourcc), 228, 0);
        __gfx_draw_menu_small(map, fb, cx + 6, __ZQ_GRID_Y + 3,
                             __vv_cards[page][c].title, val);
        __gfx_box(map, fb, cx + 4, __ZQ_GRID_Y + __VV_TITLE_H - 2,
                 __VV_CARD_W - 8, 1, sep, 1);
        for (r = 0; r < vis; r++) {
            const struct __vv_item *it = __vv_item_at(page, c, scroll + r);
            struct __vv_row_vm vm;
            if (!it) continue;
            __gfx_vv_build_row(it, &vm);
            __gfx_vv_draw_row(map, fb, fourcc, cx + 2,
                             __VV_CARD_TOP + r * __ZQ_ROW_H,
                             __VV_CARD_W - 4, &vm);
        }
    }
    /* v16: decrypt page -- VV-style "decrypt status & description" list */
    if (page == 9) {
        u32 sy = __VV_CARD_TOP + __VV_C_9_0_N * __ZQ_ROW_H + 8;
        u32 i;

        __gfx_draw_menu_small(map, fb, __ZQ_GRID_X + 4, sy, "解密状态与描述", val);
        sy += __ZQ_ROW_H;
        for (i = 0; i < NOVA_DEC_ITEM_N; i++) {
            const struct nova_dec_item *di = __dec_item(i);
            if (!di) continue;
            __gfx_draw_menu_small(map, fb, __ZQ_GRID_X + 8, sy, di->name, txt);
            sy += __ZQ_ROW_H;
            __gfx_draw_menu_small(map, fb, __ZQ_GRID_X + 12, sy,
                                 __dec_state_text(di->state), val);
            sy += __ZQ_ROW_H;
        }
    }
}

void __gfx_vv_set_msg(const char *s)
{
    u32 i;
    for (i = 0; i < sizeof(__gfx_vv_cfg_msg) - 1 && s[i]; i++)
        __gfx_vv_cfg_msg[i] = s[i];
    __gfx_vv_cfg_msg[i] = 0;
}

bool __gfx_vv_touch_sub(int x, int y, int dy)
{
    u32 sub = READ_ONCE(__gfx_vv_sub_id), n, mx, scroll, r, c, idx;
    const struct __vv_sub_item *tab;
    u32 sx = __ZQ_PANEL_X + 10, sy = __ZQ_PANEL_Y + __ZQ_TAB_H + 8;
    u32 sw = (__ZQ_PANEL_W - 24) / 2, sh = 24;
    const char *const *slist = __gfx_vv_style_list(sub, &n);
    if (sub == 7 || sub == 8) {
        int lk = (sub == 8) ? 1 : 0;
        u32 max = lk ? __vv_custom_lock_n : __vv_custom_loot_n;
        if ((u32)y < __ZQ_PANEL_Y + __ZQ_TAB_H) {
            if ((u32)x >= __ZQ_PANEL_X + 130 && (u32)x < __ZQ_PANEL_X + 240)
                WRITE_ONCE(__gfx_vv_sub_id, 0);
            else if ((u32)x >= __ZQ_PANEL_X + 290 && (u32)x < __ZQ_PANEL_X + 380) {
                if (1) __cfg_vv_custom_load();
                __gfx_vv_set_msg("LIST REFRESHED");
            } else if ((u32)x >= __ZQ_PANEL_X + 380) {
                /* open palette for current visible row's color (or all-rows batch) */
                u32 col = (max)
                          ? __cfg_vv_custom_color(lk, READ_ONCE(__gfx_vv_sub_scroll)) : 0;
                if (col >= NOVA_PALETTE_N) col = 0;
                WRITE_ONCE(__gfx_palette_custom_lk, lk ? 2u : 1u);
                WRITE_ONCE(__gfx_palette_custom_max, max | 0x80000000u);
                WRITE_ONCE(__gfx_palette_target, (s32)col);
                WRITE_ONCE(__gfx_palette_open, 1);
            }
            return true;
        }
        if (dy > 24 || dy < -24) {
            u32 mx = max > 28 ? max - 28 : 0;
            scroll = READ_ONCE(__gfx_vv_sub_scroll);
            WRITE_ONCE(__gfx_vv_sub_scroll,
                       dy < 0 ? (scroll < mx ? scroll + 1 : mx)
                              : (scroll ? scroll - 1 : 0));
            return true;
        }
        if ((u32)x < sx || (u32)y < sy) return false;
        c = ((u32)x - sx) / sw;
        if (c >= 2) return false;
        r = ((u32)y - sy) / 24;
        if (r >= 14) return false;
        scroll = READ_ONCE(__gfx_vv_sub_scroll);
        idx = scroll + c * 14 + r;
        if (idx >= max) return false;
        if ((u32)x >= sx + c * sw + sw - 44) {
            u32 col = (idx < max)
                      ? __cfg_vv_custom_color(lk, idx) : 0;
            if (col >= NOVA_PALETTE_N) col = 0;
            WRITE_ONCE(__gfx_palette_custom_lk, lk ? 2u : 1u);
            WRITE_ONCE(__gfx_palette_custom_max, idx + 1); /* single-row target */
            WRITE_ONCE(__gfx_palette_target, (s32)col);
            WRITE_ONCE(__gfx_palette_open, 1);
            return true;
        }
        if (1) __cfg_vv_custom_toggle(lk, idx);
        return true;
    }
    if (sub >= __ZQ_VV_STYLE_SUB_BEGIN) {
        /* style single choice: tap an option -> set cfg id, close popup */
        if ((u32)y < __ZQ_PANEL_Y + __ZQ_TAB_H) {
            if ((u32)x >= __ZQ_PANEL_X + 130 && (u32)x < __ZQ_PANEL_X + 240)
                WRITE_ONCE(__gfx_vv_sub_id, 0);
            return true;
        }
        if (!slist || (u32)x < sx || (u32)y < sy) return false;
        c = ((u32)x - sx) / sw;
        if (c >= 2) return false;
        r = ((u32)y - sy) / 26;
        idx = c * 6 + r;
        if (r >= 6 || idx >= n) return false;
        __gfx_cfg_set(__gfx_vv_style_cid(sub), (s32)idx);
        __gfx_vv_set_msg("STYLE SET");
        WRITE_ONCE(__gfx_vv_sub_id, 0);
        return true;
    }
    tab = __gfx_vv_sub_table(sub, &n);
    if (!tab || !n) return false;
    mx = n > 28 ? n - 28 : 0;
    scroll = READ_ONCE(__gfx_vv_sub_scroll);
    if (dy > 24 || dy < -24) {
        u32 ns = dy < 0 ? (scroll < mx ? scroll + 1 : mx)
                        : (scroll ? scroll - 1 : 0);
        WRITE_ONCE(__gfx_vv_sub_scroll, ns);
        return true;
    }
    if ((u32)y < __ZQ_PANEL_Y + __ZQ_TAB_H) {
        if ((u32)y >= __ZQ_PANEL_Y && (u32)x >= __ZQ_PANEL_X + 130 &&
            (u32)x < __ZQ_PANEL_X + 240) {
            WRITE_ONCE(__gfx_vv_sub_id, 0);
            WRITE_ONCE(__gfx_vv_sub_scroll, 0);
            return true;
        }
        if ((u32)y >= __ZQ_PANEL_Y && (u32)x >= __ZQ_PANEL_X + 290) {
            if (1) {
                __cfg_vv_sub_all(sub - 1, 1);
                __gfx_vv_set_msg("SUB ALL ON");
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
        __cfg_vv_sub_toggle(sub - 1, tab[idx].bit);
    return true;
}

struct __vv_vact {
    u16 id;
    u8 act;
    u16 arg;
    const char *msg;
};

const struct __vv_vact __vv_vacts[] = {
    { __NC_VV_G_STYLE,      __VV_ACT_SUB, 5, 0 },
    { __NC_VV_G_PERSON,     __VV_ACT_SUB, 6, 0 },
    { __NC_VV_AIM_PART_UI,  __VV_ACT_SUB, 9, 0 },
    { __NC_VV_AIM_TRIG_UI,  __VV_ACT_SUB, 10, 0 },
    { __NC_VV_G_CSTM_LOOT,  __VV_ACT_SUB_LOAD, 7, 0 },
    { __NC_VV_G_CSTM_LOCK,  __VV_ACT_SUB_LOAD, 8, 0 },
    { __NC_VV_CFG_READ,     __VV_ACT_MSG, 0, "LOCAL CFG READ" },
    { __NC_VV_CFG_VERIFY,   __VV_ACT_CRC, 0, 0 },
    { __NC_VV_CFG_RELOAD,   __VV_ACT_CFG_LOAD, 0, "CFG RELOADED" },
    { __NC_VV_CFG_SAVE,     __VV_ACT_CFG_SAVE, 0, "CFG SAVED" },
    { __NC_VV_CFG_RESET,    __VV_ACT_CFG_RESET, 0, "CFG RESET" },
    { __NC_VV_CFG_AUTO,     __VV_ACT_CFG_AUTO, 0, "AUTO SAVE TOGGLED" },
    { __NC_VV_CFG_INFO,     __VV_ACT_MSG, 0, "NO GAME MEM READ" },
    { __NC_VV_CSTM_EN,      __VV_ACT_CSTM_EN, 0, 0 },
    { __NC_VV_CSTM_SHOW,    __VV_ACT_CSTM_SHOW, 0, 0 },
    { __NC_VV_CSTM_ADD,     __VV_ACT_CSTM_ADD, 0, 0 },
    { __NC_VV_CSTM_DEL,     __VV_ACT_CSTM_DEL, 0, "CSTM DEL" },
    { __NC_VV_CSTM_CLADD,   __VV_ACT_CSTM_CLADD, 0, 0 },
    { __NC_VV_CSTM_CLDEL,   __VV_ACT_CSTM_CLDEL, 0, "CLASS DEL" },
    { __NC_VV_CSTM_CLEAR,   __VV_ACT_CSTM_CLEAR, 0, "CSTM CLEARED" },
    { __NC_VV_ST_DUMP,      __VV_ACT_MSG, 0, "DUMP: LOCAL ONLY" },
    { __NC_VV_ST_CLEAR,     __VV_ACT_MSG, 0, "CACHE CLEARED" },
    { __NC_VV_DEC_FLASH,    __VV_ACT_DEC_FLASH, 0, 0 },
    { __NC_VV_DEC_ARRAY,    __VV_ACT_DEC_ARRAY, 0, 0 },
};

void __gfx_vv_vact(u32 id)
{
    const struct __vv_vact *a = NULL;
    u32 i;

    for (i = 0; i < sizeof(__vv_vacts) / sizeof(__vv_vacts[0]); i++)
        if (__vv_vacts[i].id == (u16)id) { a = &__vv_vacts[i]; break; }
    if (!a) return;
    switch (a->act) {
    case __VV_ACT_MSG:
        if (a->msg) __gfx_vv_set_msg(a->msg);
        break;
    case __VV_ACT_SUB:
        WRITE_ONCE(__gfx_vv_sub_id, a->arg);
        WRITE_ONCE(__gfx_vv_sub_scroll, 0);
        break;
    case __VV_ACT_SUB_LOAD:
        if (1) __cfg_vv_custom_load();
        WRITE_ONCE(__gfx_vv_sub_id, a->arg);
        WRITE_ONCE(__gfx_vv_sub_scroll, 0);
        break;
    case __VV_ACT_CFG_LOAD:
        if (1) __cfg_load();
        if (a->msg) __gfx_vv_set_msg(a->msg);
        break;
    case __VV_ACT_CFG_SAVE:
        if (1) __cfg_save();
        if (a->msg) __gfx_vv_set_msg(a->msg);
        break;
    case __VV_ACT_CFG_RESET:
        __cfg_reset_defaults();
        if (a->msg) __gfx_vv_set_msg(a->msg);
        break;
    case __VV_ACT_CFG_AUTO:
        __gfx_cfg_set(__NC_ASAVE, __gfx_cfg_get(__NC_ASAVE) ? 0 : 1);
        if (a->msg) __gfx_vv_set_msg(a->msg);
        break;
    case __VV_ACT_CRC:
        __gfx_vv_set_msg((__cfg_vv_status(__NC_VV_ST_CRC)) ? "CRC OK" : "CRC FAIL");
        break;
    case __VV_ACT_CSTM_EN:
        __gfx_vv_set_msg(__gfx_cfg_get(58) ? "CSTM ON" : "CSTM OFF");
        break;
    case __VV_ACT_CSTM_SHOW: {
        char buf[24];
        u32 n = __cfg_vv_custom_count(0);
        if (n) {
            __cfg_vv_custom_get((__gfx_vv_loot_cur % n), 0, buf, sizeof(buf));
            __gfx_vv_set_msg(buf);
        } else {
            __gfx_vv_set_msg("CSTM EMPTY");
        }
        break;
    }
    case __VV_ACT_CSTM_ADD: {
        const char *s = __gfx_vv_loot_pool[__gfx_vv_loot_cur %
                        (sizeof(__gfx_vv_loot_pool) / sizeof(__gfx_vv_loot_pool[0]))];
        if (__cfg_vv_custom_add(s))
            __gfx_vv_set_msg("CSTM ADDED");
        __gfx_vv_loot_cur++;
        break;
    }
    case __VV_ACT_CSTM_DEL:
        if (1) __cfg_vv_custom_del(0);
        if (a->msg) __gfx_vv_set_msg(a->msg);
        break;
    case __VV_ACT_CSTM_CLADD: {
        const char *s = __gfx_vv_class_pool[__gfx_vv_class_cur %
                        (sizeof(__gfx_vv_class_pool) / sizeof(__gfx_vv_class_pool[0]))];
        if (__cfg_custom_class_add(s))
            __gfx_vv_set_msg("CLASS ADDED");
        __gfx_vv_class_cur++;
        break;
    }
    case __VV_ACT_CSTM_CLDEL:
        __cfg_custom_class_del(0);
        if (a->msg) __gfx_vv_set_msg(a->msg);
        break;
    case __VV_ACT_CSTM_CLEAR: {
        u32 n, m;
        n = __cfg_vv_custom_count(0);
        while (n--) __cfg_vv_custom_del(0);
        m = __cfg_vv_custom_count(1);
        while (m--) __cfg_custom_class_del(0);
        if (a->msg) __gfx_vv_set_msg(a->msg);
        break;
    }
    case __VV_ACT_DEC_FLASH: {
        s32 nv = __gfx_cfg_get(__NC_DEC_FLASH) ? 0 : 1;
        __gfx_cfg_set(__NC_DEC_FLASH, nv);
        __gfx_vv_set_msg(nv ? "FLASH DEC ON" : "FLASH DEC OFF");
        break;
    }
    case __VV_ACT_DEC_ARRAY: {
        s32 nv = __gfx_cfg_get(__NC_DEC_ARRAY) ? 0 : 1;
        __gfx_cfg_set(__NC_DEC_ARRAY, nv);
        __gfx_vv_set_msg(nv ? "ARRAY DEC ON" : "ARRAY DEC OFF");
        break;
    }
    default:
        break;
    }
}

struct __vv_tgl {
    u16 id;
    u8 act;
    const char *on;
    const char *off;
};

const struct __vv_tgl __vv_tgls[] = {
    { 12, __VV_TGL_AIM_EN, 0, 0 },
    { 13, __VV_TGL_RECOIL_EN, 0, 0 },
    { __NC_TRK_ENABLE, __VV_TGL_MSG, "TRACK ON", "TRACK OFF" },
    { __NC_DEC_FLASH, __VV_TGL_MSG, "FLASH FIX ON", "FLASH FIX OFF" },
    { __NC_DEC_COORD, __VV_TGL_MSG, "COORD FILTER ON", "COORD FILTER OFF" },
    { __NC_DEC_KEY, __VV_TGL_MSG, "KEY DEC ON", "KEY DEC OFF" },
    { __NC_DEC_OBJARR, __VV_TGL_MSG, "OBJARR DEC ON", "OBJARR DEC OFF" },
    { __NC_DEC_MODEL, __VV_TGL_MSG, "MODEL DEC ON", "MODEL DEC OFF" },
};

void __gfx_vv_tgl(u32 id, s32 nv)
{
    u32 i;

    for (i = 0; i < sizeof(__vv_tgls) / sizeof(__vv_tgls[0]); i++) {
        const struct __vv_tgl *t = &__vv_tgls[i];

        if (t->id != (u16)id) continue;
        if (t->act == __VV_TGL_AIM_EN) __aux_set_aim_en(nv);
        else if (t->act == __VV_TGL_RECOIL_EN) __aux_set_recoil_en(nv);
        else if (t->act == __VV_TGL_MSG)
            __gfx_vv_set_msg(nv ? t->on : t->off);
        break;
    }
}

bool __gfx_vv_touch(int x, int y, int dy)
{
    u32 page, scroll, mx, c, r, cx, half, id;
    __vv_lay_update();
    const struct __vv_item *it;
    if (READ_ONCE(__gfx_palette_open)) {
        if ((u32)y < __ZQ_PAL_BY || (u32)y >= __ZQ_PAL_BY + __ZQ_PAL_BH ||
            (u32)x < __ZQ_PAL_BX || (u32)x >= __ZQ_PAL_BX + __ZQ_PAL_BW)
            WRITE_ONCE(__gfx_palette_open, 0);
        else
            __gfx_palette_touch(x, y, dy);
        return true;
    }
    if (READ_ONCE(__gfx_vv_sub_id))
        return __gfx_vv_touch_sub(x, y, dy);
    if ((u32)y < __ZQ_PANEL_Y + __ZQ_TAB_H) return false;
    /* left rail click -> switch category */
    if ((u32)x >= __ZQ_PANEL_X + 2 && (u32)x < __ZQ_PANEL_X + __ZQ_SIDE_W) {
        u32 t = (u32)(y - __ZQ_GRID_Y) / __VV_STRIDE;
        if (t < __VV_RAILS) {
            WRITE_ONCE(__gfx_page, t);
            WRITE_ONCE(__gfx_scroll, 0);
            return true;
        }
        return false;
    }
    page = READ_ONCE(__gfx_page) % __VV_RAILS;
    mx = __vv_max_scroll(page);
    scroll = READ_ONCE(__gfx_scroll);
    if (scroll > mx) scroll = mx;
    if (dy > 24 || dy < -24) {
        u32 ns = dy < 0 ? (scroll < mx ? scroll + 1 : mx) :
                          (scroll ? scroll - 1 : 0);
        WRITE_ONCE(__gfx_scroll, ns);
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
            WRITE_ONCE(__gfx_vv_sub_id, id - __NC_VV_SUB_SMG + 1);
            WRITE_ONCE(__gfx_vv_sub_scroll, 0);
            return true;
        }
        __gfx_vv_vact(id);
        return true;
    }
    if (it->kind == 3) {
        WRITE_ONCE(__gfx_palette_target, it->cfg_id);
        WRITE_ONCE(__gfx_palette_open, 1);
        return true;
    }
    if (it->cfg_id == __NC_VV_AIM_PART_UI) {
        WRITE_ONCE(__gfx_vv_sub_id, 9);
        WRITE_ONCE(__gfx_vv_sub_scroll, 0);
        return true;
    }
    if (it->cfg_id == __NC_VV_SOFTLK_UI) {
        s32 nv = __gfx_cfg_get(__NC_SOFTLK) ? 0 : 1;
        __gfx_cfg_set(__NC_SOFTLK, nv);
        __gfx_vv_set_msg(nv ? "SOFT LOCK ON" : "FAST LOCK");
        return true;
    }
    if (it->cfg_id == __NC_VV_HUMANHAND_UI) {
        s32 nv = __gfx_cfg_get(__NC_HUMANHAND) ? 0 : 1;
        __gfx_cfg_set(__NC_HUMANHAND, nv);
        __gfx_vv_set_msg(nv ? "HUMAN HAND ON" : "HUMAN HAND OFF");
        return true;
    }
    if (it->cfg_id == __NC_TRK_MODE) {
        s32 nv = __gfx_cfg_get(__NC_TRK_MODE) ? 0 : 1;
        __gfx_cfg_set(__NC_TRK_MODE, nv);
        __gfx_vv_set_msg(nv ? "SAFE MODE: NO TRACK" : "DANGER MODE: TRACK ON");
        return true;
    }
    /* Safe mode hard gate: tracking switches and sliders have no effect. */
    if (!__gfx_cfg_get(__NC_TRK_MODE) &&
        it->cfg_id >= __NC_TRK_ENABLE && it->cfg_id <= __NC_TRK_PRI) {
        __gfx_vv_set_msg("SAFE MODE: SWITCH TO DANGER");
        return true;
    }
    if (it->kind == 1) {
        half = (int)((u32)x - cx) % (int)__VV_CARD_W;
        __gfx_slider_step(it->cfg_id, half >= (int)__VV_CARD_W / 2 ? 1 : -1);
    } else {
        s32 nv = __gfx_cfg_get(it->cfg_id) ? 0 : 1;
        __gfx_cfg_set(it->cfg_id, nv);
        __gfx_vv_tgl(it->cfg_id, nv);
    }
    return true;
}
