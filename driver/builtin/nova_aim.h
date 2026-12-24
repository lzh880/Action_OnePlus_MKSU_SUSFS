/*
 * nova_aim.h - ioctl protocol between the built-in aim/recoil/target driver
 *              (nova_aim.c) and the companion controller APK / HAL overlay.
 *
 * SINGLE source of truth: APK copies this file verbatim into its JNI layer.
 * Command numbers use the standard _IOW/_IOR/_IO macros (ASM-generic), so
 * kernel and userspace match exactly.
 *
 * ARM64 encoding: dir[31:30] | size[29:16] | type[15:8] | nr[7:0]
 *   SET_TARGET   _IOW('A',1,struct nova_aim_target)    = 0x40104101 (16)
 *   SET_RECOIL   _IOW('A',2,struct nova_aim_recoil)    = 0x40304102 (48)
 *   SET_FIRE     _IOW('A',3,struct nova_aim_fire)      = 0x40084103 (8)
 *   GET_STATUS   _IOR('A',4,struct nova_aim_status)    = 0x801C4104 (28)
 *   CLEAR        _IO ('A',5)                           = 0x00004105
 *   SET_PID      _IOW('A',6,int)                       = 0x40044106 (4)
 *   SET_OFFSET   _IOW('A',7,struct nova_aim_offsets)   = 0x41C84107 (456)
 *   SET_RAY      _IOW('A',8,struct nova_aim_ray)       = 0x40084108 (8)
 *   GET_TARGET   _IOR('A',9,struct nova_aim_target_req)= 0x80984109 (152)
 *   SET_FB       _IOW('A',10,struct nova_aim_fb)       = 0x4008410A (8)
 *   struct nova_aim_offsets size = 456 (前 424B 冻结 + 4 个 v5 u64 = 456)
 *
 * Device node: /dev/nova_aim  (misc char device, mode 0666)
 *
 * DATA FLOW (v2, kernel reads game memory -- no ptrace, no fd, no syscall):
 *   SET_PID + SET_OFFSET -> kernel find_vpid/pid_task/access_process_vm
 *   kernel每帧: 读实体坐标 -> W2S投影 -> 可见性判定 -> 染色 -> 写全局目标数组
 *   nova_draw (in-kernel) 经 extern 访问器读目标数组画骨骼
 *   SET_RAY(用户态射线兜底) -> 覆盖内核 visible 字段结果
 *   60Hz: Humanizer + recoil_compensate -> 角速度快照 {x,y,z,seq} -> HAL 叠加
 */
#ifndef NOVA_AIM_H
#define NOVA_AIM_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
#endif

#include "nova_target.h"
#include "nova_loot.h"

#define NOVA_AIM_MAGIC   'A'
#define NOVA_AIM_DEV     "/dev/nova_aim"
#define NOVA_OFF_VERSION 0x4E41564Fu   /* 'NAVO' -- offsets table is activated only when matched */

struct nova_aim_target {
    float    yaw_deg;      /* yaw angle error, deg (demo/override; production uses memory target) */
    float    pitch_deg;    /* pitch angle error, deg */
    uint32_t valid;        /* 1 = fresh/active target */
    uint32_t reserved;
}; /* 16B */

struct nova_aim_recoil {
    uint32_t enable;
    uint32_t weapon_id;
    uint32_t use_custom;   /* 1 = use coefficients below, override table */
    float    a, b;         /* dy(n)=a*n+b*n^2 */
    float    c, w, p;      /* dx(n)=c*sin(w*n+p) */
    float    k_up, k_side; /* 反向补偿系数 0.6~0.9, 待实测 */
    uint32_t shots_max;
    uint32_t reserved;
}; /* 48B */

struct nova_aim_fire {
    uint32_t shot_index;   /* n, starts from 1 */
    uint32_t firing;       /* 1 = trigger held */
}; /* 8B */

struct nova_aim_status {
    uint32_t ready;
    uint32_t aim_active;
    uint32_t recoil_active;
    uint32_t seq;
    float    rate_x, rate_y, rate_z;  /* rad/s angular-rate snapshot */
}; /* 28B */

/*
 * Offset table -- ALL values are PLACEHOLDER, must be dumped on the real
 * game version (GWorld->PersistentLevel->Actors->RootComponent->RelativeLocation
 * ->BoneArray->visible). Pointer fields are ABSOLUTE virtual addresses in the
 * target process. version must equal NOVA_OFF_VERSION to activate scanning;
 * so_crc binds the table to a specific libUE4.so build (待实测).
 */
