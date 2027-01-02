// SPDX-License-Identifier: GPL-2.0
/*
 * nova_math - Q16.16 fixed-point math core (pure integer, no FP).
 * Decoupled from nova_aim.c: no engine state, no memory access.
 */
#include <linux/kernel.h>
#include <linux/string.h>

#include "nova_math.h"

/* Q16 multiply / divide. s64 intermediate avoids overflow. */
s32 __aux_mul(s32 a, s32 b)
{
    return (s32)(((s64)a * (s64)b) >> 16);
}
s32 __aux_div(s32 a, s32 b)
{
    if (!b)
        return 0;
    return (s32)((((s64)a) * 65536) / (s64)b);
}

/* ---- IEEE754 binary32 <-> Q16.16, PURE INTEGER (no FP register ever) ---- */
/* float bits -> Q16: value = sign * mant * 2^(exp-127-23); Q16 = value<<16. */
s32 __aux_f2q(u32 bits)
{
    u32 sign = bits >> 31;
    s32 e = (s32)((bits >> 23) & 0xffu);
    u32 m = bits & 0x7fffffu;
    s64 q;

    if (e == 0xff)
        return sign ? __NA_Q_MIN : __NA_Q_MAX;      /* inf / NaN saturate */
    if (e == 0)
        return 0;                                   /* zero / subnormal < 1 Q16 */
    m |= 0x800000u;                                 /* implicit leading 1 */
    e -= 127;                                       /* unbiased exponent */
    /* Q16 = m * 2^(e-7) */
    if (e >= 7) {
        if (e - 7 >= 40)
            return sign ? __NA_Q_MIN : __NA_Q_MAX;
        q = (s64)m << (e - 7);
    } else {
        s32 sh = 7 - e;
        if (sh >= 32)
            return 0;
        q = (s64)m >> sh;
    }
    if (sign)
        q = -q;
    if (q > (__NA_Q_MAX))
        return __NA_Q_MAX;
    if (q < ((s64)__NA_Q_MIN))
        return __NA_Q_MIN;
    return (s32)q;
}

/* Q16 -> float bits: normalize significand, bias exponent by -16 (the Q16
 * scale) and +127 (IEEE bias). Inverse of __aux_f2q. */
u32 __aux_q2f(s32 q)
{
    u32 sign = 0, uq, m;
    s32 e;

    if (q == 0)
        return 0;
    if (q == __NA_Q_MIN)
        return 0xff800000u;                          /* saturate to -inf */
    if (q < 0) {
        sign = 0x80000000u;
        uq = (u32)(-q);
    } else {
        uq = (u32)q;
    }
    e = 31 - __builtin_clz(uq);                      /* floor(log2) */
    m = (e >= 23) ? (uq >> (e - 23)) : (uq << (23 - e));
    e = e - 16 + 127;
    if (e <= 0)
        return sign;                                 /* underflow -> 0 */
    if (e >= 255)
        return sign | 0x7f800000u;                   /* overflow -> inf */
    return sign | ((u32)e << 23) | (m & 0x7fffffu);
}

/* raw IEEE754 bits of an in-memory float field (ABI struct field stays float,
 * but we never create a float lvalue -- memcpy of 4 bytes only). */
u32 __aux_ldf(const void *p)
{
    u32 b;
    memcpy(&b, p, sizeof(b));
    return b;
}
void __aux_stf(void *p, u32 bits)
{
    memcpy(p, &bits, sizeof(bits));
}

/* private PRNG (xorshift32) */
static u32 __aux_rng = 0x12345678u;
void __aux_rand_seed(u32 s)
{
    __aux_rng = s | 1u;
}
u32 __aux_rand(void)
{
    u32 x = __aux_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    __aux_rng = x;
    return x;
}
/* was __aux_randf(): now Q16 in [0,1). No float anywhere. */
s32 __aux_randf(void)
{
    return (s32)((__aux_rand() & 0x00ffffffu) >> 8);  /* 24-bit -> 16-bit */
}

/* ------------------------------------------------------------------ */
/* math helpers -- fixed point, kernel has no libm and NO FP ABI       */
/* ------------------------------------------------------------------ */
s32 __aux_clamp(s32 v, s32 lo, s32 hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}
s32 __aux_norm180(s32 a)
{
    while (a > __NA_DEG180_Q) a -= __NA_DEG360_Q;
    while (a < -__NA_DEG180_Q) a += __NA_DEG360_Q;
    return a;
}
/* sin(x), x in Q16 radians, result Q16.
 * Taylor: x - x^3/6 + x^5/120 - x^7/5040, range-reduced to [-pi/2,pi/2]. */
s32 __aux_sin(s32 x)
{
    s32 x2, r;
    while (x > __NA_PI_Q) x -= __NA_2PI_Q;
    while (x < -__NA_PI_Q) x += __NA_2PI_Q;
    if (x > __NA_HPI_Q) x = __NA_PI_Q - x;
    else if (x < -__NA_HPI_Q) x = -__NA_PI_Q - x;
    x2 = __aux_mul(x, x);
    r = x - __aux_mul(__aux_mul(x2, x), (__NA_Q_ONE / 6));
    r += __aux_mul(__aux_mul(__aux_mul(x2, x2), x), (__NA_Q_ONE / 120));
    r -= __aux_mul(__aux_mul(__aux_mul(__aux_mul(x2, x2), x2), x),
                  (__NA_Q_ONE / 5040));
    return r;
}
/* e^(-y), y in Q16, result Q16: 1 - y + y^2/2 - y^3/6 + y^4/24. */
s32 __aux_exp_neg(s32 y)
{
    s32 y2 = __aux_mul(y, y);
    s32 r = __NA_Q_ONE - y;
    r += __aux_mul(y2, (__NA_Q_ONE / 2));
    r -= __aux_mul(__aux_mul(y2, y), (__NA_Q_ONE / 6));
    r += __aux_mul(__aux_mul(y2, y2), (__NA_Q_ONE / 24));
    return r;
}
/* integer Newton sqrt of a Q16 value -> Q16 result.
 * solve r^2 = x*65536 with r in Q16; r=(r+n/r)/2. Pure integer, no FP. */
s32 __maybe_unused __aux_sqrt(s32 x)
{
    s64 n, r, nr, t;
    int i, bl = 0;
    if (x <= 0)
        return 0;
    n = ((s64)x) << 16;                 /* target r^2 = n (both fixed Q16) */
    if (n <= 0)
        return __NA_Q_MAX;              /* x too large, saturate */
    t = n;
    while (t > 1) { t >>= 1; bl++; }    /* bl = floor(log2(n)) */
    r = (s64)1 << ((bl + 1) >> 1);      /* initial guess 2^ceil(bl/2) */
    for (i = 0; i < 12; i++) {
        nr = (r + n / r) >> 1;
        if (nr >= r)
            break;                      /* converged (integer fixed point) */
        r = nr;
    }
    return (s32)(r > __NA_Q_MAX ? __NA_Q_MAX : r);
}

/* ------------------------------------------------------------------ */
/*        +    ->         +                      */
/*       /    , 0=           ,       .       */
/* ------------------------------------------------------------------ */
u32 __aux_hash_str(const char *s)
{
    u32 h = 2166136261u;
    int i;
    if (!s) return 0;
    for (i = 0; s[i] && i < 32; i++) {
        h ^= (u8)s[i];
        h *= 16777619u;
    }
    return h;
}
