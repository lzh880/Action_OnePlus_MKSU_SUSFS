/*
 * nova_net.c -               MQTT     (built-in, zero userspace)
 *
 *       :       MQTT broker (broker.emqx.io:1883  )      .
 *
 *   -     (v2):
 *              6      + 8     (DRM      );
 *             struct nova_net_peer   RC4      (  magic),
 *                -> magic   (   )   ;
 *         ,       + mqtt.js   broker   WebSocket   .
 *
 *    :
 *   nova_aim.__aux_get_world_snap() -> self +         
 *        -> struct nova_net_peer -> RC4(pass) -> MQTT PUBLISH -> broker
 *        -> broker ->       mqtt.js -> RC4(pass)    ->    
 *
 *   :
 *   -      (arm64 GKI      ),    int32   
 *   -   hook,   ptrace,   usermodehelper,      ;     socket
 *   - peers        : kthread   back,     front; DRM       
 *
 * kallsyms    :        __nwk_* (net kernel),   nova/cheat   .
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
/*    broker: broker.emqx.io   A      (     MQTT,    ).  *
 *      SET_CFG ioctl       IP/  /   .                    */
/* ------------------------------------------------------------------ */
/*    broker: EMQX      broker-cn.emqx.io (2026-12-21    103.97.176.73)
 *        VPN;        wss://broker-cn.emqx.io:8084     broker,
 *       (MQTT TCP 1883 vs WebSocket 8084), topic   . */
#ifndef __NK_DFLT_IP0
#define __NK_DFLT_IP0 103
#define __NK_DFLT_IP1 97
#define __NK_DFLT_IP2 176
#define __NK_DFLT_IP3 73
#endif
#define __NK_DFLT_PORT   1883
#define __NK_TOPIC_PRE   "krd/"

