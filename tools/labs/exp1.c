#include "host.h"
#include "kernel/include/blockipc.h"

static inline void vmm_fence(void);
static uint32 vmm_read(uint64, uint);
static void vmm_write(uint64, uint, uint32);
#include "kernel/include/virtio_split.h"

static uint32 regs[128], offered[2], selected[2];
static struct vmm_desc desc[VMM_QUEUE_SIZE];
static struct vmm_avail avail;
static struct vmm_used used;
static struct vmm_header header;
static uchar result;
static struct vmm_queue q;
static int refuse, confirmed, fences, notifications, submitting;
static uint16 fence_idx[8];

static inline void vmm_fence(void)
{
  CHECK(fences < 8);
  if (submitting && !fences) {
    CHECK(avail.ring[avail.idx % VMM_QUEUE_SIZE] == 0);
    CHECK(desc[0].len == sizeof(header) && desc[2].len == 1 && result == 0xff);
  }
  fence_idx[fences++] = avail.idx;
}

static uint32 vmm_read(uint64 base, uint off)
{
  CHECK(base == q.base && off % 4 == 0 && off / 4 < 128);
  if (off == VMM_DEV_FEAT)
    return offered[regs[VMM_DEV_SEL / 4]];
  if (off == VMM_STATUS && (regs[off / 4] & VMM_FEATURES_OK))
    confirmed = 1;
  return regs[off / 4];
}

static void vmm_write(uint64 base, uint off, uint32 value)
{
  CHECK(base == q.base && off % 4 == 0 && off / 4 < 128);
  if (off == VMM_DEV_SEL || off == VMM_DRV_SEL)
    CHECK(value < 2);
  if (off == VMM_DRV_FEAT) {
    CHECK(regs[VMM_STATUS / 4] == (VMM_ACKNOWLEDGE | VMM_DRIVER));
    selected[regs[VMM_DRV_SEL / 4]] = value;
  }
  if (off == VMM_STATUS) {
    uint32 old = regs[off / 4];
    CHECK((old == 0 && value == 1) || (old == 1 && value == 3) ||
          (old == 3 && value == 11) || (old == 11 && value == 15));
    if (value & VMM_DRIVER_OK)
      CHECK(regs[VMM_QUEUE_READY / 4] == 1);
    if (refuse)
      value &= ~VMM_FEATURES_OK;
  }
  if (off == VMM_QUEUE_READY)
    CHECK(confirmed && fences && value == 1);
  if (off == VMM_NOTIFY) {
    CHECK(value == 0 && fences >= 2 && fence_idx[fences - 1] == avail.idx);
    notifications++;
  }
  regs[off / 4] = value;
}

static void reset(void)
{
  memset(regs, 0, sizeof(regs));
  memset(selected, 0, sizeof(selected));
  memset(&avail, 0xff, sizeof(avail));
  memset(desc, 0xff, sizeof(desc));
  memset(&header, 0xff, sizeof(header));
  memset(&used, 0, sizeof(used));
  result = refuse = confirmed = fences = notifications = submitting = 0;
  q = (struct vmm_queue){ .base = 0x4000, .desc = desc, .avail = &avail,
    .used = &used, .header = &header, .result = &result, .seen = 42,
    .desc_pa = 0x100002000ULL, .used_pa = 0x200009000ULL, .data_pa = 0x300005000ULL };
  regs[VMM_MAGIC / 4] = 0x74726976;
  regs[VMM_VERSION / 4] = regs[VMM_DEVICE / 4] = 2;
  regs[VMM_QUEUE_MAX / 4] = VMM_QUEUE_SIZE;
  offered[0] = VMM_F_FLUSH | 0x80000000U;
  offered[1] = VMM_F_VERSION1 | 0x10;
}

static uint64 address(uint off)
{
  return regs[off / 4] | ((uint64)regs[off / 4 + 1] << 32);
}

