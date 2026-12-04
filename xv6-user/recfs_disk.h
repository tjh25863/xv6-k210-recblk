#ifndef RECFS_DISK_H
#define RECFS_DISK_H

#include "kernel/include/recfsipc.h"

#define RECFS_SECTOR_SIZE 512
#define RECFS_VERSION 1
#define RECFS_SUPER_MAGIC 0x52454346U
#define RECFS_PREPARE_MAGIC 0x50524550U
#define RECFS_COMMIT_MAGIC 0x434f4d4dU
#define RECFS_LOG_START 1
#define RECFS_LOG_CAP_MAX 1024

// Disk fields use little-endian integers (the native RISC-V QEMU byte order).
// Each trailing CRC covers exactly the first 508 bytes of its sector.
struct recfs_super {
  uint32 magic;
  uint32 version;
  uint8 uuid[16];
  uint64 log_start;
  uint32 log_cap;
  uint8 reserved[472];
  uint32 crc;
};

struct recfs_prepare {
  uint32 magic;
  uint32 version;
  uint64 txn;
  struct recfs_key key;
  uint64 offset;
  uint32 length;
  uint32 payload_crc;
  uint8 payload[RECFS_PAYLOAD_MAX];
  uint32 crc;
};

struct recfs_commit {
  uint32 magic;
  uint32 version;
  uint64 txn;
  struct recfs_key key;
  uint64 offset;
  uint32 length;
  uint32 prepare_crc;
  uint8 reserved[RECFS_PAYLOAD_MAX];
  uint32 crc;
};

_Static_assert(sizeof(struct recfs_super) == RECFS_SECTOR_SIZE, "super sector size");
_Static_assert(sizeof(struct recfs_prepare) == RECFS_SECTOR_SIZE, "prepare sector size");
_Static_assert(sizeof(struct recfs_commit) == RECFS_SECTOR_SIZE, "commit sector size");

#endif
