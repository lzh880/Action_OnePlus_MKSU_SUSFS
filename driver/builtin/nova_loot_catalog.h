/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nova_loot_catalog.h - VV loot_catalog.json 静态化 (纯内核只读数据).
 * 由 _gen_nova_loot_catalog.py 从 VV 启动器 assets/loot_catalog.json 生成.
 * 118 项 VV 原表 + 8 项新增特殊物资 (空投/淘汰盒子/金叉/信号枪/召唤信号枪/自定义).
 * 配件+弹匣 39 项与子弹 7 项支持逐项位图独立勾选.
 * 无动态分配、无字符串池、无用户态依赖, 只读 .rodata.
 */
#ifndef NOVA_LOOT_CATALOG_H
#define NOVA_LOOT_CATALOG_H

struct nova_loot_entry {
    u32         item_id;     /* VV itemId, 位图索引 = 表中下标 */
    u32         category;    /* enum in nova_loot.h */
    const char *cls;         /* UE4 Pickup 类名 (子串匹配) */
    const char *name;        /* 原始英文物资名 */
    const char *tag;         /* <=6 字符 ASCII 短标, 5x7 字库直画 */
    u32         text_color;  /* ARGB 低 24 位 RGB, 来自 VV */
    u32         outline_color;
    const char *zh;          /* 中文名 (配件/弹匣/子弹), 其余为 NULL */
};

#define NOVA_LOOT_CAT_N  126

