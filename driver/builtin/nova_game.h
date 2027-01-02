/* SPDX-License-Identifier: GPL-2.0 */
#ifndef NOVA_GAME_H
#define NOVA_GAME_H

enum {
    __NA_GAME_NONE = 0,
    __NA_GAME_PUBG = 1,     /*       UE4          com.tencent.tmgp.pubgmhd */
    __NA_GAME_HOK  = 2,     /*       Unity/IL2CPP com.tencent.tmgp.sgame   */
    __NA_GAME_DFM  = 3,     /*        UE5          com.tencent.tmgp.dfm     */
    __NA_GAME_VCT  = 4,     /*       UE4          com.tencent.tmgp.codev   */
};
/* bit mask for per-game menu gating in nova_draw (BIT(id-1)). */
#define __NA_GAME_Mask(id)  (1u << ((id) - 1))
#define __NA_GAME_M_ALL     0x0Fu

extern int __aux_curgame;
int __aux_game_id(void);
void __aux_detect_game(int pid);

#endif /* NOVA_GAME_H */