static void basic(void)
{
  reset();
  CHECK(vmm_start(&q) == 0);
  CHECK(selected[0] == VMM_F_FLUSH && selected[1] == VMM_F_VERSION1);
  CHECK(regs[VMM_STATUS / 4] == 15 && regs[VMM_QUEUE_NUM / 4] == VMM_QUEUE_SIZE);
  CHECK(address(VMM_DESC_LO) == q.desc_pa && address(VMM_USED_LO) == q.used_pa);
  CHECK(address(VMM_AVAIL_LO) == q.desc_pa + VMM_AVAIL_OFF);
  CHECK(!avail.flags && !avail.idx && !q.seen);
  for (int i = 0; i < 12; ++i) {
    reset();
    switch (i) {
      case 0: offered[0] |= VMM_F_RO; break;
      case 1: offered[0] = 0; break;
      case 2: offered[1] = 0; break;
      case 3: refuse = 1; break;
      case 4: regs[VMM_QUEUE_MAX / 4]--; break;
      case 5: regs[VMM_QUEUE_READY / 4] = 1; break;
      case 6: q.data_pa++; break;
      case 7: regs[VMM_VERSION / 4] = 1; break;
      case 8: regs[VMM_MAGIC / 4] = 0; break;
      case 9: regs[VMM_DEVICE / 4] = 1; break;
      case 10: q.desc_pa++; break;
      case 11: q.used_pa++; break;
    }
    CHECK(vmm_start(&q) == -1 && !(regs[VMM_STATUS / 4] & VMM_DRIVER_OK));
  }
}

static void advanced(void)
{
  for (uint op = BLK_OP_READ; op <= BLK_OP_FLUSH; ++op) {
    reset();
    uint16 start = op == BLK_OP_WRITE ? 65535 : 13;
    avail.idx = start;
    submitting = 1;
    int flush = op == BLK_OP_FLUSH;
    vmm_submit(&q, op, 0x100000042ULL, flush ? 0 : 1024);
    CHECK(notifications == 1 && fence_idx[0] == start);
    CHECK(avail.idx == (uint16)(start + 1) && avail.ring[start % VMM_QUEUE_SIZE] == 0);
    CHECK(header.type == (flush ? VMM_T_FLUSH : op == BLK_OP_READ ? VMM_T_IN : VMM_T_OUT));
    CHECK(!header.reserved && header.sector == (flush ? 0 : 0x100000042ULL));
    CHECK(desc[0].addr == q.desc_pa + VMM_HDR_OFF && desc[0].len == sizeof(header));
    CHECK(desc[0].flags == VMM_DESC_NEXT && desc[0].next == (flush ? 2 : 1));
    if (!flush) {
      CHECK(desc[1].addr == q.data_pa && desc[1].len == 1024 && desc[1].next == 2);
      CHECK(desc[1].flags == (VMM_DESC_NEXT | (op == BLK_OP_READ ? VMM_DESC_WRITE : 0)));
    }
    CHECK(desc[2].addr == q.desc_pa + VMM_RESULT_OFF && desc[2].len == 1);
    CHECK(desc[2].flags == VMM_DESC_WRITE && result == 0xff);
  }
}

static void challenge(void)
{
  reset();
  q.seen = used.idx = 65535;
  CHECK(vmm_poll(&q, BLK_OP_READ, 512) == VMM_PENDING && q.seen == 65535);
  used.idx = 0;
  used.ring[7].len = 513;
  CHECK(vmm_poll(&q, BLK_OP_READ, 512) == VMM_IO_OK && !q.seen && fences);
  CHECK(vmm_poll(&q, BLK_OP_READ, 512) == VMM_PENDING);
  for (uint op = BLK_OP_READ; op <= BLK_OP_FLUSH; ++op) {
    for (int i = 0; i < 7; ++i) {
      reset();
      uint bytes = op == BLK_OP_FLUSH ? 0 : 1024;
      q.seen = 9;
      used.idx = i == 1 ? 11 : 10;
      used.ring[1].id = i == 2 ? 3 : 0;
      used.ring[1].len = i == 3 ? 0 : op == BLK_OP_READ ? bytes + 1 : 1;
      result = i == 4 ? 0xff : i == 5 ? 1 : i == 6 ? 2 : 0;
      int expected = !i ? VMM_IO_OK : i >= 5 ? VMM_IO_ERROR : VMM_MALFORMED;
      CHECK(vmm_poll(&q, op, bytes) == expected);
      if (expected != VMM_MALFORMED)
        CHECK(q.seen == 10);
    }
  }
}
