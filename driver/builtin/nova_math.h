/* SPDX-License-Identifier: GPL-2.0 */
#ifndef NOVA_MATH_H
#define NOVA_MATH_H

#include <linux/types.h>

/* ------------------------------------------------------------------ */
/* Q16.16 fixed-point core. 1.0 == 65536. ALL math below is integer.   */
/* ------------------------------------------------------------------ */
#define __NA_Q_ONE       ((s32)65536)        /* 1.0  */
#define __NA_Q_HALF      ((s32)32768)        /* 0.5  */
#define __NA_Q_MAX       ((s32)0x7fffffff)
#define __NA_Q_MIN       ((s32)0x80000000u)

/* Q16 constants converted from the original float literals (integer values
 * written literally so no float token ever appears in this translation unit). */
#define __NA_DT_Q        1092    /* 1/60   = 0.0166667 */
#define __NA_RAD_Q       1144    /* 0.01745329252 rad per degree */
#define __NA_DT120_Q     546     /* 1/120  = 0.0083333 */
#define __NA_MAX_STEP_Q  786432  /* 12.0 deg */
#define __NA_EASE_K_Q    786432  /* 12.0 */
#define __NA_SHAKE_FQ_Q  411595  /* 6.28 rad/s */
#define __NA_SHAKE_AMP_Q 9830    /* 0.15 deg */
#define __NA_SHAKE_NOISE_Q 10486 /* 0.16 deg */
#define __NA_SHAKE_PITCH_Q 39322 /* 0.6 coupling */
#define __NA_HIT_LO_Q    26214   /* 0.40 */
#define __NA_HIT_HI_Q    42598   /* 0.65 */
#define __NA_SOFTLK_EN   1       /* soft lock mode: 0=fast 1=soft(slow+accurate) 2=steady */
#define __NA_GYRO_MAX_Q  570163  /* 8.7 rad/s clamp,     per device */
#define __NA_SIGN_ONE_Q  __NA_Q_ONE
#define __NA_EPS_Q       7       /* 1e-4 */
#define __NA_W_EPS_Q     65      /* 0.001 (w2s denominator guard) */
#define __NA_PI_Q        205887  /* 3.14159265 */
#define __NA_2PI_Q       411775  /* 6.28318531 */
#define __NA_HPI_Q       102944  /* 1.57079632 */
#define __NA_DEG180_Q    11796480 /* 180 deg in Q16 */
#define __NA_DEG360_Q    23592960 /* 360 deg in Q16 */
#define __NA_DEG90_Q     5898240  /* 90 deg in Q16 */

s32 __aux_mul(s32 a, s32 b);
s32 __aux_div(s32 a, s32 b);
s32 __aux_f2q(u32 bits);
u32 __aux_q2f(s32 q);
u32 __aux_ldf(const void *p);
void __aux_stf(void *p, u32 bits);
void __aux_rand_seed(u32 s);
u32 __aux_rand(void);
s32 __aux_randf(void);
s32 __aux_clamp(s32 v, s32 lo, s32 hi);
s32 __aux_norm180(s32 a);
s32 __aux_sin(s32 x);
s32 __aux_exp_neg(s32 y);
s32 __aux_sqrt(s32 x);
u32 __aux_hash_str(const char *s);

#endif /* NOVA_MATH_H */
