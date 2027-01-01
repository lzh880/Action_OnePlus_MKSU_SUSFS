/*
 * nova_http.c - IPv6       (built-in, zero userspace process)
 *
 *     (open IPv6)        IPv6 HTTP   ,     
 *   http://[2409:xxxx:...]:8080/
 *    ,     DRM     .            ,         ,
 *             /data      .  :
 *   -       /   APK /   broker /        /     
 *
 *     : nova_aim.__aux_get_world_snap()     self +       ,
 *           /data   JSON,      .
 *
 *    :    IPv6    socket(/proc/net/tcp6   ) +      8080,
 *              ,    ,     static + __htp_*   .
 *
 * kallsyms    : __htp_* (net http),   nova/cheat   .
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

/*        (nova_target.h   ), weak: aim        */
extern struct nova_world_snap *__aux_get_world_snap(void)
    __attribute__((weak));
#define __NH_COLOR_COVER 0xFF00FF00u

static struct socket      *__htp_srv = NULL;
static struct task_struct *__htp_thr = NULL;
static struct in6_addr     __htp_addr;      /*       IPv6 */
static atomic_t            __htp_on = ATOMIC_INIT(0);

/* ----------------     IPv6 (  loopback /   link-local) ---------------- */
static int __htp_find_ipv6(struct in6_addr *out)
{
    struct net_device *dev;
    struct inet6_dev *idev;
    struct inet6_ifaddr *ifa;
    int found = 0;

    rcu_read_lock();
    for_each_netdev_rcu(&init_net, dev) {
        if (dev->flags & IFF_LOOPBACK) continue;
        if (!(dev->flags & IFF_UP)) continue;
        idev = in6_dev_get(dev);          /*    ,    RCU      */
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

/* ---------------- /data:      JSON ---------------- */
static int __htp_json(char *buf, int cap)
{
    struct nova_world_snap *ws;
    int p = 0, i, n;

    ws = __aux_get_world_snap ? __aux_get_world_snap() : NULL;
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

/* ----------------         (   /data    ) ---------------- */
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

/* ----------------   HTTP    ---------------- */
static void __htp_respond(struct socket *cl, const char *ctype, char *body, int blen)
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

/* ----------------        ---------------- */
static void __htp_serve(struct socket *cl)
{
    char *req, *body;
    int total = 0, got;
    unsigned long deadline = jiffies + msecs_to_jiffies(3000);
    struct kvec iov;
    struct msghdr msg;

    req = kmalloc(4096, GFP_KERNEL);
    if (!req) return;
    memset(req, 0, 4096);

    /*     ,        HTTP      */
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
        int n = __htp_json(body, 4096);
        __htp_respond(cl, "application/json", body, n);
    } else {
        __htp_respond(cl, "text/html; charset=utf-8",
                     (char *)__NH_HTML, strlen(__NH_HTML));
    }
    kfree(body);
    kfree(req);
}

/* ---------------- accept    ---------------- */
/*     accept:   kernel_accept(SOCK_NONBLOCK)            -EAGAIN,
 *    kthread        kthread_stop.
 * 6.12    proto_ops->accept     (sk, newsock, struct proto_accept_arg *),
 *     kernel_accept     arg    (     .flags/.kern=true     newsock). */
static int __htp_accept_one(struct socket **out)
{
    int ret;
    *out = NULL;
    if (!__htp_srv) return -EINVAL;
    ret = kernel_accept(__htp_srv, out, SOCK_NONBLOCK);
    return ret;
}

static int __htp_thread(void *arg)
{
    while (!kthread_should_stop()) {
        struct socket *cl = NULL;
        int ret = __htp_accept_one(&cl);
        if (ret == 0 && cl) {
            __htp_serve(cl);
            sock_release(cl);
        } else {
            schedule_timeout_interruptible(msecs_to_jiffies(50));
        }
    }
    return 0;
}

/* ----------------      ---------------- */
static int __htp_start(void)
{
    struct sockaddr_in6 addr;
    int ret;

    if (__htp_srv) return 0;
    ret = __htp_find_ipv6(&__htp_addr);
    if (ret) return ret;                 /*       IPv6,      */

    ret = sock_create_kern(&init_net, AF_INET6, SOCK_STREAM, IPPROTO_TCP, &__htp_srv);
    if (ret) return ret;
    memset(&addr, 0, sizeof(addr));
    addr.sin6_family = AF_INET6;
    addr.sin6_port   = htons(__NH_PORT);
    addr.sin6_addr   = in6addr_any;
    ret = __htp_srv->ops->bind(__htp_srv, (struct sockaddr *)&addr, sizeof(addr));
    if (ret) goto err;
    ret = __htp_srv->ops->listen(__htp_srv, __NH_BACKLOG);
    if (ret) goto err;
    __htp_thr = kthread_run(__htp_thread, NULL, "kworker/u16:9");
    if (IS_ERR(__htp_thr)) {
        ret = PTR_ERR(__htp_thr);
        __htp_thr = NULL;
        goto err;
    }
    atomic_set(&__htp_on, 1);
    return 0;
err:
    if (__htp_srv) { sock_release(__htp_srv); __htp_srv = NULL; }
    return ret;
}

static void __htp_stop(void)
{
    if (__htp_srv && __htp_srv->ops->shutdown)
        __htp_srv->ops->shutdown(__htp_srv, SHUT_RDWR);
    if (__htp_thr) { kthread_stop(__htp_thr); __htp_thr = NULL; }
    if (__htp_srv) { sock_release(__htp_srv); __htp_srv = NULL; }
    atomic_set(&__htp_on, 0);
}

/* ----------------      (draw / ioctl  ) ---------------- */

/*       : "http://[2409:...]:8080/",        */
int __htp_get_url(char *buf, int cap)
{
    if (ipv6_addr_any(&__htp_addr))
        __htp_find_ipv6(&__htp_addr);      /*    :       IPv6     */
    if (ipv6_addr_any(&__htp_addr))
        return snprintf(buf, cap, "NO IPv6");
    return snprintf(buf, cap, "http://[%pI6c]:%d/", &__htp_addr, __NH_PORT);
}
/* built-in   TU   extern weak     ;   EXPORT,       kallsyms */

/* RAD   :   ->   IPv6 HTTP   ;   ->   */
int __htp_set_enabled(int enable)
{
    if (enable)
        return __htp_start();
    __htp_stop();
    return 0;
}

int __htp_status(void)
{
    return atomic_read(&__htp_on);
}
/* __htp_status         ,        ,   EXPORT */

static int __init __htp_init(void)
{
    memset(&__htp_addr, 0, sizeof(__htp_addr));
    /*      :   RAD         ,        */
    return 0;
}

late_initcall(__htp_init);
