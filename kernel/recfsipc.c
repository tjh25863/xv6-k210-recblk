#include "kernel/include/blockipc.h"
#include "kernel/include/proc.h"
#include "kernel/include/recfsipc.h"
#include "kernel/include/syscall.h"
#include "kernel/include/vm.h"

// A client can detach while its operation is executing. The server owns that
// operation until it replies or exits, so a new caller cannot inherit a reply.
enum mailbox_phase { EMPTY, PENDING, SERVING, COMPLETE, LOST };

static struct {
  struct spinlock lock;
  struct proc *server;
  struct proc *client;
  enum mailbox_phase phase;
  uint64 next_cookie;
  struct recfs_message message;
} mailbox;

void
recfs_ipc_init(void)
{
  initlock(&mailbox.lock, "recfs-ipc");
}

static void
clear_mailbox(void)
{
  mailbox.client = 0;
  mailbox.phase = EMPTY;
  wakeup(&mailbox);
}

// Hold p->lock from the killed check through the transition to SLEEPING.
// The ordinary sleep(chan, &lock) contract alone does not close that race.
static int
wait_mailbox(struct proc *p)
{
  acquire(&p->lock);
  if (p->killed) {
    release(&p->lock);
    return -1;
  }
  release(&mailbox.lock);
  sleep(&mailbox, &p->lock);
  release(&p->lock);
  acquire(&mailbox.lock);
  return 0;
}

void
recfs_ipc_exit(struct proc *p)
{
  acquire(&mailbox.lock);
  if (mailbox.server == p) {
    mailbox.server = 0;
    if (mailbox.phase == PENDING || mailbox.phase == SERVING) {
      if (mailbox.client)
        mailbox.phase = LOST;
      else
        clear_mailbox();
    }
    wakeup(&mailbox);
  }
  release(&mailbox.lock);
}

static int
valid_request(const struct recfs_message *message)
{
  if (!message->key.client || !message->key.session || !message->key.seq)
    return 0;
  if (message->operation == RECFS_GET)
    return message->length == 0 && message->fault_point == RECFS_NO_FAULT;
#ifndef REC_BLK_FAULTS
  if (message->fault_point != RECFS_NO_FAULT)
    return 0;
#endif
  return message->operation == RECFS_APPEND && message->length > 0 &&
         message->length <= RECFS_PAYLOAD_MAX &&
         message->fault_point <= RECFS_AFTER_COMMIT;
}

static int
call_server(struct proc *p, uint64 address)
{
  struct recfs_message message;
  if (copyin(p->pagetable, (char *)&message, address, sizeof(message)) < 0 ||
      !valid_request(&message))
    return RECFS_INVALID;

  acquire(&mailbox.lock);
  while (mailbox.server && mailbox.phase != EMPTY) {
    if (wait_mailbox(p) < 0) {
      release(&mailbox.lock);
      return RECFS_OFFLINE;
    }
  }
  if (!mailbox.server) {
    release(&mailbox.lock);
    return RECFS_OFFLINE;
  }

  message.cookie = ++mailbox.next_cookie;
  message.offset = 0;
  message.txn = 0;
  message.payload_crc = 0;
  message.status = RECFS_INVALID;
  mailbox.message = message;
  mailbox.client = p;
  mailbox.phase = PENDING;
  wakeup(&mailbox);

  while (mailbox.phase == PENDING || mailbox.phase == SERVING) {
    if (wait_mailbox(p) < 0)
      break;
  }
  if (mailbox.phase == SERVING) {
    mailbox.client = 0;
    release(&mailbox.lock);
    return RECFS_REPLY_LOST;
  }
  if (mailbox.phase != COMPLETE) {
    clear_mailbox();
    release(&mailbox.lock);
    return RECFS_REPLY_LOST;
  }
  message = mailbox.message;
  clear_mailbox();
  release(&mailbox.lock);

  if (copyout(p->pagetable, address, (char *)&message, sizeof(message)) < 0)
    return RECFS_INVALID;
  return RECFS_OK;
}

static int
receive_call(struct proc *p, uint64 address)
{
  struct recfs_message message;

  acquire(&mailbox.lock);
  while (mailbox.server == p && mailbox.phase != PENDING) {
    if (wait_mailbox(p) < 0) {
      release(&mailbox.lock);
      return RECFS_OFFLINE;
    }
  }
  if (mailbox.server != p) {
    release(&mailbox.lock);
    return RECFS_OFFLINE;
  }
  mailbox.phase = SERVING;
  message = mailbox.message;
  release(&mailbox.lock);
  if (copyout(p->pagetable, address, (char *)&message, sizeof(message)) < 0)
    return RECFS_INVALID;
  return RECFS_OK;
}

static int
reply_to_call(struct proc *p, uint64 address)
{
  struct recfs_message message;
  if (copyin(p->pagetable, (char *)&message, address, sizeof(message)) < 0)
    return RECFS_INVALID;

  acquire(&mailbox.lock);
  if (mailbox.server != p || mailbox.phase != SERVING ||
      message.cookie != mailbox.message.cookie) {
    release(&mailbox.lock);
    return RECFS_INVALID;
  }
  if (mailbox.client) {
    mailbox.message = message;
    mailbox.phase = COMPLETE;
    wakeup(&mailbox);
  } else {
    clear_mailbox();
  }
  release(&mailbox.lock);
  return RECFS_OK;
}

uint64
sys_recfs_ipc(void)
{
  int action;
  uint64 address;
  struct proc *p = myproc();

  if (argint(0, &action) < 0 || argaddr(1, &address) < 0)
    return RECFS_INVALID;
  if (action == RECFS_CALL)
    return call_server(p, address);
  if (!(p->caps & CAP_RAW_VOL))
    return RECFS_INVALID;
  if (action == RECFS_RECEIVE)
    return receive_call(p, address);
  if (action == RECFS_REPLY)
    return reply_to_call(p, address);
  if (action != RECFS_REGISTER)
    return RECFS_INVALID;

  acquire(&mailbox.lock);
  if (mailbox.server && mailbox.server != p) {
    release(&mailbox.lock);
    return RECFS_INVALID;
  }
  mailbox.server = p;
  wakeup(&mailbox);
  release(&mailbox.lock);
  return RECFS_OK;
}
