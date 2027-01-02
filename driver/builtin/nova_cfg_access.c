// SPDX-License-Identifier: GPL-2.0
/*
 * nova_cfg_access - cfg access wrapper: __gfx_cfg_get/__gfx_cfg_set with
 * VV virtual-id forwarding and a small local fallback table.
 * Decoupled from nova_draw.c.
 */
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/compiler.h>

#include <linux/fs.h>
#include <linux/string.h>

#include "nova_cfg.h"
#include "nova_vv_cfg.h"
#include "nova_cfg_access.h"

extern s32  __cfg_get_val(u32 id) __attribute__((weak));
extern void __cfg_set_val(u32 id, s32 v) __attribute__((weak));

struct __gfx_cfg { u32 id; s32 value; };
#define __ZQ_CFG_MAX 48
/* VV-style multi-switch cfg. EVERY id below has a real consumer:
 *  1 BONE / 2 BOX / 3 HP / 6 NAME / 7 DIST / 8 ARMOR / 9 WEAPON / 10 TEAM
 *  11 CROSS / 12 AIM / 13 RECOIL / 5 SHARE-RADAR / 14 LOCAL-RADAR.
 *  15..28 =          (XF Launcher 5.0.101       ,        ):
 *  15 RADAR / 16 ENEMY / 17 FACTION / 18 SKILL / 19 VIS / 20 LOCK /
 *  21 SCL+ / 22 SCL- / 23 PEN / 24 VKEY / 25 FPS / 26 TMP / 27 SAVE /
 *  28 HOME.     id        ,     .
 *      MOBA       , XF          ->    AIM/REC. */
struct __gfx_cfg __gfx_cfg[__ZQ_CFG_MAX] = {
    { .id = 1,  .value = 0 },  /* BONE             target.bones[][] */
    { .id = 2,  .value = 0 },  /* BOX              target.bx/by/w/h */
    { .id = 3,  .value = 0 },  /* HP               target.hp */
    { .id = 5,  .value = 0 },  /* SHARE          __htp_set_enabled */
    { .id = 6,  .value = 0 },  /* NAME             target.name */
    { .id = 7,  .value = 0 },  /* DIST             target.bx/by */
    { .id = 8,  .value = 0 },  /* ARMOR            target.armor */
    { .id = 9,  .value = 0 },  /* WPN              target.weapon */
    { .id = 10, .value = 0 },  /* TEAM             target.team */
    { .id = 11, .value = 0 },  /* CROSS           pure draw */
    { .id = 12, .value = 0 },  /* AIM              __aux_set_aim_en */
    { .id = 13, .value = 0 },  /* REC              __aux_set_recoil_en */
    { .id = 14, .value = 0 },  /* LOCAL          draw-only */
    { .id = 15, .value = 0 },  /* RADAR          __aux_get_world_snap (  ) */
    { .id = 16, .value = 0 },  /* ENEMY              e[] (  ) */
    { .id = 17, .value = 0 },  /* FACTION          team    (  ) */
    { .id = 18, .value = 0 },  /* STAT           __aux_gt() (  ) */
    { .id = 19, .value = 0 },  /* VIS     /      t->visible (  ) */
    { .id = 20, .value = 0 },  /* LOCK                  */
    { .id = 21, .value = 0 },  /* SCL+          __gfx_radar_r */
    { .id = 22, .value = 0 },  /* SCL-          __gfx_radar_r */
    { .id = 23, .value = 0 },  /* PEN            __gfx_swallow_en */
    { .id = 24, .value = 0 },  /* VKEY          __gfx_flt */
    { .id = 25, .value = 0 },  /* FPS            ktime     (  ) */
    { .id = 26, .value = 0 },  /* TMP            thermal_zone (  ) */
    { .id = 27, .value = 0 },  /* SAVE                   */
    { .id = 28, .value = 0 },  /* HOME             /  */
    { .id = 30, .value = 0 },  /* MAIM    MOBA         (    +    ) */
    { .id = 31, .value = 1 },  /* S1    1       (1/0) */
    { .id = 32, .value = 1 },  /* S2    2       */
    { .id = 33, .value = 1 },  /* S3    3       */
    { .id = 34, .value = 1 },  /* S4    4       */
    { .id = 35, .value = 1 },  /* AVTR                (     ) */
    /* 40..44 = VV      +   /       (      ,      ) */
    { .id = 40, .value = 0 },  /* LOOT          */
    { .id = 41, .value = 0 },  /* ATT           (        ) */
    { .id = 42, .value = 0 },  /* AMMO          (        ) */
    { .id = 43, .value = 0 },  /* ATSEL          (0=   1=  ) */
    { .id = 44, .value = 0 },  /* AMSEL          (0=   1=  ) */
};

