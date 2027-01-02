// SPDX-License-Identifier: GPL-2.0
/*
 * nova_menu_tables - per-game menu widget tables (data only).
 * Decoupled from nova_draw.c: add a menu item by editing a table here.
 */
#include <linux/kernel.h>
#include <linux/types.h>

#include "nova_vv_layout.h"
#include "nova_menu_tables.h"

const char *const __gfx_tabs_pubg[__ZQ_VTABS] = { "绘制", "自瞄", "压枪" };
struct __gfx_widget __gfx_widgets_pubg[] = {
    /*                 */
    { __ZQ_W_GROUP, 0, 0, 0, 0, "人物绘制" },
    { __ZQ_W_GROUP, 1, 0, 0, 1, "物资绘制" },
    { __ZQ_W_GROUP, 2, 0, 0, 2, "掐雷预警" },
    { __ZQ_W_GROUP, 3, 0, 1, 0, "投掷预测" },
    { __ZQ_W_GROUP, 4, 0, 1, 1, "灵动岛" },
    /*          VV            */
    { __ZQ_W_TOGGLE, 12, 1, 0, 0, "开启自瞄" },
    { __ZQ_W_TOGGLE, 127, 1, 0, 1, "自瞄控件" },
    { __ZQ_W_TOGGLE, 76, 1, 0, 2, "准星射线" },
    { __ZQ_W_TOGGLE, 77, 1, 1, 0, "隐藏自瞄范围" },
    { __ZQ_W_TOGGLE, 128, 1, 1, 1, "倒地不锁" },
    { __ZQ_W_TOGGLE, 72, 1, 1, 2, "狙击锁定" },
    { __ZQ_W_TOGGLE, 73, 1, 2, 0, "喷子锁定" },
    { __ZQ_W_TOGGLE, 74, 1, 2, 1, "载具不锁" },
    { __ZQ_W_TOGGLE, 75, 1, 2, 2, "框内锁定" },
    { __ZQ_W_SLIDER, 65, 1, 3, 0, "自瞄速度" },
    { __ZQ_W_SLIDER, 64, 1, 3, 1, "自瞄力度" },
    { __ZQ_W_SLIDER, 66, 1, 3, 2, "自瞄范围" },
    { __ZQ_W_SLIDER, 67, 1, 4, 0, "腰射距离" },
    { __ZQ_W_SLIDER, 69, 1, 4, 1, "开镜速度" },
    { __ZQ_W_SLIDER, 71, 1, 4, 2, "开镜距离" },
    { __ZQ_W_GROUP, 5, 1, 5, 0, "自瞄总控" },
    { __ZQ_W_GROUP, 6, 1, 5, 1, "腰射参数" },
    { __ZQ_W_GROUP, 7, 1, 5, 2, "开镜参数" },
    { __ZQ_W_GROUP, 8, 1, 6, 0, "陀螺仪" },
    { __ZQ_W_GROUP, 9, 1, 6, 1, "喷子闪镜" },
    /*          /     cfg */
    { __ZQ_W_GROUP, 10, 2, 0, 0, "雷达" },
    { __ZQ_W_TOGGLE, 13, 2, 0, 1, "压枪" },
    /* ----     0:      ---- */
    { __ZQ_W_TOGGLE, 1, 16, 0, 0, "骨骼" },
    { __ZQ_W_TOGGLE, 2, 16, 0, 1, "方框" },
    { __ZQ_W_TOGGLE, 3, 16, 0, 2, "血量" },
    { __ZQ_W_TOGGLE, 6, 16, 0, 3, "名字" },
    { __ZQ_W_TOGGLE, 7, 16, 1, 0, "距离" },
    { __ZQ_W_TOGGLE, 8, 16, 1, 1, "护甲" },
    { __ZQ_W_TOGGLE, 9, 16, 1, 2, "手持武器" },
    { __ZQ_W_TOGGLE, 10, 16, 1, 3, "队伍ID" },
    { __ZQ_W_TOGGLE, 11, 16, 2, 0, "准星" },
    { __ZQ_W_TOGGLE, 45, 16, 2, 1, "掩体变色" },
    { __ZQ_W_TOGGLE, 46, 16, 2, 2, "掩体漏打" },
    { __ZQ_W_TOGGLE, 47, 16, 2, 3, "背敌箭头" },
    { __ZQ_W_SLIDER, 48, 16, 3, 0, "背敌箭头大小" },
    { __ZQ_W_SLIDER, 49, 16, 3, 1, "背敌距离" },
    { __ZQ_W_SLIDER, 50, 16, 3, 2, "可见颜色" },
    { __ZQ_W_SLIDER, 51, 16, 3, 3, "掩体颜色" },
    { __ZQ_W_SLIDER, 52, 16, 4, 0, "背敌颜色" },
    { __ZQ_W_TOGGLE, 79, 16, 4, 1, "头盔等级" },
    { __ZQ_W_TOGGLE, 80, 16, 4, 2, "护甲等级" },
    { __ZQ_W_TOGGLE, 81, 16, 4, 3, "超体职业" },
    { __ZQ_W_TOGGLE, 82, 16, 5, 0, "武器图片" },
    { __ZQ_W_TOGGLE, 83, 16, 5, 1, "队伍分组" },
    { __ZQ_W_TOGGLE, 84, 16, 5, 2, "KD战绩" },
    { __ZQ_W_TOGGLE, 85, 16, 5, 3, "淘汰王" },
    { __ZQ_W_TOGGLE, 86, 16, 6, 0, "巡查预警" },
    { __ZQ_W_TOGGLE, 134, 16, 6, 1, "出掩体红增强" },
    /* ----     1:      ---- */
    { __ZQ_W_TOGGLE, 40, 17, 0, 0, "物资总开关" },
    { __ZQ_W_TOGGLE, 53, 17, 0, 1, "空投" },
    { __ZQ_W_TOGGLE, 54, 17, 0, 2, "淘汰盒子" },
    { __ZQ_W_TOGGLE, 55, 17, 0, 3, "金叉" },
    { __ZQ_W_TOGGLE, 56, 17, 1, 0, "信号枪" },
    { __ZQ_W_TOGGLE, 57, 17, 1, 1, "召回信号枪" },
    { __ZQ_W_TOGGLE, 58, 17, 1, 2, "自定义物资" },
    { __ZQ_W_SLIDER, 59, 17, 1, 3, "物资文字大小" },
    { __ZQ_W_SLIDER, 60, 17, 2, 0, "物资显示距离" },
    { __ZQ_W_SLIDER, 61, 17, 2, 1, "物资颜色" },
    { __ZQ_W_TOGGLE, 62, 17, 2, 2, "编辑自定义物资" },
    { __ZQ_W_SUBATT, 41, 17, 2, 3, "配件单独绘制" },
    { __ZQ_W_SUBAMMO, 42, 17, 3, 0, "子弹单独绘制" },
    { __ZQ_W_TOGGLE, 129, 17, 3, 1, "盒子空投预览" },
    { __ZQ_W_TOGGLE, 130, 17, 3, 2, "空投打开状态" },
    { __ZQ_W_TOGGLE, 131, 17, 3, 3, "金叉绘制线" },
    { __ZQ_W_TOGGLE, 132, 17, 4, 0, "载具绘制" },
    { __ZQ_W_TOGGLE, 135, 17, 4, 1, "珍贵物资列表" },
    { __ZQ_W_TOGGLE, 136, 17, 4, 2, "列表固定" },
    { __ZQ_W_SLIDER, 141, 17, 4, 3, "列表背景深度" },
    { __ZQ_W_TOGGLE, 142, 17, 5, 0, "屏幕标注" },
    { __ZQ_W_SLIDER, 143, 17, 5, 1, "列表距离上限" },
    { __ZQ_W_TOGGLE, 144, 17, 5, 2, "距离调试标尺" },
    /* ----     2:      ---- */
    { __ZQ_W_TOGGLE, 145, 18, 0, 0, "掐雷预警" },
    { __ZQ_W_TOGGLE, 146, 18, 0, 1, "显示动作文字" },
    { __ZQ_W_SLIDER, 147, 18, 0, 2, "预警距离" },
    { __ZQ_W_SLIDER, 148, 18, 0, 3, "预警配色" },
    { __ZQ_W_TOGGLE, 149, 18, 1, 0, "预警调试" },
    /* ----     3:      ---- */
    { __ZQ_W_TOGGLE, 102, 19, 0, 0, "手雷预测" },
    { __ZQ_W_TOGGLE, 119, 19, 0, 1, "投掷物数据源" },
    { __ZQ_W_SLIDER, 103, 19, 0, 2, "手雷爆炸半径" },
    { __ZQ_W_SLIDER, 104, 19, 0, 3, "轨迹采样点数" },
    { __ZQ_W_TOGGLE, 105, 19, 1, 0, "烟雾范围" },
    { __ZQ_W_SLIDER, 106, 19, 1, 1, "烟雾半径" },
    { __ZQ_W_SLIDER, 107, 19, 1, 2, "烟雾持续时间" },
    { __ZQ_W_TOGGLE, 108, 19, 1, 3, "燃烧瓶范围" },
    { __ZQ_W_SLIDER, 109, 19, 2, 0, "燃烧瓶半径" },
    { __ZQ_W_SLIDER, 110, 19, 2, 1, "燃烧瓶持续时间" },
    { __ZQ_W_TOGGLE, 111, 19, 2, 2, "铝热弹范围" },
    { __ZQ_W_SLIDER, 112, 19, 2, 3, "铝热弹半径" },
    { __ZQ_W_SLIDER, 113, 19, 3, 0, "铝热弹持续时间" },
    { __ZQ_W_SLIDER, 114, 19, 3, 1, "投掷物显示距离" },
    { __ZQ_W_SLIDER, 115, 19, 3, 2, "手雷轨迹颜色" },
    { __ZQ_W_SLIDER, 116, 19, 3, 3, "烟雾颜色" },
    { __ZQ_W_SLIDER, 117, 19, 4, 0, "燃烧瓶颜色" },
    { __ZQ_W_SLIDER, 118, 19, 4, 1, "铝热弹颜色" },
    { __ZQ_W_SLIDER, 120, 19, 4, 2, "预测初速" },
    { __ZQ_W_SLIDER, 121, 19, 4, 3, "预测仰角" },
    { __ZQ_W_SLIDER, 122, 19, 5, 0, "预测飞行时长" },
    { __ZQ_W_TOGGLE, 133, 19, 5, 1, "安全区预测" },
    /* ----     4:     ---- */
    { __ZQ_W_TOGGLE, 100, 20, 0, 0, "灵动岛" },
    { __ZQ_W_SLIDER, 101, 20, 0, 1, "灵动岛配色" },
    /* ----     5:      ---- */
    { __ZQ_W_TOGGLE, 12, 21, 0, 0, "自瞄总开关" },
    { __ZQ_W_TOGGLE, 13, 21, 0, 1, "压枪" },
    { __ZQ_W_TOGGLE, 76, 21, 0, 2, "开镜自动判定" },
    { __ZQ_W_TOGGLE, 72, 21, 0, 3, "狙击枪锁定" },
    { __ZQ_W_TOGGLE, 73, 21, 1, 0, "喷子锁定" },
    { __ZQ_W_TOGGLE, 74, 21, 1, 1, "龙息弹锁定" },
    { __ZQ_W_TOGGLE, 75, 21, 1, 2, "类名锁" },
    { __ZQ_W_TOGGLE, 63, 21, 1, 3, "编辑类名锁" },
    { __ZQ_W_TOGGLE, 77, 21, 2, 0, "自动保存" },
    { __ZQ_W_TOGGLE, 78, 21, 2, 1, "自动初始化" },
    { __ZQ_W_TOGGLE, 126, 21, 2, 2, "自动识别枪械配件" },
    { __ZQ_W_TOGGLE, 127, 21, 2, 3, "软锁速度" },
    { __ZQ_W_TOGGLE, 128, 21, 3, 0, "倒地不锁" },
    /* ----     6:      ---- */
    { __ZQ_W_SLIDER, 64, 22, 0, 0, "腰射平滑" },
    { __ZQ_W_SLIDER, 65, 22, 0, 1, "腰射速度" },
    { __ZQ_W_SLIDER, 66, 22, 0, 2, "腰射范围" },
    { __ZQ_W_SLIDER, 67, 22, 0, 3, "腰射距离" },
    /* ----     7:      ---- */
    { __ZQ_W_SLIDER, 68, 23, 0, 0, "开镜平滑" },
    { __ZQ_W_SLIDER, 69, 23, 0, 1, "开镜速度" },
    { __ZQ_W_SLIDER, 70, 23, 0, 2, "开镜范围" },
    { __ZQ_W_SLIDER, 71, 23, 0, 3, "开镜距离" },
    /* ----     8:     ---- */
    { __ZQ_W_TOGGLE, 123, 24, 0, 0, "陀螺仪辅助" },
    { __ZQ_W_SLIDER, 124, 24, 0, 1, "陀螺仪强度" },
    { __ZQ_W_TOGGLE, 125, 24, 0, 2, "陀螺仪自适应" },
    /* ----     9:      ---- */
    { __ZQ_W_TOGGLE, 90, 25, 0, 0, "喷子自动闪镜" },
    { __ZQ_W_TOGGLE, 91, 25, 0, 1, "抓取开镜键" },
    { __ZQ_W_TOGGLE, 95, 25, 0, 2, "抓取开火键" },
    { __ZQ_W_TOGGLE, 98, 25, 0, 3, "触摸区域可视化" },
    { __ZQ_W_SLIDER, 94, 25, 1, 0, "闪镜按住时长" },
    { __ZQ_W_SLIDER, 92, 25, 1, 1, "自定义开镜X" },
    { __ZQ_W_SLIDER, 93, 25, 1, 2, "自定义开镜Y" },
    { __ZQ_W_SLIDER, 96, 25, 1, 3, "自定义开火X" },
    { __ZQ_W_SLIDER, 97, 25, 2, 0, "自定义开火Y" },
    /* ----     10:    ---- */
    { __ZQ_W_TOGGLE, 5, 26, 0, 0, "共享雷达" },
    { __ZQ_W_TOGGLE, 87, 26, 0, 1, "共享雷达" },
    { __ZQ_W_TOGGLE, 14, 26, 0, 2, "本地雷达" },
    { __ZQ_W_TOGGLE, 19, 26, 0, 3, "雷达视野" },
    { __ZQ_W_TOGGLE, 20, 26, 1, 0, "雷达锁定" },
    { __ZQ_W_TOGGLE, 89, 26, 1, 1, "雷达数据源" },
    { __ZQ_W_TOGGLE, 28, 26, 1, 2, "复位雷达" },
    { __ZQ_W_SLIDER, 88, 26, 1, 3, "共享雷达半径" },
};

