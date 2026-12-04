#ifndef RECFS_IPC_H
#define RECFS_IPC_H

#include "kernel/include/types.h"

#define RECFS_PAYLOAD_MAX 452

enum recfs_action {
  RECFS_CALL = 1,
  RECFS_RECEIVE,
  RECFS_REPLY,
  RECFS_REGISTER,
};

enum recfs_operation {
  RECFS_APPEND = 1,
  RECFS_GET,
};

enum recfs_fault_point {
  RECFS_NO_FAULT = 0,
  RECFS_AFTER_PREPARE,
  RECFS_AFTER_COMMIT,
};

enum recfs_status {
  RECFS_OK = 0,
  RECFS_INVALID = -1,
  RECFS_OFFLINE = -2,
  RECFS_REPLY_LOST = -3,
  RECFS_CONFLICT = -4,
  RECFS_FULL = -5,
  RECFS_READ_ONLY = -6,
  RECFS_NOT_FOUND = -7,
  RECFS_IO = -8,
};

struct recfs_key {
  uint64 client;
  uint64 session;
  uint64 seq;
};

struct recfs_message {
  struct recfs_key key;
  uint32 operation;
  uint32 fault_point;
  uint32 length;
  uint8 payload[RECFS_PAYLOAD_MAX];
  uint64 cookie;
  uint64 offset;
  uint64 txn;
  uint32 payload_crc;
  int status;
};

struct proc;
void recfs_ipc_init(void);
void recfs_ipc_exit(struct proc *);
uint64 sys_recfs_ipc(void);

#endif
