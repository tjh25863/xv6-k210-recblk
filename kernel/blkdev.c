// blkdev.c —— 内核块设备代理、代际权限管理与八态热恢复状态机核心实现
//
// 核心职责：
// 1. 为每块 VirtIO-MMIO 现代设备维护 FIFO 逻辑请求队列与写数据副本（跨驱动重启存活）；
// 2. 按 (proc*, epoch) 严格鉴权用户态驱动实例，向其映射独立 MMIO 与 3 页固定 DMA 池；
// 3. 在驱动退出或超时后依次执行 FREEZING -> REVOKING(撤销映射+TLB确认) -> RESETTING(STATUS=0)
//    -> STARTING(拉起新一代并探测) -> REPLAYING(原序重放未决请求) -> READY / UNAVAILABLE；
// 4. 输出统一 JSONL 格式的 [EVT] 审计事件，供宿主机自动验收与三组对照实验核查。
#include "include/types.h"
#include "include/param.h"
#include "include/riscv.h"
#include "include/memlayout.h"
#include "include/proc.h"
#include "include/blkdev.h"
#include "include/kalloc.h"
#include "include/printf.h"
#include "include/string.h"
#include "include/syscall.h"
#include "include/tlb.h"
#include "include/virtio_modern.h"
#include "include/vm.h"

// 时间预算与重试上限常量（基于 QEMU virt 10 MHz 共享时钟基准）
// QEMU virt has a 10 MHz timebase shared by all harts.
#define REQUEST_BUDGET 20000000UL  // 单笔请求或启动探测超时预算（约 2 秒）
#define RESET_BUDGET    4000000UL  // 硬件写 STATUS=0 复位确认超时预算（约 0.4 秒）
#define MAX_ATTEMPTS    3          // 单笔请求或连续启动失败的最大尝试次数上限
#define DMA_PAGES       3          // 每代驱动固定占用的 DMA 物理页数（desc/used/data）

// 单代驱动实例独占的 3 页物理 DMA 缓冲池
struct dma_pool {
  void *desc; // 描述符表 + avail 环 + 请求头/状态字物理页
  void *used; // used 环物理页
  void *data; // 4KB 块数据传输物理页
};

// 内核代理队列中的一笔逻辑块请求（分配于内核直接映射页，跨核/跨进程安全访问）
struct blk_request {
  struct blk_req_msg msg;   // 发送给用户态驱动的请求元数据（含稳定 request_id 与 attempt）
  struct blk_request *next; // 设备 FIFO 队列后继指针
  void *data;               // 内核保管的读写数据页（写请求保存原副本以支持重放）
  int status;               // 最终结算结果码（BLK_RES_*）
  int done;                 // 结算完成标志（置 1 后唤醒睡眠中的请求发起方）
};

// 单个块设备的代理队列与恢复状态机控制块
// 锁序约定：设备锁 d->lock 保护整个恢复状态与队列；若需同时获取进程锁，必须先持 d->lock 再持 p->lock。
// One device lock covers both recovery and its entire proxy queue. Proc
// locks are acquired below it, and sleep atomically releases the device lock.
struct blk_device {
  struct spinlock lock;        // 保护本设备全部状态、代际、DMA 池与请求队列
  struct dma_pool dma;         // 当前代际绑定的 3 页物理 DMA 池
  struct blk_request *head;    // FIFO 队首（即当前在途或待重放的逻辑请求）
  struct blk_request *tail;    // FIFO 队尾
  struct proc *owner;          // 当前绑定且存活的驱动进程指针（撤销后置 0）
  uint64 addr;                 // 设备 MMIO 寄存器内核态虚拟基址
  uint64 phys_addr;            // 设备 MMIO 寄存器物理基址（用于映射给驱动用户态）
  uint64 capacity;             // 已探测确认的磁盘总扇区数
  uint64 next_id;              // 单调递增逻辑请求号分配器
  uint64 deadline;             // 当前在途请求/启动探测的超时截止时间戳（0 表示不计时）
  uint64 recovery_start;       // 最近一次故障冻结起始时间（用于统计恢复窗口耗时）
  uint64 recovery_time;        // 最近一次成功热恢复的总耗时（时钟周期）
  uint32 epoch;                // 驱动代际号（每次 spawn 新驱动严格递增）
  uint32 state;                // 八态恢复状态机当前值（enum blkdev_state）
  uint32 queued;               // 队列中尚未结算的请求总数
  uint32 retired;              // 当前已退役、等待硬件复位确认的 DMA 页数
  uint32 quarantined;          // 因复位超时未获确认而永久隔离的 DMA 页数
  uint32 freed;                // 历史累计经复位确认后安全回收的退役 DMA 页总数
  uint32 rejected;             // 累计拒绝的旧代际/旧尝试/非法完成消息数
  uint32 recoveries;           // 累计成功完成热恢复次数
  uint32 startup_failures;     // 连续启动阶段失败计数（达到 MAX_ATTEMPTS 转入 UNAVAILABLE）
  int id;                      // 设备编号（0: 主盘 FAT32, 1: 辅助盘 RecFS）
  int owner_pid;               // 最近绑定驱动的 PID（供监护进程回收僵尸态及监控展示）
  int taken;                   // 1 表示队首请求已被当前驱动经 drv_recv 取走执行
  int irq;                     // 内核软件中断锁存位图（桥接硬中断与用户态 drv_wait_irq）
  int probe;                   // 启动探测子状态：0=未协商, 1=待发探测读, 2=探测读在途
  int in_recovery;             // 防重入标志：确保同一设备同一时刻仅有一个恢复流程在执行
#ifdef REC_BLK_FAULTS
  int arm;                     // 实验构建：一次性挂载到下一笔匹配请求的故障模式
  int stall_reset;             // 实验构建：模拟设备硬件复位不确认（F07）
  int policy;                  // 实验构建：恢复对照策略（手动重启/放弃在途/自动重放）
  int manual_wait;             // 实验构建：手动重启对照模式下等待 Ctrl-R 放行标志
#endif
};

