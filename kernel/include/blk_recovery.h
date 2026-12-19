#ifndef RECBLK_RECOVERY_H
#define RECBLK_RECOVERY_H

#include "blockipc.h"
#ifndef RECBLK_HOST_TEST
#include "string.h"
#endif

#define MAX_ATTEMPTS 3

// 探测读和普通请求使用相同的回执格式。调用者另行检查 owner、锁和 taken。
static inline int
valid_completion(const struct blk_cpl_msg *msg, const struct blk_req_msg *expected)
{
  if (msg->dev_id != expected->dev_id || msg->epoch != expected->epoch ||
      msg->request_id != expected->request_id || msg->attempt != expected->attempt)
    return 0;
  if (msg->status == BLK_RES_OK)
    return msg->completed_bytes == expected->nr_sectors * BLK_SECTOR_SIZE;
  if (msg->completed_bytes != 0)
    return 0;
  return expected->op == BLK_OP_READ ? msg->status == BLK_RES_DENIED
                                     : msg->status == BLK_RES_UNKNOWN;
}

// 调用者串行分配 generation。只向在线远核发布，返回本轮待确认位图。
static inline unsigned long
tlb_publish(unsigned long online, int self, uint64 generation, uint64 *requests, int ncpu)
{
  unsigned long peers = online & ~(1UL << self);
  for (int h = 0; h < ncpu; ++h)
    if (peers & (1UL << h))
      __atomic_store_n(&requests[h], generation, __ATOMIC_RELEASE);
  return peers;
}

// 只消费同一代次的确认。超时、IPI 自处理和 sfence.vma 由 tlb.c 负责。
static inline unsigned long
tlb_pending(unsigned long pending, uint64 generation, const uint64 *acks, int ncpu)
{
  for (int h = 0; h < ncpu; ++h)
    if ((pending & (1UL << h)) &&
        __atomic_load_n(&acks[h], __ATOMIC_ACQUIRE) == generation)
      pending &= ~(1UL << h);
  return pending;
}

// 在设备锁内为队首准备一次发送。失败时保持请求和 DMA 原状，禁止把旧代数据交给新驱动。
static inline int
blk_dispatch(uint state, uint32 epoch, struct blk_req_msg *req, void *dma, const void *saved)
{
  if (state == DEV_READY) {
    if (req->attempt != 0)
      return -1;
  } else if (state == DEV_REPLAYING) {
    if (!req->attempt || req->attempt >= MAX_ATTEMPTS || req->epoch >= epoch)
      return -1;
  } else {
    return -1;
  }

  if (req->op == BLK_OP_FLUSH) {
    if (req->nr_sectors)
      return -1;
  } else {
    if ((req->op != BLK_OP_READ && req->op != BLK_OP_WRITE) ||
        !req->nr_sectors || req->nr_sectors > BLK_MAX_SECTORS)
      return -1;
    if (req->op == BLK_OP_WRITE) {
      if (!saved || !dma)
        return -1;
      memmove(dma, saved, req->nr_sectors * BLK_SECTOR_SIZE);
    }
  }
  req->epoch = epoch;
  req->attempt++;
  return 0;
}

#endif
