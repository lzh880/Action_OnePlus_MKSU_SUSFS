/*
 * nova_net.c - 异地共享雷达 · 内核精简 MQTT 客户端 (built-in, zero userspace)
 *
 * 零服务器方案: 借免费公共 MQTT broker (broker.emqx.io:1883 等) 作公共节点。
 *
 * 房主-观众模式 (v2):
 *   房主手机内核自动生成 6 位房间号 + 8 位密码 (DRM 悬浮窗显示);
 *   发布前用密码对整包 struct nova_net_peer 做 RC4 对称加密 (含 magic),
 *   观众浏览器用同一密码解密 -> magic 不符(密码错)即丢弃;
 *   观众端零安装, 纯静态网页 + mqtt.js 走 broker 的 WebSocket 端口。
 *
 * 数据流:
 *   nova_aim.__na_get_world_snap() -> self + 敌人相对世界坐标
 *        -> struct nova_net_peer -> RC4(pass) -> MQTT PUBLISH -> broker
 *        -> broker -> 观众浏览器 mqtt.js -> RC4(pass) 解密 -> 画雷达
 *
 * 约束:
 *   - 全程整数 (arm64 GKI 软浮点约束), 坐标 int32 厘米
 *   - 零 hook, 零 ptrace, 零 usermodehelper, 零用户进程; 仅内核 socket
 *   - peers 快照双缓冲发布: kthread 写 back, 原子切 front; DRM 绘制侧无锁读
 *
 * kallsyms 代号化: 所有全局符号 __nk_* (net kernel), 无 nova/cheat 语义。
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/socket.h>
#include <linux/net.h>
#include <net/sock.h>
#include <linux/in.h>
#include <linux/uaccess.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/random.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "nova_net.h"
#include "nova_target.h"

/* ------------------------------------------------------------------ */
/* 默认 broker: broker.emqx.io 的 A 记录之一 (公共免费 MQTT, 免注册)。  *
 * 真机可用 SET_CFG ioctl 覆盖成任意 IP/端口/队伍码。                    */
/* ------------------------------------------------------------------ */
/* 默认 broker: EMQX 国内节点 broker-cn.emqx.io (2026-12-21 解析 103.97.176.73)
 * 国内直连无需 VPN; 与观众端网页 wss://broker-cn.emqx.io:8084 是同一 broker,
 * 只是端口不同(MQTT TCP 1883 vs WebSocket 8084), topic 互通。 */
#ifndef __NK_DFLT_IP0
#define __NK_DFLT_IP0 103
#define __NK_DFLT_IP1 97
#define __NK_DFLT_IP2 176
#define __NK_DFLT_IP3 73
#endif
#define __NK_DFLT_PORT   1883
#define __NK_TOPIC_PRE   "krd/"