static struct blk_device devices[BLK_DEVICES]; // 系统管理的块设备控制块数组
static struct spinlock monitor_lock;           // 保护监护事件位图与 RecFS 服务 PID
static struct spinlock event_lock;             // 串行化 [EVT] JSONL 串口审计事件输出
static uint32 events;                          // 通知 drvinit 监护程序的事件位图
static uint32 sequence;                        // 全局单调递增的客体事件序号
static int raw_pid;                            // 当前活跃的 RecFS 服务进程 PID
static int raw_dead_pid;                       // 已退出待监护进程回收的 RecFS 服务 PID

// 将无符号 64 位整数格式化为十进制字符串（无堆分配，供串口事件输出使用）
static char *
decimal(char buf[21], uint64 value)
{
  char *end = buf + 20;
  *end = 0;
  do {
    *--end = '0' + value % 10;
    value /= 10;
  } while (value);
  return end;
}

// 向串口输出结构化 JSONL 审计事件（须在持有 d->lock 时调用以读取一致的队首与代际）
static void
write_event(struct blk_device *d, char *name, int status, uint32 pages,
            struct blk_cpl_msg *received)
{
  struct blk_request *r = d->head;
  char req[21], ts[21], lba[21], provided[21];
  acquire(&event_lock);
  printf("[EVT] {\"seq\":%d,\"source\":\"guest\",\"event\":\"%s\","
         "\"dev_id\":%d,\"req_id\":%s,\"epoch\":%d,\"attempt\":%d,"
         "\"hart\":%d,\"status\":%d,\"ts\":%s,\"pages\":%d,"
         "\"op\":%d,\"lba\":%s,\"bytes\":%d,\"provided_req_id\":%s,"
         "\"provided_epoch\":%d,\"provided_attempt\":%d}\n",
         ++sequence, name, d->id, decimal(req, r ? r->msg.request_id : 0),
         d->epoch, r ? r->msg.attempt : 0, cpuid(), status, decimal(ts, r_time()), pages,
         r ? r->msg.op : 0, decimal(lba, r ? r->msg.lba : 0),
         r ? r->msg.nr_sectors * BLK_SECTOR_SIZE : 0,
         decimal(provided, received ? received->request_id : 0),
         received ? received->epoch : 0, received ? received->attempt : 0);
  release(&event_lock);
}

// 输出不带外部完成消息载荷的常规设备状态事件
static void
event(struct blk_device *d, char *name, int status, uint32 pages)
{
  write_event(d, name, status, pages, 0);
}

// 置位指定事件槽并唤醒阻塞在 sys_drv_wait_evt 的监护进程 drvinit
static void
notify_monitor(int id)
{
  acquire(&monitor_lock);
  events |= 1U << id;
  wakeup(&events);
  release(&monitor_lock);
}

// 串口中断输入拦截钩子：在手动重启对照实验中由 Ctrl-R (0x12) 放行新驱动拉起
int
blk_console_control(int c)
{
#ifdef REC_BLK_FAULTS
  if (c == 0x12) { // Ctrl-R resumes a paused manual control experiment.
    int consumed = 0;
    for (int id = 0; id < BLK_DEVICES; id++) {
      struct blk_device *d = &devices[id];
      acquire(&d->lock);
      if (d->manual_wait) {
        d->manual_wait = 0;
        event(d, "GUEST_MANUAL_RELEASE", 0, 0);
        notify_monitor(id);
        consumed = 1;
      }
      release(&d->lock);
    }
    return consumed;
  }
#endif
  return 0;
}

// 校验设备索引是否在合法范围 [0, BLK_DEVICES) 内
static int
valid_dev(int id)
{
  return id >= 0 && id < BLK_DEVICES;
}

// 判断设备是否处于允许当前驱动实例收发请求或处理中断的活动状态
static int
active(struct blk_device *d)
{
  return d->state == DEV_READY || d->state == DEV_REPLAYING ||
         d->state == DEV_STARTING;
}

// 严格鉴权进程 p 是否为设备 d 当前有效代际的唯一合法驱动实例（内核态强校验，防伪造代际）
static int
driver_matches(struct blk_device *d, struct proc *p)
{
  return (p->caps & CAP_BLK_DRV) && p->blk_dev == d->id &&
         p->blk_epoch == d->epoch && p == d->owner;
}

// 在持有 d->lock 时进一步确认驱动进程未被标记 killed 且仍处于有效活动期
static int
driver_running(struct blk_device *d, struct proc *p)
{
  acquire(&p->lock);
  int killed = p->killed;
  release(&p->lock);
  return !killed && driver_matches(d, p) && active(d);
}

