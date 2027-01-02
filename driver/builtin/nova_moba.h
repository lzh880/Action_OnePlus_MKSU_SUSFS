/* SPDX-License-Identifier: GPL-2.0 */
#ifndef NOVA_MOBA_H
#define NOVA_MOBA_H

#include <linux/types.h>

void __aux_set_moba_aim(int enable);
void __aux_set_moba_skills(u32 mask);
void __aux_set_moba_vis_gate(int enable);
int  __aux_moba_skill_allowed(int slot);
void __aux_set_drm_vis(const u8 *px, u32 n);
int  __aux_moba_select_slot(int slot);
void __aux_moba_unlock(void);
int  __aux_moba_enabled(void);
int  __aux_moba_snap(int *x, int *y);
int  __aux_moba_track(int *x, int *y);
void __aux_moba_vel_tick(void);
void __aux_hok_auto_tap(void);

#endif /* NOVA_MOBA_H */
