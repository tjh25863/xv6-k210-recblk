// Kernel-resident VirtIO-MMIO control with the same split queue as virtblkd.
#include "include/types.h"
#include "include/memlayout.h"
#include "include/printf.h"
#include "include/proc.h"
#include "include/string.h"
#include "include/virtio_split.h"

#define MMIO VIRTIO0_V
#define RESET_TICKS 1000000

static _Alignas(PGSIZE) uint8 desc_page[PGSIZE];
static _Alignas(PGSIZE) uint8 used_page[PGSIZE];
static _Alignas(PGSIZE) uint8 data_page[PGSIZE];

static struct vmm_queue queue = {
  .base = MMIO,
  .desc = (void *)desc_page,
  .avail = (void *)(desc_page + VMM_AVAIL_OFF),
  .used = (void *)used_page,
  .header = (void *)(desc_page + VMM_HDR_OFF),
  .result = desc_page + VMM_RESULT_OFF,
  .desc_pa = (uint64)desc_page,
  .used_pa = (uint64)used_page,
  .data_pa = (uint64)data_page,
};

static struct {
  struct spinlock lock;
  uint64 capacity;
  uint request_op;
  uint bytes;
  int ready;
  int busy;
  int pending;
  int result;
} disk;

static int
setup(void)
{
  if (vmm_read(MMIO, VMM_MAGIC) != 0x74726976 ||
      vmm_read(MMIO, VMM_VERSION) != 2 || vmm_read(MMIO, VMM_DEVICE) != 2)
    return -1;

  vmm_write(MMIO, VMM_STATUS, 0);
  vmm_fence();
  uint64 reset_start = r_time();
  while (vmm_read(MMIO, VMM_STATUS) != 0) {
    if (r_time() - reset_start >= RESET_TICKS)
      return -1;
  }

  if (vmm_start(&queue) < 0)
    return -1;
  disk.capacity = vmm_capacity(MMIO);
  return disk.capacity && !(vmm_read(MMIO, VMM_STATUS) & VMM_NEEDS_RESET) ? 0 : -1;
}

void
virtio_modern_init(void)
{
  initlock(&disk.lock, "virtio-modern");
  disk.ready = setup() == 0;
  if (!disk.ready)
    printf("virtio-modern: device setup failed\n");
}

int
virtio_modern_io(uint op, uint64 lba, uint sectors, void *buf)
{
  if (op == BLK_OP_FLUSH) {
    if (lba || sectors)
      return BLK_RES_DENIED;
  } else if ((op != BLK_OP_READ && op != BLK_OP_WRITE) || !buf || !sectors ||
             sectors > BLK_MAX_SECTORS) {
    return BLK_RES_DENIED;
  }

  acquire(&disk.lock);
  while (disk.busy && disk.ready)
    sleep(&disk.busy, &disk.lock);
  if (!disk.ready) {
    release(&disk.lock);
    return BLK_RES_UNAVAIL;
  }
  if (op != BLK_OP_FLUSH && (lba >= disk.capacity || sectors > disk.capacity - lba)) {
    release(&disk.lock);
    return BLK_RES_DENIED;
  }

  disk.busy = 1;
  uint bytes = sectors * BLK_SECTOR_SIZE;
  if (op == BLK_OP_WRITE)
    memmove(data_page, buf, bytes);
  disk.pending = 1;
  disk.request_op = op;
  disk.bytes = bytes;
  vmm_submit(&queue, op, lba, bytes);
  while (disk.pending)
    sleep(&disk.pending, &disk.lock);

  int result = disk.result;
  if (result == BLK_RES_OK && op == BLK_OP_READ)
    memmove(buf, data_page, bytes);
  disk.busy = 0;
  wakeup(&disk.busy);
  release(&disk.lock);
  return result;
}

void
virtio_modern_irq(void)
{
  acquire(&disk.lock);
  uint32 irq = vmm_read(MMIO, VMM_IRQ_STATUS);
  vmm_write(MMIO, VMM_IRQ_ACK, irq & 3);
  vmm_fence();

  if (disk.pending) {
    int completion = vmm_poll(&queue, disk.request_op, disk.bytes);
    if (completion == VMM_PENDING) {
      release(&disk.lock);
      return;
    }
    if (completion == VMM_MALFORMED) {
      // DMA ownership may be uncertain. Retain the reserved pages for this boot.
      disk.ready = 0;
    }
    if (completion == VMM_IO_OK)
      disk.result = BLK_RES_OK;
    else
      disk.result = disk.request_op == BLK_OP_READ ? BLK_RES_DENIED : BLK_RES_UNKNOWN;
    disk.pending = 0;
    wakeup(&disk.pending);
  }
  release(&disk.lock);
}
