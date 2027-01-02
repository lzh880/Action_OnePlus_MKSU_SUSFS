/* SPDX-License-Identifier: GPL-2.0 */
/*
 * nova_aim_ctrl.h - aim control exports (recoil/lock/humanizer/emit).
 * Decoupled from nova_aim.c.
 */
#ifndef NOVA_AIM_CTRL_H
#define NOVA_AIM_CTRL_H

#include <linux/types.h>

struct __aux_curve;

extern s32 __aux_rate_x, __aux_rate_y, __aux_rate_z;
extern u32 __aux_seq;
extern s32 __aux_tgt_yaw, __aux_tgt_pitch;
extern u32 __aux_tgt_valid;
extern u32 __aux_hit_ok;
extern unsigned long __aux_react_at;
extern s32 __aux_cur_yaw, __aux_cur_pitch;
extern s32 __aux_aim_t;
extern s32 __aux_prof_ease, __aux_prof_step;
extern s32 __aux_prof_hit;
extern u32 __aux_prof_react;
extern u32 __aux_auto_curve_ok;
extern u32 __aux_auto_wpn_sig;
extern s32 __aux_gyro_gain_q;
extern u32 __aux_lock_has_base;
extern s32 __aux_lock_int_p, __aux_lock_int_y;
extern u64 __aux_lock_cam_addr;
extern u32 __aux_lock_idle;

const struct __aux_curve *__aux_curve_get(u32 id);
void __aux_recoil_comp(const struct __aux_curve *r, int shot,
                       s32 *d_pitch, s32 *d_yaw);
s32 __aux_att_recoil_scale(void);
void __aux_auto_select_curve(const char *w);
void __aux_lock_apply(const struct __aux_curve *curve, s32 *rp, s32 *ry);
void __aux_gyro_adapt(s32 err_yaw, s32 err_pitch);
void __aux_new_target(s32 yaw, s32 pitch);
void __aux_human_update(s32 yaw_err, s32 pitch_err,
                        s32 *out_yaw, s32 *out_pitch);
void __aux_emit(s32 yaw_deg, s32 pitch_deg);
unsigned long __aux_auto_base(const char *soname);
void __aux_name_utf16(u64 strptr, char *out, int cap);
int __aux_weapon_is_sniper(const char *w);
int __aux_weapon_is_shotgun(const char *w);
int __aux_cstr_has(const char *hay, const char *needle);
void __aux_ascii_fold(const char *utf16, char *out, int cap);

#endif /* NOVA_AIM_CTRL_H */
