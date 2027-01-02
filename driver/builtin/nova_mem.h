/* SPDX-License-Identifier: GPL-2.0 */
#ifndef NOVA_MEM_H
#define NOVA_MEM_H

#include <linux/types.h>

int  __aux_rm(unsigned long addr, void *buf, int len);
u64  __aux_rd64(unsigned long addr);
u32  __aux_rd32(unsigned long addr);
u32  __aux_rdf(unsigned long addr);
int  __aux_w2s(const u32 *m, const u32 pb[3], s32 sw, s32 sh, void *sx, void *sy);
int  __aux_trk_try(unsigned long module_base, u32 so_crc, int game_id, int firing);

#endif /* NOVA_MEM_H */
