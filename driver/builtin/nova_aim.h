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
 *   struct nova_aim_offsets size = 456 (  424B    + 4   v5 u64 = 456)
 *
 * Device node: /dev/nova_aim  (misc char device, mode 0666)
 *
 * DATA FLOW (v2, kernel reads game memory -- no ptrace, no fd, no syscall):
 *   SET_PID + SET_OFFSET -> kernel find_vpid/pid_task/access_process_vm
 *   kernel  :       -> W2S   ->       ->    ->        
 *   nova_draw (in-kernel)   extern            
 *   SET_RAY(       ) ->      visible     
 *   60Hz: Humanizer + recoil_compensate ->       {x,y,z,seq} -> HAL   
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
    float    k_up, k_side; /*        0.6~0.9,     */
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
 * so_crc binds the table to a specific libUE4.so build (   ).
 */
struct nova_aim_offsets {
    uint32_t version;      /* NOVA_OFF_VERSION to activate */
    uint32_t so_crc;       /* libUE4.so CRC32,     */
    uint32_t screen_w;
    uint32_t screen_h;
    float    hfov_deg;     /* horizontal FOV, degrees */
    uint32_t reserved;
    /* 20   u64    24        8B   ; bone_idx    3 u32 + 4B padding
     *   11   u64,   sizeof = 344.   ConfigRepo.kt      . */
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
    uint64_t AActor_bVisible; /* field offset of visible bool,     */
    uint64_t UWorld_PersistentLevel; /* field offset */
    uint64_t CameraCachePrivate; /* field offset on PlayerCameraManager */
    uint64_t BoneArray;    /* field offset on skeletal mesh component */
    uint64_t ViewMatrix;   /* absolute addr of 16-float MVP matrix,     */
    /* VV-style extra field offsets (all    ; 0 = skip that field). */
    uint64_t APawn_Armor;          /* armor/shield field offset (relative) */
    uint64_t APawn_PlayerState;    /* PlayerState pointer field offset */
    uint64_t APlayerState_NamePtr; /* FString data ptr offset in PlayerState */
    uint64_t APawn_WeaponNamePtr;  /* current-weapon FString data ptr offset */
    uint64_t LocalWeaponNamePtr;   /* local player current-weapon FString ptr */
    uint32_t bone_idx[NOVA_BONE_MAX]; /* bone name -> array index,     */
    uint32_t bone_stride;  /* bytes per bone element,     */
    uint32_t bone_count;   /* bones to read,     */
    uint32_t reserved2;
    /* VV        (       ; 0 =       ,      ). */
    uint64_t LootActors;           /*    Pickup        (   ULevel) */
    uint64_t LootActorsCount;      /*    Pickup      (   ULevel) */
    uint64_t LootItemId;           /* itemId      (   Pickup actor) */
    uint64_t LootClassPtr;         /* UClass        (   Pickup actor) */
    uint64_t LootLocation;         /* FVector        (   Pickup actor) */
    /*          (       ; 0 =   ,      ) */
    uint64_t APawn_HeadLevel;      /*        */
    uint64_t APawn_VestLevel;      /*        */
    uint64_t APawn_ProfId;         /*      id    */
    uint64_t APawn_Kills;          /*       */
    uint64_t APawn_Deaths;         /*       */
    uint64_t APawn_ClassPtr;       /* UClass        (   /     ) */
    /*      /     +       (APPENDED at tail; 344 -> 376B,   APK   344B   ) */
    uint64_t APawn_IsBot;          /* PlayerState/Actor   bIsBot  /     (0=   ) */
    uint64_t AActor_ThrowVel;      /*     Actor     FVector    (0=   ) */
    uint64_t AActor_ThrowType;     /*           (0=   ) */
    uint64_t AActor_ThrowSpawnMs;  /*         ms    (0=   ) */
    /* v3        (APPENDED,     376B     ; 0=     ) */
    uint64_t APawn_IsDowned;        /*      bool/    (   Pawn/PlayerState) */
    uint64_t AActor_OpenState;      /*     /       (0=   1=  ) */
    uint64_t AActor_GoldCross;      /*     [     ]     (0=   1=   /  ) */
    uint64_t ZoneCircles;           /*    /         (   UWorld) */
    uint64_t ZoneCircleCount;       /*          (   UWorld) */
    uint64_t VehicleActors;         /*          (   ULevel) */
    uint64_t VehicleActorsCount;    /*        (   ULevel) */
    uint64_t VehicleClassPtr;       /*    UClass        */
    uint64_t VehicleLocation;       /*    FVector        */
    uint64_t VehicleHealth;         /*        */
    uint64_t VehicleFuel;           /*        */
    uint64_t LocalAttachList;       /*           (         ) */
    uint64_t LocalAttachCount;      /*           /     */
    /* v5        (APPENDED,     480B     ; 0=        ) */
    uint64_t APawn_ThrowState;      /* EThrowState        (   Pawn/ThrowComp) */
    uint64_t APawn_ThrowItem;       /*         ID/     (    ) */
    uint64_t APawn_ThrowCookMs;     /*      /     ms    (0=       ) */
    uint64_t APawn_ThrowFuseMs;     /*           ms    (0=  cfg   ) */
    /* v6 HOK (APPENDED, 456 -> 488B; 0 = unavailable, no fake CD numbers).
     * Exact field addresses MUST be dumped on device; src == 0 disables. */
    uint64_t HOK_ECD1;      /* enemy hero skill 1 CD src (float/int ms or s) */
    uint64_t HOK_ECD2;      /* enemy hero skill 2 CD src */
    uint64_t HOK_ECD3;      /* enemy hero skill 3 CD src */
    uint64_t HOK_ECD4;      /* enemy hero skill 4 CD src */
    uint64_t HOK_ESUM;      /* enemy hero summoner skill CD src */
    uint64_t HOK_EITM;      /* enemy hero active equipment CD src */
    uint64_t HOK_EPAS;      /* enemy hero passive equipment CD src */
    uint64_t HOK_CDScale;   /* bit0: 1 = seconds, 0 = milliseconds */
    /* v15 HOK jungle (APPENDED, 568 -> 636B (+4 tail pad = 640B); 0 =
     * unavailable => mob paint silent. Exact addresses/offsets MUST be
     * dumped on device, same rule as every HOK field -- never fabricated). */
    uint64_t HOK_MonActors;        /* absolute addr of monster ActorArray */
    uint64_t HOK_MonActorsCount;   /* absolute addr of monster array count */
    uint64_t HOK_MonKind;          /* per-monster kind/class ptr offset */
    uint64_t HOK_MonHp;            /* per-monster hp offset */
    uint64_t HOK_MonHpMax;         /* per-monster hp-max offset */
    uint64_t HOK_MonRespawn;       /* per-monster respawn-remaining offset */
    uint64_t HOK_MonLocX;          /* per-monster world X offset (float) */
    uint64_t HOK_MonLocY;          /* per-monster world Y offset (float) */
    /* v13 VV hint backends (APPENDED; 0 = unavailable => feature silent) */
    uint64_t APawn_IsFiring;       /* firing bool offset (enemy fire hint) */
}; /* sizeof = 648 (69 u64 + 24B head + 17*4 bone block + 4B tail pad) */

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
/*           struct nova_throw_snap     nova_target.h (        include) */
#define NOVA_AIM_AUTO_BASE   _IOWR(NOVA_AIM_MAGIC, 11, struct nova_aim_autobase)
/*         (nr=12):   __aux_get_throw_snap()   ,    APK    */
#define NOVA_AIM_GET_THROW   _IOR(NOVA_AIM_MAGIC, 12, struct nova_throw_snap)

#endif /* NOVA_AIM_H */
