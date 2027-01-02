/* SPDX-License-Identifier: GPL-2.0 */
#ifndef NOVA_RADAR_H
#define NOVA_RADAR_H

#include <linux/types.h>

struct iosys_map;
struct drm_framebuffer;

void __gfx_radar(struct iosys_map *map, const struct drm_framebuffer *fb,
                 u32 fourcc);

#endif /* NOVA_RADAR_H */
