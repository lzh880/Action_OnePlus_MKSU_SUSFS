/* SPDX-License-Identifier: GPL-2.0-only */
/* VV-style custom loot / custom lock lists: read from /data/adb text files at runtime.
 * Pure local file IO, zero game-memory decrypt. Each line = one class name;
 * enabled state stored in cfg_store.vv_custom_bits / vv_lock_bits. */
#ifndef NOVA_VV_CUSTOM_H
#define NOVA_VV_CUSTOM_H

#define __VV_CUSTOM_FILE_LOOT "/data/adb/自定义物资.txt"
#define __VV_CUSTOM_FILE_LOCK "/data/adb/自定义锁.txt"
#define __VV_CUSTOM_MAX 64
#define __VV_CUSTOM_LEN 48

struct __vv_custom_row {
    char name[__VV_CUSTOM_LEN];
    u8 on;
};

/* Loaded from file by __ncfg_vv_custom_load(); index-stable until reload. */
extern struct __vv_custom_row __vv_custom_loot[__VV_CUSTOM_MAX];
extern u32 __vv_custom_loot_n;
extern struct __vv_custom_row __vv_custom_lock[__VV_CUSTOM_MAX];
extern u32 __vv_custom_lock_n;

void __ncfg_vv_custom_load(void);
void __ncfg_vv_custom_toggle(int is_lock, u32 idx);
void __ncfg_vv_custom_set_color(int is_lock, u32 idx, u32 color);
int  __ncfg_vv_custom_on(int is_lock, u32 idx);
u32  __ncfg_vv_custom_color(int is_lock, u32 idx);

#endif /* NOVA_VV_CUSTOM_H */
