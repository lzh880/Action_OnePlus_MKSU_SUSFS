/*
 * nova_draw.h - ioctl protocol between the built-in HUD driver (nova_draw.c)
 *               and the companion launcher APK.
 *
 * This is the SINGLE source of truth. The APK copies this file verbatim and
 * rebuilds its JNI layer; both sides must use identical struct layouts,
 * magic and command numbers. Command numbers are computed with the standard
 * _IOW/_IOR macros (ASM-generic algorithm), NOT handwritten constants, so
 * the kernel-side and userspace-side values match exactly.
 *
 * ARM64 encoding: dir[31:30] | size[29:16] | type[15:8] | nr[7:0]
 *   SET_ENABLE  _IOW('D',1,int)                       = 0x40044401 (size 4)
 *   SET_TEXT    _IOW('D',2,struct nova_draw_text)     = 0x40844402 (size 132)
 *   SET_COLOR   _IOW('D',3,uint32_t)                  = 0x40044403 (size 4)
 *   GET_STATUS  _IOR('D',4,struct nova_draw_status)   = 0x80104404 (size 16)
 *   EXIT        _IO ('D',5)                           = 0x00004405
 *
 * Device node: /dev/nova_draw  (misc char device, mode 0666)
 */
#ifndef NOVA_DRAW_H
#define NOVA_DRAW_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
#endif

#define NOVA_DRAW_MAGIC   'D'
#define NOVA_DRAW_DEV     "/dev/nova_draw"

/* HUD text: UTF-8, at most 128 bytes (including trailing NUL). */
struct nova_draw_text {
    uint32_t  len;       /* valid byte count, <= 128, not counting NUL */
    char      text[128]; /* NUL-terminated UTF-8 string */
}; /* sizeof = 132 */

/* HUD status readback. */
struct nova_draw_status {
    int32_t   ready;     /* driver ready flag: 1 = ready */
    int32_t   enabled;   /* HUD state: 1 = currently painting */
    uint32_t  color;     /* current ARGB color */
    uint32_t  reserved;  /* reserved */
}; /* sizeof = 16 */

#define NOVA_DRAW_SET_ENABLE  _IOW(NOVA_DRAW_MAGIC, 1, int)
#define NOVA_DRAW_SET_TEXT    _IOW(NOVA_DRAW_MAGIC, 2, struct nova_draw_text)
#define NOVA_DRAW_SET_COLOR   _IOW(NOVA_DRAW_MAGIC, 3, uint32_t)
#define NOVA_DRAW_GET_STATUS  _IOR(NOVA_DRAW_MAGIC, 4, struct nova_draw_status)
#define NOVA_DRAW_EXIT        _IO (NOVA_DRAW_MAGIC, 5)

#endif /* NOVA_DRAW_H */
