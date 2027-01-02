/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Built-in scanout composition helper.
 *
 * Paints a configurable HUD directly into the framebuffer that the DRM
 * atomic commit is about to scan out. No SurfaceFlinger layer, no new
 * /dev/dri node, no game-process memory touch, no module object.
 *
 * All globals are static +   (__gfx_*); no pr_* anywhere; no MODULE_*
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
#  endif
#endif


int __gfx_rl_x, __gfx_rl_y, __gfx_rl_w, __gfx_rl_h;
u32 __gfx_swallow_en = 0, __gfx_vkey_en = 1;
DECLARE_PER_CPU(int, __inp_inj_guard);

/*   /        :         ,     __gfx_page tab   */
u32 __gfx_sub;
u32 __gfx_sub_scroll;





/* numeric slider drag state: (cid, row, col) captured on touch-down */
u32  __gfx_sld_drag;
s32  __gfx_sld_x0, __gfx_sld_v0;
u32  __gfx_sld_cid, __gfx_sld_bar_w, __gfx_sld_last_x, __gfx_sld_last_j;


/* ------------------------------------------------------------------ */
/* global state (process-independent)                                 */
/* ------------------------------------------------------------------ */
u32  __gfx_en       = 0;              /* 1 = paint every commit      */
static u32 __maybe_unused __gfx_ready = 1;   /* driver ready flag           */
u32  __gfx_gesture_locked = 0;        /* 1 = gestures off            */

/* fb geometry cache (updated in painter, used by touch coordinate mapping) */
u32 __gfx_fb_w, __gfx_fb_h;
u32 __gfx_rot;                        /* 0..3 = rotation quarters;    */

/* Function-menu state (process-independent global).
 * Pure volume-key UI: UP=show menu, DOWN=hide menu. No ball, no manual exit.
 * Function on/off is driven by game process lifecycle (auto-connect on game
 * start, auto-exit on game end) -- see __gfx_work_fn. */
u32 __gfx_menu_open;                  /* 1 = VV menu expanded */