// 驱动阻塞等待辅助函数：在检查 killed 到进入 SLEEPING 期间持续持 p->lock，避免漏唤醒
static int
wait_driver(struct blk_device *d, struct proc *p, void *chan)
{
  // Keep p->lock across the killed check and the sleep transition, since
  // kill(pid) can wake a process independently of the device lock.
  acquire(&p->lock);
  if (p->killed) {
    release(&p->lock);
    return -1;
  }
  release(&d->lock);
  sleep(chan, &p->lock);
  release(&p->lock);
  acquire(&d->lock);
  return 0;
}

// 带边界检查的安全用户态读入（用于驱动与监控系统调用参数读取）
static int
read_user(struct proc *p, void *dst, uint64 addr, uint n)
{
  if (addr >= p->sz || n > p->sz - addr)
    return -1;
  return copyin(p->pagetable, dst, addr, n);
}

// 带边界检查的安全用户态写出（用于向驱动下发请求或向 drvtop 回传快照）
static int
write_user(struct proc *p, uint64 addr, void *src, uint n)
{
  if (addr >= p->sz || n > p->sz - addr)
    return -1;
  return copyout(p->pagetable, addr, src, n);
}

// 释放单代驱动的 3 页 DMA 物理内存并清零指针（仅在硬件复位确认后或启动失败回滚时调用）
static void
dma_free(struct dma_pool *dma)
{
  if (dma->desc)
    kfree(dma->desc);
  if (dma->used)
    kfree(dma->used);
  if (dma->data)
    kfree(dma->data);
  memset(dma, 0, sizeof(*dma));
}

// 为新一代驱动分配并清零 3 页独立的物理 DMA 页（desc/used/data）
static int
dma_alloc(struct dma_pool *dma)
{
  dma->desc = kalloc();
  dma->used = kalloc();
  dma->data = kalloc();
  if (!dma->desc || !dma->used || !dma->data) {
    dma_free(dma);
    return -1;
  }
  memset(dma->desc, 0, PGSIZE);
  memset(dma->used, 0, PGSIZE);
  memset(dma->data, 0, PGSIZE);
  return 0;
}

// 内核启动阶段初始化所有块设备代理锁及 VIRTIO0/VIRTIO1 的物理与虚拟 MMIO 基址
void
blk_init(void)
{
  initlock(&monitor_lock, "blk monitor");
  initlock(&event_lock, "blk event");
  for (int i = 0; i < BLK_DEVICES; i++) {
    struct blk_device *d = &devices[i];
    initlock(&d->lock, "block device");
    d->id = i;
    d->phys_addr = (uint64)VIRTIO0 + i * PGSIZE;
    d->addr = d->phys_addr + VIRT_OFFSET;
  }
}

// 启动包装载回调：仅向新驱动的用户页表映射受限 MMIO 页与 3 页本代 DMA 池，并绑定代际身份
static int
bind_driver(struct proc *p, void *arg)
{
  struct blk_device *d = arg;
  uint64 pa[] = { d->phys_addr, (uint64)d->dma.desc, (uint64)d->dma.used,
                  (uint64)d->dma.data };
  for (int i = 0; i < NELEM(pa); i++) {
    if (mappages(p->pagetable, VMM_USER_BASE + i * PGSIZE, PGSIZE, pa[i],
                 PTE_U | PTE_R | PTE_W) < 0) {
      if (i)
        vmunmap(p->pagetable, VMM_USER_BASE, i, 0);
      return -1;
    }
  }
  p->blk_dev = d->id;
  p->blk_epoch = d->epoch;
  d->owner_pid = p->pid;
  d->owner = p;
  return 0;
}

// 结算队首逻辑请求：摘离 FIFO 队首、重置下一笔请求超时预算并唤醒等待中的上层调用方
static void
finish_head(struct blk_device *d, int status)
{
  struct blk_request *r = d->head;
  d->head = r->next;
  if (!d->head)
    d->tail = 0;
  d->queued--;
  d->taken = 0;
  d->deadline = d->head ? r_time() + REQUEST_BUDGET : 0;
  r->status = status;
  r->done = 1;
  wakeup(r);
}

// 将设备降级转入 UNAVAILABLE 终态：永久隔离未获复位确认的退役 DMA 页并结算全部等待请求
// 对已进入过尝试（attempt>0）的非读请求保守返回 BLK_RES_UNKNOWN，防止上层误判未落盘。
static void
unavailable(struct blk_device *d, int status)
{
  d->state = DEV_UNAVAILABLE;
  d->in_recovery = 0;
  if (d->retired)
    d->quarantined = d->retired;
  event(d, "GUEST_ENTER_UNAVAILABLE", status, d->quarantined);
  while (d->head) {
    struct blk_req_msg *m = &d->head->msg;
    finish_head(d, m->attempt && m->op != BLK_OP_READ ? BLK_RES_UNKNOWN
                                                     : BLK_RES_UNAVAIL);
  }
  d->deadline = 0;
  wakeup(d);
}

