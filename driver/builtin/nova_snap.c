// SPDX-License-Identifier: GPL-2.0
/*
 * nova_snap - double-buffered target/world/loot/island/throw/pin/arc/
 * vehicle/zone/extra/mob/mate snapshots + front accessors and loot
 * catalog class match. Decoupled from nova_aim.c.
 */
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/hrtimer.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>
#include <linux/ktime.h>
#include <linux/time.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/delay.h>
#include <linux/pid.h>
#include <linux/sched/task.h>
#include <linux/mm.h>
#include <linux/mm_types.h>     /* FOLL_WRITE for RW transient data-field write */
#include <linux/seqlock.h>
#include <linux/export.h>
#include <linux/version.h>
#include <linux/slab.h>        /* kmalloc/kfree for game-id VMA path scan */
#include <linux/path.h>        /* d_path() */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
#include <linux/mmap_lock.h>
#include <linux/sched.h>       /* task_pid_nr */
#include <linux/sched/signal.h>/* for_each_process / next_task (6.12) */
#include <linux/sched/mm.h>    /* get_task_mm / mmput */
#include <linux/rcupdate.h>    /* rcu_read_lock/unlock */
#include <linux/file.h>        /* f_path / dentry access for VMA scan */
#define __NA_MMAP_RDLOCK(mm) mmap_read_lock(mm)
#define __NA_FOR_EACH_VMA(mm, vma) \
    for (vma = find_vma((mm), 0); vma; vma = find_vma((mm), vma->vm_end))
#define __NA_MMAP_UNLOCK(mm) mmap_read_unlock(mm)
#else
#define __NA_MMAP_RDLOCK(mm) down_read(&(mm)->mmap_sem)
#define __NA_FOR_EACH_VMA(mm, vma) \
    for (vma = (mm)->mmap; vma; vma = vma->vm_next)
#define __NA_MMAP_UNLOCK(mm) up_read(&(mm)->mmap_sem)
#endif

#include "nova_aim.h"
#include "nova_game.h"
#include "nova_math.h"
#include "nova_moba.h"
#include "nova_mem.h"
#include "nova_target.h"
#include "nova_cfg.h"
#include "nova_track.h"
#include "nova_loot.h"
#include "nova_loot_catalog.h"
#include "nova_weapon_icons.h"
#include "nova_snap.h"

/* target array: DOUBLE BUFFER (producer here, consumer nova_draw in atomic
 * context). Producer fills the BACK buffer with no concurrent reader, then
 * publishes by one atomic pointer switch; the FRONT buffer is immutable
 * while published, so nova_draw can traverse it with no lock at all. */
struct nova_target __aux_tg_buf[2][NOVA_TARGET_MAX];
int               __aux_tg_front;                 /* 0 or 1 */
int               __aux_tg_n[2];                  /* count per buffer */
/* world-coord snapshot for nova_net remote radar; shares the SAME front index
 * as the target double buffer so both snapshots come from one scan frame. */
struct nova_world_snap __aux_ws_buf[2];
u32               __aux_fb_w, __aux_fb_h;          /* fb pixels, configurable */

/* Front snapshot accessor (built-in extern, declared in nova_target.h) */
struct nova_target *__aux_gt(int *out_count)
{
    int f = smp_load_acquire(&__aux_tg_front);
    /*         target / world / loot      (common front) */
    if (out_count)
        *out_count = READ_ONCE(__aux_tg_n[f]);
    return __aux_tg_buf[f];
}
/*          (  target    front,     ). nova_net kthread  ;
 *       (    ) n=0,          ,      NULL   . */
struct nova_world_snap *__aux_get_world_snap(void)
{
    int f = smp_load_acquire(&__aux_tg_front);
    return &__aux_ws_buf[f];
}

/* VV        (  target/world    front,      ,    ).
 *     +    front,          n=0, nova_draw     . */
