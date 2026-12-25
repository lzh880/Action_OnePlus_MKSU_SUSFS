/*
 * nova_http.c - IPv6 直连观众端 (built-in, zero userspace process)
 *
 * 房主手机(open IPv6)内核直接开一个 IPv6 HTTP 服务, 生成形如
 *   http://[2409:xxxx:...]:8080/
 * 的链接, 显示在 DRM 悬浮窗上。朋友用浏览器打开这个链接, 直接连到房主手机,
 * 复用同源自建的网页轮询 /data 拿雷达数据。全程:
 *   - 零用户进程 / 零 APK / 零 broker / 零公网服务器 / 国内直连
 *
 * 数据来源: nova_aim.__na_get_world_snap() 的本端 self + 敌人相对坐标,
 *           /data 吐 JSON, 网页画雷达。
 *
 * 暴露面: 一个 IPv6 监听 socket(/proc/net/tcp6 可见) + 固定端口 8080,
 *         无设备节点, 无日志, 符号全 static + __nh_* 代号。
 *
 * kallsyms 代号化: __nh_* (net http), 无 nova/cheat 语义。
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/socket.h>
#include <linux/net.h>
#include <net/sock.h>
#include <net/net_namespace.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <net/ipv6.h>
#include <net/addrconf.h>
#include <net/if_inet6.h>
#include <linux/netdevice.h>
#include <linux/rcupdate.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/fcntl.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/errno.h>
#include "nova_target.h"

#define __NH_PORT   8080
#define __NH_BACKLOG 8

/* 本端世界快照 (nova_target.h 定义), weak: aim 未编入时不崩 */
extern struct nova_world_snap *__na_get_world_snap(void)
    __attribute__((weak));
#define __NH_COLOR_COVER 0xFF00FF00u

static struct socket      *__nh_srv = NULL;
static struct task_struct *__nh_thr = NULL;
static struct in6_addr     __nh_addr;      /* 找到的公网 IPv6 */
static atomic_t            __nh_on = ATOMIC_INIT(0);

/* ---------------- 找公网 IPv6 (非 loopback / 非 link-local) ---------------- */
static int __nh_find_ipv6(struct in6_addr *out)
{
    struct net_device *dev;
    struct inet6_dev *idev;
    struct inet6_ifaddr *ifa;
    int found = 0;

    rcu_read_lock();
    for_each_netdev_rcu(&init_net, dev) {
        if (dev->flags & IFF_LOOPBACK) continue;
        if (!(dev->flags & IFF_UP)) continue;
        idev = in6_dev_get(dev);          /* 持引用, 可在 RCU 内安全取 */
        if (!idev) continue;
        read_lock_bh(&idev->lock);
        list_for_each_entry(ifa, &idev->addr_list, if_list) {
            if (ifa->flags & IFA_F_TENTATIVE) continue;
            if (ifa->flags & IFA_F_DEPRECATED) continue;
            if (ifa->scope == IPV6_ADDR_LINKLOCAL) continue;
            if (ipv6_addr_is_multicast(&ifa->addr)) continue;
            if (ipv6_addr_loopback(&ifa->addr)) continue;
            memcpy(out, &ifa->addr, sizeof(*out));
            found = 1;
            break;
        }
        read_unlock_bh(&idev->lock);
        in6_dev_put(idev);
        if (found) break;
    }
    rcu_read_unlock();
    return found ? 0 : -ENODEV;
}

/* ---------------- /data: 本端雷达 JSON ---------------- */
static int __nh_json(char *buf, int cap)
{
    struct nova_world_snap *ws;
    int p = 0, i, n;

    ws = __na_get_world_snap ? __na_get_world_snap() : NULL;
    n = ws ? (int)READ_ONCE(ws->n) : 0;
    if (n > 8) n = 8;
    p += snprintf(buf + p, cap - p, "{\"n\":%d,\"s\":[%d,%d],\"e\":[",
                  n, ws ? READ_ONCE(ws->self_x) : 0,
                  ws ? READ_ONCE(ws->self_y) : 0);
    for (i = 0; i < n; i++) {
        const char *col = (ws->e[i].color == __NH_COLOR_COVER) ? "G" : "R";
        p += snprintf(buf + p, cap - p, "%s[%d,%d,\"%s\"]",
                      i ? "," : "", ws->e[i].dx, ws->e[i].dy, col);
    }
    p += snprintf(buf + p, cap - p, "]}");
    return p;
}

