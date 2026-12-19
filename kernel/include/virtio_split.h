// virtio_split.h —— VirtIO 1.3 现代模式 Split Virtqueue 公共操作内联库
// 实现特性协商、队列激活、单请求提交与完成轮询，由内核与用户态驱动共用。
#ifndef RECBLK_VIRTIO_SPLIT_H
#define RECBLK_VIRTIO_SPLIT_H

#include "blockipc.h"
#include "virtio_modern.h"

// 单个现代 VirtIO-MMIO 块设备的队列上下文（记录虚拟映射指针与物理 DMA 地址）
struct vmm_queue {
  uint64 base;                         // MMIO 寄存器基址（内核或用户态虚拟地址）
  volatile struct vmm_desc *desc;      // 描述符表虚拟地址
  volatile struct vmm_avail *avail;    // Available 环虚拟地址
  volatile struct vmm_used *used;      // Used 环虚拟地址
  volatile struct vmm_header *header;  // 块请求头缓冲区虚拟地址
  volatile uchar *result;              // 1 字节设备执行状态字虚拟地址
  uint64 desc_pa;                      // 描述符/avail/请求头所在页物理地址
  uint64 used_pa;                      // Used 环所在页物理地址
  uint64 data_pa;                      // 4KB 数据缓冲区物理地址
  uint16 seen;                         // 驱动已消费的 used->idx 游标
};

// 执行 VirtIO 1.3 现代块设备初始化与特性协商，并配置激活 0 号分离式队列
// 前提：设备必须已由内核完成复位（VMM_STATUS == 0）。成功返回 0，失败返回 -1。
static inline int
vmm_start(struct vmm_queue *q)
{
  // TODO(EXP1-L1) 验证设备身份与复位态，协商必要特性，配置队列 0。全部成功后才置 DRIVER_OK。
  return -1;
}

// 构造描述符链并向设备提交一笔深度为 1 的块请求（READ / WRITE / FLUSH）
// 链结构：desc[0](请求头) -> [desc[1](数据页, 非FLUSH)] -> desc[2](1B状态字节)
static inline void
vmm_submit(struct vmm_queue *q, uint op, uint64 lba, uint bytes)
{
  // TODO(EXP1-L2) 构造读、写或刷盘描述符链，设置状态哨兵，按屏障顺序发布并通知设备。
  return;
}

// Used 环轮询解析结果
enum vmm_completion { VMM_PENDING, VMM_IO_OK, VMM_IO_ERROR, VMM_MALFORMED };

// 检查并校验深度为 1 的请求完成项：严格核对 idx 步进、链头 ID、状态字节与写入长度
static inline int
vmm_poll(struct vmm_queue *q, uint op, uint bytes)
{
  // TODO(EXP1-L3) 区分未完成、成功、设备错误和畸形项。处理 16 位回绕与重复轮询。
  return VMM_MALFORMED;
}

#endif
