#ifndef __SYSNUM_H
#define __SYSNUM_H

// System call numbers
#define SYS_fork         1
#define SYS_exit         2
#define SYS_wait         3
#define SYS_pipe         4
#define SYS_read         5
#define SYS_kill         6
#define SYS_exec         7
#define SYS_fstat        8
#define SYS_chdir        9
#define SYS_dup         10
#define SYS_getpid      11
#define SYS_sbrk        12
#define SYS_sleep       13
#define SYS_uptime      14
#define SYS_open        15
#define SYS_write       16
#define SYS_remove      17
#define SYS_trace       18
#define SYS_sysinfo     19
#define SYS_mkdir       20
#define SYS_close       21
#define SYS_test_proc   22
#define SYS_dev         23
#define SYS_readdir     24
#define SYS_getcwd      25
#define SYS_rename      26

// 以下为 RecBlk 扩展系统调用号（27..41），严格向下兼容原版 xv6-k210（1..26）
#define SYS_drv_spawn         27  // 从内核只读启动包拉起驱动或 RecFS 服务（CAP_DRV_MGR）
#define SYS_drv_wait_evt      28  // 监护进程阻塞等待故障或服务退出事件（CAP_DRV_MGR）
#define SYS_drv_recover       29  // 执行撤销、TLB 同步、设备复位与 DMA 回收（CAP_DRV_MGR）
#define SYS_drv_ready         30  // 驱动启动两阶段配置与协商握手（CAP_BLK_DRV）
#define SYS_drv_recv          31  // 驱动领取探测读或队首逻辑请求（CAP_BLK_DRV）
#define SYS_drv_wait_irq      32  // 驱动阻塞等待 PLIC 转发的设备中断通知（CAP_BLK_DRV）
#define SYS_drv_complete      33  // 驱动提交完成消息并接受代际/尝试号核验（CAP_BLK_DRV）
#define SYS_blk_stat          34  // 读取块设备八态与恢复计量快照（供 drvtop 展示）
#define SYS_blk_raw_io        35  // 访问辅助盘 1 原始扇区与刷盘（CAP_RAW_VOL）
#define SYS_recfs_ipc         36  // RecFS 持久回执服务内核同步邮箱 RPC
#define SYS_blk_flush         37  // 触发主盘 FAT32 显式刷盘屏障
#define SYS_blk_resources     38  // 查询活跃进程、空闲页与在用缓冲块稳态快照
#define SYS_blk_fault         39  // 实验构建（LAB=1）故障注入与恢复策略切换
#define SYS_blk_seek          40  // 定位已打开普通文件偏移（支持固定偏移覆写验收）

#define SYS_blk_time          41  // 读取共享硬件时钟计数（统一客户端延迟测量基准）

#endif