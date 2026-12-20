/*
 * nova_target.h - SHARED target data contract between nova_aim.c (producer)
 *                 and nova_draw.c (consumer, DRM atomic/atomic context).
 *
 * *** STRUCT LAYOUT IS FROZEN BY drm-driver (nova_draw.c) ***
 * Field names, order and types MUST match exactly what nova_draw.c uses.
 * nova_draw.c has __has_include and prefers this real header when present;
 * any mismatch here shifts skeleton coordinates and draws garbage.
 *
 * Concurrency: nova_aim publishes one consistent frame via an atomic front
 * buffer pointer switch (double buffer). Target array produced by nova_aim.c
 * (in-kernel memory read). __na_gt() returns the
 * read-only front snapshot; the consumer must treat it as immutable for the
 * whole draw. No seqlock is needed on the consumer side: the front buffer is
 * never written while published.
 *
 * Coordinates in bones[][] are FINAL FRAMEBUFFER PIXELS (fb width/height),
 * not NDC, not 0..1, not camera space. DRM draws these floats directly.
 *
 * Covers kernel and userspace (u32/float only, no kernel-only types).
 */
#ifndef NOVA_TARGET_H
#define NOVA_TARGET_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint32_t u32;   /* APK JNI copy: kernel type not available here */
#endif

#define NOVA_TARGET_MAX   64    /* max tracked enemy slots */
#define NOVA_BONE_MAX     14    /* <=14 per drm-driver contract */

/* colour convention (ARGB), matching VV bone_cover_color_chip /
 * bone_visible_color_chip:
 *   visible (out of cover) -> RED   0xFFFF0000  -> eligible for aim lock
 *   behind cover           -> GREEN 0xFF00FF00  -> NOT locked
 */
#define NOVA_COLOR_VISIBLE  0xFFFF0000u
#define NOVA_COLOR_COVER    0xFF00FF00u

struct nova_target {
    float bx, by;
    float w, h;
    int   visible;      /* 1=可见红 0=遮挡绿 */
    u32   color;        /* ARGB */
    int   hp;
    int   nbones;       /* <=14 */
    float bones[NOVA_BONE_MAX][2]; /* fb像素坐标 */
}; /* 4*4 + 4 + 4 + 4 + 4 + 14*2*4 = 16+16+112 = 144B */

/*
 * Return the read-only front-buffer snapshot of the target array and write
 * the number of valid targets into *out_count. Defined by nova_aim.c (built-in, extern only).
 * The pointer stays valid and immutable until the next call re-publishes a
 * new frame; the caller must not write through it.
 */
struct nova_target *__na_gt(int *out_count);

/*
 * Called by DRM integration once the real framebuffer size is known, so
 * W2S projection emits final fb-pixel coordinates. Safe to call anytime.
 */
void __na_sfs(u32 w, u32 h);

#endif /* NOVA_TARGET_H */