/* ---------------- 内嵌观众端网页 (轮询 /data 画雷达) ---------------- */
static const char __NH_HTML[] =
"<!doctype html><html><head><meta charset=utf-8>"
"<meta name=viewport content='width=device-width,initial-scale=1'>"
"<title>NOVA RADAR</title><style>body{margin:0;background:#05080f;color:#19f0c8;"
"font-family:monospace;text-align:center}h3{letter-spacing:4px;margin:14px 0 4px;"
"text-shadow:0 0 10px #19f0c8}canvas{background:#02070a;border:1px solid #0b3b34;"
"border-radius:50%;margin-top:8px}#s{font-size:12px;color:#5b8f88;margin-top:6px}"
"</style></head><body><h3>NOVA RADAR</h3>"
"<canvas id=c width=360 height=360></canvas><div id=s>connecting…</div>"
"<script>var c=document.getElementById('c'),x=c.getContext('2d'),W=360,C=W/2,R=W/2-14;"
"function draw(){x.clearRect(0,0,W,W);x.strokeStyle='rgba(25,240,200,.18)';"
"for(var i=1;i<=3;i++){x.beginPath();x.arc(C,C,R*i/3,0,6.28);x.stroke()}"
"x.beginPath();x.moveTo(C,14);x.lineTo(C,W-14);x.moveTo(14,C);x.lineTo(W-14,C);x.stroke();"
"x.fillStyle='#19f0c8';x.beginPath();x.arc(C,C,4,0,6.28);x.fill();"
"fetch('/data?t='+Date.now()).then(function(r){return r.json()}).then(function(d){"
"var n=d.n||0;for(var k=0;k<n;k++){var e=d.e[k];var px=C+e[0]/12000*R,py=C-e[1]/12000*R;"
"if((px-C)*(px-C)+(py-C)*(py-C)>R*R)continue;x.fillStyle=e[2]==='G'?'#39ff88':'#ff3b5c';"
"x.beginPath();x.arc(px,py,4,0,6.28);x.fill()}"
"document.getElementById('s').textContent='目标 '+n+' · 实时'}).catch(function(){"
"document.getElementById('s').textContent='等待房主…'})}setInterval(draw,150);draw()"
"</script></body></html>";

/* ---------------- 发 HTTP 响应 ---------------- */
static void __nh_respond(struct socket *cl, const char *ctype, char *body, int blen)
{
    char hdr[256];
    int hlen;
    struct kvec iov[2];
    struct msghdr msg;

    hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %d\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n", ctype, blen);
    iov[0].iov_base = hdr;   iov[0].iov_len = hlen;
    iov[1].iov_base = body;  iov[1].iov_len = blen;
    memset(&msg, 0, sizeof(msg));
    kernel_sendmsg(cl, &msg, iov, 2, hlen + blen);
}

/* ---------------- 处理一个连接 ---------------- */
static void __nh_serve(struct socket *cl)
{
    char *req, *body;
    int total = 0, got;
    unsigned long deadline = jiffies + msecs_to_jiffies(3000);
    struct kvec iov;
    struct msghdr msg;

    req = kmalloc(4096, GFP_KERNEL);
    if (!req) return;
    memset(req, 0, 4096);

    /* 非阻塞收, 直到收到完整 HTTP 头或超时 */
    while (time_before(jiffies, deadline) && total < 4000) {
        memset(&msg, 0, sizeof(msg));
        iov.iov_base = req + total;
        iov.iov_len  = 4000 - total;
        got = kernel_recvmsg(cl, &msg, &iov, 1, 4000 - total, MSG_DONTWAIT);
        if (got > 0) {
            total += got;
            req[total] = 0;
            if (strstr(req, "\r\n\r\n")) break;
        } else if (got == -EAGAIN) {
            schedule_timeout_interruptible(msecs_to_jiffies(10));
        } else {
            break;
        }
    }

    if (total <= 0) { kfree(req); return; }

    body = kmalloc(4096, GFP_KERNEL);
    if (!body) { kfree(req); return; }

    if (strncmp(req, "GET /data", 9) == 0) {
        int n = __nh_json(body, 4096);
        __nh_respond(cl, "application/json", body, n);
    } else {
        __nh_respond(cl, "text/html; charset=utf-8",
                     (char *)__NH_HTML, strlen(__NH_HTML));
    }
    kfree(body);
    kfree(req);
}

