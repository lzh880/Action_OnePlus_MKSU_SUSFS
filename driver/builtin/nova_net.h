/*
 * nova_net.h - 异地共享雷达网络协议 (kernel/userspace shared)
 *
 * 零服务器方案: 借用免费公共 MQTT broker (如 broker.emqx.io:1883 /
 * broker.hivemq.com:1883 / test.mosquitto.org:1883) 作为公共中转节点。
 *
 * 房主-观众模式 (v2):
 *   房主(刷机手机)内核自动生成 6 位房间号 + 8 位密码, 显示在 DRM 悬浮窗上;
 *   payload 用密码做 RC4 流加密 (magic 也加密) -> 密码错解出乱码 -> 观众端丢弃;
 *   观众(朋友)纯浏览器打开静态网页, 输房间号+密码, mqtt.js 走 broker 的
 *   WebSocket 端口订阅 -> RC4 解密 -> 画雷达。房主侧零 APK / 零用户进程。
 *
 * 传输: MQTT payload 直接搬定长二进制 struct (无 JSON, 内核解析成本为零)。
 * 坐标: s32 世界坐标(UE 厘米), 相对量 dx/dy, 全程整数 (arm64 GKI 软浮点约束)。
 *
 * SINGLE source of truth: APK/工具若需要读 peer, 逐字复制本文件。
 * ioctl 号用标准 _IOW/_IOR 宏 (ASM-generic), 内核/用户态天然一致。
 *
 * ARM64 encoding: dir[31:30] | size[29:16] | type[15:8] | nr[7:0]
 * Device node: /dev/knet0 (代号化, misc char device, mode 0666)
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

#define NOVA_NET_MAGIC   'R'          /* 与 D/A/I/N 区分 */
#define NOVA_NET_DEV     "/dev/knet0"
#define NOVA_NET_TEAM_MAX  24
#define NOVA_NET_PASS_MAX  16         /* 密码缓冲(实际用 8 位可见字符) */

/* broker + 队伍配置 (ioctl 下发; 驱动内有默认值, 零 APK 也能跑) */
struct nova_net_cfg {
    uint8_t  broker_ip[4];            /* 点分十进制已转字节, 如 185.223.151.155 */
    uint16_t broker_port;             /* 1883 (明文 MQTT) */
    uint16_t reserved;
    uint32_t enable;                  /* 1=启动收发线程 */
    uint32_t pub_interval_ms;         /* 发布间隔, 默认 1000ms */
    char     team[NOVA_NET_TEAM_MAX]; /* 队伍码/房间号, 同一码互通; 空=自动生成 */
    char     pass[NOVA_NET_PASS_MAX]; /* RC4 密码; 空=自动生成 */
};

/* 房间号/密码读回 (GET_ROOM, 供 DRM 悬浮窗显示, 零 APK) */
struct nova_net_room {
    char     room[NOVA_NET_TEAM_MAX]; /* 6 位房间号 (可见大写+数字) */
    char     pass[NOVA_NET_PASS_MAX]; /* 8 位密码   (可见大写+数字) */
    uint32_t ready;                   /* 1=已生成 */
    uint32_t reserved;
};

/* peer 雷达点: 敌人相对「发布者自己」的世界坐标偏移 */
#define NOVA_NET_PEER_MAGIC  0x50524452u   /* 'PRDR' */
#define NOVA_NET_PEER_ENEMY_MAX 8
struct nova_net_enemy {
    int32_t  dx, dy;                  /* 敌人 - 发布者自身, 世界坐标(厘米) */
    uint32_t color;                   /* ARGB: 可见红/遮挡绿 */
    uint32_t reserved;
}; /* 16B */
struct nova_net_peer {
    uint32_t magic;                   /* NOVA_NET_PEER_MAGIC 校验 */
    uint32_t dev_id;                  /* 设备标识 (随机) */
    uint32_t seq;                     /* 发布序号 */
    uint32_t stamp_ms;                /* jiffies 单调 ms, 用于过期 */
    int32_t  self_x, self_y;          /* 发布者自身世界坐标 */
    uint32_t n_enemy;
    uint32_t reserved;
    struct nova_net_enemy enemies[NOVA_NET_PEER_ENEMY_MAX];
}; /* 8*4 + 8*16 = 160B */

#define NOVA_NET_PEER_MAX  8          /* 最多缓存 8 个队友 */
#define NOVA_NET_PEER_TTL_MS  5000    /* 5s 未更新则视作过期 */

/* 连接状态 (GET_STATUS 返回值) */
#define NOVA_NET_ST_DOWN   0
#define NOVA_NET_ST_CONN   1
#define NOVA_NET_ST_ERR    2

#define NOVA_NET_SET_CFG    _IOW(NOVA_NET_MAGIC, 1, struct nova_net_cfg)
#define NOVA_NET_GET_PEER   _IOR(NOVA_NET_MAGIC, 2, struct nova_net_peer)
#define NOVA_NET_STATUS     _IOR(NOVA_NET_MAGIC, 3, uint32_t)
#define NOVA_NET_GET_ROOM   _IOR(NOVA_NET_MAGIC, 4, struct nova_net_room)

#endif /* NOVA_NET_H */
