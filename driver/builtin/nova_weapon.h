/* SPDX-License-Identifier: GPL-2.0 */
/*
 * nova_weapon.h - weapon helper exports.
 * Decoupled from nova_aim.c.
 */
#ifndef NOVA_WEAPON_H
#define NOVA_WEAPON_H

#include <linux/types.h>

u32 __aux_wicon_for(const char *weapon_ascii);
void __aux_local_weapon(char *out, int cap);
int __aux_weapon_is_sniper(const char *w);
int __aux_weapon_is_shotgun(const char *w);
int __aux_is_shotgun(void);

#endif /* NOVA_WEAPON_H */