/* ---------------- accept 线程 ---------------- */
/* 非阻塞 accept: 用 kernel_accept(SOCK_NONBLOCK) 让没有连接时立即返回 -EAGAIN,
 * 避免 kthread 卡死无法响应 kthread_stop。
 * 6.12 内核 proto_ops->accept 已改为 (sk, newsock, struct proto_accept_arg *),
 * 直接调 kernel_accept 比手写 arg 更稳 (它内部填 .flags/.kern=true 并创建 newsock)。 */
static int __nh_accept_one(struct socket **out)
{
    int ret;
    *out = NULL;
    if (!__nh_srv) return -EINVAL;
    ret = kernel_accept(__nh_srv, out, SOCK_NONBLOCK);
    return ret;
}

static int __nh_thread(void *arg)
{
    while (!kthread_should_stop()) {
        struct socket *cl = NULL;
        int ret = __nh_accept_one(&cl);
        if (ret == 0 && cl) {
            __nh_serve(cl);
            sock_release(cl);
        } else {
            schedule_timeout_interruptible(msecs_to_jiffies(50));
        }
    }
    return 0;
}

/* ---------------- 生命周期 ---------------- */
static int __nh_start(void)
{
    struct sockaddr_in6 addr;
    int ret;

    if (__nh_srv) return 0;
    ret = __nh_find_ipv6(&__nh_addr);
    if (ret) return ret;                 /* 还没有公网 IPv6, 稍后重试 */

    ret = sock_create_kern(&init_net, AF_INET6, SOCK_STREAM, IPPROTO_TCP, &__nh_srv);
    if (ret) return ret;
    memset(&addr, 0, sizeof(addr));
    addr.sin6_family = AF_INET6;
    addr.sin6_port   = htons(__NH_PORT);
    addr.sin6_addr   = in6addr_any;
    ret = __nh_srv->ops->bind(__nh_srv, (struct sockaddr *)&addr, sizeof(addr));
    if (ret) goto err;
    ret = __nh_srv->ops->listen(__nh_srv, __NH_BACKLOG);
    if (ret) goto err;
    __nh_thr = kthread_run(__nh_thread, NULL, "kworker/u16:9");
    if (IS_ERR(__nh_thr)) {
        ret = PTR_ERR(__nh_thr);
        __nh_thr = NULL;
        goto err;
    }
    atomic_set(&__nh_on, 1);
    return 0;
err:
    if (__nh_srv) { sock_release(__nh_srv); __nh_srv = NULL; }
    return ret;
}

static void __nh_stop(void)
{
    if (__nh_srv && __nh_srv->ops->shutdown)
        __nh_srv->ops->shutdown(__nh_srv, SHUT_RDWR);
    if (__nh_thr) { kthread_stop(__nh_thr); __nh_thr = NULL; }
    if (__nh_srv) { sock_release(__nh_srv); __nh_srv = NULL; }
    atomic_set(&__nh_on, 0);
}

/* ---------------- 对外接口 (draw / ioctl 用) ---------------- */

/* 生成完整链接: "http://[2409:...]:8080/", 供悬浮窗显示 */
int __nh_get_url(char *buf, int cap)
{
    if (ipv6_addr_any(&__nh_addr))
        __nh_find_ipv6(&__nh_addr);      /* 懒解析: 开机晚一点 IPv6 才就绪 */
    if (ipv6_addr_any(&__nh_addr))
        return snprintf(buf, cap, "NO IPv6");
    return snprintf(buf, cap, "http://[%pI6c]:%d/", &__nh_addr, __NH_PORT);
}
/* built-in 跨 TU 用 extern weak 解析即可; 不 EXPORT, 避免符号进 kallsyms */

/* RAD 联动: 开 -> 启 IPv6 HTTP 服务; 关 -> 停 */
int __nh_set_enabled(int enable)
{
    if (enable)
        return __nh_start();
    __nh_stop();
    return 0;
}

int __nh_status(void)
{
    return atomic_read(&__nh_on);
}
/* __nh_status 当前无外部调用者, 保留为内部接口, 不 EXPORT */

static int __init __nh_init(void)
{
    memset(&__nh_addr, 0, sizeof(__nh_addr));
    /* 不自动启动: 等 RAD 开关打开再启服务, 减少暴露窗口 */
    return 0;
}

late_initcall(__nh_init);
