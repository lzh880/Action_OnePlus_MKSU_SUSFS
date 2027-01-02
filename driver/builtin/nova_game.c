// SPDX-License-Identifier: GPL-2.0
/*
 * nova_game - game identity: map a bound pid to a stable numeric id.
 * Decoupled from nova_aim.c (engine) and nova_draw.c (UI).
 */
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/pid.h>
#include <linux/sched/task.h>
#include <linux/sched/mm.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/path.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
#include <linux/mmap_lock.h>
#include <linux/sched.h>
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

#include "nova_game.h"

static const struct {
    int   id;
    const char *pkg;
} __aux_game_pkgs[] = {
    { __NA_GAME_PUBG, "com.tencent.tmgp.pubgmhd" },
    { __NA_GAME_HOK,  "com.tencent.tmgp.sgame"   },
    { __NA_GAME_DFM,  "com.tencent.tmgp.dfm"     },
    { __NA_GAME_VCT,  "com.tencent.tmgp.codev"   },
};
int __aux_curgame = __NA_GAME_NONE;

/* Resolve current game's stable id by scanning mapped file paths for a known
 * package name. d_path() gives the full path (comm is truncated/unusable).
 * Called once when autodiscover binds a new pid. Output stored in __aux_curgame.
 * No game/cheat-semantic symbol exported to kallsyms (all __aux_* code names). */
void __aux_detect_game(int pid)
{
    struct pid *p;
    struct task_struct *t;
    struct mm_struct *mm;
    struct vm_area_struct *vma;
    char *pathbuf;
    int id = __NA_GAME_NONE;
    int i;

    if (!pid)
        return;
    pathbuf = kmalloc(PATH_MAX, GFP_KERNEL);
    if (!pathbuf)
        return;
    p = find_vpid(pid);
    if (!p)
        goto out;
    t = pid_task(p, PIDTYPE_PID);
    if (!t)
        goto out;
    get_task_struct(t);
    mm = get_task_mm(t);
    put_task_struct(t);
    if (!mm)
        goto out;

    __NA_MMAP_RDLOCK(mm);
    __NA_FOR_EACH_VMA(mm, vma) {
        if (id != __NA_GAME_NONE) break;
        struct file *f = vma->vm_file;
        char *s;
        if (!f)
            continue;
        s = d_path(&f->f_path, pathbuf, PATH_MAX);
        if (IS_ERR(s) || !s)
            continue;
        for (i = 0; i < ARRAY_SIZE(__aux_game_pkgs); i++) {
            if (strstr(s, __aux_game_pkgs[i].pkg)) {
                id = __aux_game_pkgs[i].id;
                break;
            }
        }
    }
    __NA_MMAP_UNLOCK(mm);
    mmput(mm);
out:
    WRITE_ONCE(__aux_curgame, id);
    kfree(pathbuf);
}

/* Game id snapshot accessor for nova_draw (code-named export, no semantics).
 * Returns one of __NA_GAME_* or 0 when no known game is bound. */
int __aux_game_id(void)
{
    return READ_ONCE(__aux_curgame);
}
