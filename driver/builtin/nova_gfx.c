// SPDX-License-Identifier: GPL-2.0
/*
 * nova_gfx - pure render primitives (pixel math + text raster).
 * No menu state, no cfg access: nova_draw.c calls these through nova_gfx.h.
 */
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/io.h>
#include <linux/iosys-map.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_fourcc.h>

#include "nova_gfx.h"
#include "nova_cjk_font.h"

extern u32 __vv_font_scale;

static const u8 __gfx_font[64][5] = {
    {0x00,0x00,0x00,0x00,0x00}, /* space */
    {0x00,0x00,0x5f,0x00,0x00}, /* ! */
    {0x00,0x07,0x00,0x07,0x00}, /* " */
    {0x14,0x7f,0x14,0x7f,0x14}, /* # */
    {0x24,0x2a,0x7f,0x2a,0x12}, /* $ */
    {0x23,0x13,0x08,0x64,0x62}, /* % */
    {0x36,0x49,0x55,0x22,0x50}, /* & */
    {0x00,0x05,0x03,0x00,0x00}, /* ' */
    {0x00,0x1c,0x22,0x41,0x00}, /* ( */
    {0x00,0x41,0x22,0x1c,0x00}, /* ) */
    {0x14,0x08,0x3e,0x08,0x14}, /* * */
    {0x08,0x08,0x3e,0x08,0x08}, /* + */
    {0x00,0x50,0x30,0x00,0x00}, /* , */
    {0x08,0x08,0x08,0x08,0x08}, /* - */
    {0x00,0x60,0x60,0x00,0x00}, /* . */
    {0x20,0x10,0x08,0x04,0x02}, /* / */
    {0x3e,0x51,0x49,0x45,0x3e}, /* 0 */
    {0x00,0x42,0x7f,0x40,0x00}, /* 1 */
    {0x42,0x61,0x51,0x49,0x46}, /* 2 */
    {0x21,0x41,0x45,0x4b,0x31}, /* 3 */
    {0x18,0x14,0x12,0x7f,0x10}, /* 4 */
    {0x27,0x45,0x45,0x45,0x39}, /* 5 */
    {0x3c,0x4a,0x49,0x49,0x30}, /* 6 */
    {0x01,0x71,0x09,0x05,0x03}, /* 7 */
    {0x36,0x49,0x49,0x49,0x36}, /* 8 */
    {0x06,0x49,0x49,0x29,0x1e}, /* 9 */
    {0x00,0x36,0x36,0x00,0x00}, /* : */
    {0x00,0x56,0x36,0x00,0x00}, /* ; */
    {0x08,0x14,0x22,0x41,0x00}, /* < */
    {0x14,0x14,0x14,0x14,0x14}, /* = */
    {0x00,0x41,0x22,0x14,0x08}, /* > */
    {0x02,0x01,0x51,0x09,0x06}, /* ? */
    {0x32,0x49,0x79,0x41,0x3e}, /* @ */
    {0x7e,0x11,0x11,0x11,0x7e}, /* A */
    {0x7f,0x49,0x49,0x49,0x36}, /* B */
    {0x3e,0x41,0x41,0x41,0x22}, /* C */
    {0x7f,0x41,0x41,0x22,0x1c}, /* D */
    {0x7f,0x49,0x49,0x49,0x41}, /* E */
    {0x7f,0x09,0x09,0x09,0x01}, /* F */
    {0x3e,0x41,0x49,0x49,0x7a}, /* G */
    {0x7f,0x08,0x08,0x08,0x7f}, /* H */
    {0x00,0x41,0x7f,0x41,0x00}, /* I */
    {0x20,0x40,0x41,0x3f,0x01}, /* J */
    {0x7f,0x08,0x14,0x22,0x41}, /* K */
    {0x7f,0x40,0x40,0x40,0x40}, /* L */
    {0x7f,0x02,0x0c,0x02,0x7f}, /* M */
    {0x7f,0x04,0x08,0x10,0x7f}, /* N */
    {0x3e,0x41,0x41,0x41,0x3e}, /* O */
    {0x7f,0x09,0x09,0x09,0x06}, /* P */
    {0x3e,0x41,0x51,0x21,0x5e}, /* Q */
    {0x7f,0x09,0x19,0x29,0x46}, /* R */
    {0x46,0x49,0x49,0x49,0x31}, /* S */
    {0x01,0x01,0x7f,0x01,0x01}, /* T */
    {0x3f,0x40,0x40,0x40,0x3f}, /* U */
    {0x1f,0x20,0x40,0x20,0x1f}, /* V */
    {0x3f,0x40,0x38,0x40,0x3f}, /* W */
    {0x63,0x14,0x08,0x14,0x63}, /* X */
    {0x07,0x08,0x70,0x08,0x07}, /* Y */
    {0x61,0x51,0x49,0x45,0x43}, /* Z */
    {0x00,0x7f,0x41,0x41,0x00}, /* [ */
    {0x02,0x04,0x08,0x10,0x20}, /* \ */
    {0x00,0x41,0x41,0x7f,0x00}, /* ] */
    {0x04,0x02,0x01,0x02,0x04}, /* ^ */
    {0x40,0x40,0x40,0x40,0x40}, /* _ */
};

