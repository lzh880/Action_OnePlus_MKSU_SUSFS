/* SPDX-License-Identifier: GPL-2.0 */
#ifndef NOVA_CFG_ACCESS_H
#define NOVA_CFG_ACCESS_H

#include <linux/types.h>

s32  __gfx_cfg_get(u32 id);
void __gfx_cfg_set(u32 id, s32 v);
void __gfx_load_custom(int is_class);

#endif /* NOVA_CFG_ACCESS_H */
