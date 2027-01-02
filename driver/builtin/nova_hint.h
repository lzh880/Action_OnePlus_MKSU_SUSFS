/* SPDX-License-Identifier: GPL-2.0 */
#ifndef NOVA_HINT_H
#define NOVA_HINT_H

#include <linux/types.h>

struct iosys_map;
struct drm_framebuffer;

#define __ZQ_HINT_N     4
#define __ZQ_HINT_MS    3000
struct __gfx_hint_ent { u32 kind; int a; unsigned long exp; };
extern struct __gfx_hint_ent __gfx_hints[__ZQ_HINT_N];
extern int __gfx_hint_tail;

void __gfx_hint_push(u32 kind, int a);
void __gfx_hint_paint(struct iosys_map *map, struct drm_framebuffer *fb, u32 fourcc);
#define __gfx_ko_push(idx)   __gfx_hint_push(0u, (idx))

#endif /* NOVA_HINT_H */
