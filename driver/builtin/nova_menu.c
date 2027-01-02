// SPDX-License-Identifier: GPL-2.0
/*
 * nova_menu - menu table selection, page/scroll geometry, slider step
 * and MOBA skill mask state. Decoupled from nova_draw.c.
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
#include <linux/percpu.h>
#include <linux/smp.h>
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
#include "nova_gfx.h"
#include "nova_menu_tables.h"
#include "nova_cfg_access.h"
#include "nova_vv_ui.h"
#include "nova_hok_ui.h"
#include "nova_bff_ui.h"
#include "nova_radar.h"
#include "nova_hint.h"
#include "nova_loot_ui.h"
#include "nova_touch_ui.h"
#include "nova_paint.h"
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
#include "nova_menu.h"

static u8 __gfx_page_rows[__ZQ_VTABS] = { 7, 28, 14, 19, 28, 10, 8, 7, 8 };
u32 __gfx_page;                 /* current tab index */
u32 __gfx_scroll;               /* row offset of visible window */

struct __gfx_widget *__gfx_cur_widgets(int gid, u32 *out_n)
{
    /* v11: per-game decrypt rail (rail 5) tables; %6 matches BFF rail
     * modulo so stale VV pages (6..9) wrap too */
    if (gid >= 2 && (READ_ONCE(__gfx_page) % 6) == 5) {
        struct __gfx_widget *t;
        switch (gid) {
        case 2: t = __gfx_widgets_dec_hok; break;
        case 3: t = __gfx_widgets_dec_dfm; break;
        default: t = __gfx_widgets_dec_vct; break;
        }
        *out_n = 2;
        return t;
    }
    switch (gid) {
    case 2: *out_n = __gfx_widgets_hok_n;  return __gfx_widgets_hok;
    case 3: *out_n = __gfx_widgets_dfm_n;  return __gfx_widgets_dfm;
    case 4: *out_n = __gfx_widgets_vct_n;  return __gfx_widgets_vct;
    case 1:
    default:*out_n = __gfx_widgets_pubg_n; return __gfx_widgets_pubg;
    }
}

u32 __gfx_max_scroll(u32 page)
{
    u32 rows = page < __ZQ_VTABS ? __gfx_page_rows[page] : 0;
    return rows > __ZQ_VISIBLE_ROWS ? rows - __ZQ_VISIBLE_ROWS : 0;
}

u32   __gfx_moba_skills_mask = 0xf; /* 1/2/3/4          (    ) */

void __gfx_slider_step(u32 cid, int dir)
{
    __gfx_slider_set(cid, __gfx_cfg_get(cid) + dir * __gfx_slider_step_size(cid));
}
