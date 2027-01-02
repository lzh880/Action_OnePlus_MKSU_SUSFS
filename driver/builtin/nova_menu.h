/* SPDX-License-Identifier: GPL-2.0 */
/*
 * nova_menu.h - menu table selection / scroll geometry exports.
 * Decoupled from nova_draw.c.
 */
#ifndef NOVA_MENU_H
#define NOVA_MENU_H

#include <linux/types.h>

extern u32 __gfx_page;
extern u32 __gfx_scroll;
extern u32 __gfx_moba_skills_mask;
u32 __gfx_max_scroll(u32 page);
void __gfx_slider_step(u32 cid, int dir);

#endif /* NOVA_MENU_H */
