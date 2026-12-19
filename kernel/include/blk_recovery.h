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
  // TODO(EXP2-L1) 核对四个身份字段以及结果码、字节数。探测读的 request_id 可以为零。
  return 0;
}

// 调用者串行分配 generation。只向在线远核发布，返回本轮待确认位图。
static inline unsigned long
tlb_publish(unsigned long online, int self, uint64 generation, uint64 *requests, int ncpu)
{
  // TODO(EXP2-L2) 向每个在线远核原子发布本轮代次，返回待确认掩码。占位逻辑仅等待，不发请求。
  return online & ~(1UL << self);
}

// 只消费同一代次的确认。超时、IPI 自处理和 sfence.vma 由 tlb.c 负责。
static inline unsigned long
tlb_pending(unsigned long pending, uint64 generation, const uint64 *acks, int ncpu)
{
  // TODO(EXP2-L2) 以 acquire 读取仍待确认的核。只移除本轮已确认位，禁止用超时伪造成功。
  return pending;
}

// 在设备锁内为队首准备一次发送。失败时保持请求和 DMA 原状，禁止把旧代数据交给新驱动。
static inline int
blk_dispatch(uint state, uint32 epoch, struct blk_req_msg *req, void *dma, const void *saved)
{
  // TODO(EXP2-L3) 检查设备状态、尝试预算与请求范围。恢复写副本，绑定新代次并递增尝试号。
  return -1;
}

#endif