// 触发故障冻结（DEV_FREEZING）：标记旧代 DMA 页为退役固定态、向旧驱动置 killed 并通知监护进程
static void
freeze(struct blk_device *d, int reason)
{
  if (!active(d) || !d->owner)
    return;
  if (d->state == DEV_STARTING)
    d->startup_failures++;
  d->state = DEV_FREEZING;
  d->recovery_start = r_time();
  d->deadline = 0;
  d->irq = 0;
  d->probe = 0;
  d->retired = DMA_PAGES;
  event(d, "GUEST_FREEZE", reason, d->retired);

  struct proc *p = d->owner;
  acquire(&p->lock);
  p->killed = 1;
  if (p->state == SLEEPING)
    p->state = RUNNABLE;
  release(&p->lock);
  notify_monitor(d->id);
}

// 进程退出统一钩子（由 proc.c:exit() 调用）：
// 1. 若为当前绑定块驱动：进入冻结并立即从用户页表解除 MMIO/DMA 映射，切入 DEV_REVOKING；
// 2. 若为 RecFS 原始卷服务：记录待回收 PID 并唤醒 drvinit 重启服务。
void
blk_proc_exit(struct proc *p)
{
  if ((p->caps & CAP_BLK_DRV) && valid_dev(p->blk_dev)) {
    struct blk_device *d = &devices[p->blk_dev];
    acquire(&d->lock);
    if (driver_matches(d, p)) {
      freeze(d, 0);
      // This driver cannot return to user mode. Only its user page table
      // held these aliases. Reclamation follows all TLB acknowledgements.
      acquire(&p->lock);
      vmunmap(p->pagetable, VMM_USER_BASE, 4, 0);
      release(&p->lock);
      d->owner = 0;
      d->state = DEV_REVOKING;
      event(d, "GUEST_REVOKE", 0, d->retired);
      wakeup(d);
    }
    release(&d->lock);
  }

  if (p->caps & CAP_RAW_VOL) {
    acquire(&monitor_lock);
    if (raw_pid == p->pid) {
      raw_dead_pid = raw_pid;
      raw_pid = 0;
      events |= 1U << BLK_EVENT_RECFS;
      wakeup(&events);
    }
    release(&monitor_lock);
  }
}

// 时钟中断周期回调：检查各设备在途请求或启动探测是否超过 REQUEST_BUDGET，超时则冻结触发恢复
void
blk_tick(void)
{
  uint64 now = r_time();
  for (int i = 0; i < BLK_DEVICES; i++) {
    struct blk_device *d = &devices[i];
    acquire(&d->lock);
    if (d->deadline && now >= d->deadline)
      freeze(d, -1);
    release(&d->lock);
  }
}

// PLIC 块设备中断上半部：先向硬件确认电平中断防止中断风暴，再置软件锁存位唤醒驱动
void
blk_irq(int id)
{
  if (!valid_dev(id))
    return;
  struct blk_device *d = &devices[id];
  acquire(&d->lock);
  // ACK the level-triggered line before completing the PLIC claim. Use a
  // software latch to bridge the driver checking its used ring and sleeping.
  uint32 irq = vmm_read(d->addr, VMM_IRQ_STATUS) & 3;
  if (irq) {
    vmm_write(d->addr, VMM_IRQ_ACK, irq);
    if (d->owner && active(d)) {
      d->irq |= irq;
      wakeup(&d->irq);
    }
  }
  release(&d->lock);
}

// 阻塞等待指定设备首次就绪（DEV_READY）或彻底降级（DEV_UNAVAILABLE），用于启动挂载同步
int
blk_wait_ready(int id)
{
  if (!valid_dev(id))
    return BLK_RES_DENIED;
  struct blk_device *d = &devices[id];
  acquire(&d->lock);
  while (d->state != DEV_READY && d->state != DEV_UNAVAILABLE)
    sleep(d, &d->lock);
  int result = d->state == DEV_READY ? BLK_RES_OK : BLK_RES_UNAVAIL;
  release(&d->lock);
  return result;
}

// 校验块操作类型与扇区数量是否符合协议上限（FLUSH 必须为 0 扇区，读写为 1..BLK_MAX_SECTORS）
static int
io_valid(uint op, uint sectors)
{
  if (op == BLK_OP_FLUSH)
    return sectors == 0;
  return (op == BLK_OP_READ || op == BLK_OP_WRITE) &&
         sectors > 0 && sectors <= BLK_MAX_SECTORS;
}