struct nova_loot_snap __aux_loot_buf[2];
struct nova_loot_snap *__aux_get_loot_snap(void)
{
    int f = smp_load_acquire(&__aux_tg_front);
    return &__aux_loot_buf[f];
}
/*       +        :   target/world/loot    front,      */
struct nova_island_snap __aux_island_buf[2];
struct nova_throw_snap  __aux_throw_buf[2];
struct nova_pin_snap    __aux_pin_buf[2];   /* v5          */
u32                     __aux_pin_state_prev[2]; /*              */
u32                     __aux_pin_start[2][32];  /*         ms (  cook       ) */
/* v10: self-cooking state is completely separate from enemy pin warn buffers. */
struct nova_arc_snap    __aux_arc_buf[2];
u32                     __aux_self_pin_prev;
u32                     __aux_self_pin_start;
u32                     __aux_self_pin_kind;
u32                     __aux_mvp_buf[2][16]; /* raw MVP bits,         */
/* v3     :    /     /         (  front    ) */
struct nova_vehicle_snap __aux_veh_buf[2];
struct nova_zone_snap    __aux_zone_buf[2];
struct nova_extra_snap   __aux_extra_buf[2];
struct nova_vehicle_snap *__aux_get_vehicle_snap(void)
{
    int f = smp_load_acquire(&__aux_tg_front);
    return &__aux_veh_buf[f];
}
struct nova_zone_snap *__aux_get_zone_snap(void)
{
    int f = smp_load_acquire(&__aux_tg_front);
    return &__aux_zone_buf[f];
}
struct nova_extra_snap *__aux_get_extra_snap(void)
{
    int f = smp_load_acquire(&__aux_tg_front);
    return &__aux_extra_buf[f];
}
struct nova_island_snap *__aux_get_island_snap(void)
{
    int f = smp_load_acquire(&__aux_tg_front);
    return &__aux_island_buf[f];
}
struct nova_throw_snap *__aux_get_throw_snap(void)
{
    int f = smp_load_acquire(&__aux_tg_front);
    return &__aux_throw_buf[f];
}
struct nova_pin_snap *__aux_get_pin_snap(void)
{
    int f = smp_load_acquire(&__aux_tg_front);
    return &__aux_pin_buf[f];
}
struct nova_arc_snap *__aux_get_arc_snap(void)
{
    int f = smp_load_acquire(&__aux_tg_front);
    return &__aux_arc_buf[f];
}
/* v15 HOK jungle snapshot: SAME front/back ping-pong as every other snap.
 * nova_draw's __aux_gm() reads the immutable front; producer fills BACK. */
struct nova_hok_mob_snap __aux_mobs_buf[2];
struct nova_hok_mob_snap *__aux_gm(void)
{
    int f = smp_load_acquire(&__aux_tg_front);
    return &__aux_mobs_buf[f];
}
/* v13 teammate snapshot (downed mates only): same ping-pong channel. */
struct nova_mate_snap __aux_mate_buf[2];
struct nova_mate_snap *__aux_get_mates(void)
{
    int f = smp_load_acquire(&__aux_tg_front);
    return &__aux_mate_buf[f];
}
const u32 *__aux_get_mvp(void)
{
    int f = smp_load_acquire(&__aux_tg_front);
    return __aux_mvp_buf[f];
}
/*   UClass         VV loot_catalog.json    itemClass (  ).
 *         ,    /   ;       NULL. */
const struct nova_loot_entry *__aux_lc_match(const char *cls)
{
    int i;
    if (!cls || !cls[0])
        return NULL;
    for (i = 0; i < NOVA_LOOT_CAT_N; i++) {
        const char *pat = __aux_loot_cat[i].cls;
        const char *a = cls, *b = pat;
        while (*a && *b) {
            if (*a != *b) break;
            a++; b++;
        }
        if (!*b)
            return &__aux_loot_cat[i];
    }
    return NULL;
}