/*      :        I/O/0/1, 32     -> %32    */
static const char __nwk_alpha[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
#define __NK_ALPHA_N 32
#define __NK_ROOM_LEN  6
#define __NK_PASS_LEN  8

struct __nwk_state {
    struct socket      *sock;
    struct task_struct *thr;
    struct nova_net_cfg cfg;
    atomic_t            state;
    u32                 dev_id;
    u32                 seq;
    /*    peers:   dev_id   ,   kthread    (     ) */
    struct nova_net_peer peers[NOVA_NET_PEER_MAX];
    /*     :    , kthread   back ->     front, draw      */
    struct nova_net_peer snap[2][NOVA_NET_PEER_MAX];
    int                  snap_n[2];
    int                  snap_front;
    /* MQTT        */
    u8                  rx[2048];
    int                 rx_len;
};

static struct __nwk_state __nk;
static DEFINE_MUTEX(__nwk_cfg_lk);

/* --------------------     -------------------- */
static u32 __nwk_now_ms(void)
{
    return jiffies_to_msecs(jiffies);
}

static int __nwk_topic(char *out, int cap)
{
    int n;
    n = snprintf(out, cap, __NK_TOPIC_PRE "%s",
                 __nk.cfg.team[0] ? __nk.cfg.team : "default");
    if (n < 0) n = 0;
    if (n >= cap) n = cap - 1;
    return n;
}

/* MQTT remaining length       (   4   ) */
static int __nwk_enc_len(u8 *buf, int len)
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

/*       (kernel_sendmsg, kvec) */
static int __nwk_send(u8 *buf, int len)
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

/* -------------------- RC4      (    ,    ) -------------------- */
/*     : data ^= keystream.       .key =    ASCII   . */
static void __nwk_rc4(u8 *data, int len, const u8 *key, int klen)
{
    u8 s[256];
    int i, j = 0, n;
    if (klen <= 0) return;              /*    :    (  ,       ) */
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

static int __nwk_pass_len(void)
{
    int n = strlen(__nk.cfg.pass);
    return n > 0 ? n : 0;
}

/*        /   (get_random_u32 -> 32    ) */
static void __nwk_gen_code(char *out, int n)
{
    int i;
    for (i = 0; i < n; i++)
        out[i] = __nwk_alpha[get_random_u32() & 31];   /* 32  ,      */
    out[n] = 0;
}

/*      /    :        */
static void __nwk_ensure_room(void)
{
    if (!__nk.cfg.team[0])
        __nwk_gen_code(__nk.cfg.team, __NK_ROOM_LEN);
    if (!__nk.cfg.pass[0])
        __nwk_gen_code(__nk.cfg.pass, __NK_PASS_LEN);
}

/* -------------------- MQTT      -------------------- */
static int __nwk_mqtt_connect(void)
{
    u8 pkt[128];
    u8 cid[32];
    int p = 0, clen, rlen;
    snprintf(cid, sizeof(cid), "krd%08x", __nk.dev_id);
    clen = strlen(cid);

    /* variable header: 0x00 0x04 "MQTT" 0x04 <flags> <keepalive hi/lo> */
    pkt[p++] = 0x10;                 /* CONNECT,   rlen   */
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
    return __nwk_send(pkt, p);
}

static int __nwk_mqtt_subscribe(void)
{
    u8 pkt[128];
    char topic[64];
    int tlen, p = 0, rlen;
    tlen = __nwk_topic(topic, sizeof(topic));

    pkt[p++] = 0x82;                 /* SUBSCRIBE, QoS 1 */
    p++;                             /* placeholder */
    pkt[p++] = 0x00; pkt[p++] = 0x01; /* packet id */
    pkt[p++] = (u8)(tlen >> 8); pkt[p++] = (u8)tlen;
    memcpy(pkt + p, topic, tlen); p += tlen;
    pkt[p++] = 0x00;                 /* requested QoS 0 */
    rlen = p - 2;
    pkt[1] = (u8)rlen;
    return __nwk_send(pkt, p);
}

static int __nwk_mqtt_pingreq(void)
{
    u8 pkt[2] = { 0xC0, 0x00 };
    return __nwk_send(pkt, 2);
}

/*       :    peer -> RC4    -> MQTT PUBLISH */
static int __nwk_mqtt_publish_local(void)
{
    struct nova_world_snap *ws;
    struct nova_net_peer peer;
    u8 pkt[320];                     /* topic(~64) + 160B peer +  ,    */
    char topic[64];
    int tlen, plen, p = 0, rlen, nlen, i, n;

    ws = __aux_get_world_snap();
    memset(&peer, 0, sizeof(peer));
    peer.magic     = NOVA_NET_PEER_MAGIC;
    peer.dev_id    = __nk.dev_id;
    peer.seq       = ++__nk.seq;
    peer.stamp_ms  = __nwk_now_ms();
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

    /*     : magic      ,         magic    */
    plen = sizeof(peer);
    __nwk_rc4((u8 *)&peer, plen,
             (const u8 *)__nk.cfg.pass, __nwk_pass_len());

    tlen = __nwk_topic(topic, sizeof(topic));

    pkt[p++] = 0x30;                 /* PUBLISH, QoS 0 */
    p++;                             /* placeholder remaining length */
    pkt[p++] = (u8)(tlen >> 8); pkt[p++] = (u8)tlen;
    memcpy(pkt + p, topic, tlen); p += tlen;
    memcpy(pkt + p, &peer, plen); p += plen;
    rlen = p - 2;
    nlen = __nwk_enc_len(pkt + 1, rlen);
    /*         1..4   ;   >1     payload    */
    if (nlen != 1) {
        int extra = nlen - 1;
        memmove(pkt + 2 + nlen, pkt + 2, p - 2);
        p += extra;
    }
    return __nwk_send(pkt, p);
}

/* --------------------      +     -------------------- */
static void __nwk_store_peer(struct nova_net_peer *in)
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
    if (slot < 0) slot = oldest;       /*        */
    memcpy(&__nk.peers[slot], in, sizeof(*in));
    READ_ONCE(__nk.peers[slot].stamp_ms); /* barrier pair */
}

/* kthread     peers            (draw     ) */
static void __nwk_republish(void)
{
    int f = READ_ONCE(__nk.snap_front);
    int b = f ^ 1;
    u32 now = __nwk_now_ms();
    int i, n = 0;
    for (i = 0; i < NOVA_NET_PEER_MAX; i++) {
        struct nova_net_peer *p = &__nk.peers[i];
        if (p->magic != NOVA_NET_PEER_MAGIC) continue;
        if (now - p->stamp_ms > NOVA_NET_PEER_TTL_MS) continue; /*    */
        memcpy(&__nk.snap[b][n], p, sizeof(*p));
        n++;
    }
    WRITE_ONCE(__nk.snap_n[b], n);
    smp_store_release(&__nk.snap_front, b);
}

static void __nwk_pingresp(void)
{
    u8 pkt[2] = { 0xD0, 0x00 };
    __nwk_send(pkt, 2);
}

static void __nwk_on_frame(u8 type, u8 *pl, int plen)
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
            /*        magic:     /           */
            __nwk_rc4((u8 *)&tmp, sizeof(tmp),
                     (const u8 *)__nk.cfg.pass, __nwk_pass_len());
            if (tmp.magic == NOVA_NET_PEER_MAGIC)
                __nwk_store_peer(&tmp);
        }
        __nwk_republish();
    } else if (type == 0x0C) {        /* PINGREQ (type=12) -> PINGRESP */
        __nwk_pingresp();
    }
    /* 0x90 SUBACK / 0xD0 PINGRESP:    */
}

/*      +        MQTT   */
static void __nwk_pump(void)
{
    struct kvec iov;
    struct msghdr msg;
    int got, cap;
    u8 tmp[1024];

    if (!__nk.sock) return;
    cap = (int)sizeof(__nk.rx) - __nk.rx_len;
    if (cap <= 0) { __nk.rx_len = 0; return; }  /*         */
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

    /*    :     +    remaining length + payload */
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
        if (b & 0x80) break;           /* remaining length     */
        total = hlen + rl;
        if (__nk.rx_len < total) break;/* payload     */
        __nwk_on_frame(type, __nk.rx + hlen, rl);
        /*        */
        __nk.rx_len -= total;
        if (__nk.rx_len > 0)
            memmove(__nk.rx, __nk.rx + total, __nk.rx_len);
    }
}