// 内核块代理同步 I/O 入口（供 FAT32/bcache 与 RecFS 原始卷调用）：
// 分配跨进程可见的直接映射请求与写副本页，入队等待当前或重放后的驱动结算。
int
blk_io(int id, uint op, uint64 lba, uint sectors, void *buffer)
{
  if (!valid_dev(id) || !io_valid(op, sectors) || (sectors && !buffer))
    return BLK_RES_DENIED;
  // xv6-k210 assigns every private kernel stack the same virtual address.
  // Keep cross-process queue records and buffers in directly mapped pages.
  struct blk_request *r = kalloc();
  if (!r)
    return BLK_RES_DENIED;
  memset(r, 0, sizeof(*r));
  uint bytes = sectors * BLK_SECTOR_SIZE;
  if (bytes) {
    r->data = kalloc();
    if (!r->data) {
      kfree(r);
      return BLK_RES_DENIED;
    }
    if (op == BLK_OP_WRITE)
      memmove(r->data, buffer, bytes);
  }

  struct blk_device *d = &devices[id];
  acquire(&d->lock);
  if (d->state == DEV_UNAVAILABLE) {
    r->status = BLK_RES_UNAVAIL;
  } else if (d->next_id == (uint64)-1 ||
             (sectors && (!d->capacity || lba >= d->capacity ||
                          sectors > d->capacity - lba))) {
    r->status = BLK_RES_DENIED;
  } else {
    r->msg.dev_id = id;
    r->msg.request_id = ++d->next_id;
    r->msg.op = op;
    r->msg.nr_sectors = sectors;
    r->msg.lba = lba;
    if (d->tail) {
      d->tail->next = r;
    } else {
      d->head = r;
      if (d->state == DEV_READY)
        d->deadline = r_time() + REQUEST_BUDGET;
    }
    d->tail = r;
    d->queued++;
    wakeup(d);
    while (!r->done)
      sleep(r, &d->lock);
  }
  release(&d->lock);
  int status = r->status;
  if (op == BLK_OP_READ && status == BLK_RES_OK)
    memmove(buffer, r->data, bytes);
  if (r->data)
    kfree(r->data);
  kfree(r);
  return status;
}

// 拉起或重启 RecFS 持久回执服务（仅当辅助盘 1 就绪且先回收旧服务僵尸进程后执行）
static int
spawn_raw(void)
{
  struct blk_device *d = &devices[1];
  acquire(&d->lock);
  int ready = d->state == DEV_READY || d->state == DEV_REPLAYING;
  release(&d->lock);

  acquire(&monitor_lock);
  int dead = raw_dead_pid;
  raw_dead_pid = 0;
  release(&monitor_lock);
  if (dead)
    proc_boot_reap(dead);
  if (!ready)
    return -1;

  acquire(&monitor_lock);
  if (!raw_pid) {
    int pid = proc_boot_spawn(BOOT_RECFSD, 0, CAP_BOOT_BUNDLE | CAP_RAW_VOL, 0, 0);
    if (pid > 0)
      raw_pid = pid;
  }
  int result = raw_pid ? raw_pid : -1;
  release(&monitor_lock);
  return result;
}

// sys_drv_spawn(id)：供监护进程（CAP_DRV_MGR）从内核只读启动包拉起新一代块驱动或 RecFS 服务
// 拉起块驱动前确认设备处于复位态（STATUS==0）、分配/校验 DMA 池并递增代际号 epoch。
uint64
sys_drv_spawn(void)
{
  int id;
  argint(0, &id);
  if (!(myproc()->caps & CAP_DRV_MGR))
    return -1;
  if (id == BLK_EVENT_RECFS)
    return spawn_raw();
  if (!valid_dev(id))
    return -1;

  struct blk_device *d = &devices[id];
  acquire(&d->lock);
  if ((d->state != DEV_INIT && d->state != DEV_STARTING) || d->owner) {
    release(&d->lock);
    return -1;
  }
#ifdef REC_BLK_FAULTS
  if (d->manual_wait) {
    release(&d->lock);
    return -1;
  }
#endif
  if (d->epoch == (uint32)-1 || (!d->dma.desc && dma_alloc(&d->dma) < 0)) {
    unavailable(d, -2);
    release(&d->lock);
    return -1;
  }
  if (vmm_read(d->addr, VMM_MAGIC) != 0x74726976 ||
      vmm_read(d->addr, VMM_DEVICE) != 2 || vmm_read(d->addr, VMM_VERSION) != 2 ||
      vmm_read(d->addr, VMM_STATUS) != 0) {
    dma_free(&d->dma);
    unavailable(d, -3);
    release(&d->lock);
    return -1;
  }
  d->epoch++;
  d->state = DEV_STARTING;
  d->deadline = r_time() + REQUEST_BUDGET;
  event(d, "GUEST_STARTING", 0, DMA_PAGES);
  int pid = proc_boot_spawn(BOOT_VIRTBLKD, id, CAP_BOOT_BUNDLE | CAP_BLK_DRV,
                            bind_driver, d);
  if (pid < 0) {
    dma_free(&d->dma);
    unavailable(d, -4);
  }
  release(&d->lock);
  return pid;
}

// sys_drv_wait_evt()：供监护进程 drvinit 阻塞等待下一个设备故障事件或 RecFS 退出事件
uint64
sys_drv_wait_evt(void)
{
  if (!(myproc()->caps & CAP_DRV_MGR))
    return -1;
  acquire(&monitor_lock);
  while (!events)
    sleep(&events, &monitor_lock);
  int id = 0;
  while (!(events & (1U << id)))
    id++;
  events &= ~(1U << id);
  release(&monitor_lock);
  return id;
}

