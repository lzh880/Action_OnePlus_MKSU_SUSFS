/* SPDX-License-Identifier: GPL-2.0-only */
/* nova_dec - PUBG local decrypt (decode) engine, VV-style state machine.
 *
 *   UNINIT   -> "not initialized"
 *   WAIT_PID -> "waiting target PID and module base"
 *   WAIT_RD  -> "waiting valid memory read callback"
 *   READY    -> "ready"
 *
 * Pure read only: every access goes through __aux_rm() (access_process_vm
 * flags=0). No write, no hook, no .text / GOT / PTE / HWBP touch.
 * No floating point ops (arm64 GKI -mgeneral-regs-only).
 */
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/string.h>

#include "nova_cfg.h"
#include "nova_dec.h"
#include "nova_aim.h"

extern int __aux_rm(unsigned long addr, void *buf, int len);
extern int __aux_pid;
extern struct nova_aim_offsets __aux_off;
extern s32 __cfg_get_val(u32 id) __attribute__((weak));

/* PUBG static offsets (same table as nova_aim.c __aux_off comments). */
#define __DEC_GWORLD_OFF        0x181bf200ul
#define __DEC_GWORLD_KEY_OFF    0x181bf1f8ul  /* key slot right before GWorld */
#define __DEC_PERSISTENT_LEVEL  0x30u
#define __DEC_LEVEL_ACTORS      0x28u
#define __DEC_MESH_COMP         0xa58u
#define __DEC_REL_LOC           0x1ccu
#define __DEC_ACTOR_MAX         512u
#define __DEC_PTR_LO            0x10000000ull
#define __DEC_PTR_HI            0x70000000ull

/* decrypt switch bits (same order as cfg 378/410/411/412/415) */
#define __DEC_SW_FLASH   1u
#define __DEC_SW_COORD   2u
#define __DEC_SW_KEY     4u
#define __DEC_SW_OBJARR  8u
#define __DEC_SW_MODEL   16u

static u32 __dec_state = NOVA_DEC_ST_UNINIT;
static u32 __dec_sw;
static struct nova_dec_item __dec_items[NOVA_DEC_ITEM_N] = {
    { "数组解密", NOVA_DEC_ST_UNINIT, 0 },
    { "坐标解密（人物 / 物资）", NOVA_DEC_ST_UNINIT, 0 },
    { "模型解密", NOVA_DEC_ST_UNINIT, 0 },
};

/* "fix blink" (cfg 378): keep the last good coord for each actor slot so a
 * failed / absurd read holds the previous value instead of blinking out. */
static u8 __dec_coord_cache[__DEC_ACTOR_MAX][12];
static u8 __dec_coord_valid[__DEC_ACTOR_MAX];

static int __dec_rd(unsigned long addr, void *buf, int len)
{
    if (!addr || !buf || len <= 0)
        return 0;
    return __aux_rm(addr, buf, len) == len;
}

static int __dec_rd64(unsigned long addr, u64 *out)
{
    u8 b[8];
    int i;

    if (!__dec_rd(addr, b, 8))
        return 0;
    *out = 0;
    for (i = 7; i >= 0; i--)
        *out = (*out << 8) | b[i];
    return 1;
}

static int __dec_rd32(unsigned long addr, u32 *out)
{
    u8 b[4];

    if (!__dec_rd(addr, b, 4))
        return 0;
    *out = (u32)b[0] | ((u32)b[1] << 8) | ((u32)b[2] << 16) | ((u32)b[3] << 24);
    return 1;
}

static int __dec_ptr_ok(u64 v)
{
    return v >= __DEC_PTR_LO && v < __DEC_PTR_HI && !(v & 7ull);
}

/* key decrypt (cfg 411): when the GWorld slot does not hold a valid pointer
 * the game is using the key-encrypted form. Read the key slot right before
 * GWorld and try the usual restores (xor / subtract / 32-bit swap). */
static u64 __dec_key_restore(u64 raw)
{
    unsigned long base = READ_ONCE(__aux_off.module_base);
    u64 key = 0, v;

    if (!base)
        return 0;
    if (!__dec_rd64(base + __DEC_GWORLD_KEY_OFF, &key) || !key)
        return 0;
    v = raw ^ key;
    if (__dec_ptr_ok(v))
        return v;
    v = raw - key;
    if (__dec_ptr_ok(v))
        return v;
    v = (raw >> 32) | (raw << 32);
    if (__dec_ptr_ok(v))
        return v;
    return 0;
}

