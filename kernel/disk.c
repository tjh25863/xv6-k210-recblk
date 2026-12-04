#include "include/types.h"
#include "include/buf.h"
#include "include/disk.h"
#include "include/blockipc.h"

#ifdef RECBLK
#include "include/blkdev.h"
#elif defined(RECBLK_MODERN)
void virtio_modern_init(void);
void virtio_modern_irq(void);
int virtio_modern_io(uint op, uint64 lba, uint nr, void *buf);
#elif defined(QEMU)
#include "include/virtio.h"
#else
#include "include/sdcard.h"
#include "include/dmac.h"
#endif

void
disk_init(void)
{
#ifdef RECBLK_MODERN
  virtio_modern_init();
#elif defined(QEMU) && !defined(RECBLK)
  virtio_disk_init();
#elif !defined(QEMU)
  sdcard_init();
#endif
}

int
disk_read(struct buf *b)
{
#ifdef RECBLK
  return blk_io(0, BLK_OP_READ, b->sectorno, 1, b->data);
#elif defined(RECBLK_MODERN)
  return virtio_modern_io(BLK_OP_READ, b->sectorno, 1, b->data);
#elif defined(QEMU)
  virtio_disk_rw(b, 0);
#else
  sdcard_read_sector(b->data, b->sectorno);
#endif
  return BLK_RES_OK;
}

int
disk_write(struct buf *b)
{
#ifdef RECBLK
  return blk_io(0, BLK_OP_WRITE, b->sectorno, 1, b->data);
#elif defined(RECBLK_MODERN)
  return virtio_modern_io(BLK_OP_WRITE, b->sectorno, 1, b->data);
#elif defined(QEMU)
  virtio_disk_rw(b, 1);
#else
  sdcard_write_sector(b->data, b->sectorno);
#endif
  return BLK_RES_OK;
}

int
disk_flush(void)
{
#ifdef RECBLK
  return blk_io(0, BLK_OP_FLUSH, 0, 0, 0);
#elif defined(RECBLK_MODERN)
  return virtio_modern_io(BLK_OP_FLUSH, 0, 0, 0);
#else
  return BLK_RES_DENIED;
#endif
}

void
disk_intr(void)
{
#ifdef RECBLK_MODERN
  virtio_modern_irq();
#elif defined(QEMU) && !defined(RECBLK)
  virtio_disk_intr();
#elif !defined(QEMU)
  dmac_intr(DMAC_CHANNEL0);
#endif
}