// sys_drv_recover(id)：在可调度进程上下文执行核心热恢复流水线
// 严格顺序：等旧驱动退出并回收 -> 全核同步 TLB Shootdown -> 写 STATUS=0 并轮询确认复位
//          -> 先为下一代分配互斥新 DMA 池再释放退役旧 DMA 页 -> 转入 DEV_STARTING（或对照策略）。
uint64
sys_drv_recover(void)
{
  int id;
  argint(0, &id);
  if (!valid_dev(id) || !(myproc()->caps & CAP_DRV_MGR))
    return -1;

  struct blk_device *d = &devices[id];
  acquire(&d->lock);
#ifdef REC_BLK_FAULTS
  if (d->state == DEV_STARTING && !d->owner && !d->manual_wait) {
    release(&d->lock);
    return 0;
  }
#endif
  if (d->in_recovery || (d->state != DEV_FREEZING && d->state != DEV_REVOKING)) {
    release(&d->lock);
    return -1;
  }
  d->in_recovery = 1;
  while (d->owner)
    sleep(d, &d->lock);
  int old_pid = d->owner_pid;
  d->owner_pid = 0;
  release(&d->lock);

  if (old_pid)
    proc_boot_reap(old_pid);
  int synced = blk_tlb_shootdown();
  acquire(&d->lock);
  if (synced != 0) {
    unavailable(d, -5);
    release(&d->lock);
    return -1;
  }
  event(d, "GUEST_TLB_ACK", 0, d->retired);
  d->state = DEV_RESETTING;
  event(d, "GUEST_ENTER_RESET", 0, d->retired);
  int stall = 0;
#ifdef REC_BLK_FAULTS
  stall = d->stall_reset;
  d->stall_reset = 0;
#endif
  release(&d->lock);

  // Do not poll with interrupts disabled. For the emulated non-acknowledging
  // device, avoid a synchronous MMIO write that waits for a held NBD request.
  uint64 expires = r_time() + RESET_BUDGET;
  if (!stall) {
    vmm_fence();
    vmm_write(d->addr, VMM_STATUS, 0);
    vmm_fence();
  }
  while ((stall || vmm_read(d->addr, VMM_STATUS) != 0) && r_time() < expires)
    yield();

  acquire(&d->lock);
  if (stall || vmm_read(d->addr, VMM_STATUS) != 0) {
    unavailable(d, -6);
    release(&d->lock);
    return -1;
  }
  event(d, "GUEST_RESET_CONFIRMED", 0, d->retired);

  struct dma_pool replacement = {0};
  int exhausted = d->startup_failures >= MAX_ATTEMPTS ||
                  (d->head && d->head->msg.attempt >= MAX_ATTEMPTS);
  // Keep the old pages pinned while reserving the replacement, so adjacent
  // generations always use disjoint physical pages.
  if (!exhausted && dma_alloc(&replacement) < 0)
    exhausted = 1;
  dma_free(&d->dma);
  d->retired = 0;
  d->freed += DMA_PAGES;
  d->taken = 0;
  d->dma = replacement;
  event(d, "GUEST_DMA_FREE", 0, DMA_PAGES);
  if (exhausted) {
    unavailable(d, -7);
    release(&d->lock);
    return -1;
  }
  d->in_recovery = 0;
  d->state = DEV_STARTING;
#ifdef REC_BLK_FAULTS
  if ((d->policy == BLK_FAULT_MANUAL || d->policy == BLK_FAULT_DISCARD) &&
      d->head && d->head->msg.attempt) {
    int status = d->head->msg.op == BLK_OP_READ ? BLK_RES_DENIED : BLK_RES_UNKNOWN;
    event(d, "GUEST_DROP", status, 0);
    finish_head(d, status);
  }
  if (d->policy == BLK_FAULT_MANUAL) {
    d->manual_wait = 1;
    d->deadline = 0;
    event(d, "GUEST_MANUAL_WAIT", 0, 0);
    release(&d->lock);
    return -1;
  }
#endif
  release(&d->lock);
  return 0;
}

// sys_drv_ready(phase, cfg_addr)：驱动启动两阶段握手接口
// phase=0：内核向新驱动下发本代 DMA 物理基址与 epoch；
// phase=1：驱动协商 VirtIO v2 完毕后上报参数，内核逐项核验寄存器状态与容量，随后开放扇区 0 探测读。
uint64
sys_drv_ready(void)
{
  uint64 addr;
  int phase;
  argint(0, &phase);
  argaddr(1, &addr);
  struct proc *p = myproc();
  if (!(p->caps & CAP_BLK_DRV) || !valid_dev(p->blk_dev))
    return -1;

  struct blk_driver_config cfg = {0};
  if (phase == 1 && read_user(p, &cfg, addr, sizeof(cfg)) < 0)
    return -1;
  struct blk_device *d = &devices[p->blk_dev];
  acquire(&d->lock);
  if (!driver_matches(d, p) || d->state != DEV_STARTING || d->probe) {
    release(&d->lock);
    return -1;
  }
  int result = -1;
  if (phase == 0) {
    cfg.desc_pa = (uint64)d->dma.desc;
    cfg.used_pa = (uint64)d->dma.used;
    cfg.data_pa = (uint64)d->dma.data;
    cfg.epoch = d->epoch;
    result = write_user(p, addr, &cfg, sizeof(cfg));
  } else if (phase == 1 && cfg.epoch == d->epoch && cfg.features == VMM_F_FLUSH &&
             cfg.desc_pa == (uint64)d->dma.desc && cfg.used_pa == (uint64)d->dma.used &&
             cfg.data_pa == (uint64)d->dma.data && cfg.capacity &&
             cfg.capacity == vmm_capacity(d->addr) &&
             (!d->capacity || cfg.capacity == d->capacity) &&
             vmm_read(d->addr, VMM_QUEUE_READY) == 1 &&
             vmm_read(d->addr, VMM_STATUS) ==
             (VMM_ACKNOWLEDGE | VMM_DRIVER | VMM_FEATURES_OK | VMM_DRIVER_OK)) {
    d->capacity = cfg.capacity;
    d->probe = 1;
    d->deadline = r_time() + REQUEST_BUDGET;
    result = 0;
  }
  release(&d->lock);
  return result;
}

