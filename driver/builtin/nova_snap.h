/* SPDX-License-Identifier: GPL-2.0 */
/*
 * nova_snap.h - snapshot buffers + accessors, loot class match.
 * Decoupled from nova_aim.c.
 */
#ifndef NOVA_SNAP_H
#define NOVA_SNAP_H

#include <linux/types.h>
#include "nova_target.h"
#include "nova_loot.h"

extern int __aux_tg_front;
extern int __aux_tg_n[2];
extern struct nova_target __aux_tg_buf[2][NOVA_TARGET_MAX];
extern struct nova_world_snap __aux_ws_buf[2];
extern u32 __aux_fb_w, __aux_fb_h;
extern struct nova_loot_snap __aux_loot_buf[2];
extern struct nova_island_snap __aux_island_buf[2];
extern struct nova_throw_snap __aux_throw_buf[2];
extern struct nova_pin_snap __aux_pin_buf[2];
extern u32 __aux_pin_state_prev[2];
extern u32 __aux_pin_start[2][32];
extern struct nova_arc_snap __aux_arc_buf[2];
extern u32 __aux_self_pin_prev;
extern u32 __aux_self_pin_start;
extern u32 __aux_self_pin_kind;
extern u32 __aux_mvp_buf[2][16];
extern struct nova_vehicle_snap __aux_veh_buf[2];
extern struct nova_zone_snap __aux_zone_buf[2];
extern struct nova_extra_snap __aux_extra_buf[2];
extern struct nova_hok_mob_snap __aux_mobs_buf[2];
extern struct nova_mate_snap __aux_mate_buf[2];
const struct nova_loot_entry *__aux_lc_match(const char *cls);

#endif /* NOVA_SNAP_H */
