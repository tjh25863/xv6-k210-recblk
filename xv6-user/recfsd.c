// RecFS 用户态持久回执追加日志守护进程（recfsd）。
// 运行在独立进程中，通过 blk_raw_io 直接操作第二个可恢复块设备（dev1），
// 通过 recfs_ipc 向客户端提供严格串行化的两阶段落盘与幂等去重语义：
//   1. Prepare 写盘 + FLUSH #1 -> Commit 写盘（绑定 prepare_crc）+ FLUSH #2 -> 返回回执；
//   2. 相同 OpKey 重试且载荷完全一致时返回原回执，载荷不同则返回 RECFS_CONFLICT；
//   3. 启动扫描或写盘出现任何校验/IO 异常时执行 fail-closed，降级为只读模式拒绝新写入。
#ifndef RECBLK_HOST_TEST
#include "xv6-user/user.h"
#endif
#include "kernel/include/blockipc.h"
#include "xv6-user/recfs_disk.h"
#ifndef RECBLK_HOST_TEST
#include "xv6-user/recfs_output.h"
#endif

// 编译开关：默认开启 OpKey 幂等去重；定义 RECBLK_RECFS_NO_DEDUP 时构成无去重反例对照组。
#ifdef RECBLK_RECFS_NO_DEDUP
static const int deduplicate = 0;
#else
static const int deduplicate = 1;
#endif

// 内存回执索引项：仅保存已提交记录的元数据与摘要，载荷本身保留在盘面 Prepare 扇区中。
struct receipt {
  struct recfs_key key;
  uint64 offset;
  uint32 length;
  uint32 payload_crc;
  uint32 prepare_crc;
};

static struct receipt receipts[RECFS_LOG_CAP_MAX]; // 已提交回执的内存顺序表（下标即 slot）
static uint32 count;                               // 当前已提交的日志槽总数（下一新事务号为 count + 1）
static uint64 end_offset;                          // 逻辑追加流当前总字节长度（下一条记录的起始偏移）
static uint32 capacity;                            // 从超块读取的卷日志容量上限
static int readonly;                               // fail-closed 只读标志：扫描失败或落盘异常后置 1

// 检查连续 size 字节是否全为 0（用于识别未提交的空 Commit 扇区及校验非全零 UUID）。
static int
all_zero(const void *ptr, uint size)
{
  const uint8 *p = ptr;
  while (size--)
    if (*p++)
      return 0;
  return 1;
}

// 计算标准 IEEE 802.3 CRC32（反射多项式 0xedb88320）。
static uint32
checksum(const void *ptr, uint size)
{
  const uint8 *p = ptr;
  uint32 crc = ~0U;
  while (size--) {
    crc ^= *p++;
    for (int i = 0; i < 8; i++)
      crc = (crc >> 1) ^ (0xedb88320U & -(crc & 1));
  }
  return ~crc;
}

// 计算单个 512 字节盘面结构体前 508 字节（不含末尾 4 字节 crc 字段）的校验和。
static uint32
record_checksum(const void *ptr)
{
  return checksum(ptr, RECFS_SECTOR_SIZE - sizeof(uint32));
}

// 计算第 slot 个日志槽对应的 Prepare 扇区物理 LBA（其配对 Commit 位于 prepare_sector + 1）。
static uint64
prepare_sector(uint32 slot)
{
  return RECFS_LOG_START + 2UL * slot;
}

// 比较两个 OpKey 三元组是否完全相等。
static int
same_key(const struct recfs_key *a, const struct recfs_key *b)
{
  return a->client == b->client && a->session == b->session && a->seq == b->seq;
}

// 在已提交回执表中线性查找指定 OpKey，找到返回槽位号，否则返回 -1。
static int
find_key(const struct recfs_key *key)
{
  for (uint32 slot = 0; slot < count; slot++)
    if (same_key(key, &receipts[slot].key))
      return slot;
  return -1;
}

// 严格校验 Prepare 扇区：检查魔数、版本、连续 txn 与 offset、非零 OpKey、长度边界、载荷 CRC 及整扇区 CRC。
static int
valid_prepare(const struct recfs_prepare *prepare, uint32 slot, uint64 offset)
{
  return prepare->magic == RECFS_PREPARE_MAGIC && prepare->version == RECFS_VERSION &&
         prepare->txn == slot + 1 && prepare->offset == offset &&
         prepare->key.client && prepare->key.session && prepare->key.seq &&
         prepare->length && prepare->length <= RECFS_PAYLOAD_MAX &&
         checksum(prepare->payload, prepare->length) == prepare->payload_crc &&
         record_checksum(prepare) == prepare->crc;
}

