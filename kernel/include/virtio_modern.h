// virtio_modern.h —— VirtIO 1.3 现代 MMIO（Version=2）寄存器与数据结构定义
// 同时供内核参考驱动（virtio_modern.c）与用户态驱动（virtblkd.c）复用，确保对照口径一致。
#ifndef RECBLK_VIRTIO_MODERN_H
#define RECBLK_VIRTIO_MODERN_H

#include "types.h"

// VirtIO-MMIO 现代传输寄存器偏移（参见 VirtIO 1.3 规范第 4.2.2 节）
#define VMM_MAGIC       0x000  // 魔数寄存器，固定为 "virt" (0x74726976)
#define VMM_VERSION     0x004  // 传输版本号（现代模式必须为 2）
#define VMM_DEVICE      0x008  // 子系统设备 ID（块设备为 2）
#define VMM_DEV_FEAT    0x010  // 设备支持的特性位窗口
#define VMM_DEV_SEL     0x014  // 设备特性位高/低 32 位选择寄存器
#define VMM_DRV_FEAT    0x020  // 驱动确认启用的特性位窗口
#define VMM_DRV_SEL     0x024  // 驱动特性位高/低 32 位选择寄存器
#define VMM_QUEUE_SEL   0x030  // 虚拟队列索引选择寄存器
#define VMM_QUEUE_MAX   0x034  // 当前队列支持的最大描述符数
#define VMM_QUEUE_NUM   0x038  // 驱动配置的当前队列长度
#define VMM_QUEUE_READY 0x044  // 队列就绪使能寄存器（写 1 激活）
#define VMM_NOTIFY      0x050  // 队列门铃通知寄存器
#define VMM_IRQ_STATUS  0x060  // 中断状态寄存器（bit0: used 环更新, bit1: 配置变更）
#define VMM_IRQ_ACK     0x064  // 中断确认清除寄存器
#define VMM_STATUS      0x070  // 设备状态机寄存器（写 0 触发硬件复位）
#define VMM_DESC_LO     0x080  // 描述符表物理地址低 32 位
#define VMM_DESC_HI     0x084  // 描述符表物理地址高 32 位
#define VMM_AVAIL_LO    0x090  // Available 环物理地址低 32 位
#define VMM_AVAIL_HI    0x094  // Available 环物理地址高 32 位
#define VMM_USED_LO     0x0a0  // Used 环物理地址低 32 位
#define VMM_USED_HI     0x0a4  // Used 环物理地址高 32 位
#define VMM_GENERATION  0x0fc  // 设备配置空间代次计数器（防 64 位读取撕裂）
#define VMM_CAPACITY_LO 0x100  // 块设备容量（扇区数）低 32 位
#define VMM_CAPACITY_HI 0x104  // 块设备容量（扇区数）高 32 位

// 设备状态寄存器标志位（VirtIO 1.3 第 2.1 节）
#define VMM_ACKNOWLEDGE 1      // 客户机已发现设备
#define VMM_DRIVER      2      // 客户机已加载对应驱动
#define VMM_DRIVER_OK   4      // 驱动初始化完成，设备可开始处理请求
#define VMM_FEATURES_OK 8      // 特性协商完毕（写入后必须读回核验）
#define VMM_NEEDS_RESET 64     // 设备发生不可恢复错误，要求驱动复位
#define VMM_FAILED      128    // 驱动放弃该设备

// 必需与关注的 VirtIO-blk 特性位
#define VMM_F_FLUSH    (1U << 9)  // 支持 VIRTIO_BLK_T_FLUSH 刷盘命令
#define VMM_F_RO       (1U << 5)  // 只读设备标志（本实验要求可写卷，拒接只读盘）
#define VMM_F_VERSION1 1U  // upper feature word（bit 32：强制现代 VirtIO 1.0+ 语义）

// 单页描述符页内部布局：desc[0..7] 占 128B，后接 avail 环、请求头与 1B 状态字节
#define VMM_QUEUE_SIZE 8
#define VMM_AVAIL_OFF  128
#define VMM_HDR_OFF    256
#define VMM_RESULT_OFF 272

// VirtIO 块请求头操作码
#define VMM_T_IN    0  // 读扇区（设备写内存）
#define VMM_T_OUT   1  // 写扇区（设备读内存）
#define VMM_T_FLUSH 4  // 刷盘屏障

// Split Virtqueue 描述符标志位
#define VMM_DESC_NEXT  1  // 通过 next 字段链接下一个描述符
#define VMM_DESC_WRITE 2  // 设备可写缓冲（反之由设备只读）

// 用户态驱动进程地址空间中映射的固定设备虚拟地址窗口（仅当前有效驱动映射）
// Entries use independent physical addresses in modern MMIO mode.
#define VMM_USER_BASE 0x3dff000000UL             // VirtIO MMIO 寄存器页虚拟地址
#define VMM_USER_DESC (VMM_USER_BASE + 0x1000)   // 描述符/avail/请求头共享页虚拟地址
#define VMM_USER_USED (VMM_USER_BASE + 0x2000)   // used 环共享页虚拟地址
#define VMM_USER_DATA (VMM_USER_BASE + 0x3000)   // 4KB DMA 数据缓冲页虚拟地址

// Split Virtqueue 描述符表项（16 字节）
struct vmm_desc {
  uint64 addr;   // 缓冲区的物理地址
  uint32 len;    // 缓冲区字节长度
  uint16 flags;  // VMM_DESC_NEXT / VMM_DESC_WRITE
  uint16 next;   // 链中下一个描述符索引
};

// Available 环：驱动生产、设备消费
struct vmm_avail {
  uint16 flags;
  uint16 idx;                  // 驱动单调递增写入游标
  uint16 ring[VMM_QUEUE_SIZE]; // 待处理描述符链头索引数组
};

// Used 环单条完成项
struct vmm_used_elem {
  uint32 id;  // 已完成描述符链头索引
  uint32 len; // 设备向可写描述符实际写入的总字节数
};

// Used 环：设备生产、驱动消费
struct vmm_used {
  uint16 flags;
  uint16 idx;                               // 设备单调递增完成游标
  struct vmm_used_elem ring[VMM_QUEUE_SIZE];
};

// VirtIO 块设备请求头（描述操作类型与起始 LBA）
struct vmm_header {
  uint32 type;     // VMM_T_IN / VMM_T_OUT / VMM_T_FLUSH
  uint32 reserved;
  uint64 sector;   // 起始扇区号（FLUSH 时置 0）
};

#ifndef RECBLK_HOST_TEST
// RISC-V 全向 I/O 与内存屏障，确保 DMA 缓冲与 MMIO 寄存器访问严格保序
static inline void
vmm_fence(void)
{
  asm volatile("fence iorw, iorw" ::: "memory");
}

// 读取 32 位 MMIO 寄存器
static inline uint32
vmm_read(uint64 base, uint offset)
{
  return *(volatile uint32 *)(base + offset);
}

// 写入 32 位 MMIO 寄存器
static inline void
vmm_write(uint64 base, uint offset, uint32 value)
{
  *(volatile uint32 *)(base + offset) = value;
}

#endif

// 向连续高低 32 位 MMIO 寄存器写入 64 位物理地址
static inline void
vmm_addr(uint64 base, uint offset, uint64 addr)
{
  vmm_write(base, offset, (uint32)addr);
  vmm_write(base, offset + 4, addr >> 32);
}

// 按 VirtIO 规范读取 64 位设备扇区容量（借助 generation 计数防高低字并发撕裂）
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
