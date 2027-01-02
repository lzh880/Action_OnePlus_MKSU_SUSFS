// SPDX-License-Identifier: GPL-2.0
/*
 * nova_weapon - weapon name helpers: local weapon read, sniper/shotgun
 * classification, weapon-icon key match. Decoupled from nova_aim.c.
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
#include "nova_weapon.h"
#include "nova_aim_ctrl.h"

/* state owned by nova_aim.c */
extern struct nova_aim_offsets __aux_off;

u32 __aux_wicon_for(const char *weapon_ascii)
{
    int i;
    if (!weapon_ascii || !weapon_ascii[0]) return 0;
    for (i = 0; i < NOVA_WICON_N; i++) {
        char key[24];
        __aux_ascii_fold(__aux_wicons[i].key, key, sizeof(key));
        if (__aux_cstr_has(weapon_ascii, key))
            return __aux_wicons[i].id;
    }
    return 0;
}

void __aux_local_weapon(char *out, int cap)
{
    u64 p;
    out[0] = 0;
    if (!__aux_off.LocalWeaponNamePtr) return;
    p = __aux_rd64((unsigned long)__aux_off.LocalWeaponNamePtr);
    __aux_name_utf16(p, out, cap);
}
int __aux_weapon_is_sniper(const char *w)
{
    static const char *const k[] = {
        "AWM", "Kar98", "M24", "SKS", "VSS", "Mini14", "Mk14",
        "Win94", "SLR", "QBU", "Mosin", "Mk12", "Crossbow", NULL
    };
    int i;
    char a[24];
    __aux_ascii_fold(w, a, sizeof(a));
    for (i = 0; k[i]; i++)
        if (__aux_cstr_has(a, k[i])) return 1;
    return 0;
}
int __aux_weapon_is_shotgun(const char *w)
{
    static const char *const k[] = {
        "S686", "S1897", "S12K", "DP12", "M1014", "Sawed", "Dragon", NULL
    };
    int i;
    char a[24];
    __aux_ascii_fold(w, a, sizeof(a));
    for (i = 0; k[i]; i++)
        if (__aux_cstr_has(a, k[i])) return 1;
    return 0;
}
/*          :  nova_draw.c         "       ".
 *       (LocalWeaponNamePtr==0)     0,    . */
int __aux_is_shotgun(void)
{
    char lw[24];
    __aux_local_weapon(lw, sizeof(lw));
    return __aux_weapon_is_shotgun(lw);
}

