/* SPDX-License-Identifier: GPL-2.0-only */
/* VV draw-style / person-style option lists (pure local, no game memory decrypt). */
#ifndef NOVA_VV_STYLE_ITEMS_H
#define NOVA_VV_STYLE_ITEMS_H

static const char *const __vv_style_items[] = {
    "默认", "骨骼", "方框", "骨骼+方框", "圆角框", "描边", "线框", "动态骨架"
};
#define __VV_STYLE_ITEMS_N 8

static const char *const __vv_person_items[] = {
    "标准", "精简", "精细", "轮廓", "半透明", "高亮", "模型", "超级"
};
#define __VV_PERSON_ITEMS_N 8

#endif /* NOVA_VV_STYLE_ITEMS_H */
