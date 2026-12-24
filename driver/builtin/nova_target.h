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
    int   is_bot;      /* APPENDED: -1=未知 0=真人 1=人机 (灵动岛只读判定) */
    int   is_downed;   /* v3: 1=倒地状态 (APawn_IsDowned 只读), 0=正常/未知 */
}; /* 256B */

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

/* ------------------------------------------------------------------ *
 * 灵动岛人数快照 (APPENDED, 不移动上面任何冻结布局).                 *
 * nova_aim.c 在 __na_scan_targets 末尾按只读判定填好, 与 target 共用   *
 * front 双缓冲; nova_draw.c 顶部中央胶囊直接读. 未校准时 vis_n=0,     *
 * total_n 为只读快照内有效敌人数(不伪造真人与人机区分).               *
 * ------------------------------------------------------------------ */
struct nova_island_snap {
    u32 vis_n;         /* 视野内(可见红)敌人数 */
    u32 vis_human;     /* 视野内真人 */
    u32 vis_bot;       /* 视野内人机 */
    u32 total_human;   /* 全图真人 */
    u32 total_bot;     /* 全图人机 */
    u32 unknown;       /* 真人/人机标志未校准的敌人数 */
};

/*
 * 只读灵动岛计数快照 (nova_aim.c 定义, 与 __na_gt() 同帧).
 * 无有效数据时返回全 0 结构指针, 调用方按 0 处理即可.
 */
struct nova_island_snap *__na_get_island_snap(void);

/* ------------------------------------------------------------------ *
 * 投掷物只读快照 (APPENDED). 400B 定长 POD, 可由 nova_aim.c 发布,      *
 * nova_draw.c 画轨迹/落点/范围/时长; 也可由 APK 经 GET_THROW ioctl 读. *
 * 全部 Q16 定点 / 整数, 无浮点指令; 坐标单位 cm (与世界坐标一致).      *
 * ------------------------------------------------------------------ */
#define NOVA_THROW_MAX      8
#define NOVA_TRAIL_MAX      32
#define NOVA_THROW_GRENADE  1   /* 手雷 */
#define NOVA_THROW_SMOKE    2   /* 烟雾弹 */
#define NOVA_THROW_FIRE     3   /* 燃烧瓶 */
#define NOVA_THROW_THERMITE 4   /* 铝热弹 */

struct nova_throw_item {
    u32 kind;                      /* NOVA_THROW_* (0=空槽) */
    u32 age_ms;                    /* 已飞行/存在时间 ms */
    u32 ttl_ms;                    /* 持续时间 ms, 0=未知; 烟雾/燃烧/铝热生效后显示倒计时 */
    u32 ntrail;                    /* 有效轨迹点数 <= NOVA_TRAIL_MAX */
    int pos[3];                    /* 当前世界坐标 cm */
    int landing[3];                /* 预测落点世界坐标 cm */
    int trail[NOVA_TRAIL_MAX][3];  /* 轨迹点世界坐标 cm */
};

struct nova_throw_snap {
    u32 n;                         /* 本帧有效投掷物数 <= NOVA_THROW_MAX */
    u32 reserved;
    struct nova_throw_item item[NOVA_THROW_MAX];
};

/* 只读投掷物快照 (nova_aim.c 定义, 与 __na_gt() 同帧 front 双缓冲). */
struct nova_throw_snap *__na_get_throw_snap(void);

/* 只读 16-float MVP 矩阵原始位模式 (与 __na_gt() 同帧), 供绘制端把
 * 投掷物世界坐标投影到 fb; 无有效快照时返回全 0. */
const u32 *__na_get_mvp(void);

/* ------------------------------------------------------------------ *
 * v5 敌人掐投掷物预警快照 (APPENDED, 不移动任何冻结布局).              *
 * 走与敌人相同的只读 access_process_vm 通道, 无 hook/注入.             *
 * state=1 表示敌人正在掐(拉环/捏住引信), 0=无;                         *
 * fuse_ms=引信总时长, cook_ms=已掐时长(ms), 倒计时=fuse_ms-cook_ms.   *
 * 坐标 bx/by 为最终 fb 像素 (与 struct nova_target 同源 W2S).           *
 * ------------------------------------------------------------------ */
#define NOVA_PIN_MAX     8
#define NOVA_PIN_GRENADE 1   /* 破片手雷 */
#define NOVA_PIN_SMOKE   2   /* 烟雾弹 */
#define NOVA_PIN_FIRE    3   /* 燃烧瓶 */
#define NOVA_PIN_THERM   4   /* 铝热弹 */
#define NOVA_PIN_FLASH   5   /* 震爆弹 */
#define NOVA_PIN_STUN    6   /* 闪光弹 */

struct nova_pin_item {
    int   state;       /* 1=正在掐/捏, 0=无 */
    u32   kind;        /* NOVA_PIN_* */
    u32   cook_ms;     /* 已经掐了多久 (ms) */
    u32   fuse_ms;     /* 引信总时长 (ms), 0=未知 */
    int   slot;        /* 对应敌人 __na_gt() 槽位, -1=无 */
    int   dist_m;      /* 敌人距离(米), 0=未知 */
    float bx, by;      /* 敌人屏幕位置 (fb 像素) */
};

struct nova_pin_snap {
    u32 n;             /* 本帧有效掐投掷物数 <= NOVA_PIN_MAX */
    u32 reserved;
    struct nova_pin_item item[NOVA_PIN_MAX];
};

/* 只读掐投掷物预警快照 (nova_aim.c 定义, 与 __na_gt() 同帧 front 双缓冲). */
struct nova_pin_snap *__na_get_pin_snap(void);

/* ------------------------------------------------------------------ *
 * v3 只读快照: 载具 / 安全区 / 空投与金叉状态 (APPENDED, 不动冻结布局). *
 * 全部纯整数, 未校准偏移时 n=0, 绘制端按空处理, 绝不伪造数值.          *
 * ------------------------------------------------------------------ */
#define NOVA_VEHICLE_MAX  8
#define NOVA_ZONE_MAX     6
struct nova_vehicle_item {
    float bx, by;      /* fb 像素坐标 */
    int   dist_m;      /* 距离(米), 0=未知 */
    int   hp;          /* 血量, 0=未知 */
    int   fuel;        /* 油量 0..100, -1=未知 */
    char  name[24];    /* ASCII 折叠载具名 */
};
struct nova_vehicle_snap {
    struct nova_vehicle_item item[NOVA_VEHICLE_MAX];
    int n;
};
struct nova_zone_circle {
    int x, y;          /* 世界坐标 cm */
    int r;             /* 半径 cm */
    int phase;         /* 0=当前圈 1=下一圈预测 */
};
struct nova_zone_snap {
    struct nova_zone_circle c[NOVA_ZONE_MAX];
    int n;
};
struct nova_extra_snap {
    int airdrop_open;  /* 1=空投已被捡/打开 */
    int gold_cross;    /* 1=超体金叉已被打开/已捡 */
    int box_preview_n; /* 盒子/空投物资预览条目数 */
};
struct nova_vehicle_snap *__na_get_vehicle_snap(void);
struct nova_zone_snap    *__na_get_zone_snap(void);
struct nova_extra_snap   *__na_get_extra_snap(void);

#endif /* NOVA_TARGET_H */
