#ifndef RECBLK_BLKDEV_H
#define RECBLK_BLKDEV_H

#include "blockipc.h"

struct proc;

void blk_init(void);
int blk_wait_ready(int dev);
int blk_io(int dev, uint op, uint64 lba, uint nsectors, void *buf);
void blk_irq(int dev);
void blk_tick(void);
void blk_proc_exit(struct proc *p);
int blk_console_control(int c);

uint64 sys_drv_spawn(void);
uint64 sys_drv_wait_evt(void);
uint64 sys_drv_recover(void);
uint64 sys_drv_ready(void);
uint64 sys_drv_recv(void);
uint64 sys_drv_wait_irq(void);
uint64 sys_drv_complete(void);
uint64 sys_blk_stat(void);
uint64 sys_blk_raw_io(void);
uint64 sys_blk_fault(void);

#endif
