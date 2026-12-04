// RecFS 持久回执日志服务的磁盘布局定义（位于块设备 dev1，每条记录精确占 512 字节）。
// 盘面采用“超块 + 成对两阶段日志槽（Prepare 扇区 + Commit 扇区）”结构：
//   LBA 0                  : struct recfs_super（卷超块）
//   LBA log_start + 2*slot : struct recfs_prepare（载荷与操作键，阶段 1 刷盘）
//   LBA log_start + 2*slot+1: struct recfs_commit（绑定 prepare_crc 的提交点，阶段 2 刷盘）
#ifndef RECFS_DISK_H
#define RECFS_DISK_H

#include "kernel/include/recfsipc.h"

#define RECFS_SECTOR_SIZE 512            // 单扇区字节数（同时也是所有磁盘结构体的固定大小）
#define RECFS_VERSION 1                  // 当前磁盘格式版本号
#define RECFS_SUPER_MAGIC 0x52454346U    // 超块魔数（ASCII "RECF"）
#define RECFS_PREPARE_MAGIC 0x50524550U  // 预写扇区魔数（ASCII "PREP"）
#define RECFS_COMMIT_MAGIC 0x434f4d4dU   // 提交扇区魔数（ASCII "COMM"）
#define RECFS_LOG_START 1                // 日志区起始扇区号（紧跟在 LBA 0 超块之后）
#define RECFS_LOG_CAP_MAX 1024           // 支持的最大日志槽数量（每槽占 2 个扇区）

// Disk fields use little-endian integers (the native RISC-V QEMU byte order).
// Each trailing CRC covers exactly the first 508 bytes of its sector.
// 卷超块（LBA 0）：描述卷唯一标识与日志区范围，供启动校验与离线工具检查。
struct recfs_super {
  uint32 magic;       // 必须等于 RECFS_SUPER_MAGIC
  uint32 version;     // 格式版本号（RECFS_VERSION）
  uint8 uuid[16];     // 非全零卷 UUID，防止误挂未初始化磁盘
  uint64 log_start;   // 日志区起始 LBA（必须等于 RECFS_LOG_START）
  uint32 log_cap;     // 日志区总槽位数（1..RECFS_LOG_CAP_MAX）
  uint8 reserved[472];// 零填充保留区，使结构体严格对齐到 512 字节
  uint32 crc;         // 前 508 字节的 IEEE CRC32 校验和
};

// 阶段 1 预写记录（LBA = log_start + 2*slot）：保存操作键 OpKey、逻辑偏移与用户载荷。
// 仅当其后紧邻的 Commit 扇区同样有效落盘后，该槽才被视为已提交。
struct recfs_prepare {
  uint32 magic;                      // 必须等于 RECFS_PREPARE_MAGIC
  uint32 version;                    // 格式版本号
  uint64 txn;                        // 单调递增事务号（等于 slot + 1）
  struct recfs_key key;              // 幂等操作键（client, session, seq）
  uint64 offset;                     // 该条记录在逻辑追加流中的起始字节偏移
  uint32 length;                     // 有效载荷字节长度（1..RECFS_PAYLOAD_MAX）
  uint32 payload_crc;                // payload[0..length-1] 的 CRC32，供幂等去重快速比对
  uint8 payload[RECFS_PAYLOAD_MAX];  // 用户写入的原始字节载荷
  uint32 crc;                        // 前 508 字节的整扇区 CRC32（同时被 Commit 引用）
};

// 阶段 2 提交记录（LBA = log_start + 2*slot + 1）：作为该事务的唯一原子生效点。
struct recfs_commit {
  uint32 magic;                      // 必须等于 RECFS_COMMIT_MAGIC
  uint32 version;                    // 格式版本号
  uint64 txn;                        // 必须与对应 Prepare 的 txn 一致
  struct recfs_key key;              // 必须与对应 Prepare 的 OpKey 一致
  uint64 offset;                     // 必须与对应 Prepare 的逻辑偏移一致
  uint32 length;                     // 必须与对应 Prepare 的载荷长度一致
  uint32 prepare_crc;                // 强绑定对应 Prepare 扇区的整扇区 crc，防乱序/错配
  uint8 reserved[RECFS_PAYLOAD_MAX]; // 零填充保留区
  uint32 crc;                        // 前 508 字节的整扇区 CRC32
};

// 编译期静态断言：确保三种盘面结构体严格等于单个 512 字节扇区，避免填充差异破坏布局。
_Static_assert(sizeof(struct recfs_super) == RECFS_SECTOR_SIZE, "super sector size");
_Static_assert(sizeof(struct recfs_prepare) == RECFS_SECTOR_SIZE, "prepare sector size");
_Static_assert(sizeof(struct recfs_commit) == RECFS_SECTOR_SIZE, "commit sector size");

#endif
