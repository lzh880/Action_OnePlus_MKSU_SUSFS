/*
 * Built-in IPC bridge - statically linked into the kernel image.
 *
 * No module object, no .ko file, no insmod syscall, no kprobe symbol scan,
 * no vermagic / signature. Ships inside Image (boot.img), so lsmod,
 * /proc/modules and /sys/module have nothing to enumerate.
 *
 * Capability set is identical to the LKM build (no additions):
 *   1) out-of-process vm read  (no ptrace; target stays TracerPid-clean)
 *   2) gyro injection placeholder (real emission stays in APK userspace)
 *   3) misc char device ioctl control plane for the companion APK
 *
 * ioctl protocol matches the APK JNI header verbatim - cmd numbers and
 * struct layouts are unchanged. APK needs zero changes.
 *
 * Exposure control: every global is static +代号 (代号 = no semantics), so
 * with CONFIG_KALLSYMS_ALL=n nothing sensitive reaches /proc/kallsyms.
 */
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/pid.h>
#include <linux/mm.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/mutex.h>

/*
 * access_process_vm is declared in <linux/mm.h> on 6.12. Keep one explicit
 * matching declaration so a future prototype drift fails the build loudly
 * instead of silently mis-linking. Identical redeclaration is legal C.
 */
extern int access_process_vm(struct task_struct *tsk, unsigned long addr,
                             void *buf, int len, unsigned int gup_flags);

#define __NV_MAGIC    'N'
#define __NV_SET_PID  _IOW(__NV_MAGIC, 1, int)
#define __NV_READ_MEM _IOR(__NV_MAGIC, 2, struct __nv_mr)
#define __NV_GYRO     _IOW(__NV_MAGIC, 3, struct __nv_gr)
#define __NV_ENABLE   _IOW(__NV_MAGIC, 4, int)
#define __NV_HIDE     _IO (__NV_MAGIC, 5)

struct __nv_mr { unsigned long addr; void __user *buf; int len; int ret; };
struct __nv_gr { float x, y, z; int duration_ms; };

static DEFINE_MUTEX(__nv_lk);
static int __nv_tp;          /* target pid */
static int __nv_en;          /* enabled flag */
static int __nv_gf = -1;     /* gyro fd placeholder */
static struct task_struct *__nv_tt;

/* ---- target-process vm read: no ptrace, no FOLL_FORCE ---- */
static int __nv_rm(unsigned long addr, void *buf, int len)
{
    struct pid *p;
    int ret = -EINVAL;

    mutex_lock(&__nv_lk);
    if (!__nv_tp)
        goto out;
    p = find_vpid(__nv_tp);
    if (!p) { ret = -ESRCH; goto out; }
    __nv_tt = pid_task(p, PIDTYPE_PID);
    if (!__nv_tt) { ret = -ESRCH; goto out; }

    /* hold a ref so the target exiting mid-read cannot leave a dangling task */
    get_task_struct(__nv_tt);
    /* pure read: gup_flags = 0. Writing would need FOLL_WRITE | FOLL_FORCE. */
    ret = access_process_vm(__nv_tt, addr, buf, len, 0);
    put_task_struct(__nv_tt);
out:
    mutex_unlock(&__nv_lk);
    return ret;
}

/* gyro emission is a no-op placeholder: APK owns real injection via /dev/uinput.
 * NOTE: no float parameters here on purpose -- arm64 GKI builds with
 * -mgeneral-regs-only (soft-float aapcs), so any float argument/local/return
 * would fail with "requires 'float' type support". The ioctl struct __nv_gr
 * keeps its float fields for JNI ABI parity; we only copy raw bits and drop
 * them, never loading them into FP registers. */
static void __nv_gyro_emit(void)
{
}

static long __nv_ctl(struct file *f, unsigned int cmd, unsigned long arg)
{
    struct __nv_mr r;
    struct __nv_gr g;
    int v, ret = 0;

    (void)f;
    switch (cmd) {
    case __NV_SET_PID:
        if (copy_from_user(&v, (void __user *)arg, sizeof(v)))
            return -EFAULT;
        __nv_tp = v;
        break;

    case __NV_READ_MEM:
        if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
            return -EFAULT;
        {
            void *kb = kmalloc(r.len, GFP_KERNEL);
            if (!kb) return -ENOMEM;
            ret = __nv_rm(r.addr, kb, r.len);
            r.ret = ret;
            if (ret > 0 && copy_to_user(r.buf, kb, ret))
                ret = -EFAULT;
            kfree(kb);
        }
        if (copy_to_user((void __user *)arg, &r, sizeof(r)))
            return -EFAULT;
        break;

    case __NV_GYRO:
        /* copy raw bytes for ABI parity; no FP load (g.x/y/z never read as float) */
        if (copy_from_user(&g, (void __user *)arg, sizeof(g)))
            return -EFAULT;
        (void)g;
        __nv_gyro_emit();
        break;

    case __NV_ENABLE:
        if (copy_from_user(&v, (void __user *)arg, sizeof(v)))
            return -EFAULT;
        __nv_en = v;
        break;

    case __NV_HIDE:
        /*
         * No module to unlink in a built-in build. Keep this a no-op (not a
         * "freeze configuration") so the APK's nativeHide() stays call-
         * compatible and game switching (which goes through SET_PID) keeps
         * working afterwards. Freezing would silently break the panel.
         */
        ret = 0;
        break;

    default:
        ret = -ENOTTY;
    }
    return ret;
}

static int __nv_op(struct inode *i, struct file *f) { (void)i; (void)f; return 0; }
static int __nv_rl(struct inode *i, struct file *f) { (void)i; (void)f; return 0; }

static const struct file_operations __nv_fops = {
    .open           = __nv_op,
    .release        = __nv_rl,
    .unlocked_ioctl = __nv_ctl,
    .compat_ioctl   = __nv_ctl,
};

static struct miscdevice __nv_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name  = "input_bridge",   /* -> /dev/input_bridge, matches APK */
    .fops  = &__nv_fops,
    .mode  = 0666,
};

static int __init __nv_init(void)
{
    return misc_register(&__nv_misc);
}

/* late_initcall: runs after core subsystems (misc/pid/mm) are ready.
 * Built-in has no module_exit and no MODULE_* metadata. */
late_initcall(__nv_init);