// 严格校验 Commit 扇区并与配对 Prepare 进行交叉绑定验证（含 prepare_crc 与整扇区 CRC）。
static int
valid_commit(const struct recfs_commit *commit, const struct recfs_prepare *prepare)
{
  return commit->magic == RECFS_COMMIT_MAGIC && commit->version == RECFS_VERSION &&
         commit->txn == prepare->txn && same_key(&commit->key, &prepare->key) &&
         commit->offset == prepare->offset && commit->length == prepare->length &&
         commit->prepare_crc == prepare->crc &&
         record_checksum(commit) == commit->crc;
}

// 将已验证提交的 Prepare 摘要登记到内存回执表，并前推逻辑尾偏移 end_offset。
static void
remember(const struct recfs_prepare *prepare)
{
  struct receipt *receipt = &receipts[count++];
  receipt->key = prepare->key;
  receipt->offset = prepare->offset;
  receipt->length = prepare->length;
  receipt->payload_crc = prepare->payload_crc;
  receipt->prepare_crc = prepare->crc;
  end_offset += prepare->length;
}

// 启动恢复扫描：先验证 LBA 0 超块，再顺序遍历日志槽重建已提交前缀。
// 语义要点：
//   - Commit 扇区全零即视为进入未提交尾部（tail = 1），自动忽略 after-prepare 崩溃遗留的孤立 Prepare；
//   - 若尾部之后又出现非全零 Commit（空洞后乱序提交），或任一已提交槽校验/去重失败，返回 -1 触发只读降级。
static int
scan_volume(void)
{
  struct recfs_super super;
  struct recfs_prepare prepare;
  struct recfs_commit commit;
  int tail = 0;

  if (blk_raw_io(BLK_OP_READ, 0, 1, &super) != BLK_RES_OK ||
      super.magic != RECFS_SUPER_MAGIC || super.version != RECFS_VERSION ||
      super.log_start != RECFS_LOG_START || !super.log_cap ||
      super.log_cap > RECFS_LOG_CAP_MAX || all_zero(super.uuid, sizeof(super.uuid)) ||
      record_checksum(&super) != super.crc)
    return -1;

  capacity = super.log_cap;
  for (uint32 slot = 0; slot < capacity; slot++) {
    uint64 sector = prepare_sector(slot);
    if (blk_raw_io(BLK_OP_READ, sector + 1, 1, &commit) != BLK_RES_OK)
      return -1;
    if (all_zero(&commit, sizeof(commit))) {
      tail = 1;
      continue;
    }
    if (tail || blk_raw_io(BLK_OP_READ, sector, 1, &prepare) != BLK_RES_OK ||
        !valid_prepare(&prepare, slot, end_offset) || !valid_commit(&commit, &prepare) ||
        (deduplicate && find_key(&prepare.key) >= 0))
      return -1;
    remember(&prepare);
  }
  return 0;
}

// 将内存索引中指定槽位的规范回执字段回填至 IPC 响应消息。
static void
fill_receipt(struct recfs_message *message, uint32 slot)
{
  const struct receipt *receipt = &receipts[slot];
  message->offset = receipt->offset;
  message->length = receipt->length;
  message->txn = slot + 1;
  message->payload_crc = receipt->payload_crc;
}

// 下发 dev1 写屏障（BLK_OP_FLUSH）；开启故障测试编译时同步记录刷盘阶段与耗时滴答数。
static int
flush(uint phase, uint64 txn)
{
#ifdef REC_BLK_FAULTS
  uint start = uptime();
#endif
  int status = blk_raw_io(BLK_OP_FLUSH, 0, 0, 0);
#ifdef REC_BLK_FAULTS
  if (status == BLK_RES_OK) {
    uint elapsed = (uint)uptime() - start;
    char line[96];
    char *end = recfs_decimal(recfs_text(line, "[RECFS_FLUSH] phase="), phase);
    end = recfs_decimal(recfs_text(end, " txn="), txn);
    end = recfs_decimal(recfs_text(end, " ticks="), elapsed);
    *end++ = '\n';
    write(1, line, end - line);
  }
#endif
  return status;
}

#ifndef RECBLK_HOST_TEST
// 故障注入辅助：输出结构化崩溃事件日志后立即 exit(1)，由 drvinit 自动拉起新 recfsd 实例。
static void
crash_after(const char *event, const struct recfs_prepare *prepare)
{
  struct recfs_message message;
  message.offset = prepare->offset;
  message.length = prepare->length;
  message.txn = prepare->txn;
  message.payload_crc = prepare->payload_crc;
  recfs_receipt_event(event, &message);
  exit(1);
}

#endif