u32 __gfx_tone_rot(u32 c, s32 tone)
{
    u32 a = c & 0xff000000u;
    u32 r = (c >> 16) & 0xffu, g = (c >> 8) & 0xffu, b = c & 0xffu;
    u32 k = (u32)(((tone % 6) + 6) % 6);
    u32 nr = r, ng = g, nb = b;
    if (k == 1u) { nr = g; ng = b; nb = r; }
    else if (k == 2u) { nr = b; ng = r; nb = g; }
    else if (k == 3u) { nr = g; ng = r; nb = b; }
    else if (k == 4u) { nr = b; ng = g; nb = r; }
    else if (k == 5u) { nr = r; ng = b; nb = g; }
    return a | (nr << 16) | (ng << 8) | nb;
}

u32 __gfx_pixel(u32 argb, u32 fourcc)
{
    u32 a = (argb >> 24) & 0xff, r = (argb >> 16) & 0xff;
    u32 g = (argb >> 8) & 0xff, b = argb & 0xff;

    switch (fourcc) {
    case DRM_FORMAT_ARGB8888:
        return argb;
    case DRM_FORMAT_XRGB8888:
        return (argb & 0x00ffffff);
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_RGBA8888:
        return (a << 24) | (b << 16) | (g << 8) | r;
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_BGRA8888:
        return (b << 16) | (g << 8) | r;
    default:
        return argb;
    }
}

void __gfx_put_pixel(struct iosys_map *map, const struct drm_framebuffer *fb,
                            u32 x, u32 y, u32 word)
{
    unsigned long off;

    if (x >= fb->width || y >= fb->height)
        return;
    off = (unsigned long)y * fb->pitches[0] + (unsigned long)x * fb->format->cpp[0];
    if (map->is_iomem)
        iowrite32(word, (void __iomem *)(map->vaddr_iomem + off));
    else
        *(u32 *)((u8 *)map->vaddr + off) = word;
}

u32 __gfx_isqrt(u32 v)
{
    u32 res = 0, bit = 1u << 30;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= res + bit) { v -= res + bit; res = (res >> 1) + bit; }
        else res >>= 1;
        bit >>= 2;
    }
    return res;
}

void __gfx_circle(struct iosys_map *map, const struct drm_framebuffer *fb,
                        u32 cx, u32 cy, u32 r, u32 word)
{
    s32 dy, span;
    u32 sx;
    for (dy = -(s32)r; dy <= (s32)r; dy++) {
        if ((u32)(dy * dy) > r * r)
            continue;
        span = (s32)__gfx_isqrt(r * r - (u32)(dy * dy));
        for (sx = (u32)((s32)cx - span); sx <= cx + span; sx++)
            __gfx_put_pixel(map, fb, sx, (u32)((s32)cy + dy), word);
    }
}

void __gfx_box(struct iosys_map *map, const struct drm_framebuffer *fb,
                      u32 x, u32 y, u32 w, u32 h, u32 word, u32 fill)
{
    u32 i, j;

    if (!w || !h)
        return;
    if (fill) {
        for (j = 0; j < h; j++)
            for (i = 0; i < w; i++)
                __gfx_put_pixel(map, fb, x + i, y + j, word);
    } else {
        for (i = 0; i < w; i++) {
            __gfx_put_pixel(map, fb, x + i, y, word);
            __gfx_put_pixel(map, fb, x + i, y + h - 1, word);
        }
        for (j = 0; j < h; j++) {
            __gfx_put_pixel(map, fb, x, y + j, word);
            __gfx_put_pixel(map, fb, x + w - 1, y + j, word);
        }
    }
}

