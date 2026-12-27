/* SPDX-License-Identifier: GPL-2.0-only */
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/string.h>
#include <linux/compiler.h>
#include <linux/slab.h>
#include "nova_cfg.h"

struct __vv_custom_row __vv_custom_loot[__VV_CUSTOM_MAX];
u32 __vv_custom_loot_n;
struct __vv_custom_row __vv_custom_lock[__VV_CUSTOM_MAX];
u32 __vv_custom_lock_n;

/* bit states + per-row palette index kept in cfg store tail (no ABI change) */
static u32 __vv_custom_bits[2][2];   /* [is_lock][word 0..1] for 64 rows */
static u8  __vv_custom_col[2][__VV_CUSTOM_MAX];

static void __vv_parse_file(const char *path, struct __vv_custom_row *arr,
                            u32 *pn, u32 word_base)
{
    struct file *f;
    loff_t pos = 0;
    char *buf;
    int ret, i, start = 0;
    u32 n = 0;
    buf = kmalloc(4096, GFP_KERNEL);
    if (!buf) { *pn = 0; return; }
    f = filp_open(path, O_RDONLY, 0);
    if (IS_ERR(f)) { kfree(buf); *pn = 0; return; }
    ret = kernel_read(f, buf, 4095, &pos);
    filp_close(f, NULL);
    if (ret <= 0) { kfree(buf); *pn = 0; return; }
    buf[ret] = 0;
    for (i = 0; i <= ret && n < __VV_CUSTOM_MAX; i++) {
        if (buf[i] == '\n' || buf[i] == '\r' || buf[i] == 0) {
            int len = i - start;
            while (len > 0 && (buf[start + len - 1] == ' ' ||
                               buf[start + len - 1] == '\t')) len--;
            if (len > 0 && len < __VV_CUSTOM_LEN) {
                memcpy(arr[n].name, buf + start, len);
                arr[n].name[len] = 0;
                arr[n].on = (__vv_custom_bits[word_base][n >> 5] >> (n & 31)) & 1u;
                n++;
            }
            start = i + 1;
        }
    }
    kfree(buf);
    *pn = n;
}

void __ncfg_vv_custom_load(void)
{
    __vv_parse_file(__VV_CUSTOM_FILE_LOOT, __vv_custom_loot, &__vv_custom_loot_n, 0);
    __vv_parse_file(__VV_CUSTOM_FILE_LOCK, __vv_custom_lock, &__vv_custom_lock_n, 1);
}

void __ncfg_vv_custom_toggle(int is_lock, u32 idx)
{
    u32 max = is_lock ? __vv_custom_lock_n : __vv_custom_loot_n;
    int lk = is_lock ? 1 : 0;
    if (idx >= max) return;
    __vv_custom_bits[lk][idx >> 5] ^= (1u << (idx & 31));
    if (is_lock) __vv_custom_lock[idx].on ^= 1;
    else         __vv_custom_loot[idx].on ^= 1;
    __ncfg_mark_dirty();
}

void __ncfg_vv_custom_set_color(int is_lock, u32 idx, u32 color)
{
    u32 max = is_lock ? __vv_custom_lock_n : __vv_custom_loot_n;
    if (idx >= max || color >= NOVA_PALETTE_N) return;
    __vv_custom_col[is_lock ? 1 : 0][idx] = (u8)color;
    __ncfg_mark_dirty();
}

int __ncfg_vv_custom_on(int is_lock, u32 idx)
{
    u32 max = is_lock ? __vv_custom_lock_n : __vv_custom_loot_n;
    if (idx >= max) return 0;
    return is_lock ? __vv_custom_lock[idx].on : __vv_custom_loot[idx].on;
}

u32 __ncfg_vv_custom_color(int is_lock, u32 idx)
{
    u32 max = is_lock ? __vv_custom_lock_n : __vv_custom_loot_n;
    if (idx >= max) return 0;
    return __vv_custom_col[is_lock ? 1 : 0][idx];
}
