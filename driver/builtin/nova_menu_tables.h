/* SPDX-License-Identifier: GPL-2.0 */
#ifndef NOVA_MENU_TABLES_H
#define NOVA_MENU_TABLES_H

#include <linux/types.h>

enum __ZQ_WIDGET_KIND {
    __ZQ_W_TOGGLE = 0,   /* tap -> value = !value */
    __ZQ_W_PLUS,         /* tap -> value++ */
    __ZQ_W_MINUS,        /* tap -> value-- */
    __ZQ_W_GROUP,        /* tap ->         (grp_id = cfg_id   ) */
    __ZQ_W_SLIDER,       /*  /    ,       +     (cfg_id       ) */
    __ZQ_W_SUBATT,       /*       :    +          */
    __ZQ_W_SUBAMMO,      /*       :    +          */
};

/*         . nova_aim.c   __aux_game_id()         /  .
 *        tab   +    widget   ,              /    ,
 *        .      "    "  ,          ,
 *            __gfx_widgets_<game>[]       ,      .
 *
 * id   nova_aim.c   : 1=PUBG   2=HOK   3=DFM    4=VCT  .
 * gid<=0(   /aim  )       1 (  ),         . */
struct __gfx_widget {
    u32 kind;            /* enum __ZQ_WIDGET_KIND */
    u32 cfg_id;          /* config entry / group id */
    u8  page;            /* tab (   )          row/col    */
    u8  row;             /* absolute grid row (scrollable) */
    u8  col;             /* grid column */
    char label[24];      /*      (UTF-8,         ) */
};

extern struct __gfx_widget __gfx_widgets_pubg[];
extern struct __gfx_widget __gfx_widgets_hok[];
extern struct __gfx_widget __gfx_widgets_dfm[];
extern struct __gfx_widget __gfx_widgets_vct[];
extern struct __gfx_widget __gfx_widgets_dec_hok[];
extern struct __gfx_widget __gfx_widgets_dec_dfm[];
extern struct __gfx_widget __gfx_widgets_dec_vct[];
extern const u32 __gfx_widgets_pubg_n;
extern const u32 __gfx_widgets_hok_n;
extern const u32 __gfx_widgets_dfm_n;
extern const u32 __gfx_widgets_vct_n;
extern const char *const __gfx_tabs_pubg[];
extern const char *const __gfx_tabs_hok[];
extern const char *const __gfx_tabs_dfm[];
extern const char *const __gfx_tabs_vct[];
extern const char *const __gfx_bff_tabs_hok[6];
extern const char *const __gfx_bff_tabs_dfm[6];
extern const char *const __gfx_bff_tabs_vct[6];

#endif /* NOVA_MENU_TABLES_H */
