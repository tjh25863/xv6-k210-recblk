// blkdev.h —— 内核块代理、设备恢复状态机与相关系统调用接口声明
#ifndef RECBLK_BLKDEV_H
#define RECBLK_BLKDEV_H

#include "blockipc.h"

struct proc;

// 初始化所有块设备代理与恢复状态机数据结构
void blk_init(void);
// 阻塞等待指定块设备首次探测完成进入 READY 或失败进入 UNAVAILABLE
int blk_wait_ready(int dev);
// 内核上层（FAT32/bcache/RecFS）提交同步块 I/O 请求的统一入口
int blk_io(int dev, uint op, uint64 lba, uint nsectors, void *buf);
// PLIC 外设中断上半部入口：确认设备中断并唤醒用户态驱动
void blk_irq(int dev);
// 时钟中断周期回调：检查启动探测与在途请求的超时预算
void blk_tick(void);
// 进程退出钩子：检测当前活跃驱动或 RecFS 服务退出并触发恢复流程
void blk_proc_exit(struct proc *p);
// 串口调试控制钩子：支持测试与演示通过特殊控制字符触发事件
int blk_console_control(int c);

// 驱动监护、用户态驱动 IPC、状态监控与实验故障注入系统调用
uint64 sys_drv_spawn(void);
uint64 sys_drv_wait_evt(void);
uint64 sys_drv_recover(void);
uint64 sys_drv_ready(void);
uint64 sys_drv_recv(void);
uint64 sys_drv_wait_irq(void);
uint64 sys_drv_complete(void);
uint64 sys_blk_stat(void);
uint64 sys_blk_raw_io(void);
uint64 sys_blk_fault(void);

#endif
