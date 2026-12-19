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
  uint64 mmio = q->base;
  // 校验魔数、现代版本号（2）、块设备类型（2）及初始复位态
  if (vmm_read(mmio, VMM_MAGIC) != 0x74726976 ||
      vmm_read(mmio, VMM_VERSION) != 2 || vmm_read(mmio, VMM_DEVICE) != 2 ||
      vmm_read(mmio, VMM_STATUS) != 0)
    return -1;
  uint32 status = VMM_ACKNOWLEDGE;
  vmm_write(mmio, VMM_STATUS, status);
  status |= VMM_DRIVER;
  vmm_write(mmio, VMM_STATUS, status);
  // 读取低/高 32 位设备特性：必须支持 FLUSH 与 VERSION_1，且不能为只读盘
  vmm_write(mmio, VMM_DEV_SEL, 0);
  uint32 low = vmm_read(mmio, VMM_DEV_FEAT);
  vmm_write(mmio, VMM_DEV_SEL, 1);
  uint32 high = vmm_read(mmio, VMM_DEV_FEAT);
  if (!(low & VMM_F_FLUSH) || (low & VMM_F_RO) || !(high & VMM_F_VERSION1))
    return -1;
  // 回写驱动确认的特性子集并设置 FEATURES_OK，按规范读回核验设备接受协商
  vmm_write(mmio, VMM_DRV_SEL, 0);
  vmm_write(mmio, VMM_DRV_FEAT, VMM_F_FLUSH);
  vmm_write(mmio, VMM_DRV_SEL, 1);
  vmm_write(mmio, VMM_DRV_FEAT, VMM_F_VERSION1);
  status |= VMM_FEATURES_OK;
  vmm_write(mmio, VMM_STATUS, status);
  if (!(vmm_read(mmio, VMM_STATUS) & VMM_FEATURES_OK))
    return -1;

  // 配置 0 号队列：要求物理页严格 4KB 对齐，写入独立 desc/avail/used 物理基址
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
  // 激活队列并置 DRIVER_OK，此后设备开始响应门铃通知
  vmm_write(mmio, VMM_QUEUE_READY, 1);
  vmm_write(mmio, VMM_STATUS, status | VMM_DRIVER_OK);
  return 0;
}

// 构造描述符链并向设备提交一笔深度为 1 的块请求（READ / WRITE / FLUSH）
// 链结构：desc[0](请求头) -> [desc[1](数据页, 非FLUSH)] -> desc[2](1B状态字节)
static inline void
vmm_submit(struct vmm_queue *q, uint op, uint64 lba, uint bytes)
{
  int flush = op == BLK_OP_FLUSH;
  q->header->type = flush ? VMM_T_FLUSH : op == BLK_OP_READ ? VMM_T_IN : VMM_T_OUT;
  q->header->reserved = 0;
  q->header->sector = flush ? 0 : lba;
  // 预填哨兵值 0xff，以便区分“设备已写入 0(OK)”与“DMA 未发生写入”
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

  // 双内存屏障：先确保描述符与 ring 槽位落到内存再推进 avail->idx，再敲门铃
  uint16 next = q->avail->idx;
  q->avail->ring[next % VMM_QUEUE_SIZE] = 0;
  vmm_fence();
  q->avail->idx = next + 1;
  vmm_fence();
  vmm_write(q->base, VMM_NOTIFY, 0);
}

// Used 环轮询解析结果
enum vmm_completion { VMM_PENDING, VMM_IO_OK, VMM_IO_ERROR, VMM_MALFORMED };

// 检查并校验深度为 1 的请求完成项：严格核对 idx 步进、链头 ID、状态字节与写入长度
static inline int
vmm_poll(struct vmm_queue *q, uint op, uint bytes)
{
  uint16 produced = q->used->idx;
  if (produced == q->seen)
    return VMM_PENDING;
  // 读屏障：确保看到设备在更新 used->idx 前写入的 used 环项与 DMA 缓冲数据
  vmm_fence();
  struct vmm_used_elem elem = q->used->ring[q->seen % VMM_QUEUE_SIZE];
  if (produced != (uint16)(q->seen + 1) || elem.id != 0)
    return VMM_MALFORMED;
  q->seen++;
  uchar result = *q->result;
  // VirtIO-blk 状态字：0=OK, 1=IOERR, 2=UNSUPP；其余值或长度不符视作畸形完成
  if (result == 1 || result == 2)
    return VMM_IO_ERROR;
  if (result != 0 || elem.len != (op == BLK_OP_READ ? bytes + 1 : 1))
    return VMM_MALFORMED;
  return VMM_IO_OK;
}

#endif