u32 __gfx_get_pixel(struct iosys_map *map, const struct drm_framebuffer *fb,
                          u32 x, u32 y)
{
    unsigned long off;

    if (x >= fb->width || y >= fb->height)
        return 0;
    off = (unsigned long)y * fb->pitches[0] + (unsigned long)x * fb->format->cpp[0];
    if (map->is_iomem)
        return ioread32((void __iomem *)(map->vaddr_iomem + off));
    return *(u32 *)((u8 *)map->vaddr + off);
}

void __gfx_glass_card(struct iosys_map *map, const struct drm_framebuffer *fb,
                            u32 x, u32 y, u32 w, u32 h, u32 rad,
                            u32 fill, u32 alpha, u32 edge)
{
    u32 i, j, r = rad, ia = 255 - alpha;

    if (!w || !h)
        return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    for (j = 0; j < h; j++) {
        for (i = 0; i < w; i++) {
            u32 dx = 0, dy = 0, d2, col;
            if (i < r) dx = r - i;
            else if (i >= w - r) dx = i + 1 - (w - r);
            if (j < r) dy = r - j;
            else if (j >= h - r) dy = j + 1 - (h - r);
            d2 = dx * dx + dy * dy;
            if (r && d2 > r * r)
                continue;
            if (edge && (i == 0 || j == 0 || i == w - 1 || j == h - 1 ||
                         (r && d2 + 2 * r >= r * r))) {
                col = edge;
            } else {
                u32 bg = __gfx_get_pixel(map, fb, x + i, y + j);
                u32 cr = (((fill & 0x00ff0000u) >> 16) * alpha +
                          ((bg   & 0x00ff0000u) >> 16) * ia) >> 8;
                u32 cg = (((fill & 0x0000ff00u) >> 8) * alpha +
                          ((bg   & 0x0000ff00u) >> 8) * ia) >> 8;
                u32 cb = ((fill & 0x000000ffu) * alpha +
                          (bg   & 0x000000ffu) * ia) >> 8;
                col = 0xff000000u | (cr << 16) | (cg << 8) | cb;
            }
            __gfx_put_pixel(map, fb, x + i, y + j, col);
        }
    }
}

u32 __gfx_fbits_to_px(const void *p)
{
    u32 bits, exp, mant;
    memcpy(&bits, p, sizeof(bits));       /* raw bits, never a float lvalue */
    if (bits & 0x80000000u)               /* negative -> clamp 0 */
        return 0;
    exp = (bits >> 23) & 0xffu;
    if (exp == 0)                         /* zero / subnormal -> 0 */
        return 0;
    exp -= 127;                           /* unbiased exponent */
    mant = (bits & 0x7fffffu) | 0x800000u;/* 24-bit significand */
    if (exp >= 23)
        return exp > 54 ? 0x7fffffffu : (mant << (exp - 23));
    return mant >> (23 - exp);            /* value < 2^23 -> integer floor */
}

void __gfx_line(struct iosys_map *map, const struct drm_framebuffer *fb,
                       u32 x0, u32 y0, u32 x1, u32 y1, u32 word, u32 t)
{
    s32 dx = (s32)x1 - (s32)x0, dy = (s32)y1 - (s32)y0;
    s32 sx = dx > 0 ? 1 : -1, sy = dy > 0 ? 1 : -1;
    s32 err = dx - dy, e2;
    u32 k;

    if (!t) t = 1;
    for (;;) {
        for (k = 0; k < t; k++)
            __gfx_put_pixel(map, fb, x0 + k, y0, word);
        if (x0 == x1 && y0 == y1)
            break;
        e2 = err * 2;
        if (e2 > -dy) { err -= dy; x0 = (u32)((s32)x0 + sx); }
        if (e2 <  dx) { err += dx; y0 = (u32)((s32)y0 + sy); }
    }
}