/* float32 sanity check by bit pattern (no fp ops): reject NaN / Inf / 0 and
 * anything far outside the map coordinate range. */
static int __dec_f32_ok(u32 b)
{
    u32 e = (b >> 23) & 0xffu;

    if (e == 0xffu)
        return 0;
    if (e == 0u && (b & 0x7fffffu) == 0u)
        return 0;
    if (e < 110u || e > 150u)
        return 0;
    return 1;
}

static int __dec_vec3_ok(const u8 *f)
{
    u32 x, y, z;

    x = (u32)f[0] | ((u32)f[1] << 8) | ((u32)f[2] << 16) | ((u32)f[3] << 24);
    y = (u32)f[4] | ((u32)f[5] << 8) | ((u32)f[6] << 16) | ((u32)f[7] << 24);
    z = (u32)f[8] | ((u32)f[9] << 8) | ((u32)f[10] << 16) | ((u32)f[11] << 24);
    return __dec_f32_ok(x) && __dec_f32_ok(y) && __dec_f32_ok(z);
}

/* array decrypt: GWorld -> PersistentLevel -> Actors TArray (Data/Num/Max) */
static int __dec_array(u64 *out_data, u32 *out_num, u32 keydec)
{
    unsigned long base = READ_ONCE(__aux_off.module_base);
    u64 gw = 0, pl = 0, data = 0;
    u32 num = 0, max = 0;

    if (!base)
        return 0;
    if (!__dec_rd64(base + __DEC_GWORLD_OFF, &gw))
        return 0;
    if (!__dec_ptr_ok(gw)) {
        if (!keydec)
            return 0;
        gw = __dec_key_restore(gw);
        if (!gw)
            return 0;
    }
    if (!__dec_rd64((unsigned long)gw + __DEC_PERSISTENT_LEVEL, &pl) ||
        !__dec_ptr_ok(pl))
        return 0;
    if (!__dec_rd64((unsigned long)pl + __DEC_LEVEL_ACTORS, &data) ||
        !__dec_ptr_ok(data))
        return 0;
    if (!__dec_rd32((unsigned long)pl + __DEC_LEVEL_ACTORS + 8, &num))
        return 0;
    if (!__dec_rd32((unsigned long)pl + __DEC_LEVEL_ACTORS + 12, &max))
        return 0;
    if (!num || num > max || max > 0x4000u)
        return 0;
    *out_data = data;
    *out_num = num;
    return 1;
}

/* coord decrypt: per-actor USceneComponent::RelativeLocation (12 bytes).
 * With flashfix on (cfg 378) a bad read falls back to the last good coord
 * of the same slot, so the esp box does not blink. */
static u32 __dec_coord(u64 data, u32 num, u32 flashfix)
{
    u32 i, ok = 0;

    for (i = 0; i < num && i < __DEC_ACTOR_MAX; i++) {
        u64 a = 0;
        u8 f[12];
        int good = 0;

        if (__dec_rd64((unsigned long)(data + (u64)i * 8ull), &a) &&
            __dec_ptr_ok(a) &&
            __dec_rd((unsigned long)a + __DEC_REL_LOC, f, 12)) {
            good = 1;
            if (flashfix && !__dec_vec3_ok(f))
                good = 0;
        }
        if (!good && flashfix && __dec_coord_valid[i]) {
            memcpy(f, __dec_coord_cache[i], 12);
            good = 1;
        }
        if (!good)
            continue;
        if (flashfix) {
            memcpy(__dec_coord_cache[i], f, 12);
            __dec_coord_valid[i] = 1;
        }
        ok++;
    }
    return ok;
}

/* model decrypt: per-actor APawn::MeshComponent pointer */
static u32 __dec_model(u64 data, u32 num)
{
    u32 i, ok = 0;

    for (i = 0; i < num && i < __DEC_ACTOR_MAX; i++) {
        u64 a = 0, mesh = 0;

        if (!__dec_rd64((unsigned long)(data + (u64)i * 8ull), &a))
            continue;
        if (!__dec_ptr_ok(a))
            continue;
        if (!__dec_rd64((unsigned long)a + __DEC_MESH_COMP, &mesh))
            continue;
        if (!__dec_ptr_ok(mesh))
            continue;
        ok++;
    }
    return ok;
}

