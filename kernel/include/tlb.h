// tlb.h —— 多核同步 TLB 失效（TLB Shootdown）内核接口声明
// 在撤销旧驱动页表映射后确保全部在线核刷新旧地址翻译，才允许继续设备复位。
#ifndef RECBLK_TLB_H
#define RECBLK_TLB_H

// 将当前正在运行的处理器核登记为在线核
void blk_tlb_online(void);
// S-mode 软件中断（SSIP）回调：清挂起位并执行 sfence.vma 确认当前代次
void blk_tlb_interrupt(void);
// 时钟中断兜底回调：应对旧版 RustSBI 首次投递后关闭 MSoft 的兼容约束
void blk_tlb_timer(void);
// 发起跨核同步 TLB 失效并等待全部在线核确认，超时返回 -1
int blk_tlb_shootdown(void);

#endif