s32 __gfx_cfg_get(u32 id)
{
    int i;
    /* VV virtual ids (>=10000): pure-kernel local config status / custom slot flags */
    if (id >= __NC_VV_VIRTUAL_BASE) {
        if (id >= __NC_VV_ST_MAGIC && id <= __NC_VV_ST_CLEAR)
            return __cfg_vv_status(id);
        if (1) {
            u32 n = __cfg_vv_custom_count(0);
            u32 m = __cfg_vv_custom_count(1);
            if (id >= __NC_VV_CUSTOM0 + 1 && id <= __NC_VV_CUSTOM0 + 12)
                return (id - (__NC_VV_CUSTOM0 + 1)) < n ? 1 : 0;
            if (id >= __NC_VV_CUSTOMC0 + 1 && id <= __NC_VV_CUSTOMC0 + 12)
                return (id - (__NC_VV_CUSTOMC0 + 1)) < m ? 1 : 0;
        }
        if (id >= __NC_VV_CFGSLOT0 + 1 && id <= __NC_VV_CFGSLOT0 + 12)
            return (id - (__NC_VV_CFGSLOT0 + 1)) == 0 ? 1 : 0;
        /* v11: legacy decrypt virtual ids forward to the real per-game cfg
         * (layout regen safety: layout id falls back through here) */
        if (id == __NC_VV_DEC_FLASH)
            return __cfg_get_val ? __cfg_get_val(__NC_DEC_FLASH) : 0;
        if (id == __NC_VV_DEC_ARRAY)
            return __cfg_get_val ? __cfg_get_val(__NC_DEC_ARRAY) : 0;
        return 0;
    }
    if (__cfg_get_val)
        return __cfg_get_val(id);
    for (i = 0; i < __ZQ_CFG_MAX; i++)
        if (__gfx_cfg[i].id == id)
            return READ_ONCE(__gfx_cfg[i].value);
    return 0;
}

void __gfx_cfg_set(u32 id, s32 v)
{
    int i;
    if (__cfg_set_val) {
        __cfg_set_val(id, v);          /*          +      */
        return;
    }
    for (i = 0; i < __ZQ_CFG_MAX; i++)
        if (__gfx_cfg[i].id == id) {
            WRITE_ONCE(__gfx_cfg[i].value, v);
            return;
        }
}

/* ---- custom loot/class file load + aim profile sync ---- */
extern s32  __cfg_get_val(u32 id) __attribute__((weak));
extern struct nova_cfg_store *__cfg_get(void) __attribute__((weak));
extern struct nova_aim_profile *__cfg_aim_prof(int scope) __attribute__((weak));
extern int __cfg_custom_class_add(const char *s) __attribute__((weak));
extern int __cfg_custom_loot_add(const char *s) __attribute__((weak));

/*      /       : /data/local/tmp/.loot_list.dat, nova_class.txt
 *      ASCII     ,        ,     ;        . */
void __gfx_load_custom(int is_class)
{
    struct file *f;
    loff_t pos = 0;
    char buf[1024];
    int ret, i, start = 0;
    f = filp_open(is_class ? "/data/local/tmp/.cls_list.dat"
                           : "/data/local/tmp/.loot_list.dat", O_RDONLY, 0);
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
                    if (1) __cfg_custom_class_add(tmp);
                } else {
                    if (1) __cfg_custom_loot_add(tmp);
                }
            }
            start = i + 1;
        }
    }
}
/*    cfg64..71 -> Q16        (  /    ) */
void __gfx_sync_aim_profile(void)
{
    struct nova_aim_profile *p;
    if (0) return;
    p = __cfg_aim_prof(1);   /*    */
    p->ease_k   = (__gfx_cfg_get(68) * 30000) + 65536;
    p->max_step = (__gfx_cfg_get(69) * 30000) + 65536;
    p->range_m  = __gfx_cfg_get(71);
    p->fov_px   = (__gfx_cfg_get(70) * 1280) / 100;
    p = __cfg_aim_prof(0);   /*    */
    p->ease_k   = (__gfx_cfg_get(64) * 30000) + 65536;
    p->max_step = (__gfx_cfg_get(65) * 30000) + 65536;
    p->range_m  = __gfx_cfg_get(67);
    p->fov_px   = (__gfx_cfg_get(66) * 1280) / 100;
    __cfg_mark_dirty();
}

