#ifndef RECBLK_VIRTIO_SPLIT_H
#define RECBLK_VIRTIO_SPLIT_H

#include "blockipc.h"
#include "virtio_modern.h"

struct vmm_queue {
  uint64 base;
  volatile struct vmm_desc *desc;
  volatile struct vmm_avail *avail;
  volatile struct vmm_used *used;
  volatile struct vmm_header *header;
  volatile uchar *result;
  uint64 desc_pa;
  uint64 used_pa;
  uint64 data_pa;
  uint16 seen;
};

static inline int
vmm_start(struct vmm_queue *q)
{
  uint64 mmio = q->base;
  if (vmm_read(mmio, VMM_MAGIC) != 0x74726976 ||
      vmm_read(mmio, VMM_VERSION) != 2 || vmm_read(mmio, VMM_DEVICE) != 2 ||
      vmm_read(mmio, VMM_STATUS) != 0)
    return -1;
  uint32 status = VMM_ACKNOWLEDGE;
  vmm_write(mmio, VMM_STATUS, status);
  status |= VMM_DRIVER;
  vmm_write(mmio, VMM_STATUS, status);
  vmm_write(mmio, VMM_DEV_SEL, 0);
  uint32 low = vmm_read(mmio, VMM_DEV_FEAT);
  vmm_write(mmio, VMM_DEV_SEL, 1);
  uint32 high = vmm_read(mmio, VMM_DEV_FEAT);
  if (!(low & VMM_F_FLUSH) || (low & VMM_F_RO) || !(high & VMM_F_VERSION1))
    return -1;
  // TODO(EXP1): Choose the required feature bits from low and high.
  // Refuse startup until both feature words have been negotiated.
  uint32 driver_low = 0;
  uint32 driver_high = 0;
  if (!driver_low || !driver_high)
    return -1;
  vmm_write(mmio, VMM_DRV_SEL, 0);
  vmm_write(mmio, VMM_DRV_FEAT, driver_low);
  vmm_write(mmio, VMM_DRV_SEL, 1);
  vmm_write(mmio, VMM_DRV_FEAT, driver_high);
  status |= VMM_FEATURES_OK;
  vmm_write(mmio, VMM_STATUS, status);
  if (!(vmm_read(mmio, VMM_STATUS) & VMM_FEATURES_OK))
    return -1;

  vmm_write(mmio, VMM_QUEUE_SEL, 0);
  if (vmm_read(mmio, VMM_QUEUE_READY) || vmm_read(mmio, VMM_QUEUE_MAX) < VMM_QUEUE_SIZE)
    return -1;
  if ((q->desc_pa | q->used_pa | q->data_pa) & 4095)
    return -1;
  q->avail->flags = 0;
  q->avail->idx = 0;
  q->seen = 0;
  vmm_write(mmio, VMM_QUEUE_NUM, VMM_QUEUE_SIZE);
  vmm_addr(mmio, VMM_DESC_LO, q->desc_pa);
  vmm_addr(mmio, VMM_AVAIL_LO, q->desc_pa + VMM_AVAIL_OFF);
  vmm_addr(mmio, VMM_USED_LO, q->used_pa);
  vmm_fence();
  vmm_write(mmio, VMM_QUEUE_READY, 1);
  vmm_write(mmio, VMM_STATUS, status | VMM_DRIVER_OK);
  return 0;
}

static inline void
vmm_submit(struct vmm_queue *q, uint op, uint64 lba, uint bytes)
{
  int flush = op == BLK_OP_FLUSH;
  q->header->type = flush ? VMM_T_FLUSH : op == BLK_OP_READ ? VMM_T_IN : VMM_T_OUT;
  q->header->reserved = 0;
  q->header->sector = flush ? 0 : lba;
  *q->result = 0xff;

  q->desc[0] = (struct vmm_desc){ q->desc_pa + VMM_HDR_OFF, sizeof(*q->header),
                                VMM_DESC_NEXT, flush ? 2 : 1 };
  if (!flush) {
    uint16 flags = VMM_DESC_NEXT;
    if (op == BLK_OP_READ)
      flags |= VMM_DESC_WRITE;
    q->desc[1] = (struct vmm_desc){ q->data_pa, bytes, flags, 2 };
  }
  q->desc[2] = (struct vmm_desc){ q->desc_pa + VMM_RESULT_OFF, 1, VMM_DESC_WRITE, 0 };

  uint16 next = q->avail->idx;
  q->avail->ring[next % VMM_QUEUE_SIZE] = 0;
  vmm_fence();
  q->avail->idx = next + 1;
  vmm_fence();
  vmm_write(q->base, VMM_NOTIFY, 0);
}

enum vmm_completion { VMM_PENDING, VMM_IO_OK, VMM_IO_ERROR, VMM_MALFORMED };

static inline int
vmm_poll(struct vmm_queue *q, uint op, uint bytes)
{
  uint16 produced = q->used->idx;
  if (produced == q->seen)
    return VMM_PENDING;
  vmm_fence();
  struct vmm_used_elem elem = q->used->ring[q->seen % VMM_QUEUE_SIZE];
  if (produced != (uint16)(q->seen + 1) || elem.id != 0)
    return VMM_MALFORMED;
  q->seen++;
  uchar result = *q->result;
  if (result == 1 || result == 2)
    return VMM_IO_ERROR;
  if (result != 0 || elem.len != (op == BLK_OP_READ ? bytes + 1 : 1))
    return VMM_MALFORMED;
  return VMM_IO_OK;
}

#endif
