#ifndef RECBLK_TLB_H
#define RECBLK_TLB_H

void blk_tlb_online(void);
void blk_tlb_interrupt(void);
void blk_tlb_timer(void);
int blk_tlb_shootdown(void);

#endif