/* ----    2:      (Unity/IL2CPP)    XF 5.0.101         ----
 *     :      /      /      /      /      /        
 *          /       /      /      /      /     
 *      :        + DRM      ,    / hook/      .
 *    "   /  /    /    "        ,    ,
 *         ESP    (BONE/BOX/HP/NAME/DIST/SKILL).
 * tabs: RDR=    /    , ESP=  /  /  , SYS=  /  /   */
const char *const __gfx_tabs_hok[__ZQ_VTABS] = { "雷达", "绘制", "系统", "解密", "触摸" };
struct __gfx_widget __gfx_widgets_hok[] = {
    /* RDR:      +      +        */
    { __ZQ_W_TOGGLE, 15, 0, 0, 0, "战局雷达" },
    { __ZQ_W_TOGGLE, 16, 0, 0, 1, "敌人" },
    { __ZQ_W_TOGGLE, 19, 0, 0, 2, "视野"   },
    { __ZQ_W_TOGGLE, 20, 0, 0, 3, "锁定"  },
    { __ZQ_W_PLUS,   21, 0, 1, 0, "比例+"  },
    { __ZQ_W_MINUS,  22, 0, 1, 1, "比例-"  },
    { __ZQ_W_TOGGLE, 28, 0, 1, 2, "复位"  },
    { __ZQ_W_TOGGLE, 17, 0, 1, 3, "阵营"},
    /* ESP:      +     (  ) +          */
    /* STAT =     (HP/ARMOR/  )     ;      CD   libil2cpp.so
     *       ,         CD   . */
    { __ZQ_W_TOGGLE, 18, 1, 0, 0, "状态"  },
    { __ZQ_W_TOGGLE,  2, 1, 0, 1, "方框"   },
    { __ZQ_W_TOGGLE,  3, 1, 0, 2, "血量"    },
    { __ZQ_W_TOGGLE,  6, 1, 0, 3, "名字"  },
    { __ZQ_W_TOGGLE,  7, 1, 1, 0, "距离"  },
    { __ZQ_W_TOGGLE,  1, 1, 1, 1, "骨架"  },
    { __ZQ_W_TOGGLE, 10, 1, 1, 2, "队伍"  },
    { __ZQ_W_TOGGLE, 11, 1, 1, 3, "准星" },
    /* MAIM(30): MOBA               ,       __aux_gt()   
     * + nova_inject.c             ;       / hook/   
     *     .   FPS   __aux_set_aim_en()          . */
    { __ZQ_W_TOGGLE, 30, 1, 2, 0, "技瞄"  },
    { __ZQ_W_TOGGLE, 35, 1, 2, 1, "虚拟触"  },
    { __ZQ_W_TOGGLE, 152, 1, 2, 2, "漏视野"  },
    { __ZQ_W_TOGGLE, 151, 1, 2, 3, "敌CD"   },
    /* v15 HOK jungle overlay (cfg 386..389, page 1 rows 3+4) */
    { __ZQ_W_TOGGLE, 386, 1, 3, 0, "野区"    },
    { __ZQ_W_TOGGLE, 387, 1, 3, 1, "野图"    },
    { __ZQ_W_TOGGLE, 388, 1, 3, 2, "野屏"    },
    { __ZQ_W_TOGGLE, 389, 1, 3, 3, "野计时"  },
    /* v15 HOK touch page (cfg 390..407, page 4 rows 0..2) --
     * rail 4 "触摸" (HOK page 5 -> 6 tabs). Row budget raised to 8. */
    { __ZQ_W_TOGGLE, 390, 4, 0, 0, "触摸"     },
    { __ZQ_W_TOGGLE, 391, 4, 0, 1, "技瞄30"   },
    { __ZQ_W_TOGGLE, 392, 4, 0, 2, "自动惩戒" },
    { __ZQ_W_TOGGLE, 393, 4, 0, 3, "自动斩杀" },
    { __ZQ_W_SLIDER, 394, 4, 1, 0, "惩戒阈值" },
    { __ZQ_W_SLIDER, 395, 4, 1, 1, "斩杀阈值" },
    { __ZQ_W_TOGGLE, 396, 4, 1, 2, "玄守坐标" },
    /* SYS:     /    /    /    /      */
    { __ZQ_W_TOGGLE, 26, 2, 0, 1, "温度"   },
    { __ZQ_W_TOGGLE, 23, 2, 0, 3, "穿透"   },
    { __ZQ_W_TOGGLE, 24, 2, 1, 0, "音量键"  },
    /* 1/2/3/4         :            ,         */
    { __ZQ_W_TOGGLE, 31, 2, 2, 0, "一技"    },
    { __ZQ_W_TOGGLE, 32, 2, 2, 1, "二技"    },
    { __ZQ_W_TOGGLE, 33, 2, 2, 2, "三技"    },
    { __ZQ_W_TOGGLE, 34, 2, 2, 3, "四技"    },
    { __ZQ_W_TOGGLE, 150, 2, 3, 0, "真视野"  },
};

