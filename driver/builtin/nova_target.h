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
    /* VV-style extras, APPENDED so the frozen bones[] layout never shifts.
     * All read via the same in-kernel access_process_vm path (no ptrace/fd/
     * syscall -> no new detection category). 0/empty until real offsets are
     * dumped on device, exactly like the bone offsets. */
    int   team;        /* VV ##draw_team */
    int   armor;       /* VV ##draw_armor */
    char  name[24];    /* VV ##draw_name  (UTF-16 folded to ASCII) */
    char  weapon[24];  /* VV ##draw_weapon_txt (UTF-16 folded to ASCII) */
    /* 追加只读字段: 绘制头甲 / 超体职业 / 敌人手持武器图片 (APPENDED, 不移动冻结区) */
    int   head_lv;     /* 头盔等级 0..3, 偏移未校准时 -1 */
    int   vest_lv;     /* 护甲等级 0..3, 偏移未校准时 -1 */
    u32   prof_id;     /* 超体职业枚举 id, 0=未知 */
    u32   wimg_id;     /* 手持武器图标枚举 id (对应 nova_weapon_icons.h) */
    int   dist_m;      /* 敌人距离(米), 0=未知; 用于自瞄距离/范围过滤 */
    int   offscreen;   /* 1 = W2S 失败/屏幕外, 仅用于背敌360°箭头 */
    float dir_x;       /* 屏幕外方向 Q16 (-65536..65536) 存于 float 位模式 */
    float dir_y;       /* 同上 y; 以准星为中心, 纯整数读写 */
    int   kills;       /* 淘汰数, 偏移未校准时 -1 */
    int   deaths;      /* 死亡数, 偏移未校准时 -1 */
    int   is_king;     /* 1 = 当前淘汰王 (本地快照内淘汰数最高) */
}; /* 144B + 4 + 4 + 24 + 24 + 48 = 248B */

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

/* ------------------------------------------------------------------ *
 * 世界坐标快照 (给 nova_net.c 异地共享雷达用, 不改动上面冻结的绘制契约)。*
 * nova_aim 在 __na_scan_targets 里顺带填好, 双缓冲发布; nova_net kthread 读。
 * 坐标全部 int32 厘米 (arm64 GKI 软浮点约束), 敌人为相对 self 的偏移。    *
 * ------------------------------------------------------------------ */
#define NOVA_WORLD_ENEMY_MAX  8
struct nova_world_enemy {
    int   dx, dy;      /* 敌人 - self, 世界坐标(厘米) */
    u32   color;       /* ARGB 可见红/遮挡绿 */
};
struct nova_world_snap {
    int   self_x, self_y;                /* 本地玩家世界坐标(厘米) */
    u32   n;                             /* 有效敌人数 */
    struct nova_world_enemy e[NOVA_WORLD_ENEMY_MAX];
};

/*
 * 只读世界坐标快照 (nova_aim.c 定义)。无锁读取; 调用方视为不可变。
 * 无有效快照(未激活/未校准)时返回 NULL。
 */
struct nova_world_snap *__na_get_world_snap(void);

#endif /* NOVA_TARGET_H */