struct nova_aim_offsets {
    uint32_t version;      /* NOVA_OFF_VERSION to activate */
    uint32_t so_crc;       /* libUE4.so CRC32, 待实测 */
    uint32_t screen_w;
    uint32_t screen_h;
    float    hfov_deg;     /* horizontal FOV, degrees */
    uint32_t reserved;
    /* 20 个 u64 从第 24 字节开始自然 8B 对齐; bone_idx 之后 3×u32 + 4B padding
     * 接 11 个 u64, 总 sizeof = 344. 与 ConfigRepo.kt 逐字节一致. */
    uint64_t module_base;  /* libUE4.so runtime base */
    uint64_t GWorld;       /* absolute addr */
    uint64_t GNames;
    uint64_t GUObjectArray;
    uint64_t ULevel_Actors;
    uint64_t ULevel_ActorsCount;
    uint64_t AActor_RootComponent;
    uint64_t USceneComponent_RelativeLocation;
    uint64_t APawn_Health; /* field offset (relative to actor) */
    uint64_t APawn_TeamID; /* field offset */
    uint64_t AActor_bVisible; /* field offset of visible bool, 待实测 */
    uint64_t UWorld_PersistentLevel; /* field offset */
    uint64_t CameraCachePrivate; /* field offset on PlayerCameraManager */
    uint64_t BoneArray;    /* field offset on skeletal mesh component */
    uint64_t ViewMatrix;   /* absolute addr of 16-float MVP matrix, 待实测 */
    /* VV-style extra field offsets (all 待实测; 0 = skip that field). */
    uint64_t APawn_Armor;          /* armor/shield field offset (relative) */
    uint64_t APawn_PlayerState;    /* PlayerState pointer field offset */
    uint64_t APlayerState_NamePtr; /* FString data ptr offset in PlayerState */
    uint64_t APawn_WeaponNamePtr;  /* current-weapon FString data ptr offset */
    uint64_t LocalWeaponNamePtr;   /* local player current-weapon FString ptr */
    uint32_t bone_idx[NOVA_BONE_MAX]; /* bone name -> array index, 待实测 */
    uint32_t bone_stride;  /* bytes per bone element, 待实测 */
    uint32_t bone_count;   /* bones to read, 待实测 */
    uint32_t reserved2;
    /* VV 物资绘制偏移 (全部待真机校准; 0 = 跳过物资扫描, 不伪造坐标). */
    uint64_t LootActors;           /* 地面 Pickup 数组指针偏移 (相对 ULevel) */
    uint64_t LootActorsCount;      /* 地面 Pickup 数量偏移 (相对 ULevel) */
    uint64_t LootItemId;           /* itemId 字段偏移 (相对 Pickup actor) */
    uint64_t LootClassPtr;         /* UClass 名称指针偏移 (相对 Pickup actor) */
    uint64_t LootLocation;         /* FVector 世界坐标偏移 (相对 Pickup actor) */
    /* 追加只读字段偏移 (全部待真机校准; 0 = 跳过, 不伪造数值) */
    uint64_t APawn_HeadLevel;      /* 头盔等级偏移 */
    uint64_t APawn_VestLevel;      /* 护甲等级偏移 */
    uint64_t APawn_ProfId;         /* 超体职业 id 偏移 */
    uint64_t APawn_Kills;          /* 淘汰数偏移 */
    uint64_t APawn_Deaths;         /* 死亡数偏移 */
    uint64_t APawn_ClassPtr;       /* UClass 名称指针偏移 (类名锁/自定义物资) */
    /* 灵动岛真人/人机判定 + 投掷物预测 (APPENDED at tail; 344 -> 376B, 旧 APK 前 344B 兼容) */
    uint64_t APawn_IsBot;          /* PlayerState/Actor 的 bIsBot 位/布尔偏移 (0=未校准) */
    uint64_t AActor_ThrowVel;      /* 投掷物 Actor 初速度 FVector 偏移 (0=未校准) */
    uint64_t AActor_ThrowType;     /* 投掷物类型枚举偏移 (0=未校准) */
    uint64_t AActor_ThrowSpawnMs;  /* 投掷物生成时刻 ms 偏移 (0=未校准) */
    /* v3 追加只读偏移 (APPENDED, 不动前 376B 冻结布局; 0=跳过该字段) */
    uint64_t APawn_IsDowned;        /* 倒地状态 bool/位偏移 (相对 Pawn/PlayerState) */
    uint64_t AActor_OpenState;      /* 空投打开/已捡状态偏移 (0=未开 1=已开) */
    uint64_t AActor_GoldCross;      /* 超体金叉【是否已打开】状态偏移 (0=未开 1=已打开/已捡) */
    uint64_t ZoneCircles;           /* 安全区/毒圈数组指针偏移 (相对 UWorld) */
    uint64_t ZoneCircleCount;       /* 安全区圈数量偏移 (相对 UWorld) */
    uint64_t VehicleActors;         /* 载具数组指针偏移 (相对 ULevel) */
    uint64_t VehicleActorsCount;    /* 载具数量偏移 (相对 ULevel) */
    uint64_t VehicleClassPtr;       /* 载具 UClass 名称指针偏移 */
    uint64_t VehicleLocation;       /* 载具 FVector 世界坐标偏移 */
    uint64_t VehicleHealth;         /* 载具血量偏移 */
    uint64_t VehicleFuel;           /* 载具油量偏移 */
    uint64_t LocalAttachList;       /* 本地武器配件数组指针(绝对地址或相对基址) */
    uint64_t LocalAttachCount;      /* 本地武器配件数量偏移/绝对地址 */
    /* v5 追加只读偏移 (APPENDED, 不动前 480B 冻结布局; 0=跳过掐投掷物预警) */
    uint64_t APawn_ThrowState;      /* EThrowState 状态枚举偏移 (相对 Pawn/ThrowComp) */
    uint64_t APawn_ThrowItem;       /* 当前手持投掷物 ID/枚举偏移 (相对同上) */
    uint64_t APawn_ThrowCookMs;     /* 掐雷起拉环/开始计时 ms 偏移 (0=用状态进入时刻) */
    uint64_t APawn_ThrowFuseMs;     /* 该投掷物引信总时长 ms 偏移 (0=用 cfg 分解) */
}; /* sizeof = 456 (52 u64 + 10*4 + 14*4 = 456) */