void __gfx_draw_text(struct iosys_map *map, const struct drm_framebuffer *fb,
                       u32 x, u32 y, const u8 *s, u32 n, u32 word, u32 scale)
{
    u32 i, c, col, row, k;

    if (!scale) scale = 1;
    for (i = 0; i < n && s[i]; i++) {
        c = s[i];
        if (c >= 'a' && c <= 'z') c -= 0x20;
        if (c < 0x20 || c > 0x5f) c = '?';
        c -= 0x20;
        for (col = 0; col < 5; col++) {
            u8 bits = __gfx_font[c][col];
            for (row = 0; row < 7; row++) {
                if (!(bits & (1u << row)))
                    continue;
                for (k = 0; k < scale; k++)
                    __gfx_put_pixel(map, fb, x + i * 6 * scale + col * scale + k,
                                   y + row * scale, word);
            }
        }
    }
}

void __gfx_draw_cjk(struct iosys_map *map, const struct drm_framebuffer *fb,
                          u32 x, u32 y, u16 cp, u32 word)
{
    int gi = __gfx_cjk_find(cp), row, col;
    if (gi < 0)
        return;                       /* glyph absent: skip, never crash */
    for (row = 0; row < 16; row++) {
        u8 hi = __gfx_cjk_font[gi].b[row * 2];
        u8 lo = __gfx_cjk_font[gi].b[row * 2 + 1];
        for (col = 0; col < 8; col++) {
            if (hi & (0x80 >> col))
                __gfx_put_pixel(map, fb, x + col, y + row, word);
            if (lo & (0x80 >> col))
                __gfx_put_pixel(map, fb, x + 8 + col, y + row, word);
        }
    }
}

void __gfx_draw_menu_label(struct iosys_map *map, const struct drm_framebuffer *fb,
                                 u32 x, u32 y, const char *s, u32 word)
{
    u32 cx = x;
    while (*s) {
        u8 c = (u8)*s;
        if (c < 0x80) {
            if (!c) break;
            __gfx_draw_text(map, fb, cx, y, &c, 1, word, 2);
            cx += 12;
            s++;
        } else if ((c & 0xe0) == 0xe0 && (u8)s[1] && (u8)s[2]) {
            u16 cp = (u16)(((u32)(c & 0x0f) << 12) |
                           ((u32)((u8)s[1] & 0x3f) << 6) |
                            ((u8)s[2] & 0x3f));
            __gfx_draw_cjk(map, fb, cx, y - 2, cp, word);
            cx += 16;
            s += 3;
        } else {
            cx += 6;
            s++;
        }
        if (cx >= fb->width) break;
    }
}

void __gfx_draw_menu_small(struct iosys_map *map, const struct drm_framebuffer *fb,
                                 u32 x, u32 y, const char *s, u32 word)
{
    u32 cx = x;
    while (*s) {
        u8 c = (u8)*s;
        if (c < 0x80) {
            u32 sc;
            if (!c) break;
            sc = __vv_font_scale ? __vv_font_scale : 1u;
            __gfx_draw_text(map, fb, cx, y, &c, 1, word, sc);
            cx += 6u * sc;
            s++;
        } else if ((c & 0xe0) == 0xe0 && (u8)s[1] && (u8)s[2]) {
            u16 cp = (u16)(((u32)(c & 0x0f) << 12) |
                           ((u32)((u8)s[1] & 0x3f) << 6) |
                           ((u32)((u8)s[2] & 0x3f)));
            __gfx_draw_cjk(map, fb, cx, y - 2, cp, word);
            cx += 16;
            s += 3;
        } else {
            cx += 4;
            s++;
        }
        if (cx >= fb->width) break;
    }
}

void __gfx_draw_utf16(struct iosys_map *map, const struct drm_framebuffer *fb,
                            u32 x, u32 y, const char *s, int bytes, u32 word,
                            u32 scale)
{
    int i;
    u32 cx = x;
    if (scale < 1) scale = 1;
    for (i = 0; i + 1 < bytes; i += 2) {
        u16 cp = (u16)(u8)s[i] | (u16)((u8)s[i + 1] << 8);
        if (!cp)
            break;
        if (cp >= 0x20 && cp < 0x7f) {
            __gfx_draw_text(map, fb, cx, y, (const u8 *)&s[i], 1, word,
                           scale);
            cx += 6 * scale;
        } else if (cp >= 0x4e00 && cp <= 0x9fff) {
            __gfx_draw_cjk(map, fb, cx, y, cp, word);
            cx += 16 * scale;
        } else {
            cx += 6 * scale;          /* unsupported: advance, skip */
        }
        if (cx >= fb->width)
            break;
    }
}

