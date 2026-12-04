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

// QEMU virt has a 10 MHz timebase shared by all harts.
#define REQUEST_BUDGET 20000000UL
#define RESET_BUDGET    4000000UL
#define MAX_ATTEMPTS    3
#define DMA_PAGES       3

struct dma_pool {
  void *desc;
  void *used;
  void *data;
};

struct blk_request {
  struct blk_req_msg msg;
  struct blk_request *next;
  void *data;
  int status;
  int done;
};

// One device lock covers both recovery and its entire proxy queue. Proc
// locks are acquired below it, and sleep atomically releases the device lock.
struct blk_device {
  struct spinlock lock;
  struct dma_pool dma;
  struct blk_request *head;
  struct blk_request *tail;
  struct proc *owner;
  uint64 addr;
  uint64 phys_addr;
  uint64 capacity;
  uint64 next_id;
  uint64 deadline;
  uint64 recovery_start;
  uint64 recovery_time;
  uint32 epoch;
  uint32 state;
  uint32 queued;
  uint32 retired;
  uint32 quarantined;
  uint32 freed;
  uint32 rejected;
  uint32 recoveries;
  uint32 startup_failures;
  int id;
  int owner_pid;
  int taken;
  int irq;
  int probe;
  int in_recovery;
#ifdef REC_BLK_FAULTS
  int arm;
  int stall_reset;
  int policy;
  int manual_wait;
#endif
};

static struct blk_device devices[BLK_DEVICES];
static struct spinlock monitor_lock;
static struct spinlock event_lock;
static uint32 events;
static uint32 sequence;
static int raw_pid;
static int raw_dead_pid;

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

static void
event(struct blk_device *d, char *name, int status, uint32 pages)
{
  write_event(d, name, status, pages, 0);
}

static void
notify_monitor(int id)
{
  acquire(&monitor_lock);
  events |= 1U << id;
  wakeup(&events);
  release(&monitor_lock);
}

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

static int
valid_dev(int id)
{
  return id >= 0 && id < BLK_DEVICES;
}

static int
active(struct blk_device *d)
{
  return d->state == DEV_READY || d->state == DEV_REPLAYING ||
         d->state == DEV_STARTING;
}

static int
driver_matches(struct blk_device *d, struct proc *p)
{
  return (p->caps & CAP_BLK_DRV) && p->blk_dev == d->id &&
         p->blk_epoch == d->epoch && p == d->owner;
}

static int
driver_running(struct blk_device *d, struct proc *p)
{
  acquire(&p->lock);
  int killed = p->killed;
  release(&p->lock);
  return !killed && driver_matches(d, p) && active(d);
}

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

static int
read_user(struct proc *p, void *dst, uint64 addr, uint n)
{
  if (addr >= p->sz || n > p->sz - addr)
    return -1;
  return copyin(p->pagetable, dst, addr, n);
}

static int
write_user(struct proc *p, uint64 addr, void *src, uint n)
{
  if (addr >= p->sz || n > p->sz - addr)
    return -1;
  return copyout(p->pagetable, addr, src, n);
}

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

static int
io_valid(uint op, uint sectors)
{
  if (op == BLK_OP_FLUSH)
    return sectors == 0;
  return (op == BLK_OP_READ || op == BLK_OP_WRITE) &&
         sectors > 0 && sectors <= BLK_MAX_SECTORS;
}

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

static int
may_receive(struct blk_device *d)
{
  return (d->state == DEV_STARTING && d->probe == 1) ||
         ((d->state == DEV_READY || d->state == DEV_REPLAYING) &&
          d->head && !d->taken);
}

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