/* userspace raycast visibility fallback (kernel cannot call in-process
 * Physics.Raycast without injection -> that would violate the hard rule). */
struct nova_aim_ray {
    uint32_t slot;         /* target slot index */
    uint32_t visible;      /* 1 = visible (userspace raycast 2/3 vote) */
}; /* 8B */

/* framebuffer pixel dimensions for W2S projection (DRM integration). */
struct nova_aim_fb {
    uint32_t w;
    uint32_t h;
}; /* 8B */

/* GET_TARGET reads one target slot at a time (whole array too big for ioctl
 * size field). On input index = slot; output n = total valid count. */
struct nova_aim_target_req {
    uint32_t index;
    uint32_t n;
    struct nova_target t;
}; /* 8 + 144 = 152B */

/* auto-detect a mapped .so load base (nr=11). in: soname, out: base/ok. */
struct nova_aim_autobase {
    char     soname[32];   /* in: e.g. "libUE4.so" */
    uint64_t base;         /* out: ELF load base */
    uint32_t ok;           /* out: 1 = found */
}; /* 48B, _IOWR = 0xC030410B */

#define NOVA_AIM_SET_TARGET  _IOW(NOVA_AIM_MAGIC, 1, struct nova_aim_target)
#define NOVA_AIM_SET_RECOIL  _IOW(NOVA_AIM_MAGIC, 2, struct nova_aim_recoil)
#define NOVA_AIM_SET_FIRE    _IOW(NOVA_AIM_MAGIC, 3, struct nova_aim_fire)
#define NOVA_AIM_GET_STATUS  _IOR(NOVA_AIM_MAGIC, 4, struct nova_aim_status)
#define NOVA_AIM_CLEAR       _IO (NOVA_AIM_MAGIC, 5)
#define NOVA_AIM_SET_PID     _IOW(NOVA_AIM_MAGIC, 6, int)
#define NOVA_AIM_SET_OFFSET  _IOW(NOVA_AIM_MAGIC, 7, struct nova_aim_offsets) /* 0x41C84107, 456B */
#define NOVA_AIM_SET_RAY     _IOW(NOVA_AIM_MAGIC, 8, struct nova_aim_ray)
#define NOVA_AIM_GET_TARGET  _IOR(NOVA_AIM_MAGIC, 9, struct nova_aim_target_req)
#define NOVA_AIM_SET_FB      _IOW(NOVA_AIM_MAGIC, 10, struct nova_aim_fb)
/* 投掷物只读快照类型 struct nova_throw_snap 定义在 nova_target.h (本文件已在顶部 include) */
#define NOVA_AIM_AUTO_BASE   _IOWR(NOVA_AIM_MAGIC, 11, struct nova_aim_autobase)
/* 投掷物只读快照 (nr=12): 与 __na_get_throw_snap() 同源, 仅供 APK 读取 */
#define NOVA_AIM_GET_THROW   _IOR(NOVA_AIM_MAGIC, 12, struct nova_throw_snap)

#endif /* NOVA_AIM_H */