void __gfx_num(struct iosys_map *map, const struct drm_framebuffer *fb,
                     u32 x, u32 y, s32 v, u32 word, u32 scale)
{
    char buf[16];
    u32 n = 0, i, tmp;
    u32 val;

    if (v < 0) { buf[n++] = '-'; val = (u32)(-(s64)v); }
    else val = (u32)v;
    tmp = val;
    do { buf[n++] = (char)('0' + tmp % 10); tmp /= 10; } while (tmp);
    for (i = 0; i < n; i++) {
        u8 c = (u8)buf[n - 1 - i];
        __gfx_draw_text(map, fb, x + i * 6 * scale, y, &c, 1, word, scale);
    }
}

void __gfx_q16(struct iosys_map *map, const struct drm_framebuffer *fb,
                     u32 x, u32 y, s32 q, u32 word, u32 scale)
{
    s32 v = q / 65536, frac = ((q < 0 ? -q : q) % 65536) * 10 / 65536;
    char buf[16];
    u32 n = 0, i;
    u32 av;
    if (v < 0) { buf[n++] = '-'; av = (u32)(-(s64)v); }
    else av = (u32)v;
    if (!av) buf[n++] = '0';
    else {
        char tmp[12];
        u32 k = 0, t = av;
        while (t) { tmp[k++] = (char)('0' + t % 10); t /= 10; }
        while (k) buf[n++] = tmp[--k];
    }
    buf[n++] = '.';
    buf[n++] = (char)('0' + frac);
    buf[n] = 0;
    for (i = 0; i < n; i++)
        __gfx_draw_text(map, fb, x + i * 6 * scale, y,
                       (const u8 *)&buf[i], 1, word, scale);
}

void __gfx_cstr(struct iosys_map *map, const struct drm_framebuffer *fb,
                      u32 x, u32 y, const char *s, u32 word)
{
    u32 cx = x;
    const u8 *p = (const u8 *)s;
    while (*p) {
        u16 cp;
        if (*p < 0x80) {
            __gfx_draw_text(map, fb, cx, y + 4, p, 1, word, 1);
            cx += 6;
            p++;
        } else if ((p[0] & 0xe0) == 0xe0 && p[1] && p[2]) {
            cp = (u16)(((u16)(p[0] & 0x0f) << 12) |
                       ((u16)(p[1] & 0x3f) << 6) | (u16)(p[2] & 0x3f));
            __gfx_draw_cjk(map, fb, cx, y, cp, word);
            cx += 16;
            p += 3;
        } else {
            cx += 6;
            p++;
        }
        if (cx >= fb->width) break;
    }
}

void __gfx_radar_ring(struct iosys_map *map, const struct drm_framebuffer *fb,
                             u32 cx, u32 cy, u32 r, u32 word)
{
    s32 x, y, d;
    /*       (  ),   4          */
    x = (s32)r; y = 0; d = 1 - (s32)r;
    while (x >= y) {
        __gfx_put_pixel(map, fb, (u32)((s32)cx + x), (u32)((s32)cy + y), word);
        __gfx_put_pixel(map, fb, (u32)((s32)cx + y), (u32)((s32)cy + x), word);
        __gfx_put_pixel(map, fb, (u32)((s32)cx - y), (u32)((s32)cy + x), word);
        __gfx_put_pixel(map, fb, (u32)((s32)cx - x), (u32)((s32)cy + y), word);
        __gfx_put_pixel(map, fb, (u32)((s32)cx - x), (u32)((s32)cy - y), word);
        __gfx_put_pixel(map, fb, (u32)((s32)cx - y), (u32)((s32)cy - x), word);
        __gfx_put_pixel(map, fb, (u32)((s32)cx + y), (u32)((s32)cy - x), word);
        __gfx_put_pixel(map, fb, (u32)((s32)cx + x), (u32)((s32)cy - y), word);
        y++;
        if (d < 0) d += 2 * y + 1;
        else { x--; d += 2 * (y - x) + 1; }
    }
}
