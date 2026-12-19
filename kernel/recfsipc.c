// recfsipc.c —— RecFS 用户态持久回执服务与客户端之间的单槽内核同步邮箱
// 负责请求合法性校验、单调 cookie 鉴权、服务端崩溃通知（LOST）与客户端中途终止隔离。
#include "kernel/include/blockipc.h"
#include "kernel/include/proc.h"
#include "kernel/include/recfsipc.h"
#include "kernel/include/syscall.h"
#include "kernel/include/vm.h"

// 邮箱五态生命周期：空闲 -> 待取 -> 处理中 -> 已完成 / 回复丢失
// A client can detach while its operation is executing. The server owns that
// operation until it replies or exits, so a new caller cannot inherit a reply.
enum mailbox_phase { EMPTY, PENDING, SERVING, COMPLETE, LOST };

// 全局单通道邮箱状态（由 mailbox.lock 保护）
static struct {
  struct spinlock lock;
  struct proc *server;          // 当前已注册的 RecFS 服务进程
  struct proc *client;          // 当前等待回复的客户端进程（若客户端提前退出则置空）
  enum mailbox_phase phase;     // 邮箱当前阶段
  uint64 next_cookie;           // 单调递增调用令牌，防止旧回复匹配新调用
  struct recfs_message message; // 在途请求与回执共享缓冲区
} mailbox;

// 初始化 RecFS 内核邮箱锁
void
recfs_ipc_init(void)
{
  initlock(&mailbox.lock, "recfs-ipc");
}

// 复位邮箱为空闲态并唤醒等待队列中的其他客户端或服务端
static void
clear_mailbox(void)
{
  mailbox.client = 0;
  mailbox.phase = EMPTY;
  wakeup(&mailbox);
}

// 在持有 mailbox.lock 的前提下安全睡眠：先锁住 p->lock 检查 killed 再入睡，消除漏唤醒竞态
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

// 进程退出回调：若退出的正是 RecFS 服务进程，将进行中的调用标记为 LOST 并唤醒客户端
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

// 校验客户端请求的 OpKey、操作类型、负载长度与故障注入点合法性
static int
valid_request(const struct recfs_message *message)
{
  // OpKey 三元组均不允许为 0
  if (!message->key.client || !message->key.session || !message->key.seq)
    return 0;
  if (message->operation == RECFS_GET)
    return message->length == 0 && message->fault_point == RECFS_NO_FAULT;
  // 非实验构建（LAB=0）禁止携带非零故障注入点
#ifndef REC_BLK_FAULTS
  if (message->fault_point != RECFS_NO_FAULT)
    return 0;
#endif
  return message->operation == RECFS_APPEND && message->length > 0 &&
         message->length <= RECFS_PAYLOAD_MAX &&
         message->fault_point <= RECFS_AFTER_COMMIT;
}

// 客户端同步调用入口：提交请求、分配 cookie、阻塞等待服务端回复并回拷结果
static int
call_server(struct proc *p, uint64 address)
{
  struct recfs_message message;
  if (copyin(p->pagetable, (char *)&message, address, sizeof(message)) < 0 ||
      !valid_request(&message))
    return RECFS_INVALID;

  acquire(&mailbox.lock);
  // 串行等待前一个客户端调用释放邮箱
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

  // 清空输出字段、签发新 cookie 并投递到邮箱唤醒服务端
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
  // 若客户端被杀时服务端仍在执行，仅解绑 client 指针，保持 SERVING 防止新调用串答
  if (mailbox.phase == SERVING) {
    mailbox.client = 0;
    release(&mailbox.lock);
    return RECFS_REPLY_LOST;
  }
  // 若服务端退出导致进入 LOST 态，清空邮箱并通知客户端重试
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

// 服务端接收请求入口：阻塞等待 PENDING 请求并将其切换为 SERVING 后拷贝至服务端用户空间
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

// 服务端回复入口：校验服务进程身份、SERVING 状态与 cookie 后唤醒等待中的客户端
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
    // 原客户端已分离退出，服务端完成本次处理后直接释放邮箱
    clear_mailbox();
  }
  release(&mailbox.lock);
  return RECFS_OK;
}

// sys_recfs_ipc 系统调用分发：客户端操作向所有进程开放，服务端操作要求持有 CAP_RAW_VOL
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
  // 非客户端调用须校验原始卷服务能力位
  if (!(p->caps & CAP_RAW_VOL))
    return RECFS_INVALID;
  if (action == RECFS_RECEIVE)
    return receive_call(p, address);
  if (action == RECFS_REPLY)
    return reply_to_call(p, address);
  if (action != RECFS_REGISTER)
    return RECFS_INVALID;

  // 服务端注册：同一时刻只允许一个活跃 RecFS 服务占用邮箱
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
