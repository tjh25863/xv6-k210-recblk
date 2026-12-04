// Timer Interrupt handler


#include "include/types.h"
#include "include/param.h"
#include "include/riscv.h"
#include "include/sbi.h"
#include "include/spinlock.h"
#include "include/timer.h"
#include "include/printf.h"
#include "include/proc.h"
#ifdef RECBLK
#include "include/blkdev.h"
#include "include/tlb.h"
#endif

struct spinlock tickslock;
uint ticks;

void timerinit() {
    initlock(&tickslock, "time");
    #ifdef DEBUG
    printf("timerinit\n");
    #endif
}

void
set_next_timeout() {
    // There is a very strange bug,
    // if comment the `printf` line below
    // the timer will not work.

    // this bug seems to disappear automatically
    // printf("");
    sbi_set_timer(r_time() + INTERVAL);
}

// 时钟中断处理：各核先执行 TLB 同步兜底确认；仅由 0 号核推进全局 ticks 并驱动块设备超时检测
void timer_tick() {
#ifdef RECBLK
    blk_tlb_timer();
#endif
    if (cpuid() == 0) {
        acquire(&tickslock);
        ticks++;
        wakeup(&ticks);
        release(&tickslock);
#ifdef RECBLK
        blk_tick();
#endif
    }
    set_next_timeout();
}