/* --------------------    /    -------------------- */
static int __nwk_connect(void)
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

static int __nwk_handshake(void)
{
    int tries;
    __nk.rx_len = 0;
    if (__nwk_mqtt_connect() != 0) return -EIO;
    /*   CONNACK (    pump   ) */
    for (tries = 0; tries < 100 && atomic_read(&__nk.state) != NOVA_NET_ST_CONN; tries++) {
        __nwk_pump();
        schedule_timeout_interruptible(msecs_to_jiffies(20));
    }
    if (atomic_read(&__nk.state) != NOVA_NET_ST_CONN) return -ETIMEDOUT;
    __nwk_mqtt_subscribe();
    return 0;
}

/* --------------------       -------------------- */
static int __nwk_thread(void *arg)
{
    unsigned long last_pub = 0;
    unsigned long last_ping = jiffies;

    while (!kthread_should_stop()) {
        if (atomic_read(&__nk.state) != NOVA_NET_ST_CONN || !__nk.sock) {
            if (__nwk_connect() == 0 && __nwk_handshake() == 0) {
                /*    : dmesg      */
            } else {
                atomic_set(&__nk.state, NOVA_NET_ST_ERR);
                if (__nk.sock) { sock_release(__nk.sock); __nk.sock = NULL; }
                schedule_timeout_interruptible(msecs_to_jiffies(3000));
                continue;
            }
        }
        /*          */
        if (time_after_eq(jiffies, last_pub +
                          msecs_to_jiffies(__nk.cfg.pub_interval_ms ? : 1000))) {
            __nwk_mqtt_publish_local();
            last_pub = jiffies;
        }
        /* keepalive: 30s PINGREQ */
        if (time_after_eq(jiffies, last_ping + msecs_to_jiffies(30000))) {
            __nwk_mqtt_pingreq();
            last_ping = jiffies;
        }
        __nwk_pump();
        schedule_timeout_interruptible(msecs_to_jiffies(20));
    }
    if (__nk.sock) { sock_release(__nk.sock); __nk.sock = NULL; }
    atomic_set(&__nk.state, NOVA_NET_ST_DOWN);
    return 0;
}

/* --------------------     accessor (draw / ioctl  ) -------------------- */
int __nwk_get_peers(struct nova_net_peer *out, int max)
{
    int f = smp_load_acquire(&__nk.snap_front);
    int n = READ_ONCE(__nk.snap_n[f]);
    if (n > max) n = max;
    if (n > 0 && out)
        memcpy(out, __nk.snap[f], n * sizeof(struct nova_net_peer));
    return n;
}

int __nwk_status(void)
{
    return atomic_read(&__nk.state);
}

/*    /     (ioctl + DRM      ) */
int __nwk_get_room(struct nova_net_room *out)
{
    if (!out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    strscpy(out->room, __nk.cfg.team, sizeof(out->room));
    strscpy(out->pass, __nk.cfg.pass, sizeof(out->pass));
    out->ready = 1;
    return 0;
}

/*   nova_draw.c     : "R:XXXXXX P:XXXXXXXX"
 *             (    ),    +         .
 *      <  >?r=  &p=        . */
#ifndef __NK_VIEWER_URL
#define __NK_VIEWER_URL "https://nova-viewer.pages.dev/"
#endif
int __nwk_get_room_text(char *buf, int cap)
{
    return snprintf(buf, cap, "R:%s P:%s", __nk.cfg.team, __nk.cfg.pass);
}

/* RAD     :      ->              ;    ->    .
 *   nova_draw.c   RAD toggle     ,     ,   APK. */
static void __nwk_start(void);
static void __nwk_stop(void);
int __nwk_set_enabled(int enable)
{
    mutex_lock(&__nwk_cfg_lk);
    enable = enable ? 1 : 0;
    if (enable && !__nk.cfg.enable) {
        __nwk_ensure_room();          /*      /     */
        __nk.cfg.enable = 1;
        __nwk_start();
    } else if (!enable && __nk.cfg.enable) {
        __nk.cfg.enable = 0;
        __nwk_stop();
    }
    mutex_unlock(&__nwk_cfg_lk);
    return 0;
}

/* --------------------      -------------------- */
static void __nwk_start(void)
{
    if (__nk.thr && !IS_ERR(__nk.thr)) return;
    __nk.thr = kthread_run(__nwk_thread, NULL, "kworker/u16:10");
    if (IS_ERR(__nk.thr)) __nk.thr = NULL;
}

static void __nwk_stop(void)
{
    if (__nk.thr) {
        kthread_stop(__nk.thr);
        __nk.thr = NULL;
    }
}

static int __init __nwk_init(void)
{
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
    __nwk_ensure_room();               /*         +   */
    return 0;
}

late_initcall(__nwk_init);
