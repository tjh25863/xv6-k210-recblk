#include "include/types.h"
#include "include/param.h"
#include "include/riscv.h"
#include "include/intr.h"
#include "include/proc.h"
#include "include/printf.h"
#include "include/tlb.h"

static unsigned long online_harts;
static uint64 requested[NCPU];
static uint64 acknowledged[NCPU];
static uint64 acknowledged_by_ipi[NCPU];
static uint64 sequence;
static uint sending;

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

void
blk_tlb_online(void)
{
  push_off();
  __atomic_fetch_or(&online_harts, 1UL << cpuid(), __ATOMIC_RELEASE);
  pop_off();
}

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

void
blk_tlb_interrupt(void)
{
  // Clear SSIP first so that an IPI issued during this handler stays pending.
  asm volatile("csrc sip, %0" : : "r"(2UL) : "memory");
  acknowledge(1);
}

void
blk_tlb_timer(void)
{
  // The supplied RustSBI disables machine software interrupts after the
  // first delivery. The timer trap can acknowledge the same fenced generation.
  acknowledge(0);
}

int
blk_tlb_shootdown(void)
{
  const uint64 deadline = r_time() + 20 * INTERVAL;
  push_off();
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

  int self = cpuid();
  unsigned long peers = __atomic_load_n(&online_harts, __ATOMIC_ACQUIRE) & ~(1UL << self);
  uint64 generation = ++sequence;
  for (int h = 0; h < NCPU; ++h)
    if (peers & (1UL << h))
      __atomic_store_n(&requested[h], generation, __ATOMIC_RELEASE);

  sfence_vma();
  unsigned long pending = peers;
  int sent = peers ? send_ipi(peers) == 0 : 0;
  int error = 0;
  while (pending) {
    if (r_sip() & 2)
      blk_tlb_interrupt();
    // TODO(EXP2): Retire each peer's pending bit after that peer has
    // acknowledged this generation. Until implemented, let the existing
    // timeout keep the old DMA pages quarantined.
    if (pending && r_time() >= deadline) {
      error = 1;
      break;
    }
  }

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