static const struct nova_loot_entry __na_loot_cat[NOVA_LOOT_CAT_N] = {
    /*   0 */ { 101001, NOVA_LC_RIFLE, "BP_Rifle_AKM_Wrapper_C_1", "AKM", "AKM", 0xffFCC89D, 0xff000000 },
    /*   1 */ { 101002, NOVA_LC_RIFLE, "BP_Rifle_M16A4_Wrapper_C_1", "M16A4", "M16A4", 0xffD1EEEE, 0xff000000 },
    /*   2 */ { 101003, NOVA_LC_RIFLE, "BP_Rifle_SCAR_Wrapper_C_1", "SCAR-L", "SCARL", 0xffD1EEEE, 0xff000000 },
    /*   3 */ { 101004, NOVA_LC_RIFLE, "BP_Rifle_M416_Wrapper_C_1", "M416", "M416", 0xffD1EEEE, 0xff000000 },
    /*   4 */ { 101005, NOVA_LC_RIFLE, "BP_Rifle_Groza_Wrapper_C_1", "Groza", "GROZA", 0xffFCC89D, 0xff000000 },
    /*   5 */ { 101006, NOVA_LC_RIFLE, "BP_Rifle_AUG_Wrapper_C_1", "AUG A3", "AUGA3", 0xffD1EEEE, 0xff000000 },
    /*   6 */ { 101007, NOVA_LC_RIFLE, "BP_Rifle_QBZ_Wrapper_C_1", "QBZ", "QBZ", 0xffD1EEEE, 0xff000000 },
    /*   7 */ { 101008, NOVA_LC_RIFLE, "BP_Rifle_M762_Wrapper_C_1", "M762", "M762", 0xffFCC89D, 0xff000000 },
    /*   8 */ { 101009, NOVA_LC_RIFLE, "BP_Rifle_Mk47_Wrapper_C_1", "Mk47 Mutant", "MK47MU", 0xffFCC89D, 0xff000000 },
    /*   9 */ { 101010, NOVA_LC_RIFLE, "BP_Rifle_G36_Wrapper_C_1", "G36C", "G36C", 0xffD1EEEE, 0xff000000 },
    /*  10 */ { 101012, NOVA_LC_RIFLE, "BP_Rifle_HoneyBadger_Wrapper_C", "Honey", "HONEY", 0xffD1EEEE, 0xff000000 },
    /*  11 */ { 101100, NOVA_LC_RIFLE, "BP_Rifle_FAMAS_Wrapper_C_1", "FAMAS", "FAMAS", 0xffD1EEEE, 0xff000000 },
    /*  12 */ { 101102, NOVA_LC_RIFLE, "BP_Rifle_ACE32_Wrapper_C", "ACE32", "ACE32", 0xffD1EEEE, 0xff000000 },
    /*  13 */ { 102001, NOVA_LC_SMG, "BP_MachineGun_Uzi_Wrapper_C_1", "UZI", "UZI", 0xff919AFF, 0xff000000 },
    /*  14 */ { 102002, NOVA_LC_SMG, "BP_MachineGun_UMP9_Wrapper_C_1", "UMP45", "UMP45", 0xffF8FAB9, 0xff000000 },
    /*  15 */ { 102003, NOVA_LC_SMG, "BP_MachineGun_Vector_Wrapper_C_1", "Vector", "VECTOR", 0xff919AFF, 0xff000000 },
    /*  16 */ { 102004, NOVA_LC_SMG, "BP_MachineGun_TommyGun_Wrapper_C_1", "Tompson SMG", "TOMPSO", 0xffF8FAB9, 0xff000000 },
    /*  17 */ { 102005, NOVA_LC_SMG, "BP_MachineGun_PP19_Wrapper_C", "PP-19 Bizon", "PP19BI", 0xff919AFF, 0xff000000 },
    /*  18 */ { 102007, NOVA_LC_SMG, "BP_MachineGun_MP5K_Wrapper_C_1", "Skorpion", "SKORPI", 0xff919AFF, 0xff000000 },
    /*  19 */ { 103001, NOVA_LC_SNIPER, "BP_Sniper_Kar98k_Wrapper_C_1", "Kar98K", "KAR98K", 0xffFCC89D, 0xff000000 },
    /*  20 */ { 103002, NOVA_LC_SNIPER, "BP_Sniper_M24_Wrapper_C_1", "M24", "M24", 0xffFCC89D, 0xff000000 },
    /*  21 */ { 103003, NOVA_LC_SNIPER, "BP_Sniper_AWM_Wrapper_C_1", "AWM", "AWM", 0xffFF66C9, 0xff000000 },
    /*  22 */ { 103004, NOVA_LC_SNIPER, "BP_Sniper_SKS_Wrapper_C_1", "SKS", "SKS", 0xffFCC89D, 0xff000000 },
    /*  23 */ { 103005, NOVA_LC_SNIPER, "BP_Sniper_VSS_Wrapper_C_1", "VSS", "VSS", 0xff919AFF, 0xff000000 },
    /*  24 */ { 103006, NOVA_LC_SNIPER, "BP_Sniper_Mini14_Wrapper_C_1", "Mini14", "MINI14", 0xffD1EEEE, 0xff000000 },
    /*  25 */ { 103007, NOVA_LC_SNIPER, "BP_WEP_Mk14_Pickup_C_1", "Mk14", "MK14", 0xffFCC89D, 0xff000000 },
    /*  26 */ { 103008, NOVA_LC_SNIPER, "BP_Sniper_Win94_Wrapper_C_1", "Win94", "WIN94", 0xffF8FAB9, 0xff000000 },
    /*  27 */ { 103009, NOVA_LC_SNIPER, "BP_Sniper_SLR_Wrapper_C_1", "SLR", "SLR", 0xffFCC89D, 0xff000000 },
    /*  28 */ { 103010, NOVA_LC_SNIPER, "BP_Sniper_QBU_Wrapper_C_1", "QBU", "QBU", 0xffD1EEEE, 0xff000000 },
    /*  29 */ { 103011, NOVA_LC_SNIPER, "BP_Sniper_Mosin_Wrapper_C_1", "Mosin Nagant Sniper Rifle", "MOSINN", 0xffFCC89D, 0xff000000 },
    /*  30 */ { 103100, NOVA_LC_SNIPER, "BP_Sniper_MK12_Wrapper_C_1", "Mk12", "MK12", 0xffFCC89D, 0xff000000 },
    /*  31 */ { 104001, NOVA_LC_SHOTGUN, "BP_ShotGun_S686_Wrapper_C_1", "S686", "S686", 0xffFF66C9, 0xff000000 },
    /*  32 */ { 104002, NOVA_LC_SHOTGUN, "BP_ShotGun_S1897_Wrapper_C_1", "S1897", "S1897", 0xffFF66C9, 0xff000000 },
    /*  33 */ { 104003, NOVA_LC_SHOTGUN, "BP_ShotGun_S12K_Wrapper_C_1", "S12K", "S12K", 0xffFF66C9, 0xff000000 },
    /*  34 */ { 104004, NOVA_LC_SHOTGUN, "BP_ShotGun_DP12_Wrapper_C", "DP12", "DP12", 0xffFF66C9, 0xff000000 },
    /*  35 */ { 104101, NOVA_LC_SHOTGUN, "BP_ShotGun_M1014_Wrapper_C_1", "M1014 Shotgun", "M1014S", 0xffFF66C9, 0xff000000 },
    /*  36 */ { 105001, NOVA_LC_RIFLE, "BP_Other_M249_Wrapper_C_1", "M249", "M249", 0xffD1EEEE, 0xff000000 },
    /*  37 */ { 105002, NOVA_LC_RIFLE, "BP_Other_DP28_Wrapper_C_1", "DP-28", "DP28", 0xffFCC89D, 0xff000000 },
    /*  38 */ { 106001, NOVA_LC_PISTOL, "BP_Pistol_P92_Wrapper_C_1", "P92", "P92", 0xff919AFF, 0xff000000 },
    /*  39 */ { 106002, NOVA_LC_PISTOL, "BP_Pistol_P1911_Wrapper_C_1", "P1911", "P1911", 0xffF8FAB9, 0xff000000 },
    /*  40 */ { 106003, NOVA_LC_PISTOL, "BP_Pistol_R1895_Wrapper_C_1", "R1895", "R1895", 0xffFCC89D, 0xff000000 },
    /*  41 */ { 106004, NOVA_LC_PISTOL, "BP_Pistol_P18C_Wrapper_C_1", "P18C", "P18C", 0xffFCC89D, 0xff000000 },
    /*  42 */ { 106005, NOVA_LC_PISTOL, "BP_Pistol_R45_Wrapper_C_1", "R45", "R45", 0xffF8FAB9, 0xff000000 },
    /*  43 */ { 106006, NOVA_LC_SHOTGUN, "BP_ShotGun_SawedOff_Wrapper_C_1", "Sawed-off", "SAWEDO", 0xffFF66C9, 0xff000000 },
    /*  44 */ { 106007, NOVA_LC_NEWS, "BP_Pistol_FlareGun_Wrapper_C", "FlareGun", "FLAREG", 0xffFFF266, 0xff000000 },
    /*  45 */ { 106008, NOVA_LC_PISTOL, "BP_Pistol_Vz61_Wrapper_C_1", "Vz61", "VZ61", 0xffFCC89D, 0xff000000 },
    /*  46 */ { 106010, NOVA_LC_PISTOL, "BP_Pistol_DesertEagle_Wrapper_C_1", "Desert Eagle", "DESERT", 0xffF8FAB9, 0xff000000 },
    /*  47 */ { 107001, NOVA_LC_OTHER, "BP_Other_CrossBow_Wrapper_C_1", "Crossbow", "CROSSB", 0xff9FBD1C, 0xff000000 },
    /*  48 */ { 108001, NOVA_LC_MELEE, "BP_WEP_Machete_Pickup_C_1", "Machete", "MACHET", 0xff9FBD1C, 0xff000000 },
    /*  49 */ { 108002, NOVA_LC_MELEE, "BP_WEP_Cowbar_Pickup_C_1", "Crowbar", "CROWBA", 0xff9FBD1C, 0xff000000 },
    /*  50 */ { 108003, NOVA_LC_MELEE, "BP_WEP_Sickle_Pickup_C_1", "Sickle", "SICKLE", 0xff9FBD1C, 0xff000000 },
    /*  51 */ { 108004, NOVA_LC_MELEE, "BP_WEP_Pan_Pickup_C_1", "Pan", "PAN", 0xff9FBD1C, 0xff000000 },
    /*  52 */ { 201001, NOVA_LC_ATTACH, "BP_QK_Choke_Pickup_C_1", "Choke", "CHOKE", 0xff9FBD1C, 0xff000000 , "霰弹枪收束器" },
    /*  53 */ { 201002, NOVA_LC_ATTACH, "BP_QK_Mid_Compensator_Pickup_C_1", "Compensator (SMG)", "CMP-SMG", 0xff9FBD1C, 0xff000000 , "冲锋枪补偿器" },
    /*  54 */ { 201003, NOVA_LC_ATTACH, "BP_QK_Sniper_Compensator_Pickup_C_1", "Compensator (Snipers)", "CMP-SNP", 0xff9FBD1C, 0xff000000 , "狙击枪补偿器" },
    /*  55 */ { 201004, NOVA_LC_ATTACH, "BP_QK_Mid_FlashHider_Pickup_C_1", "Flash Hider (SMG)", "FH-SMG", 0xff9FBD1C, 0xff000000 , "冲锋枪消焰器" },
    /*  56 */ { 201005, NOVA_LC_ATTACH, "BP_QK_Sniper_FlashHider_Pickup_C_1", "Flash Hider (Snipers)", "FH-SNP", 0xff9FBD1C, 0xff000000 , "狙击枪消焰器" },
    /*  57 */ { 201006, NOVA_LC_ATTACH, "BP_QK_Mid_Suppressor_Pickup_C_1", "Suppressor (SMG)", "SUP-SMG", 0xff9FBD1C, 0xff000000 , "冲锋枪消音器" },
    /*  58 */ { 201007, NOVA_LC_ATTACH, "BP_QK_Sniper_Suppressor_Pickup_C_1", "Suppressor (Snipers)", "SUP-SNP", 0xff9FBD1C, 0xff000000 , "狙击枪消音器" },
    /*  59 */ { 201009, NOVA_LC_ATTACH, "BP_QK_Large_Compensator_Pickup_C_1", "Compensator (AR)", "CMP-AR", 0xff9FBD1C, 0xff000000 , "步枪补偿器" },
    /*  60 */ { 201010, NOVA_LC_ATTACH, "BP_QK_Large_FlashHider_Pickup_C_1", "Flash Hider (AR)", "FH-AR", 0xff9FBD1C, 0xff000000 , "步枪消焰器" },
    /*  61 */ { 201011, NOVA_LC_ATTACH, "BP_QK_Large_Suppressor_Pickup_C_1", "Suppressor (AR)", "SUP-AR", 0xff9FBD1C, 0xff000000 , "步枪消音器" },
    /*  62 */ { 201012, NOVA_LC_ATTACH, "BP_QK_DuckBill_Pickup_C_1", "Duckbill (Shotguns)", "DUCKBL", 0xffFF66C9, 0xff000000 , "鸭嘴枪口" },
    /*  63 */ { 202001, NOVA_LC_ATTACH, "BP_WB_Angled_Pickup_C_1", "Angled Foregrip", "ANGLED", 0xff9FBD1C, 0xff000000 , "直角握把" },
    /*  64 */ { 202002, NOVA_LC_ATTACH, "BP_WB_Vertical_Pickup_C_1", "Vertical Foregrip", "VERT", 0xff9FBD1C, 0xff000000 , "垂直握把" },
    /*  65 */ { 202004, NOVA_LC_ATTACH, "BP_WB_LightGrip_Pickup_C_1", "Light Grip", "L-GRIP", 0xff9FBD1C, 0xff000000 , "轻型握把" },
    /*  66 */ { 202005, NOVA_LC_ATTACH, "BP_WB_HalfGrip_Pickup_C_1", "Half Grip", "H-GRIP", 0xff9FBD1C, 0xff000000 , "半截式握把" },
    /*  67 */ { 202006, NOVA_LC_ATTACH, "BP_WB_ThumbGrip_Pickup_C_1", "Thumb Grip", "T-GRIP", 0xff9FBD1C, 0xff000000 , "拇指握把" },
    /*  68 */ { 202007, NOVA_LC_ATTACH, "BP_WB_Lasersight_Pickup_C_1", "Laser Sight", "LASER", 0xff9FBD1C, 0xff000000 , "激光瞄准器" },
    /*  69 */ { 203001, NOVA_LC_ATTACH, "BP_MZJ_HD_Pickup_C_1", "Red Dot Sight", "RED-DOT", 0xff9FBD1C, 0xff000000 , "红点瞄准镜" },
    /*  70 */ { 203002, NOVA_LC_ATTACH, "BP_MZJ_QX_Pickup_C_1", "Holographic Sight", "HOLO", 0xff9FBD1C, 0xff000000 , "全息瞄准镜" },
    /*  71 */ { 203003, NOVA_LC_ATTACH, "BP_MZJ_2X_Pickup_C_1", "2x Scope", "SCOPE2X", 0xff9FBD1C, 0xff000000 , "2倍镜" },
    /*  72 */ { 203004, NOVA_LC_ATTACH, "BP_MZJ_4X_Pickup_C_1", "4x Scope", "SCOPE4X", 0xff9FBD1C, 0xff000000 , "4倍镜" },
    /*  73 */ { 203005, NOVA_LC_ATTACH, "BP_MZJ_8X_Pickup_C_1", "8x Scope", "SCOPE8X", 0xff9FBD1C, 0xff000000 , "8倍镜" },
    /*  74 */ { 203014, NOVA_LC_ATTACH, "BP_MZJ_3X_Pickup_C_1", "3x Scope", "SCOPE3X", 0xff9FBD1C, 0xff000000 , "3倍镜" },
    /*  75 */ { 203015, NOVA_LC_ATTACH, "BP_MZJ_6X_Pickup_C_1", "6x Scope", "SCOPE6X", 0xff9FBD1C, 0xff000000 , "6倍镜" },
    /*  76 */ { 203018, NOVA_LC_ATTACH, "BP_MZJ_SideRMR_Pickup_C_1", "Canted Sight", "CANTED", 0xff9FBD1C, 0xff000000 , "侧装红点" },
    /*  77 */ { 204004, NOVA_LC_MAG, "BP_DJ_Mid_E_Pickup_C_1", "Extended Mag (SMG, Pistols)", "EXT-SMG", 0xff9FBD1C, 0xff000000 , "冲锋枪手枪扩容" },
    /*  78 */ { 204005, NOVA_LC_MAG, "BP_DJ_Mid_Q_Pickup_C_1", "Quickdraw Mag (SMG, Pistols)", "QD-SMG", 0xff9FBD1C, 0xff000000 , "冲锋枪手枪快弹" },
    /*  79 */ { 204006, NOVA_LC_MAG, "BP_DJ_Mid_EQ_Pickup_C_1", "Extended Quickdraw Mag (SMG, Pistols)", "EQ-SMG", 0xff9FBD1C, 0xff000000 , "冲锋枪手枪快扩" },
    /*  80 */ { 204007, NOVA_LC_MAG, "BP_DJ_Sniper_E_Pickup_C_1", "Extended Mag (Snipers)", "EXT-SNP", 0xff9FBD1C, 0xff000000 , "狙击枪扩容弹匣" },
    /*  81 */ { 204008, NOVA_LC_MAG, "BP_DJ_Sniper_Q_Pickup_C_1", "Quickdraw Mag (Snipers)", "QD-SNP", 0xff9FBD1C, 0xff000000 , "狙击枪快速弹匣" },
    /*  82 */ { 204009, NOVA_LC_MAG, "BP_DJ_Sniper_EQ_Pickup_C_1", "Extended Quickdraw Mag (Snipers)", "EQ-SNP", 0xff9FBD1C, 0xff000000 , "狙击枪快速扩容" },
    /*  83 */ { 204011, NOVA_LC_MAG, "BP_DJ_Large_E_Pickup_C_1", "Extended Quickdraw Mag (AR)", "EXT-AR", 0xff9FBD1C, 0xff000000 , "步枪快速扩容" },
    /*  84 */ { 204012, NOVA_LC_MAG, "BP_DJ_Large_Q_Pickup_C_1", "Quickdraw Mag (AR)", "QD-AR", 0xff9FBD1C, 0xff000000 , "步枪快速弹匣" },
    /*  85 */ { 204013, NOVA_LC_MAG, "BP_DJ_Large_EQ_Pickup_C_1", "Extended Quickdraw Mag (AR)", "EXT-AR", 0xff9FBD1C, 0xff000000 , "步枪扩容弹匣" },
    /*  86 */ { 204014, NOVA_LC_ATTACH, "BP_ZDD_Sniper_Pickup_C_1", "Bullet Loop (Shotguns, Sniper Rifles)", "B-LOOP", 0xffFF66C9, 0xff000000 , "子弹袋" },
    /*  87 */ { 205001, NOVA_LC_ATTACH, "BP_QT_UZI_Pickup_C_1", "Stock (Micro UZI)", "ST-UZI", 0xff919AFF, 0xff000000 , "乌兹枪托" },
    /*  88 */ { 205002, NOVA_LC_ATTACH, "BP_QT_A_Pickup_C_1", "Tactical Stock (Rifles, SMG)", "T-STOCK", 0xff9FBD1C, 0xff000000 , "战术枪托" },
    /*  89 */ { 205003, NOVA_LC_ATTACH, "BP_QT_Sniper_Pickup_C_1", "Cheek Pad (Snipers)", "CHEEK", 0xff9FBD1C, 0xff000000 , "狙击枪托腮板" },
    /*  90 */ { 205004, NOVA_LC_ATTACH, "BP_ZDD_Crossbow_Q_Pickup_C_1", "Quiver (Crossbow)", "QUIVER", 0xff9FBD1C, 0xff000000 , "弩箭袋" },
    /*  91 */ { 301001, NOVA_LC_AMMO, "BP_Ammo_9mm_Pickup_C_1", "9mm", "9MM", 0xff919AFF, 0xff000000 , "9毫米子弹" },
    /*  92 */ { 302001, NOVA_LC_AMMO, "BP_Ammo_762mm_Pickup_C_1", "7.62mm", "7.62MM", 0xffFCC89D, 0xff000000 , "7.62毫米子弹" },
    /*  93 */ { 303001, NOVA_LC_AMMO, "BP_Ammo_556mm_Pickup_C_1", "5.56mm", "5.56MM", 0xffD1EEEE, 0xff000000 , "5.56毫米子弹" },
    /*  94 */ { 304001, NOVA_LC_AMMO, "BP_Ammo_12Guage_Pickup_C_1", "12 Gauge", "12GA", 0xffFF66C9, 0xff000000 , "12号口径子弹" },
    /*  95 */ { 305001, NOVA_LC_AMMO, "BP_Ammo_45ACP_Pickup_C_1", ".45 ACP", ".45ACP", 0xffF8FAB9, 0xff000000 , "点45口径子弹" },
    /*  96 */ { 306001, NOVA_LC_AMMO, "BP_Ammo_300Magnum_Pickup_C_1", ".300 Magnum", ".300MG", 0xffFF66C9, 0xff000000 , "点300马格南弹" },
    /*  97 */ { 307001, NOVA_LC_AMMO, "BP_Ammo_Bolt_Pickup_C_1", "Bolt", "BOLT", 0xffFF66C9, 0xff000000 , "弩箭" },
    /*  98 */ { 308001, NOVA_LC_NEWS, "BP_Ammo_Flare_Pickup_C", "FlareGun Ammo", "FLAREG", 0xffFFF266, 0xff000000 },
    /*  99 */ { 501001, NOVA_LC_BAG, "PickUp_BP_Bag_Lv1_C_1", "Backpack (Lv. 1)", "BACKPA", 0xffFFF266, 0xff000000 },
    /* 100 */ { 501002, NOVA_LC_BAG, "PickUp_BP_Bag_Lv2_C_1", "Backpack (Lv. 2)", "BACKPA", 0xffFFF266, 0xff000000 },
    /* 101 */ { 501006, NOVA_LC_BAG, "PickUp_BP_Bag_Lv3_B_C_1", "Backpack (Lv. 3)", "BACKPA", 0xffFFF266, 0xff000000 },
    /* 102 */ { 502001, NOVA_LC_HELMET, "PickUp_BP_Helmet_Lv1_C_1", "Motorcycle Helmet (Lv. 1)", "MOTORC", 0xffFFF266, 0xff000000 },
    /* 103 */ { 502002, NOVA_LC_HELMET, "PickUp_BP_Helmet_Lv2_C_1", "Military Helmet (Lv. 2)", "MILITA", 0xffFFF266, 0xff000000 },
    /* 104 */ { 502003, NOVA_LC_HELMET, "PickUp_BP_Helmet_Lv3_C_1", "Spetsnaz Helmet (Lv. 3)", "SPETSN", 0xffFFF266, 0xff000000 },
    /* 105 */ { 503001, NOVA_LC_ARMOR, "PickUp_BP_Armor_Lv1_C_1", "Police Vest (Lv. 1)", "POLICE", 0xffFFF266, 0xff000000 },
    /* 106 */ { 503002, NOVA_LC_ARMOR, "PickUp_BP_Armor_Lv2_C_1", "Police Vest (Lv. 2)", "POLICE", 0xffFFF266, 0xff000000 },
    /* 107 */ { 503003, NOVA_LC_ARMOR, "PickUp_BP_Armor_Lv3_C_1", "Military Vest (Lv. 3)", "MILITA", 0xffFFF266, 0xff000000 },
    /* 108 */ { 601001, NOVA_LC_MEDIC, "Drink_Pickup_C_1", "Energy Drink", "ENERGY", 0xff4DFF76, 0xff000000 },
    /* 109 */ { 601002, NOVA_LC_MEDIC, "Injection_Pickup_C_1", "Adrenaline Syringe", "ADRENA", 0xff4DFF76, 0xff000000 },
    /* 110 */ { 601003, NOVA_LC_MEDIC, "Pills_Pickup_C_1", "Painkiller", "PAINKI", 0xff4DFF76, 0xff000000 },
    /* 111 */ { 601004, NOVA_LC_MEDIC, "Bandage_Pickup_C_1", "Bandage", "BANDAG", 0xff4DFF76, 0xff000000 },
    /* 112 */ { 601005, NOVA_LC_MEDIC, "Firstaid_Pickup_C_1", "First Aid Kit", "FIRSTA", 0xff4DFF76, 0xff000000 },
    /* 113 */ { 601006, NOVA_LC_MEDIC, "FirstAidbox_Pickup_C_1", "Med Kit", "MEDKIT", 0xff4DFF76, 0xff000000 },
    /* 114 */ { 602002, NOVA_LC_THROW, "BP_Grenade_Smoke_Weapon_Wrapper_C_1", "Smoke", "SMOKE", 0xffFFF266, 0xff000000 },
    /* 115 */ { 602003, NOVA_LC_THROW, "BP_Grenade_Burn_Weapon_Wrapper_C", "Molotov", "MOLOTO", 0xffFFF266, 0xff000000 },
    /* 116 */ { 602004, NOVA_LC_THROW, "BP_Grenade_Shoulei_Weapon_Wrapper_C_1", "Grenade", "GRENAD", 0xffFFF266, 0xff000000 },
    /* 117 */ { 3000312, NOVA_LC_NEWS, "BP_GameCoin_Pickup_C", "GameCoin", "GAMECO", 0xffFFF266, 0xff000000 },
    /* ---- 追加 8 项: 真机类名子串; 偏移未校准时不会产生假坐标 ---- */
    /* 118 */ { 900001, NOVA_LC_AIRDROP, "AirDrop", "Airdrop", "AIRDRP", 0xffff4040, 0xff000000 },
    /* 119 */ { 900002, NOVA_LC_BOX, "DeathBox", "DeadBox", "DEADBX", 0xffffff40, 0xff000000 },
    /* 120 */ { 900003, NOVA_LC_GOLD, "GoldCross", "GoldCross", "GOLDCR", 0xffffd700, 0xff000000 },
    /* 121 */ { 900004, NOVA_LC_FLARE, "BP_Pistol_FlareGun_Wrapper_C", "FlareGun", "FLAREG", 0xffffff80, 0xff000000 },
    /* 122 */ { 900005, NOVA_LC_FLARE, "BP_Ammo_Flare_Pickup_C", "FlareAmmo", "FLRAMM", 0xffffff80, 0xff000000 },
    /* 123 */ { 900006, NOVA_LC_RECALL, "RecallFlare", "RecallFlare", "RCLFLR", 0xff40ffff, 0xff000000 },
    /* 124 */ { 900007, NOVA_LC_RECALL, "BP_Recall_Flare_C", "RecallFlare", "RCLFLR", 0xff40ffff, 0xff000000 },
    /* 125 */ { 900008, NOVA_LC_CUSTOM, "BP_", "Custom", "CUSTOM", 0xff00ffff, 0xff000000 },
};

