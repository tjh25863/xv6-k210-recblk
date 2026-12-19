// blockipc.h —— 内核块代理与用户态块驱动之间的共享 ABI 定义
// 包含设备常量、能力位掩码、8 态恢复状态机枚举、故障注入模式及定宽 IPC 消息结构。
#ifndef RECBLK_BLOCKIPC_H
#define RECBLK_BLOCKIPC_H

#include "types.h"

#define BLK_DEVICES 2              // 管理的 VirtIO 块设备数（0: FAT32 主盘, 1: RecFS 原始盘）
#define BLK_EVENT_RECFS BLK_DEVICES // 监护事件通道编号：RecFS 服务异常退出事件
#define BLK_SECTOR_SIZE 512        // 标准块设备扇区大小（字节）
#define BLK_MAX_SECTORS 8          // 单次块请求最大扇区数（4KB，对齐单页 DMA 数据槽）

// 块操作类型编码
#define BLK_OP_READ  1             // 扇区读请求
#define BLK_OP_WRITE 2             // 扇区写请求
#define BLK_OP_FLUSH 3             // 易失写缓存刷盘请求

// 块请求结算结果码（区分明确失败与写入结果未知）
#define BLK_RES_OK       0         // 成功完成
#define BLK_RES_DENIED  -1         // 参数非法、明确拒绝或读失败（未产生未知写）
#define BLK_RES_UNKNOWN -2         // 写/FLUSH 结果未知（上层须防状态分叉）
#define BLK_RES_UNAVAIL -3         // 设备已进入 UNAVAILABLE 降级态

// 进程细粒度内核能力位掩码（存于 struct proc.caps，内核态强鉴权）
#define CAP_BOOT_BUNDLE (1U << 0)  // 来自内核只读启动包，允许在挂载前以 cwd==NULL 运行
#define CAP_DRV_MGR     (1U << 1)  // 驱动监护权限：可拉起启动包、等待故障事件与发起恢复
#define CAP_BLK_DRV     (1U << 2)  // 块驱动权限：仅当前绑定代际实例可收发块 IPC 与中断
#define CAP_RAW_VOL     (1U << 3)  // 原始卷权限：允许经代理对辅助盘执行原始扇区读写

// 内核只读启动包镜像索引
#define BOOT_DRVINIT  0            // 驱动与服务监护进程
#define BOOT_VIRTBLKD 1            // 用户态 VirtIO 现代块驱动进程
#define BOOT_RECFSD   2            // 进阶实验持久回执存储服务进程

// 块设备热恢复八态有限状态机
enum blkdev_state {
  DEV_INIT, DEV_READY, DEV_FREEZING, DEV_REVOKING,
  DEV_RESETTING, DEV_STARTING, DEV_REPLAYING, DEV_UNAVAILABLE,
};

// 实验构建（LAB=1）支持的故障注入与教学恢复策略模式
enum blk_fault_mode {
  BLK_FAULT_NONE, BLK_FAULT_RECV, BLK_FAULT_CPL, BLK_FAULT_STALE,
  BLK_FAULT_TIMEOUT, BLK_FAULT_RESET_TIMEOUT, BLK_FAULT_KILL,
  BLK_FAULT_READ_ERROR, BLK_FAULT_MANUAL, BLK_FAULT_DISCARD, BLK_FAULT_REPLAY,
};

// 内核块代理下发给用户态驱动的定宽请求消息（48 字节）
struct blk_req_msg {
  uint32 dev_id;      // 目标设备号（0 或 1）
  uint32 pad;         // 8 字节对齐填充
  uint64 request_id;  // 稳定逻辑请求号（跨驱动重启与重放保持不变）
  uint32 epoch;       // 当前有效驱动代际号（单调递增）
  uint32 attempt;     // 本逻辑请求的尝试号（每次重放递增）
  uint32 op;          // 操作类型（BLK_OP_*）
  uint32 nr_sectors;  // 读写扇区数（FLUSH 为 0）
  uint64 lba;         // 起始逻辑扇区号
  uint32 dma_slot;    // 本代际固定 DMA 数据槽编号
  uint32 reserved;  // one-shot fault assigned by the lab build
};

// 用户态驱动上报给内核块代理的定宽完成消息（32 字节）
struct blk_cpl_msg {
  uint32 dev_id;          // 设备号
  uint32 pad;             // 对齐填充
  uint64 request_id;      // 对应的稳定逻辑请求号
  uint32 epoch;           // 上报者声明的驱动代际号（须与内核登记一致）
  uint32 attempt;         // 对应的尝试号（用于过滤旧尝试迟到通知）
  int status;             // 执行状态码（BLK_RES_*）
  uint32 completed_bytes; // 实际完成字节数（读操作须精确匹配请求长度）
};

// 内核授予新一代驱动实例的 DMA 物理地址与设备协商快照
struct blk_driver_config {
  uint64 desc_pa;   // 描述符表 + avail 环物理页地址
  uint64 used_pa;   // used 环物理页地址
  uint64 data_pa;   // 单页 DMA 数据缓冲物理页地址
  uint64 capacity;  // 设备总扇区容量
  uint32 epoch;     // 分配给本驱动实例的代际号
  uint32 features;  // 已协商生效的 VirtIO 特性位
};

// 供 drvtop 实时观测面板与自动化测试读取的设备状态快照
struct blk_snapshot {
  uint64 request_id;        // 当前活动逻辑请求号
  uint64 capacity;          // 块设备容量（扇区）
  uint64 recovery_time;     // 最近一次热恢复耗时（时钟周期）
  uint32 state;             // 当前恢复状态机状态（enum blkdev_state）
  uint32 epoch;             // 当前有效代际号
  uint32 attempt;           // 当前活动请求的尝试号
  uint32 queued;            // 代理队列中等待执行的请求数
  uint32 retired_pages;     // 已退役待复位确认后回收的 DMA 页数
  uint32 quarantined_pages; // 因复位超时未确认而永久隔离的 DMA 页数
  uint32 freed_pages;       // 历史累计安全回收的退役 DMA 页总数
  uint32 rejected;          // 累计拒绝的旧代际/旧尝试/重复完成消息次数
  uint32 recoveries;        // 累计成功完成热恢复的次数
  uint32 driver_pid;        // 当前绑定驱动进程的 PID
};

// 编译期校验跨用户/内核边界消息体尺寸，防止结构填充漂移
_Static_assert(sizeof(struct blk_req_msg) == 48, "block request ABI");
_Static_assert(sizeof(struct blk_cpl_msg) == 32, "block completion ABI");

#endif
