/*
 * nova_net.h -            (kernel/userspace shared)
 *
 *       :        MQTT broker (  broker.emqx.io:1883 /
 * broker.hivemq.com:1883 / test.mosquitto.org:1883)         .
 *
 *   -     (v2):
 *     (    )       6      + 8    ,     DRM     ;
 *   payload      RC4     (magic    ) ->         ->      ;
 *     (  )          ,     +  , mqtt.js   broker  
 *   WebSocket      -> RC4    ->    .     APK /      .
 *
 *   : MQTT payload          struct (  JSON,         ).
 *   : s32     (UE   ),     dx/dy,      (arm64 GKI      ).
 *
 * SINGLE source of truth: APK/       peer,        .
 * ioctl      _IOW/_IOR   (ASM-generic),   /       .
 *
 * ARM64 encoding: dir[31:30] | size[29:16] | type[15:8] | nr[7:0]
 * Device node: /dev/knet0 (   , misc char device, mode 0666)
 */
#ifndef NOVA_NET_H
#define NOVA_NET_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
#endif

#define NOVA_NET_MAGIC   'R'          /*   D/A/I/N    */
#define NOVA_NET_DEV     "/dev/knet0"
#define NOVA_NET_TEAM_MAX  24
#define NOVA_NET_PASS_MAX  16         /*     (    8      ) */

/* broker +      (ioctl   ;        ,   APK    ) */
struct nova_net_cfg {
    uint8_t  broker_ip[4];            /*          ,   185.223.151.155 */
    uint16_t broker_port;             /* 1883 (   MQTT) */
    uint16_t reserved;
    uint32_t enable;                  /* 1=       */
    uint32_t pub_interval_ms;         /*     ,    1000ms */
    char     team[NOVA_NET_TEAM_MAX]; /*    /   ,      ;  =     */
    char     pass[NOVA_NET_PASS_MAX]; /* RC4   ;  =     */
};

/*    /     (GET_ROOM,   DRM      ,   APK) */
struct nova_net_room {
    char     room[NOVA_NET_TEAM_MAX]; /* 6      (    +  ) */
    char     pass[NOVA_NET_PASS_MAX]; /* 8       (    +  ) */
    uint32_t ready;                   /* 1=    */
    uint32_t reserved;
};

/* peer    :                    */
#define NOVA_NET_PEER_MAGIC  0x50524452u   /* 'PRDR' */
#define NOVA_NET_PEER_ENEMY_MAX 8
struct nova_net_enemy {
    int32_t  dx, dy;                  /*    -      ,     (  ) */
    uint32_t color;                   /* ARGB:    /    */
    uint32_t reserved;
}; /* 16B */
struct nova_net_peer {
    uint32_t magic;                   /* NOVA_NET_PEER_MAGIC    */
    uint32_t dev_id;                  /*      (  ) */
    uint32_t seq;                     /*      */
    uint32_t stamp_ms;                /* jiffies    ms,      */
    int32_t  self_x, self_y;          /*           */
    uint32_t n_enemy;
    uint32_t reserved;
    struct nova_net_enemy enemies[NOVA_NET_PEER_ENEMY_MAX];
}; /* 8*4 + 8*16 = 160B */

#define NOVA_NET_PEER_MAX  8          /*      8     */
#define NOVA_NET_PEER_TTL_MS  5000    /* 5s          */

/*      (GET_STATUS    ) */
#define NOVA_NET_ST_DOWN   0
#define NOVA_NET_ST_CONN   1
#define NOVA_NET_ST_ERR    2

#define NOVA_NET_SET_CFG    _IOW(NOVA_NET_MAGIC, 1, struct nova_net_cfg)
#define NOVA_NET_GET_PEER   _IOR(NOVA_NET_MAGIC, 2, struct nova_net_peer)
#define NOVA_NET_STATUS     _IOR(NOVA_NET_MAGIC, 3, uint32_t)
#define NOVA_NET_GET_ROOM   _IOR(NOVA_NET_MAGIC, 4, struct nova_net_room)

#endif /* NOVA_NET_H */
