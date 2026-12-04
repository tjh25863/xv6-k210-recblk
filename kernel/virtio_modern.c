// virtio_modern.c —— 内核态现代 VirtIO-MMIO v2 参考块驱动（用于 Ctrl-1 隔离开销对照）
// 采用与用户态 virtblkd 完全相同的现代传输、split virtqueue 与深度 1 串行策略。
// Kernel-resident VirtIO-MMIO control with the same split queue as virtblkd.
#include "include/types.h"
#include "include/memlayout.h"
#include "include/printf.h"
#include "include/proc.h"
#include "include/string.h"
#include "include/virtio_split.h"

#define MMIO VIRTIO0_V       // 主磁盘 VIRTIO0 的内核态虚拟映射地址
#define RESET_TICKS 1000000  // 启动阶段硬件复位确认轮询超时上限

// 三个 4KB 页对齐静态 DMA 缓冲（内核直接映射段中虚拟地址即物理地址）
static _Alignas(PGSIZE) uint8 desc_page[PGSIZE];
static _Alignas(PGSIZE) uint8 used_page[PGSIZE];
static _Alignas(PGSIZE) uint8 data_page[PGSIZE];

// 现代 VirtIO 队列描述符上下文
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

// 内核参考驱动的串行化状态与在途请求上下文
static struct {
  struct spinlock lock;
  uint64 capacity;  // 设备容量（扇区数）
  uint request_op;  // 当前在途操作类型
  uint bytes;       // 当前在途请求字节数
  int ready;        // 设备是否就绪可用
  int busy;         // 串行占用标记（同一时刻最多一笔请求）
  int pending;      // 1 表示正在等待中断完成
  int result;       // 中断回写的完成状态码
} disk;

// 复位并初始化 VIRTIO0 现代块设备，读取容量并确认未置 NEEDS_RESET
static int
setup(void)
{
  if (vmm_read(MMIO, VMM_MAGIC) != 0x74726976 ||
      vmm_read(MMIO, VMM_VERSION) != 2 || vmm_read(MMIO, VMM_DEVICE) != 2)
    return -1;

  // 写 0 触发硬件复位并轮询读回 0 确认设备归位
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

// 初始化内核参考现代 VirtIO 块驱动
void
virtio_modern_init(void)
{
  initlock(&disk.lock, "virtio-modern");
  disk.ready = setup() == 0;
  if (!disk.ready)
    printf("virtio-modern: device setup failed\n");
}

// 同步提交一笔块 I/O（READ / WRITE / FLUSH）并阻塞至中断完成
int
virtio_modern_io(uint op, uint64 lba, uint sectors, void *buf)
{
  // 参数合法性及单次最大扇区数校验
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

  // 拷贝写负载到静态 DMA 页，提交描述符并睡眠等待完成中断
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

  // 读成功时再把 DMA 页数据回拷到上层缓冲区，最后释放串行占用
  int result = disk.result;
  if (result == BLK_RES_OK && op == BLK_OP_READ)
    memmove(buf, data_page, bytes);
  disk.busy = 0;
  wakeup(&disk.busy);
  release(&disk.lock);
  return result;
}

// VIRTIO0 中断处理函数：确认硬件中断、轮询 used 环并唤醒等待请求的内核线程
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
      // 畸形完成意味着 DMA 状态不可信，直接停用本驱动避免继续污染内存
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