/* v11: decrypt page (rail 5) -- per-game switch ids, each game keeps its
 * own cfg pair so engines can be built independently later. Never share
 * decrypt logic across games. BFF paint filters widgets[].page == rail+1. */
struct __gfx_widget __gfx_widgets_dec_hok[] = {
    { __ZQ_W_TOGGLE, __NC_DEC_HOK_FLASH, 6, 0, 0, "闪框解密" },
    { __ZQ_W_TOGGLE, __NC_DEC_HOK_ARRAY, 6, 1, 0, "数组解密" },
};
struct __gfx_widget __gfx_widgets_dec_dfm[] = {
    { __ZQ_W_TOGGLE, __NC_DEC_DFM_FLASH, 6, 0, 0, "闪框解密" },
    { __ZQ_W_TOGGLE, __NC_DEC_DFM_ARRAY, 6, 1, 0, "数组解密" },
};
struct __gfx_widget __gfx_widgets_dec_vct[] = {
    { __ZQ_W_TOGGLE, __NC_DEC_VCT_FLASH, 6, 0, 0, "闪框解密" },
    { __ZQ_W_TOGGLE, __NC_DEC_VCT_ARRAY, 6, 1, 0, "数组解密" },
};

/* ----    3:       (UE5)         (com.tencent.tmgp.dfm) ----
 *     UE4   :                  cfg 1..14,     .
 * tabs: ESP=UE5     (  /   /  /  /  /  /  )
 *       AIM=     /   (     __aux_set_aim_en/__aux_set_recoil_en)
 *       RDR=      /       (    +        )
 *         access_process_vm    + DRM      ,        . */
