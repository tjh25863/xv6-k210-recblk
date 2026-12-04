#include "xv6-user/user.h"
#include "kernel/include/blockipc.h"
#include "xv6-user/recfs_disk.h"
#include "xv6-user/recfs_output.h"

#ifdef RECBLK_RECFS_NO_DEDUP
static const int deduplicate = 0;
#else
static const int deduplicate = 1;
#endif

struct receipt {
  struct recfs_key key;
  uint64 offset;
  uint32 length;
  uint32 payload_crc;
  uint32 prepare_crc;
};

static struct receipt receipts[RECFS_LOG_CAP_MAX];
static uint32 count;
static uint64 end_offset;
static uint32 capacity;
static int readonly;

static int
all_zero(const void *ptr, uint size)
{
  const uint8 *p = ptr;
  while (size--)
    if (*p++)
      return 0;
  return 1;
}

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

static uint32
record_checksum(const void *ptr)
{
  return checksum(ptr, RECFS_SECTOR_SIZE - sizeof(uint32));
}

static uint64
prepare_sector(uint32 slot)
{
  return RECFS_LOG_START + 2UL * slot;
}

static int
same_key(const struct recfs_key *a, const struct recfs_key *b)
{
  return a->client == b->client && a->session == b->session && a->seq == b->seq;
}

static int
find_key(const struct recfs_key *key)
{
  // TODO(EXP3): Find the committed receipt whose full OpKey matches.
  // Until implemented, the server treats a retry as a fresh append.
  (void)key;
  return -1;
}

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

static int
valid_commit(const struct recfs_commit *commit, const struct recfs_prepare *prepare)
{
  return commit->magic == RECFS_COMMIT_MAGIC && commit->version == RECFS_VERSION &&
         commit->txn == prepare->txn && same_key(&commit->key, &prepare->key) &&
         commit->offset == prepare->offset && commit->length == prepare->length &&
         commit->prepare_crc == prepare->crc &&
         record_checksum(commit) == commit->crc;
}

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

static void
fill_receipt(struct recfs_message *message, uint32 slot)
{
  const struct receipt *receipt = &receipts[slot];
  message->offset = receipt->offset;
  message->length = receipt->length;
  message->txn = slot + 1;
  message->payload_crc = receipt->payload_crc;
}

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

  if (blk_raw_io(BLK_OP_WRITE, sector, 1, &prepare) != BLK_RES_OK ||
      flush(1, prepare.txn) != BLK_RES_OK)
    goto io_error;
  if (message->fault_point == RECFS_AFTER_PREPARE)
    crash_after("[RECFS_CRASH] after-prepare", &prepare);

  memset(&commit, 0, sizeof(commit));
  commit.magic = RECFS_COMMIT_MAGIC;
  commit.version = RECFS_VERSION;
  commit.txn = prepare.txn;
  commit.key = prepare.key;
  commit.offset = prepare.offset;
  commit.length = prepare.length;
  commit.prepare_crc = prepare.crc;
  commit.crc = record_checksum(&commit);

  if (blk_raw_io(BLK_OP_WRITE, sector + 1, 1, &commit) != BLK_RES_OK ||
      flush(2, prepare.txn) != BLK_RES_OK)
    goto io_error;
  if (message->fault_point == RECFS_AFTER_COMMIT)
    crash_after("[RECFS_CRASH] after-commit", &prepare);

  remember(&prepare);
  fill_receipt(message, count - 1);
  return RECFS_OK;

io_error:
  readonly = 1;
  return RECFS_IO;
}

static int
handle(struct recfs_message *message)
{
  struct recfs_prepare prepare;
  int slot = find_key(&message->key);

  if (!deduplicate && message->operation == RECFS_APPEND)
    return append(message);
  if (slot < 0) {
    if (message->operation == RECFS_GET)
      return RECFS_NOT_FOUND;
    return append(message);
  }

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