/* 可见字符表: 去掉易混淆的 I/O/0/1, 32 个字符 -> %32 无偏 */
static const char __nk_alpha[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
#define __NK_ALPHA_N 32
#define __NK_ROOM_LEN  6
#define __NK_PASS_LEN  8

struct __nk_state {
    struct socket      *sock;
    struct task_struct *thr;
    struct nova_net_cfg cfg;
    atomic_t            state;
    u32                 dev_id;
    u32                 seq;
    /* 逻辑 peers: 按 dev_id 聚合, 仅 kthread 访问 (单线程无锁) */
    struct nova_net_peer peers[NOVA_NET_PEER_MAX];
    /* 发布快照: 双缓冲, kthread 写 back -> 原子切 front, draw 侧无锁读 */
    struct nova_net_peer snap[2][NOVA_NET_PEER_MAX];
    int                  snap_n[2];
    int                  snap_front;
    /* MQTT 收包累积缓冲 */
    u8                  rx[2048];
    int                 rx_len;
};

static struct __nk_state __nk;
static DEFINE_MUTEX(__nk_cfg_lk);

/* -------------------- 小工具 -------------------- */
static u32 __nk_now_ms(void)
{
    return jiffies_to_msecs(jiffies);
}

static int __nk_topic(char *out, int cap)
{
    int n;
    n = snprintf(out, cap, __NK_TOPIC_PRE "%s",
                 __nk.cfg.team[0] ? __nk.cfg.team : "default");
    if (n < 0) n = 0;
    if (n >= cap) n = cap - 1;
    return n;
}

/* MQTT remaining length 可变长编码 (最多 4 字节) */
static int __nk_enc_len(u8 *buf, int len)
{
    int n = 0;
    u8 b;
    do {
        b = (u8)(len % 128);
        len /= 128;
        if (len) b |= 0x80;
        buf[n++] = b;
    } while (len && n < 4);
    return n;
}

/* 一次性发送 (kernel_sendmsg, kvec) */
static int __nk_send(u8 *buf, int len)
{
    struct kvec iov;
    struct msghdr msg;
    int ret;
    if (!__nk.sock || len <= 0) return -EINVAL;
    iov.iov_base = buf;
    iov.iov_len  = len;
    memset(&msg, 0, sizeof(msg));
    ret = kernel_sendmsg(__nk.sock, &msg, &iov, 1, len);
    return (ret == len) ? 0 : (ret < 0 ? ret : -EIO);
}

/* -------------------- RC4 对称加密 (整数实现, 无浮点) -------------------- */
/* 原地异或: data ^= keystream。加解密同一函数。key = 密码 ASCII 字节。 */
static void __nk_rc4(u8 *data, int len, const u8 *key, int klen)
{
    u8 s[256];
    int i, j = 0, n;
    if (klen <= 0) return;              /* 密码空: 不加密(兜底, 正常不会发生) */
    for (i = 0; i < 256; i++) s[i] = (u8)i;
    for (i = 0; i < 256; i++) {
        u8 t;
        j = (j + s[i] + key[i % klen]) & 0xff;
        t = s[i]; s[i] = s[j]; s[j] = t;
    }
    i = j = 0;
    for (n = 0; n < len; n++) {
        u8 t;
        i = (i + 1) & 0xff;
        j = (j + s[i]) & 0xff;
        t = s[i]; s[i] = s[j]; s[j] = t;
        data[n] ^= s[(s[i] + s[j]) & 0xff];
    }
}

static int __nk_pass_len(void)
{
    int n = strlen(__nk.cfg.pass);
    return n > 0 ? n : 0;
}

/* 生成可见房间号/密码 (get_random_u32 -> 32 字符表) */
static void __nk_gen_code(char *out, int n)
{
    int i;
    for (i = 0; i < n; i++)
        out[i] = __nk_alpha[get_random_u32() & 31];   /* 32 表, 掩码无偏 */
    out[n] = 0;
}

/* 确保房间号/密码存在: 空则自动生成 */
static void __nk_ensure_room(void)
{
    if (!__nk.cfg.team[0])
        __nk_gen_code(__nk.cfg.team, __NK_ROOM_LEN);
    if (!__nk.cfg.pass[0])
        __nk_gen_code(__nk.cfg.pass, __NK_PASS_LEN);
}

/* -------------------- MQTT 报文构造 -------------------- */
static int __nk_mqtt_connect(void)
{
    u8 pkt[128];
    u8 cid[32];
    int p = 0, clen, rlen;
    snprintf(cid, sizeof(cid), "krd%08x", __nk.dev_id);
    clen = strlen(cid);

    /* variable header: 0x00 0x04 "MQTT" 0x04 <flags> <keepalive hi/lo> */
    pkt[p++] = 0x10;                 /* CONNECT, 留 rlen 位 */
    p++;                             /* placeholder remaining length */
    pkt[p++] = 0x00; pkt[p++] = 0x04;
    pkt[p++] = 'M'; pkt[p++] = 'Q'; pkt[p++] = 'T'; pkt[p++] = 'T';
    pkt[p++] = 0x04;                 /* protocol level 3.1.1 */
    pkt[p++] = 0x02;                 /* clean session */
    pkt[p++] = 0x00; pkt[p++] = 0x3C; /* keepalive 60s */
    /* payload: client id */
    pkt[p++] = (u8)(clen >> 8); pkt[p++] = (u8)clen;
    memcpy(pkt + p, cid, clen); p += clen;
    rlen = p - 2;
    pkt[1] = (u8)rlen;               /* rlen < 128 here */
    return __nk_send(pkt, p);
}

static int __nk_mqtt_subscribe(void)
{
    u8 pkt[128];
    char topic[64];
    int tlen, p = 0, rlen;
    tlen = __nk_topic(topic, sizeof(topic));

    pkt[p++] = 0x82;                 /* SUBSCRIBE, QoS 1 */
    p++;                             /* placeholder */
    pkt[p++] = 0x00; pkt[p++] = 0x01; /* packet id */
    pkt[p++] = (u8)(tlen >> 8); pkt[p++] = (u8)tlen;
    memcpy(pkt + p, topic, tlen); p += tlen;
    pkt[p++] = 0x00;                 /* requested QoS 0 */
    rlen = p - 2;
    pkt[1] = (u8)rlen;
    return __nk_send(pkt, p);
}

static int __nk_mqtt_pingreq(void)
{
    u8 pkt[2] = { 0xC0, 0x00 };
    return __nk_send(pkt, 2);
}

/* 发布本地快照: 构造 peer -> RC4 加密 -> MQTT PUBLISH */
static int __nk_mqtt_publish_local(void)
{
    struct nova_world_snap *ws;
    struct nova_net_peer peer;
    u8 pkt[320];                     /* topic(~64) + 160B peer + 头, 足够 */
    char topic[64];
    int tlen, plen, p = 0, rlen, nlen, i, n;

    ws = __na_get_world_snap();
    memset(&peer, 0, sizeof(peer));
    peer.magic     = NOVA_NET_PEER_MAGIC;
    peer.dev_id    = __nk.dev_id;
    peer.seq       = ++__nk.seq;
    peer.stamp_ms  = __nk_now_ms();
    if (ws) {
        peer.self_x = ws->self_x;
        peer.self_y = ws->self_y;
        n = (int)READ_ONCE(ws->n);
        if (n > NOVA_NET_PEER_ENEMY_MAX) n = NOVA_NET_PEER_ENEMY_MAX;
        for (i = 0; i < n; i++) {
            peer.enemies[i].dx    = ws->e[i].dx;
            peer.enemies[i].dy    = ws->e[i].dy;
            peer.enemies[i].color = ws->e[i].color;
        }
        peer.n_enemy = (u32)n;
    }

    /* 整包加密: magic 也一起加密, 密码错的解出来 magic 不符 */
    plen = sizeof(peer);
    __nk_rc4((u8 *)&peer, plen,
             (const u8 *)__nk.cfg.pass, __nk_pass_len());

    tlen = __nk_topic(topic, sizeof(topic));

    pkt[p++] = 0x30;                 /* PUBLISH, QoS 0 */
    p++;                             /* placeholder remaining length */
    pkt[p++] = (u8)(tlen >> 8); pkt[p++] = (u8)tlen;
    memcpy(pkt + p, topic, tlen); p += tlen;
    memcpy(pkt + p, &peer, plen); p += plen;
    rlen = p - 2;
    nlen = __nk_enc_len(pkt + 1, rlen);
    /* 变长长度可能占 1..4 字节; 若 >1 需要把 payload 后移 */
    if (nlen != 1) {
        int extra = nlen - 1;
        memmove(pkt + 2 + nlen, pkt + 2, p - 2);
        p += extra;
    }
    return __nk_send(pkt, p);
}

/* -------------------- 收包聚合 + 帧处理 -------------------- */
static void __nk_store_peer(struct nova_net_peer *in)
{
    int i, slot = -1, oldest = 0;
    u32 ots = 0xffffffff;

    if (in->magic != NOVA_NET_PEER_MAGIC || in->dev_id == __nk.dev_id)
        return;
    for (i = 0; i < NOVA_NET_PEER_MAX; i++) {
        if (__nk.peers[i].magic == in->magic &&
            __nk.peers[i].dev_id == in->dev_id) { slot = i; break; }
        if (__nk.peers[i].stamp_ms < ots) { ots = __nk.peers[i].stamp_ms; oldest = i; }
    }
    if (slot < 0) slot = oldest;       /* 满则替换最旧 */
    memcpy(&__nk.peers[slot], in, sizeof(*in));
    READ_ONCE(__nk.peers[slot].stamp_ms); /* barrier pair */
}

/* kthread 把逻辑 peers 重新发布为双缓冲快照 (draw 侧无锁读) */
static void __nk_republish(void)
{
    int f = READ_ONCE(__nk.snap_front);
    int b = f ^ 1;
    u32 now = __nk_now_ms();
    int i, n = 0;
    for (i = 0; i < NOVA_NET_PEER_MAX; i++) {
        struct nova_net_peer *p = &__nk.peers[i];
        if (p->magic != NOVA_NET_PEER_MAGIC) continue;
        if (now - p->stamp_ms > NOVA_NET_PEER_TTL_MS) continue; /* 过期 */
        memcpy(&__nk.snap[b][n], p, sizeof(*p));
        n++;
    }
    WRITE_ONCE(__nk.snap_n[b], n);
    smp_store_release(&__nk.snap_front, b);
}

static void __nk_pingresp(void)
{
    u8 pkt[2] = { 0xD0, 0x00 };
    __nk_send(pkt, 2);
}

static void __nk_on_frame(u8 type, u8 *pl, int plen)
{
    if (type == 0x20) {               /* CONNACK */
        if (plen >= 2 && pl[1] == 0)
            atomic_set(&__nk.state, NOVA_NET_ST_CONN);
        else
            atomic_set(&__nk.state, NOVA_NET_ST_ERR);
    } else if (type == 0x30) {        /* PUBLISH */
        int tlen, poff;
        if (plen < 2) return;
        tlen = (pl[0] << 8) | pl[1];
        poff = 2 + tlen;
        if (poff > plen) return;
        if (plen - poff >= (int)sizeof(struct nova_net_peer)) {
            struct nova_net_peer tmp;
            memcpy(&tmp, pl + poff, sizeof(tmp));
            /* 先解密再校验 magic: 其它房间/密码错的包自然被丢弃 */
            __nk_rc4((u8 *)&tmp, sizeof(tmp),
                     (const u8 *)__nk.cfg.pass, __nk_pass_len());
            if (tmp.magic == NOVA_NET_PEER_MAGIC)
                __nk_store_peer(&tmp);
        }
        __nk_republish();
    } else if (type == 0x0C) {        /* PINGREQ (type=12) -> PINGRESP */
        __nk_pingresp();
    }
    /* 0x90 SUBACK / 0xD0 PINGRESP: 忽略 */
}

/* 非阻塞读 + 累积解析完整 MQTT 帧 */
static void __nk_pump(void)
{
    struct kvec iov;
    struct msghdr msg;
    int got, cap;
    u8 tmp[1024];

    if (!__nk.sock) return;
    cap = (int)sizeof(__nk.rx) - __nk.rx_len;
    if (cap <= 0) { __nk.rx_len = 0; return; }  /* 溢出丢弃重同步 */
    iov.iov_base = tmp;
    iov.iov_len  = min(cap, (int)sizeof(tmp));
    memset(&msg, 0, sizeof(msg));
    got = kernel_recvmsg(__nk.sock, &msg, &iov, 1, iov.iov_len, MSG_DONTWAIT);
    if (got > 0) {
        if (__nk.rx_len + got > (int)sizeof(__nk.rx))
            got = (int)sizeof(__nk.rx) - __nk.rx_len;
        memcpy(__nk.rx + __nk.rx_len, tmp, got);
        __nk.rx_len += got;
    }

    /* 解析帧: 固定头 + 变长 remaining length + payload */
    while (__nk.rx_len >= 2) {
        u8 type = __nk.rx[0] >> 4;
        int mul = 1, rl = 0, hlen = 1, i, b = 0;
        int total;
        for (i = 0; i < 4 && (1 + i) < __nk.rx_len; i++) {
            b = __nk.rx[1 + i];
            rl += (b & 0x7f) * mul;
            mul *= 128;
            hlen++;
            if (!(b & 0x80)) break;
        }
        if (b & 0x80) break;           /* remaining length 未收全 */
        total = hlen + rl;
        if (__nk.rx_len < total) break;/* payload 未收全 */
        __nk_on_frame(type, __nk.rx + hlen, rl);
        /* 移除已处理帧 */
        __nk.rx_len -= total;
        if (__nk.rx_len > 0)
            memmove(__nk.rx, __nk.rx + total, __nk.rx_len);
    }
}

/* -------------------- 连接 / 握手 -------------------- */
static int __nk_connect(void)
{
    struct sockaddr_in addr;
    int ret;
    ret = sock_create_kern(&init_net, AF_INET, SOCK_STREAM, IPPROTO_TCP, &__nk.sock);
    if (ret) return ret;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(__nk.cfg.broker_port);
    memcpy(&addr.sin_addr.s_addr, __nk.cfg.broker_ip, 4);
    ret = __nk.sock->ops->connect(__nk.sock, (struct sockaddr *)&addr,
                                   sizeof(addr), 0);
    if (ret) {
        sock_release(__nk.sock);
        __nk.sock = NULL;
        return ret;
    }
    return 0;
}

static int __nk_handshake(void)
{
    int tries;
    __nk.rx_len = 0;
    if (__nk_mqtt_connect() != 0) return -EIO;
    /* 等 CONNACK (非阻塞 pump 循环) */
    for (tries = 0; tries < 100 && atomic_read(&__nk.state) != NOVA_NET_ST_CONN; tries++) {
        __nk_pump();
        schedule_timeout_interruptible(msecs_to_jiffies(20));
    }
    if (atomic_read(&__nk.state) != NOVA_NET_ST_CONN) return -ETIMEDOUT;
    __nk_mqtt_subscribe();
    return 0;
}

/* -------------------- 主收发线程 -------------------- */
static int __nk_thread(void *arg)
{
    unsigned long last_pub = 0;
    unsigned long last_ping = jiffies;

    while (!kthread_should_stop()) {
        if (atomic_read(&__nk.state) != NOVA_NET_ST_CONN || !__nk.sock) {
            if (__nk_connect() == 0 && __nk_handshake() == 0) {
                /* 无日志: dmesg 不留痕迹 */
            } else {
                atomic_set(&__nk.state, NOVA_NET_ST_ERR);
                if (__nk.sock) { sock_release(__nk.sock); __nk.sock = NULL; }
                schedule_timeout_interruptible(msecs_to_jiffies(3000));
                continue;
            }
        }
        /* 定期发布本地快照 */
        if (time_after_eq(jiffies, last_pub +
                          msecs_to_jiffies(__nk.cfg.pub_interval_ms ? : 1000))) {
            __nk_mqtt_publish_local();
            last_pub = jiffies;
        }
        /* keepalive: 30s PINGREQ */
        if (time_after_eq(jiffies, last_ping + msecs_to_jiffies(30000))) {
            __nk_mqtt_pingreq();
            last_ping = jiffies;
        }
        __nk_pump();
        schedule_timeout_interruptible(msecs_to_jiffies(20));
    }
    if (__nk.sock) { sock_release(__nk.sock); __nk.sock = NULL; }
    atomic_set(&__nk.state, NOVA_NET_ST_DOWN);
    return 0;
}

/* -------------------- 内核侧 accessor (draw / ioctl 用) -------------------- */
int __nk_get_peers(struct nova_net_peer *out, int max)
{
    int f = smp_load_acquire(&__nk.snap_front);
    int n = READ_ONCE(__nk.snap_n[f]);
    if (n > max) n = max;
    if (n > 0 && out)
        memcpy(out, __nk.snap[f], n * sizeof(struct nova_net_peer));
    return n;
}
EXPORT_SYMBOL_GPL(__nk_get_peers);

int __nk_status(void)
{
    return atomic_read(&__nk.state);
}
EXPORT_SYMBOL_GPL(__nk_status);

/* 房间号/密码读回 (ioctl + DRM 悬浮窗显示) */
int __nk_get_room(struct nova_net_room *out)
{
    if (!out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    strscpy(out->room, __nk.cfg.team, sizeof(out->room));
    strscpy(out->pass, __nk.cfg.pass, sizeof(out->pass));
    out->ready = 1;
    return 0;
}
EXPORT_SYMBOL_GPL(__nk_get_room);

/* 供 nova_draw.c 一行画出: "R:XXXXXX P:XXXXXXXX"
 * 网页地址前缀是编译期常量(部署时填), 房间号+密码运行时随机生成。
 * 朋友打开 <前缀>?r=房间&p=密码 即自动连上。 */
#ifndef __NK_VIEWER_URL
#define __NK_VIEWER_URL "https://nova-viewer.pages.dev/"
#endif
int __nk_get_room_text(char *buf, int cap)
{
    return snprintf(buf, cap, "R:%s P:%s", __nk.cfg.team, __nk.cfg.pass);
}
EXPORT_SYMBOL_GPL(__nk_get_room_text);

/* RAD 开关联动: 打开雷达 -> 自动生成房间并启动收发线程; 关闭 -> 停线程。
 * 由 nova_draw.c 的 RAD toggle 直接调用, 全程内核, 零 APK。 */
static void __nk_start(void);
static void __nk_stop(void);
int __nk_set_enabled(int enable)
{
    mutex_lock(&__nk_cfg_lk);
    enable = enable ? 1 : 0;
    if (enable && !__nk.cfg.enable) {
        __nk_ensure_room();          /* 确保房间号/密码存在 */
        __nk.cfg.enable = 1;
        __nk_start();
    } else if (!enable && __nk.cfg.enable) {
        __nk.cfg.enable = 0;
        __nk_stop();
    }
    mutex_unlock(&__nk_cfg_lk);
    return 0;
}
EXPORT_SYMBOL_GPL(__nk_set_enabled);

/* -------------------- 生命周期 -------------------- */
static void __nk_start(void)
{
    if (__nk.thr && !IS_ERR(__nk.thr)) return;
    __nk.thr = kthread_run(__nk_thread, NULL, "knet_rx");
    if (IS_ERR(__nk.thr)) __nk.thr = NULL;
}

static void __nk_stop(void)
{
    if (__nk.thr) {
        kthread_stop(__nk.thr);
        __nk.thr = NULL;
    }
}

/* -------------------- file ops / ioctl -------------------- */
static long __nk_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
    int ret = 0;
    mutex_lock(&__nk_cfg_lk);
    switch (cmd) {
    case NOVA_NET_SET_CFG: {
        struct nova_net_cfg cfg;
        int was = (int)READ_ONCE(__nk.cfg.enable);
        if (copy_from_user(&cfg, (void __user *)arg, sizeof(cfg))) {
            ret = -EFAULT; break;
        }
        cfg.team[NOVA_NET_TEAM_MAX - 1] = 0;
        cfg.pass[NOVA_NET_PASS_MAX - 1] = 0;
        if (!cfg.broker_port) cfg.broker_port = __NK_DFLT_PORT;
        if (!cfg.pub_interval_ms) cfg.pub_interval_ms = 1000;
        __nk.cfg = cfg;
        __nk_ensure_room();            /* 空房间/密码 -> 自动生成 */
        if (cfg.enable && !was) __nk_start();
        else if (!cfg.enable && was) __nk_stop();
        break;
    }
    case NOVA_NET_GET_PEER: {
        struct nova_net_peer p;
        int n = __nk_get_peers(&p, 1);
        if (n <= 0) { ret = -ENOENT; break; }
        if (copy_to_user((void __user *)arg, &p, sizeof(p))) ret = -EFAULT;
        break;
    }
    case NOVA_NET_STATUS: {
        u32 st = (u32)__nk_status();
        if (copy_to_user((void __user *)arg, &st, sizeof(st))) ret = -EFAULT;
        break;
    }
    case NOVA_NET_GET_ROOM: {
        struct nova_net_room r;
        int n = __nk_get_room(&r);
        if (n != 0) { ret = n; break; }
        if (copy_to_user((void __user *)arg, &r, sizeof(r))) ret = -EFAULT;
        break;
    }
    default:
        ret = -ENOTTY;
    }
    mutex_unlock(&__nk_cfg_lk);
    return ret;
}

static int __nk_open(struct inode *i, struct file *f) { return 0; }
static int __nk_release(struct inode *i, struct file *f) { return 0; }

static const struct file_operations __nk_fops = {
    .owner          = THIS_MODULE,
    .unlocked_ioctl = __nk_ioctl,
    .compat_ioctl   = __nk_ioctl,
    .open           = __nk_open,
    .release        = __nk_release,
};

static struct miscdevice __nk_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name  = "knet0",
    .fops  = &__nk_fops,
    .mode  = 0666,
};

static int __init __nk_init(void)
{
    int ret;
    memset(&__nk, 0, sizeof(__nk));
    __nk.cfg.broker_ip[0] = __NK_DFLT_IP0;
    __nk.cfg.broker_ip[1] = __NK_DFLT_IP1;
    __nk.cfg.broker_ip[2] = __NK_DFLT_IP2;
    __nk.cfg.broker_ip[3] = __NK_DFLT_IP3;
    __nk.cfg.broker_port      = __NK_DFLT_PORT;
    __nk.cfg.pub_interval_ms  = 1000;
    __nk.dev_id    = get_random_u32();
    __nk.snap_front = 0;
    atomic_set(&__nk.state, NOVA_NET_ST_DOWN);
    __nk_ensure_room();               /* 开机即生成房间号+密码 */
    ret = misc_register(&__nk_misc);
    if (ret) return ret;
    /* 无日志: dmesg 不留痕迹 */
    return 0;
}

static void __exit __nk_exit(void)
{
    __nk_stop();
    misc_deregister(&__nk_misc);
    /* 无日志: dmesg 不留痕迹 */
}

module_init(__nk_init);
module_exit(__nk_exit);
MODULE_LICENSE("GPL");