const char *const __gfx_tabs_dfm[__ZQ_VTABS] = { "绘制", "自瞄", "雷达" };
struct __gfx_widget __gfx_widgets_dfm[] = {
    /* ESP: UE5                __aux_gt()    target    */
    { __ZQ_W_TOGGLE,  2, 0, 0, 0, "方框"   },
    { __ZQ_W_TOGGLE,  1, 0, 0, 1, "骨架"  },
    { __ZQ_W_TOGGLE,  3, 0, 0, 2, "血量"    },
    { __ZQ_W_TOGGLE,  8, 0, 0, 3, "护甲" },
    { __ZQ_W_TOGGLE,  6, 0, 1, 0, "名字"  },
    { __ZQ_W_TOGGLE,  9, 0, 1, 1, "武器"   },
    { __ZQ_W_TOGGLE,  7, 0, 1, 2, "距离"  },
    { __ZQ_W_TOGGLE, 10, 0, 1, 3, "队伍"  },
    { __ZQ_W_TOGGLE, 11, 0, 2, 0, "准星" },
    { __ZQ_W_TOGGLE,134, 0, 2, 1, "出掩红"  },  /*       +     */
    { __ZQ_W_TOGGLE,132, 0, 2, 2, "载具"   },  /*      */
    { __ZQ_W_TOGGLE,128, 0, 2, 3, "倒不锁"  },  /*      */
    /* AIM:      nova_aim.c     (      FPS     /  ) */
    { __ZQ_W_TOGGLE, 12, 1, 0, 0, "自瞄"   },
    { __ZQ_W_TOGGLE, 13, 1, 0, 1, "压枪"   },
    { __ZQ_W_TOGGLE,123, 1, 0, 2, "陀螺仪"  },  /*         */
    { __ZQ_W_TOGGLE,125, 1, 0, 3, "陀自适"  },  /*        */
    { __ZQ_W_TOGGLE,126, 1, 1, 0, "识枪械" },  /*       +   */
    { __ZQ_W_TOGGLE,127, 1, 1, 1, "软锁"  },  /*    */
    { __ZQ_W_PLUS,  124, 1, 1, 2, "陀强+"  },
    { __ZQ_W_MINUS, 124, 1, 1, 3, "陀强-"  },
    /* RDR:     (__htp_set_enabled)+    ,      ->      */
    { __ZQ_W_TOGGLE,  5, 2, 0, 0, "共享" },
    { __ZQ_W_TOGGLE, 14, 2, 0, 1, "本地" },
    { __ZQ_W_TOGGLE,133, 2, 0, 2, "安全区"  },  /*       */
};