// 判断当前设备是否有一笔待驱动取走的探测读或代理队首逻辑请求
static int
may_receive(struct blk_device *d)
{
  return (d->state == DEV_STARTING && d->probe == 1) ||
         ((d->state == DEV_READY || d->state == DEV_REPLAYING) &&
          d->head && !d->taken);
}

// sys_drv_recv(msg_addr)：用户态驱动阻塞领取下一笔请求（启动探测读或队首正常/重放请求）
// 领取写请求时由内核将代理保管的原数据副本拷贝到本代 DMA 数据页，并递增 attempt。
uint64
sys_drv_recv(void)
{
  uint64 addr;
  argaddr(0, &addr);
  struct proc *p = myproc();
  if (!(p->caps & CAP_BLK_DRV) || !valid_dev(p->blk_dev))
    return -1;

  struct blk_device *d = &devices[p->blk_dev];
  acquire(&d->lock);
  while (driver_matches(d, p) && active(d) && !may_receive(d))
    if (wait_driver(d, p, d) < 0)
      break;
  if (!driver_running(d, p)) {
    release(&d->lock);
    return -1;
  }

  struct blk_req_msg msg = { .dev_id = d->id, .epoch = d->epoch,
                             .attempt = 1, .op = BLK_OP_READ, .nr_sectors = 1 };
  if (d->state == DEV_STARTING) {
    d->probe = 2;
  } else {
    struct blk_request *r = d->head;
    r->msg.epoch = d->epoch;
    r->msg.attempt++;
    msg = r->msg;
    d->taken = 1;
    d->deadline = r_time() + REQUEST_BUDGET;
    if (msg.op == BLK_OP_WRITE)
      memmove(d->dma.data, r->data, msg.nr_sectors * BLK_SECTOR_SIZE);
    if (d->state == DEV_REPLAYING)
      event(d, "GUEST_REPLAY", 0, DMA_PAGES);
#ifdef REC_BLK_FAULTS
    int arm = d->arm;
    if (arm && ((arm != BLK_FAULT_CPL && arm != BLK_FAULT_RESET_TIMEOUT) ||
                msg.op == BLK_OP_WRITE) &&
               (arm != BLK_FAULT_READ_ERROR || msg.op == BLK_OP_READ)) {
      msg.reserved = arm;
      d->arm = BLK_FAULT_NONE;
      if (arm == BLK_FAULT_RESET_TIMEOUT)
        d->stall_reset = 1;
      event(d, "GUEST_FAULT", arm, DMA_PAGES);
    }
#endif
  }
  vmm_fence();
  int result = write_user(p, addr, &msg, sizeof(msg));
  if (result < 0)
    freeze(d, -2);
  release(&d->lock);
  return result;
}

// sys_drv_wait_irq()：用户态驱动阻塞等待内核 PLIC 转发并锁存的本设备中断位图
uint64
sys_drv_wait_irq(void)
{
  struct proc *p = myproc();
  if (!(p->caps & CAP_BLK_DRV) || !valid_dev(p->blk_dev))
    return -1;
  struct blk_device *d = &devices[p->blk_dev];
  acquire(&d->lock);
  while (driver_matches(d, p) && active(d) && !d->irq)
    if (wait_driver(d, p, &d->irq) < 0)
      break;
  int result = -1;
  if (driver_running(d, p)) {
    result = d->irq;
    d->irq = 0;
  }
  release(&d->lock);
  return result;
}

// 将设备切入 DEV_READY 常规服务态，结算本次热恢复耗时并唤醒等待挂载或排队的调用方
static void
ready(struct blk_device *d)
{
  d->state = DEV_READY;
  if (d->recovery_start) {
    d->recovery_time = r_time() - d->recovery_start;
    d->recovery_start = 0;
    d->recoveries++;
  }
  event(d, "GUEST_READY", 0, DMA_PAGES);
  if (d->id == 1)
    notify_monitor(BLK_EVENT_RECFS);
  wakeup(d);
}

// 校验驱动上报的完成消息是否严格匹配期望的逻辑请求号、尝试号、状态码与字节长度
static int
valid_completion(struct blk_cpl_msg *msg, struct blk_req_msg *expected)
{
  uint bytes = expected->nr_sectors * BLK_SECTOR_SIZE;
  if (msg->request_id != expected->request_id || msg->attempt != expected->attempt)
    return 0;
  if (msg->status == BLK_RES_OK)
    return msg->completed_bytes == bytes;
  if (msg->completed_bytes != 0)
    return 0;
  return expected->op == BLK_OP_READ ? msg->status == BLK_RES_DENIED
                                     : msg->status == BLK_RES_UNKNOWN;
}

