#ifndef RECBLK_BLOCKIPC_H
#define RECBLK_BLOCKIPC_H

#include "types.h"

#define BLK_DEVICES 2
#define BLK_EVENT_RECFS BLK_DEVICES
#define BLK_SECTOR_SIZE 512
#define BLK_MAX_SECTORS 8

#define BLK_OP_READ  1
#define BLK_OP_WRITE 2
#define BLK_OP_FLUSH 3

#define BLK_RES_OK       0
#define BLK_RES_DENIED  -1
#define BLK_RES_UNKNOWN -2
#define BLK_RES_UNAVAIL -3

#define CAP_BOOT_BUNDLE (1U << 0)
#define CAP_DRV_MGR     (1U << 1)
#define CAP_BLK_DRV     (1U << 2)
#define CAP_RAW_VOL     (1U << 3)

#define BOOT_DRVINIT  0
#define BOOT_VIRTBLKD 1
#define BOOT_RECFSD   2

enum blkdev_state {
  DEV_INIT, DEV_READY, DEV_FREEZING, DEV_REVOKING,
  DEV_RESETTING, DEV_STARTING, DEV_REPLAYING, DEV_UNAVAILABLE,
};

enum blk_fault_mode {
  BLK_FAULT_NONE, BLK_FAULT_RECV, BLK_FAULT_CPL, BLK_FAULT_STALE,
  BLK_FAULT_TIMEOUT, BLK_FAULT_RESET_TIMEOUT, BLK_FAULT_KILL,
  BLK_FAULT_READ_ERROR, BLK_FAULT_MANUAL, BLK_FAULT_DISCARD, BLK_FAULT_REPLAY,
};

struct blk_req_msg {
  uint32 dev_id;
  uint32 pad;
  uint64 request_id;
  uint32 epoch;
  uint32 attempt;
  uint32 op;
  uint32 nr_sectors;
  uint64 lba;
  uint32 dma_slot;
  uint32 reserved;  // one-shot fault assigned by the lab build
};

struct blk_cpl_msg {
  uint32 dev_id;
  uint32 pad;
  uint64 request_id;
  uint32 epoch;
  uint32 attempt;
  int status;
  uint32 completed_bytes;
};

struct blk_driver_config {
  uint64 desc_pa;
  uint64 used_pa;
  uint64 data_pa;
  uint64 capacity;
  uint32 epoch;
  uint32 features;
};

struct blk_snapshot {
  uint64 request_id;
  uint64 capacity;
  uint64 recovery_time;
  uint32 state;
  uint32 epoch;
  uint32 attempt;
  uint32 queued;
  uint32 retired_pages;
  uint32 quarantined_pages;
  uint32 freed_pages;
  uint32 rejected;
  uint32 recoveries;
  uint32 driver_pid;
};

_Static_assert(sizeof(struct blk_req_msg) == 48, "block request ABI");
_Static_assert(sizeof(struct blk_cpl_msg) == 32, "block completion ABI");

#endif
