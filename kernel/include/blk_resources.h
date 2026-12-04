// blk_resources.h —— 内核关键资源稳态快照结构定义
// 用于在驱动热重启前后核对进程槽、空闲物理页与在用块缓存是否归零无泄漏。
#ifndef RECBLK_RESOURCES_H
#define RECBLK_RESOURCES_H

#include "types.h"

// 内核瞬时资源计数快照（经 SYS_blk_stat / 验收日志输出）
struct blk_resources {
  uint32 procs;        // 当前非 UNUSED 状态的活跃进程总数
  uint32 pages_free;   // 物理页分配器当前剩余空闲 4KB 页数
  uint32 buffers_busy; // 块缓存中当前被引用（refcnt > 0）的缓冲块数
};

#endif