/* 珍贵物资独立表 (空投限定枪 + 特殊子弹 + 信号枪/召回/金叉).
 * 与 __na_loot_cat 分离, 不污染原表 126 项位图; 命中后在普通物资上叠加
 * 专属标注 + 竖列表. 纯 .rodata, 全部短标 <=6 字符 (5x7 字库). */
#define NOVA_LOOT_RARE_N  19
static const struct nova_loot_entry __na_rare_cat[NOVA_LOOT_RARE_N] = {
    /*  0 空投枪 */ { 901001, NOVA_LC_AIRWEAPON, "BP_Sniper_AWM_Wrapper_C_1",   "AWM",        "AWM",    0xffff40c0, 0xff000000 },
    /*  1 空投枪 */ { 901002, NOVA_LC_AIRWEAPON, "BP_WEP_Mk14_Pickup_C_1",      "Mk14 EBR",   "MK14",   0xffffa040, 0xff000000 },
    /*  2 空投枪 */ { 901003, NOVA_LC_AIRWEAPON, "BP_Rifle_Groza_Wrapper_C_1",  "Groza",      "GROZA",  0xffffa040, 0xff000000 },
    /*  3 空投枪 */ { 901004, NOVA_LC_AIRWEAPON, "BP_Other_M249_Wrapper_C_1",   "M249",       "M249",   0xffff40c0, 0xff000000 },
    /*  4 空投枪 */ { 901005, NOVA_LC_AIRWEAPON, "MG3",                         "MG3",        "MG3",    0xffff40c0, 0xff000000 },
    /*  5 空投枪 */ { 901006, NOVA_LC_AIRWEAPON, "P90",                         "P90",        "P90",    0xffff40c0, 0xff000000 },
    /*  6 空投枪 */ { 901007, NOVA_LC_AIRWEAPON, "AMR",                         "AMR",        "AMR",    0xffff40c0, 0xff000000 },
    /*  7 空投枪 */ { 901008, NOVA_LC_AIRWEAPON, "M200",                        "M200",       "M200",   0xffff40c0, 0xff000000 },
    /*  8 特殊弹 */ { 901009, NOVA_LC_AIRWEAPON, "300Magnum",                   ".300 Mag",   "300MG",  0xffffff40, 0xff000000 },
    /*  9 特殊弹 */ { 901010, NOVA_LC_AIRWEAPON, "Ammo_300Magnum",              ".300 Mag",   "300MG",  0xffffff40, 0xff000000 },
    /* 10 特殊弹 */ { 901011, NOVA_LC_AIRWEAPON, "Ammo_458",                    ".458 Mag",   "458MG",  0xffffff40, 0xff000000 },
    /* 11 特殊弹 */ { 901012, NOVA_LC_AIRWEAPON, "BP_Ammo_300Magnum_Pickup_C_1",".300 Mag",   "300MG",  0xffffff40, 0xff000000 },
    /* 12 信号枪 */ { 901013, NOVA_LC_AIRWEAPON, "BP_Pistol_FlareGun_Wrapper_C", "FlareGun",   "FLAREG", 0xffffff80, 0xff000000 },
    /* 13 信号弹 */ { 901014, NOVA_LC_AIRWEAPON, "BP_Ammo_Flare_Pickup_C",       "FlareAmmo",  "FLRAMM", 0xffffff80, 0xff000000 },
    /* 14 召唤 */   { 901015, NOVA_LC_AIRWEAPON, "RecallFlare",                  "RecallFlare","RCLFLR", 0xff40ffff, 0xff000000 },
    /* 15 召唤 */   { 901016, NOVA_LC_AIRWEAPON, "BP_Recall_Flare_C",            "RecallFlare","RCLFLR", 0xff40ffff, 0xff000000 },
    /* 16 金叉 */   { 901017, NOVA_LC_AIRWEAPON, "GoldCross",                    "GoldCross",  "GOLDCR", 0xffffd700, 0xff000000 },
    /* 17 空投箱 */ { 901018, NOVA_LC_AIRWEAPON, "AirDrop",                      "Airdrop",    "AIRDRP", 0xffff4040, 0xff000000 },
    /* 18 特殊弹 */ { 901019, NOVA_LC_AIRWEAPON, "300_Mag",                      ".300 Mag",   "300MG",  0xffffff40, 0xff000000 },
};

#endif /* NOVA_LOOT_CATALOG_H */