// sys_drv_complete(cpl_addr)：用户态驱动上报完成结果
// 仅当 (进程, dev_id, epoch, request_id, attempt) 全部匹配时才结算一次；
// 任何旧代际、旧尝试或重复完成均会被拒绝并记录 GUEST_REJECT_CPL 审计事件。
uint64
sys_drv_complete(void)
{
  struct proc *p = myproc();
  uint64 addr;
  argaddr(0, &addr);
  struct blk_cpl_msg msg;
  if (read_user(p, &msg, addr, sizeof(msg)) < 0 || msg.dev_id >= BLK_DEVICES)
    return -1;
  struct blk_device *d = &devices[msg.dev_id];
  acquire(&d->lock);
  int accepted = 0;
  if (driver_matches(d, p) && msg.epoch == d->epoch && d->state == DEV_STARTING &&
      d->probe == 2) {
    struct blk_req_msg expected = { .attempt = 1, .op = BLK_OP_READ, .nr_sectors = 1 };
    if (valid_completion(&msg, &expected)) {
      accepted = 1;
      if (msg.status == BLK_RES_OK) {
        d->startup_failures = 0;
        d->probe = 0;
        d->deadline = d->head ? r_time() + REQUEST_BUDGET : 0;
        if (d->head && d->head->msg.attempt)
          d->state = DEV_REPLAYING;
        else
          ready(d);
      } else {
        freeze(d, -3);
      }
    }
  } else if (driver_matches(d, p) && msg.epoch == d->epoch &&
             (d->state == DEV_READY || d->state == DEV_REPLAYING) &&
             d->head && d->taken && valid_completion(&msg, &d->head->msg)) {
    accepted = 1;
    if (msg.status == BLK_RES_OK && d->head->msg.op == BLK_OP_READ) {
      vmm_fence();
      memmove(d->head->data, d->dma.data, msg.completed_bytes);
    }
    if (d->state == DEV_REPLAYING)
      event(d, "GUEST_COMPLETE", msg.status, DMA_PAGES);
    finish_head(d, msg.status);
    if (d->state == DEV_REPLAYING)
      ready(d);
  }
  if (!accepted) {
    d->rejected++;
    write_event(d, "GUEST_REJECT_CPL", -1, d->retired, &msg);
  }
  release(&d->lock);
  return accepted ? 0 : -1;
}

// sys_blk_stat(id, snap_addr)：原子导出设备当前状态快照，供 drvtop 与自动测试查询
uint64
sys_blk_stat(void)
{
  int id;
  uint64 addr;
  argint(0, &id);
  argaddr(1, &addr);
  if (!valid_dev(id))
    return -1;
  struct blk_device *d = &devices[id];
  acquire(&d->lock);
  struct blk_snapshot snap = {
    .request_id = d->head ? d->head->msg.request_id : 0,
    .capacity = d->capacity,
    .recovery_time = d->recovery_time,
    .state = d->state, .epoch = d->epoch,
    .attempt = d->head ? d->head->msg.attempt : 0,
    .queued = d->queued, .retired_pages = d->retired,
    .quarantined_pages = d->quarantined, .freed_pages = d->freed,
    .rejected = d->rejected, .recoveries = d->recoveries, .driver_pid = d->owner_pid,
  };
  release(&d->lock);
  return write_user(myproc(), addr, &snap, sizeof(snap));
}

// sys_blk_raw_io(op, lba, sectors, addr)：供持 CAP_RAW_VOL 的 RecFS 服务读写辅助盘 1（原始卷）
uint64
sys_blk_raw_io(void)
{
  int op, sectors;
  uint64 lba, addr;
  argint(0, &op);
  argaddr(1, &lba);
  argint(2, &sectors);
  argaddr(3, &addr);
  struct proc *p = myproc();
  if (!(p->caps & CAP_RAW_VOL) || !io_valid(op, sectors))
    return BLK_RES_DENIED;
  if (op == BLK_OP_FLUSH)
    return blk_io(1, op, 0, 0, 0);

  char *buf = kalloc();
  if (!buf)
    return BLK_RES_DENIED;
  uint bytes = sectors * BLK_SECTOR_SIZE;
  int status = BLK_RES_DENIED;
  if (op == BLK_OP_READ || read_user(p, buf, addr, bytes) == 0) {
    status = blk_io(1, op, lba, sectors, buf);
    if (status == BLK_RES_OK && op == BLK_OP_READ && write_user(p, addr, buf, bytes) < 0)
      status = BLK_RES_DENIED;
  }
  kfree(buf);
  return status;
}

// sys_blk_fault(id, mode)：仅在 LAB=1 实验构建下启用，用于挂载一次性故障注入或切换恢复对照策略
uint64
sys_blk_fault(void)
{
#ifdef REC_BLK_FAULTS
  int id, mode;
  argint(0, &id);
  argint(1, &mode);
  if (!valid_dev(id) || mode < BLK_FAULT_NONE || mode > BLK_FAULT_REPLAY)
    return -1;
  struct blk_device *d = &devices[id];
  acquire(&d->lock);
  if (d->state != DEV_READY) {
    release(&d->lock);
    return -1;
  }
  if (mode == BLK_FAULT_KILL)
    freeze(d, mode);
  else if (mode >= BLK_FAULT_MANUAL)
    d->policy = mode;
  else
    d->arm = mode;
  release(&d->lock);
  return 0;
#else
  return -1;
#endif
}
