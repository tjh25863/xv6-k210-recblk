// tlb.c —— 多核同步 TLB 失效（TLB Shootdown）实现
// 负责在旧驱动页表映射撤销后，经由 SBI IPI 与定时器双确认通道，
// 保证全部在线处理器核执行 sfence.vma 后再进入设备复位与页回收。
#include "include/types.h"
#include "include/param.h"
#include "include/riscv.h"
#include "include/intr.h"
#include "include/proc.h"
#include "include/printf.h"
#include "include/tlb.h"

static unsigned long online_harts;       // 已上线可参与 TLB 同步的核位图
static uint64 requested[NCPU];           // 要求各核刷新的目标同步代次
static uint64 acknowledged[NCPU];        // 各核已执行 sfence.vma 并确认的代次
static uint64 acknowledged_by_ipi[NCPU]; // 记录经由 IPI 路径确认的代次（用于日志区分 IPI/timer）
static uint64 sequence;                  // 全局单调递增的 TLB 同步代次号
static uint sending;                     // 串行化跨核 shootdown 发起方的原子互斥标志

// 调用 SBI v0.2 sPI 扩展（EID=0x735049, FID=0）向掩码指定核发送核间软件中断
static long
send_ipi(unsigned long mask)
{
  // SBI v0.2 sends a mask by value, so the firmware never needs a pointer
  // into the caller's per-process virtual kernel stack.
  register unsigned long a0 asm("a0") = mask;
  register unsigned long a1 asm("a1") = 0;
  register unsigned long a6 asm("a6") = 0;
  register unsigned long a7 asm("a7") = 0x735049;
  asm volatile("ecall" : "+r"(a0), "+r"(a1) : "r"(a6), "r"(a7) : "memory");
  return (long)a0;
}

// 启动阶段各核完成初始化后登记自身进入 online_harts 位图
void
blk_tlb_online(void)
{
  push_off();
  __atomic_fetch_or(&online_harts, 1UL << cpuid(), __ATOMIC_RELEASE);
  pop_off();
}

// 检查本核是否有未确认的同步代次；若有则执行 sfence.vma 并回写确认代次
static void
acknowledge(int by_ipi)
{
  int hart = cpuid();
  uint64 generation = __atomic_load_n(&requested[hart], __ATOMIC_ACQUIRE);
  if (generation == __atomic_load_n(&acknowledged[hart], __ATOMIC_RELAXED))
    return;
  sfence_vma();
  if (by_ipi)
    __atomic_store_n(&acknowledged_by_ipi[hart], generation, __ATOMIC_RELAXED);
  __atomic_store_n(&acknowledged[hart], generation, __ATOMIC_RELEASE);
}

// S-mode 软件中断入口：先清 SSIP 再确认，避免遗漏处理期间新到达的 IPI
void
blk_tlb_interrupt(void)
{
  // Clear SSIP first so that an IPI issued during this handler stays pending.
  asm volatile("csrc sip, %0" : : "r"(2UL) : "memory");
  acknowledge(1);
}

// 时钟中断兜底确认入口：弥补旧版 RustSBI 首次投递后关闭 MSoft 导致的后续 IPI 缺失
void
blk_tlb_timer(void)
{
  // The supplied RustSBI disables machine software interrupts after the
  // first delivery. The timer trap can acknowledge the same fenced generation.
  acknowledge(0);
}

// 发起全核同步 TLB 失效并阻塞自旋等待所有在线远核确认（带 20 tick 超时预算）
// 成功返回 0 并打印 GUEST_TLB_ACK 审计日志；超时返回 -1 交由上层降级隔离。
int
blk_tlb_shootdown(void)
{
  const uint64 deadline = r_time() + 20 * INTERVAL;
  push_off();
  // 争抢发送权期间持续响应发往本核的 IPI/同步请求，防止双核互发死锁
  while (__atomic_exchange_n(&sending, 1, __ATOMIC_ACQUIRE)) {
    if (r_sip() & 2)
      blk_tlb_interrupt();
    else
      acknowledge(0);
    if (r_time() >= deadline) {
      pop_off();
      return -1;
    }
  }

  // 读取除本核外的在线远核掩码，分配新代次并发布到目标核的 requested 槽位
  int self = cpuid();
  unsigned long peers = __atomic_load_n(&online_harts, __ATOMIC_ACQUIRE) & ~(1UL << self);
  uint64 generation = ++sequence;
  for (int h = 0; h < NCPU; ++h)
    if (peers & (1UL << h))
      __atomic_store_n(&requested[h], generation, __ATOMIC_RELEASE);

  // 先刷新本核 TLB，再向远核广播 IPI 并轮询等待所有远核确认
  sfence_vma();
  unsigned long pending = peers;
  int sent = peers ? send_ipi(peers) == 0 : 0;
  int error = 0;
  while (pending) {
    if (r_sip() & 2)
      blk_tlb_interrupt();
    for (int h = 0; h < NCPU; ++h)
      if ((pending & (1UL << h)) &&
          __atomic_load_n(&acknowledged[h], __ATOMIC_ACQUIRE) == generation)
        pending &= ~(1UL << h);
    if (pending && r_time() >= deadline) {
      error = 1;
      break;
    }
  }

  // 分别汇总经由 IPI 路径与定时器兜底路径确认的远核位图
  unsigned long ipi_peers = 0;
  for (int h = 0; h < NCPU; ++h)
    if ((peers & (1UL << h)) &&
        __atomic_load_n(&acknowledged_by_ipi[h], __ATOMIC_RELAXED) == generation)
      ipi_peers |= 1UL << h;
  __atomic_store_n(&sending, 0, __ATOMIC_RELEASE);
  pop_off();
  if (!error)
    printf("GUEST_TLB_ACK hart=%d mask=%d ipi=%d timer=%d sent=%d\n", self,
           (int)(peers | (1UL << self)), (int)ipi_peers, (int)(peers & ~ipi_peers), sent);
  return error ? -1 : 0;
}
