#ifndef RECBLK_VIRTIO_MODERN_H
#define RECBLK_VIRTIO_MODERN_H

#include "types.h"

#define VMM_MAGIC       0x000
#define VMM_VERSION     0x004
#define VMM_DEVICE      0x008
#define VMM_DEV_FEAT    0x010
#define VMM_DEV_SEL     0x014
#define VMM_DRV_FEAT    0x020
#define VMM_DRV_SEL     0x024
#define VMM_QUEUE_SEL   0x030
#define VMM_QUEUE_MAX   0x034
#define VMM_QUEUE_NUM   0x038
#define VMM_QUEUE_READY 0x044
#define VMM_NOTIFY      0x050
#define VMM_IRQ_STATUS  0x060
#define VMM_IRQ_ACK     0x064
#define VMM_STATUS      0x070
#define VMM_DESC_LO     0x080
#define VMM_DESC_HI     0x084
#define VMM_AVAIL_LO    0x090
#define VMM_AVAIL_HI    0x094
#define VMM_USED_LO     0x0a0
#define VMM_USED_HI     0x0a4
#define VMM_GENERATION  0x0fc
#define VMM_CAPACITY_LO 0x100
#define VMM_CAPACITY_HI 0x104

#define VMM_ACKNOWLEDGE 1
#define VMM_DRIVER      2
#define VMM_DRIVER_OK   4
#define VMM_FEATURES_OK 8
#define VMM_NEEDS_RESET 64
#define VMM_FAILED      128

#define VMM_F_FLUSH    (1U << 9)
#define VMM_F_RO       (1U << 5)
#define VMM_F_VERSION1 1U  // upper feature word

#define VMM_QUEUE_SIZE 8
#define VMM_AVAIL_OFF  128
#define VMM_HDR_OFF    256
#define VMM_RESULT_OFF 272

#define VMM_T_IN    0
#define VMM_T_OUT   1
#define VMM_T_FLUSH 4

#define VMM_DESC_NEXT  1
#define VMM_DESC_WRITE 2

// Entries use independent physical addresses in modern MMIO mode.
#define VMM_USER_BASE 0x3dff000000UL
#define VMM_USER_DESC (VMM_USER_BASE + 0x1000)
#define VMM_USER_USED (VMM_USER_BASE + 0x2000)
#define VMM_USER_DATA (VMM_USER_BASE + 0x3000)

struct vmm_desc {
  uint64 addr;
  uint32 len;
  uint16 flags;
  uint16 next;
};

struct vmm_avail {
  uint16 flags;
  uint16 idx;
  uint16 ring[VMM_QUEUE_SIZE];
};

struct vmm_used_elem {
  uint32 id;
  uint32 len;
};

struct vmm_used {
  uint16 flags;
  uint16 idx;
  struct vmm_used_elem ring[VMM_QUEUE_SIZE];
};

struct vmm_header {
  uint32 type;
  uint32 reserved;
  uint64 sector;
};

static inline void
vmm_fence(void)
{
  asm volatile("fence iorw, iorw" ::: "memory");
}

static inline uint32
vmm_read(uint64 base, uint offset)
{
  return *(volatile uint32 *)(base + offset);
}

static inline void
vmm_write(uint64 base, uint offset, uint32 value)
{
  *(volatile uint32 *)(base + offset) = value;
}

static inline void
vmm_addr(uint64 base, uint offset, uint64 addr)
{
  vmm_write(base, offset, (uint32)addr);
  vmm_write(base, offset + 4, addr >> 32);
}

static inline uint64
vmm_capacity(uint64 base)
{
  for (int tries = 0; tries < 8; tries++) {
    uint32 before = vmm_read(base, VMM_GENERATION);
    uint64 low = vmm_read(base, VMM_CAPACITY_LO);
    uint64 high = vmm_read(base, VMM_CAPACITY_HI);
    if (before == vmm_read(base, VMM_GENERATION))
      return low | (high << 32);
  }
  return 0;
}

#endif
