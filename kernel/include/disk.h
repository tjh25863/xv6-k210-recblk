// disk.h —— 块设备抽象接口声明（扩展返回错误码并新增显式刷盘接口）
#ifndef __DISK_H
#define __DISK_H

#include "buf.h"

void disk_init(void);          // 初始化底层块设备驱动
int disk_read(struct buf *b);  // 同步读单扇区，失败返回负值错误码
int disk_write(struct buf *b); // 同步写单扇区，失败返回负值错误码
int disk_flush(void);          // 发送显式刷盘屏障
void disk_intr(void);          // 底层磁盘中断处理

#endif