static void __dec_items_set(u32 st)
{
    u32 i;

    for (i = 0; i < NOVA_DEC_ITEM_N; i++) {
        __dec_items[i].state = st;
        __dec_items[i].count = 0;
    }
}

void __dec_tick(void)
{
    u32 pid = READ_ONCE(__aux_pid);
    unsigned long base = READ_ONCE(__aux_off.module_base);
    u32 sw = 0;
    u64 data = 0;
    u32 num = 0;

    if (__cfg_get_val) {
        if (__cfg_get_val(__NC_DEC_FLASH))  sw |= __DEC_SW_FLASH;
        if (__cfg_get_val(__NC_DEC_COORD))  sw |= __DEC_SW_COORD;
        if (__cfg_get_val(__NC_DEC_KEY))    sw |= __DEC_SW_KEY;
        if (__cfg_get_val(__NC_DEC_OBJARR)) sw |= __DEC_SW_OBJARR;
        if (__cfg_get_val(__NC_DEC_MODEL))  sw |= __DEC_SW_MODEL;
    }
    __dec_sw = sw;

    if (!pid || !base) {
        __dec_state = NOVA_DEC_ST_WAIT_PID;
        __dec_items_set(NOVA_DEC_ST_WAIT_PID);
        return;
    }
    if (!__dec_array(&data, &num, (sw & __DEC_SW_KEY) != 0)) {
        __dec_state = NOVA_DEC_ST_WAIT_RD;
        __dec_items_set(NOVA_DEC_ST_WAIT_RD);
        return;
    }
    __dec_state = NOVA_DEC_ST_READY;

    /* array decrypt: driven by the object-array decrypt switch */
    if (sw & __DEC_SW_OBJARR) {
        __dec_items[NOVA_DEC_ITEM_ARRAY].state = NOVA_DEC_ST_READY;
        __dec_items[NOVA_DEC_ITEM_ARRAY].count = num;
    } else {
        __dec_items[NOVA_DEC_ITEM_ARRAY].state = NOVA_DEC_ST_UNINIT;
        __dec_items[NOVA_DEC_ITEM_ARRAY].count = 0;
    }
    /* coord decrypt: driven by the coord-filter switch; flash-fix (378)
     * stabilises the per-slot coord read. */
    if (sw & __DEC_SW_COORD) {
        __dec_items[NOVA_DEC_ITEM_COORD].state = NOVA_DEC_ST_READY;
        __dec_items[NOVA_DEC_ITEM_COORD].count =
            __dec_coord(data, num, (sw & __DEC_SW_FLASH) != 0);
    } else {
        __dec_items[NOVA_DEC_ITEM_COORD].state = NOVA_DEC_ST_UNINIT;
        __dec_items[NOVA_DEC_ITEM_COORD].count = 0;
    }
    /* model decrypt: driven by the model-decrypt switch */
    if (sw & __DEC_SW_MODEL) {
        __dec_items[NOVA_DEC_ITEM_MODEL].state = NOVA_DEC_ST_READY;
        __dec_items[NOVA_DEC_ITEM_MODEL].count = __dec_model(data, num);
    } else {
        __dec_items[NOVA_DEC_ITEM_MODEL].state = NOVA_DEC_ST_UNINIT;
        __dec_items[NOVA_DEC_ITEM_MODEL].count = 0;
    }
}

u32 __dec_state(void)
{
    return READ_ONCE(__dec_state);
}

const char *__dec_state_text(u32 st)
{
    switch (st) {
    case NOVA_DEC_ST_UNINIT:   return "未初始化";
    case NOVA_DEC_ST_WAIT_PID: return "等待目标 PID 与模块基址";
    case NOVA_DEC_ST_WAIT_RD:  return "等待有效内存读取回调";
    case NOVA_DEC_ST_READY:    return "就绪";
    default:                   return "未知";
    }
}

const struct nova_dec_item *__dec_item(u32 item)
{
    if (item >= NOVA_DEC_ITEM_N)
        return NULL;
    return &__dec_items[item];
}

const char *__dec_item_desc(u32 item)
{
    static const char *const desc[NOVA_DEC_ITEM_N] = {
        "尚未初始化", "尚未初始化", "尚未初始化"
    };
    if (item >= NOVA_DEC_ITEM_N)
        return "";
    if (__dec_items[item].state == NOVA_DEC_ST_READY && __dec_items[item].count)
        return "已解码";
    return desc[item];
}

u32 __dec_switches(void)
{
    return __dec_sw;
}
