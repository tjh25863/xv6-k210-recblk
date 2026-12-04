// disk.c —— 块设备抽象适配层
// 按编译模式（RECBLK 用户态可恢复驱动 / RECBLK_MODERN 内核现代对照驱动 /
// QEMU 原版传统驱动 / K210 SD 卡）统一路由读写、刷盘与中断处理，并向上返回错误码。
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

// 初始化当前编译目标对应的底层块设备驱动（RECBLK 模式下由用户态 virtblkd 接管）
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

// 读取单个 512B 扇区至缓冲块 b->data，返回 BLK_RES_OK 或负值错误码供 bcache 传播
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

// 将缓冲块 b->data 写入单个 512B 扇区，返回 BLK_RES_OK 或负值错误码（含 BLK_RES_UNKNOWN）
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

// 向主磁盘发出显式 FLUSH 刷盘屏障，确保宿主机块后端持久化已提交写入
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

// 底层磁盘外设中断入口（RECBLK 模式下由 trap.c 直接分发给 blk_irq）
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
