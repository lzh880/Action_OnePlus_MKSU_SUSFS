// SPDX-License-Identifier: GPL-2.0
/*
 * nova_drm - HOOK-FREE paint pump: DRM framebuffer discovery, hrtimer
 * poll, workqueue paint trigger, exit/rearm lifecycle and driver init.
 * Decoupled from nova_draw.c.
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
#include "nova_touch_ui.h"
#include "nova_paint.h"

/* shared state owned by nova_draw.c */
extern u32 __gfx_en;
extern u32 __gfx_gesture_locked;
extern u32 __gfx_menu_open;
static unsigned long __gfx_exited;           /* bit0 = exit already done    */

/* ------------------------------------------------------------------ */
/* HOOK-FREE paint trigger: hrtimer polls the active primary plane.     */
/*   - no kprobe/kretprobe  (no .text patch, no kprobe_table entry)     */
/*   - no ftrace ops        (nothing registered in the tracing subsys)  */
/*   - no source hook       (DRM/msm sources stay untouched)            */
/* The timer runs in softirq/atomic context: it only grabs an fb ref and
 * schedules work. vmap/mutex/dma_resv_wait happen in the workqueue.     */
/* ------------------------------------------------------------------ */
static struct work_struct __gfx_work;
static unsigned long __gfx_busy;

/* Locate the msm DRM device through the public platform-bus API. No hook,
 * no private symbol: msm_probe() stores the drm_device as driver_data. */
static int __gfx_match_drm(struct device *dev, const void *data)
{
    const char *n = dev->driver ? dev->driver->name : NULL;
    (void)data;
    return n && !strcmp(n, "msm_drm");
}

static struct drm_framebuffer *__gfx_active_fb(void)
{
    struct device *d;
    struct drm_device *drm;
    struct drm_crtc *crtc;
    struct drm_framebuffer *fb = NULL;

    d = bus_find_device(&platform_bus_type, NULL, NULL, __gfx_match_drm);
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

static void __gfx_work_fn(struct work_struct *w)
{
    struct drm_framebuffer *fb;
    int alive;

    (void)w;
    __gfx_tp_grab_sync();
    __gfx_hok_sample();
    /* game lifecycle:            (   ).
     *         (__gfx_rearm);        (__gfx_do_exit).
     *  /         ,      . */
    alive = __aux_game_alive();
    if (alive) {
        if (test_bit(0, &__gfx_exited) || !READ_ONCE(__gfx_en))
            __gfx_rearm();                       /*    :      */
    } else if (!test_bit(0, &__gfx_exited) && READ_ONCE(__gfx_en)) {
        __gfx_do_exit();                         /*    :      */
    }

    if (READ_ONCE(__gfx_en)) {
        fb = __gfx_active_fb();
        if (fb) {
            __gfx_paint_fb(fb);
            drm_framebuffer_put(fb);
        }
    }
    clear_bit(0, &__gfx_busy);
}

/* Jitter the poll period so there is no fixed-cadence signature (pure
 * integer, no FP: arm64 GKI builds with -mgeneral-regs-only). */
static u32 __gfx_next_delay_ms(void)
{
    u32 j = (u32)jiffies ^ (u32)(jiffies >> 11);
    return 13 + (j % 7);   /* 13..19ms */
}

static struct hrtimer __gfx_poll_timer;

static enum hrtimer_restart __gfx_poll_fn(struct hrtimer *t)
{
    /*      :      (en=0)              */
    if (!test_and_set_bit(0, &__gfx_busy))
        schedule_work(&__gfx_work);
    hrtimer_forward_now(t, ms_to_ktime(__gfx_next_delay_ms()));
    return HRTIMER_RESTART;
}

/* ------------------------------------------------------------------ */
/* exit logic: game process gone -> auto exit (idempotent)             */
/* ------------------------------------------------------------------ */
static void __gfx_do_exit(void)
{
    if (test_and_set_bit(0, &__gfx_exited))
        return;
    WRITE_ONCE(__gfx_en, 0);
    WRITE_ONCE(__gfx_gesture_locked, 1);
    WRITE_ONCE(__gfx_menu_open, 0);
    __gfx_tp_grab_sync();
}

/*         :      +    HUD.  workqueue(     )  ;
 *    clear_bit/WRITE_ONCE     .          . */
static void __gfx_rearm(void)
{
    clear_bit(0, &__gfx_exited);
    WRITE_ONCE(__gfx_gesture_locked, 0);
    WRITE_ONCE(__gfx_en, 1);
    /* game restart: re-push panel switch states into the producers so the
     * UI stays the single source of truth (aim driver clears on game death). */
    if (1)
        __aux_set_aim_en(__gfx_cfg_get(12) ? 1 : 0);
    if (1)
        __aux_set_recoil_en(__gfx_cfg_get(13) ? 1 : 0);
    if (1)
        __htp_set_enabled(__gfx_cfg_get(5) ? 1 : 0);
}

/* ------------------------------------------------------------------ */
/* touch tracking + coordinate mapping                                 */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* misc device / ioctl                                                */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* init -- late_initcall, no module_exit, no MODULE_*                  */
/* ------------------------------------------------------------------ */
static int __init __gfx_init(void)
{
    int ret;

    INIT_WORK(&__gfx_work, __gfx_work_fn);
    __gfx_hok_radar_reset();
    clear_bit(0, &__gfx_busy);
    clear_bit(0, &__gfx_exited);
    clear_bit(0, &__gfx_touch_active);
    WRITE_ONCE(__gfx_dn_valid, 0);

    /* warn_unused_result: collect and explicitly discard (zero-log requirement) */
    ret = input_register_handler(&__gfx_ih);   (void)ret;
    /* HOOK-FREE paint pump: no kretprobe, no source hook. */
    hrtimer_init(&__gfx_poll_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    __gfx_poll_timer.function = __gfx_poll_fn;
    hrtimer_start(&__gfx_poll_timer, ms_to_ktime(13), HRTIMER_MODE_REL);
    return 0;
}
late_initcall_sync(__gfx_init);