// 执行新记录的两阶段持久化追加：
//   阶段 1：写入 Prepare 扇区 -> flush(1)（在此崩溃不会对外生效，重启后被安全覆写）；
//   阶段 2：写入绑定 prepare.crc 的 Commit 扇区 -> flush(2)（落盘即生效，重启后可幂等取回）；
//   两道屏障全部成功后才更新内存索引并返回回执；若中途 I/O 失败则置 readonly = 1 防止不确定状态扩散。
static int
append(struct recfs_message *message)
{
  struct recfs_prepare prepare;
  struct recfs_commit commit;
  uint64 sector = prepare_sector(count);

  if (readonly)
    return RECFS_READ_ONLY;
  if (count == capacity)
    return RECFS_FULL;

  // 组装 Prepare 扇区并计算载荷 CRC 与整扇区 CRC。
  memset(&prepare, 0, sizeof(prepare));
  prepare.magic = RECFS_PREPARE_MAGIC;
  prepare.version = RECFS_VERSION;
  prepare.txn = count + 1;
  prepare.key = message->key;
  prepare.offset = end_offset;
  prepare.length = message->length;
  memmove(prepare.payload, message->payload, prepare.length);
  prepare.payload_crc = checksum(prepare.payload, prepare.length);
  prepare.crc = record_checksum(&prepare);

  // 阶段 1 落盘与屏障；若请求指定 after-prepare 故障点，在写 Commit 前模拟崩溃。
  if (blk_raw_io(BLK_OP_WRITE, sector, 1, &prepare) != BLK_RES_OK ||
      flush(1, prepare.txn) != BLK_RES_OK)
    goto io_error;
  if (message->fault_point == RECFS_AFTER_PREPARE)
    crash_after("[RECFS_CRASH] after-prepare", &prepare);

  // 组装 Commit 扇区并强绑定 prepare.crc。
  memset(&commit, 0, sizeof(commit));
  commit.magic = RECFS_COMMIT_MAGIC;
  commit.version = RECFS_VERSION;
  commit.txn = prepare.txn;
  commit.key = prepare.key;
  commit.offset = prepare.offset;
  commit.length = prepare.length;
  commit.prepare_crc = prepare.crc;
  commit.crc = record_checksum(&commit);

  // 阶段 2 落盘与屏障；若请求指定 after-commit 故障点，在回复客户端前模拟崩溃。
  if (blk_raw_io(BLK_OP_WRITE, sector + 1, 1, &commit) != BLK_RES_OK ||
      flush(2, prepare.txn) != BLK_RES_OK)
    goto io_error;
  if (message->fault_point == RECFS_AFTER_COMMIT)
    crash_after("[RECFS_CRASH] after-commit", &prepare);

  remember(&prepare);
  fill_receipt(message, count - 1);
  return RECFS_OK;

io_error:
  // 写盘或刷盘结果不确定，遵循 fail-closed 降级为只读模式，阻止后续写入破坏日志连续性。
  readonly = 1;
  return RECFS_IO;
}

// 处理单条客户端 RPC 请求（RECFS_GET 查询或 RECFS_APPEND 幂等追加）。
static int
handle(struct recfs_message *message)
{
  struct recfs_prepare prepare;
  int slot = find_key(&message->key);

  // 反例对照组（RECBLK_RECFS_NO_DEDUP）：跳过去重逻辑，直接重复追加。
  if (!deduplicate && message->operation == RECFS_APPEND)
    return append(message);
  if (slot < 0) {
    if (message->operation == RECFS_GET)
      return RECFS_NOT_FOUND;
    return append(message);
  }

  // OpKey 已命中历史提交记录：若是重复 APPEND，必须验证长度、CRC 及盘面逐字节载荷一致，
  // 一致则幂等返回原回执，不一致则返回 RECFS_CONFLICT 拒绝覆盖。
  if (message->operation == RECFS_APPEND) {
    const struct receipt *receipt = &receipts[slot];
    if (message->length != receipt->length ||
        checksum(message->payload, message->length) != receipt->payload_crc)
      return RECFS_CONFLICT;
    if (blk_raw_io(BLK_OP_READ, prepare_sector(slot), 1, &prepare) != BLK_RES_OK ||
        !valid_prepare(&prepare, slot, receipt->offset) ||
        prepare.crc != receipt->prepare_crc || !same_key(&prepare.key, &receipt->key)) {
      readonly = 1;
      return RECFS_IO;
    }
    // The checksum rejects differing payloads cheaply. Compare bytes to handle collisions.
    if (memcmp(prepare.payload, message->payload, message->length) != 0)
      return RECFS_CONFLICT;
  }
  fill_receipt(message, slot);
  return RECFS_OK;
}

#ifndef RECBLK_HOST_TEST
// 守护进程入口：先扫描并恢复盘面，再向内核注册为唯一 RecFS 服务端并进入串行服务循环。
int
main(void)
{
  struct recfs_message message;
  readonly = scan_volume() < 0;
  if (readonly)
    fprintf(2, "[RECFS_READ_ONLY] volume validation failed at slot %d\n", count);
  if (recfs_ipc(RECFS_REGISTER, 0) != RECFS_OK)
    exit(1);
  printf("[RECFS_READY] count=%d readonly=%d\n", count, readonly);
  while (recfs_ipc(RECFS_RECEIVE, &message) == RECFS_OK) {
    message.status = handle(&message);
    if (recfs_ipc(RECFS_REPLY, &message) != RECFS_OK)
      exit(1);
  }
  exit(0);
}
#endif
