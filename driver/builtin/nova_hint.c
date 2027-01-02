// SPDX-License-Identifier: GPL-2.0
/*
 * nova_hint - draw-side event banners (KO / mate down / firing) with
 * jiffies expiry. Decoupled from nova_draw.c.
 */
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/jiffies.h>
#include <linux/iosys-map.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_fourcc.h>

#include "nova_cfg.h"
#include "nova_vv_cfg.h"
#include "nova_cfg_access.h"
#include "nova_gfx.h"
#include "nova_hint.h"

#define __ZQ_HINT_N     4
#define __ZQ_HINT_MS    3000
struct __gfx_hint_ent { u32 kind; int a; unsigned long exp; };
struct __gfx_hint_ent __gfx_hints[__ZQ_HINT_N];
int __gfx_hint_tail;

void __gfx_hint_push(u32 kind, int a)
{
    struct __gfx_hint_ent *e;
    int i;
    unsigned long now = jiffies;
    /* dedupe: refresh an unexpired same-kind entry instead of consuming
     * a new slot (fire pushes every frame while the enemy fires). */
    for (i = 0; i < __ZQ_HINT_N; i++) {
        e = &__gfx_hints[i];
        if (e->kind == kind && e->exp &&
            !time_after(now, e->exp)) {
            e->a = a;
            e->exp = now + msecs_to_jiffies(__ZQ_HINT_MS);
            return;
        }
    }
    e = &__gfx_hints[__gfx_hint_tail];
    e->kind = kind;             /* 0=KO 1=rescue 2=fire */
    e->a = a;
    e->exp = now + msecs_to_jiffies(__ZQ_HINT_MS);
    __gfx_hint_tail = (__gfx_hint_tail + 1) % __ZQ_HINT_N;
}
#define __gfx_ko_push(idx)   __gfx_hint_push(0u, (idx))

void __gfx_hint_paint(struct iosys_map *map,
                            struct drm_framebuffer *fb, u32 fourcc)
{
    int i, row = 0;
    unsigned long now = jiffies;
    for (i = 0; i < __ZQ_HINT_N; i++) {
        struct __gfx_hint_ent *e = &__gfx_hints[i];
        u32 col;
        const char *txt;
        if (!e->exp || time_after(now, e->exp))
            continue;
        switch (e->kind) {
        case 0:  txt = "K.O.";       col = __gfx_pixel(0xffff4040, fourcc); break;
        case 1:  txt = "MATE DOWN!"; col = __gfx_pixel(0xffff8020, fourcc); break;
        case 2:  txt = "FIRING";     col = __gfx_pixel(0xffffd000, fourcc); break;
        default: continue;
        }
        {
            u32 hx = 16, hy = (u32)(52 + row * 16), hs = 1;
            /* v15: cfg314 rescue offset / cfg315 rescue size (kind 1). */
            if (e->kind == 1) {
                s32 ro = __gfx_cfg_get(__VV_RESCUE_OFFSET);
                s32 rs = __gfx_cfg_get(__VV_RESCUE_SIZE);
                if (ro >= -400 && ro <= 400) {
                    s32 nx = (s32)hx + ro;
                    hx = (u32)(nx < 0 ? 0 : nx);
                }
                if (rs >= 1 && rs <= 3)
                    hs = (u32)rs;
            }
            if (e->kind == 1 && hs > 1) {
                u32 n = 0;
                while (txt[n]) n++;
                __gfx_draw_text(map, fb, hx, hy + 4, (const u8 *)txt, n, col, hs);
            } else {
                __gfx_cstr(map, fb, hx, hy, txt, col);
            }
            if (e->kind == 0)
                __gfx_num(map, fb, 52, hy, e->a, col, 1);
        }
        row++;
    }
}
