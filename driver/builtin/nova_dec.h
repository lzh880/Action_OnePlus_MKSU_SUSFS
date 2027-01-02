/* SPDX-License-Identifier: GPL-2.0-only */
/* nova_dec - PUBG local decrypt (decode) engine, VV-style state machine.
 *
 * States mirror VV "local decrypt" status texts:
 *   UNINIT   -> "local decrypt not initialized"
 *   WAIT_PID -> "waiting target PID and module base"
 *   WAIT_RD  -> "waiting valid memory read callback"
 *   READY    -> "ready"
 *
 * Pure read only (access_process_vm flags=0 via __aux_rm). Never writes,
 * never hooks, never touches .text / GOT / PTE / HWBP.
 */
#ifndef NOVA_DEC_H
#define NOVA_DEC_H

#include <linux/types.h>

#define NOVA_DEC_ST_UNINIT   0u
#define NOVA_DEC_ST_WAIT_PID 1u
#define NOVA_DEC_ST_WAIT_RD  2u
#define NOVA_DEC_ST_READY    3u

/* decode items shown in the VV-style "decrypt status & description" list */
#define NOVA_DEC_ITEM_ARRAY  0   /* array decrypt (ULevel::Actors TArray) */
#define NOVA_DEC_ITEM_COORD  1   /* coord decrypt (player / loot) */
#define NOVA_DEC_ITEM_MODEL  2   /* model decrypt (MeshComponent) */
#define NOVA_DEC_ITEM_N      3

struct nova_dec_item {
    const char *name;
    u32 state;
    u32 count;
};

void __dec_tick(void);
u32 __dec_state(void);
const char *__dec_state_text(u32 st);
const char *__dec_item_desc(u32 item);
const struct nova_dec_item *__dec_item(u32 item);
u32 __dec_switches(void);

#endif /* NOVA_DEC_H */
