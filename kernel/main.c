// Copyright (c) 2006-2019 Frans Kaashoek, Robert Morris, Russ Cox,
//                         Massachusetts Institute of Technology

#include "include/types.h"
#include "include/param.h"
#include "include/memlayout.h"
#include "include/riscv.h"
#include "include/sbi.h"
#include "include/console.h"
#include "include/printf.h"
#include "include/kalloc.h"
#include "include/timer.h"
#include "include/trap.h"
#include "include/proc.h"
#include "include/plic.h"
#include "include/vm.h"
#include "include/disk.h"
#include "include/buf.h"
#ifdef RECBLK
#include "include/blkdev.h"
#include "include/recfsipc.h"
#include "include/tlb.h"
#endif
#ifndef QEMU
#include "include/sdcard.h"
#include "include/fpioa.h"
#include "include/dmac.h"
#endif

static inline void inithartid(unsigned long hartid) {
  asm volatile("mv tp, %0" : : "r" (hartid & 0x1));
}

volatile static int started = 0;

void
main(unsigned long hartid, unsigned long dtb_pa)
{
  inithartid(hartid);
  
  if (hartid == 0) {
    consoleinit();
    printfinit();   // init a lock for printf 
    print_logo();
    #ifdef DEBUG
    printf("hart %d enter main()...\n", hartid);
    #endif
    kinit();         // physical page allocator
    kvminit();       // create kernel page table
    kvminithart();   // turn on paging
    timerinit();     // init a lock for timer
    trapinithart();  // install kernel trap vector, including interrupt handler
    procinit();
    plicinit();
    plicinithart();
    #ifndef QEMU
    fpioa_pin_init();
    dmac_init();
    #endif 
#ifdef RECBLK
    // 先初始化块设备代理与 RecFS 邮箱，再在挂载 FAT32 前从只读启动包拉起监护进程 drvinit
    blk_init();
    recfs_ipc_init();
#endif
    disk_init();
    binit();         // buffer cache
    fileinit();      // file table
    userinit();      // first regular user process (mounts FAT32)
#ifdef RECBLK
    if (proc_boot_spawn(BOOT_DRVINIT, 0, CAP_BOOT_BUNDLE | CAP_DRV_MGR, 0, 0) < 0)
      panic("drvinit boot");
#endif
    printf("hart 0 init done\n");
    
    // The bundled RustSBI parks the secondary hart until a startup IPI.
    for(int i = 1; i < NCPU; i++) {
      unsigned long mask = 1 << i;
      sbi_send_ipi(&mask);
    }
    __sync_synchronize();
    started = 1;
  }
  else
  {
    // hart 1
    while (started == 0)
      ;
    __sync_synchronize();
    #ifdef DEBUG
    printf("hart %d enter main()...\n", hartid);
    #endif
    kvminithart();
    trapinithart();
    plicinithart();  // ask PLIC for device interrupts
    printf("hart %d init done\n", (int)hartid);
  }
#ifdef RECBLK
  // 当前核登记进入在线核位图，开始参与多核同步 TLB Shootdown
  blk_tlb_online();
#endif
  scheduler();
}