/* ----    4:        (   FPS,        ) ---- */
const char *const __gfx_tabs_vct[__ZQ_VTABS] = { "绘制", "自瞄", "雷达" };
struct __gfx_widget __gfx_widgets_vct[] = {
    /* ESP:      +        +      */
    { __ZQ_W_TOGGLE,  2, 0, 0, 0, "方框"   },
    { __ZQ_W_TOGGLE,  1, 0, 0, 1, "骨架"  },
    { __ZQ_W_TOGGLE,  3, 0, 0, 2, "血量"    },
    { __ZQ_W_TOGGLE,  6, 0, 0, 3, "名字"  },
    { __ZQ_W_TOGGLE,  7, 0, 1, 0, "距离"  },
    { __ZQ_W_TOGGLE, 10, 0, 1, 1, "队伍"  },
    { __ZQ_W_TOGGLE, 11, 0, 1, 2, "准星" },
    { __ZQ_W_TOGGLE,134, 0, 1, 3, "出掩红"  },
    { __ZQ_W_TOGGLE,128, 0, 2, 0, "倒不锁"  },
    /* AIM:      /    +       /   +    */
    { __ZQ_W_TOGGLE, 12, 1, 0, 0, "自瞄"   },
    { __ZQ_W_TOGGLE, 13, 1, 0, 1, "压枪"   },
    { __ZQ_W_TOGGLE,123, 1, 0, 2, "陀螺仪"  },
    { __ZQ_W_TOGGLE,125, 1, 0, 3, "陀自适"  },
    { __ZQ_W_TOGGLE,126, 1, 1, 0, "识枪械" },
    { __ZQ_W_TOGGLE,127, 1, 1, 1, "软锁"  },
    { __ZQ_W_PLUS,  124, 1, 1, 2, "陀强+"  },
    { __ZQ_W_MINUS, 124, 1, 1, 3, "陀强-"  },
    /* RDR:    +    (      ) */
    { __ZQ_W_TOGGLE, 14, 2, 0, 0, "本地" },
    { __ZQ_W_TOGGLE,133, 2, 0, 1, "安全区"  },
};

/* widget           (VCT      -> 0,     dim   ,   "  "). */
const u32 __gfx_widgets_pubg_n = ARRAY_SIZE(__gfx_widgets_pubg);
const u32 __gfx_widgets_hok_n  = ARRAY_SIZE(__gfx_widgets_hok);
const u32 __gfx_widgets_dfm_n  = ARRAY_SIZE(__gfx_widgets_dfm);
const u32 __gfx_widgets_vct_n  = ARRAY_SIZE(__gfx_widgets_vct);

const char *const __gfx_bff_tabs_hok[6]  = { "总览", "雷达", "绘制", "技能", "系统", "解密" };
const char *const __gfx_bff_tabs_dfm[6]  = { "总览", "绘制", "自瞄", "雷达", "系统", "解密" };
const char *const __gfx_bff_tabs_vct[6]  = { "总览", "绘制", "自瞄", "雷达", "系统", "解密" };
