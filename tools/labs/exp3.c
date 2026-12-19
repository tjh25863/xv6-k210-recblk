#include "host.h"
#include <setjmp.h>
#include "xv6-user/recfs_disk.h"

static int blk_raw_io(int, uint64, int, void *);
static void crash_after(const char *, const struct recfs_prepare *);
#include "xv6-user/recfsd.c"

// Only a successful FLUSH transfers the simulated write cache to stable media.
static uchar cache[9][512], stable[9][512];
static int step, fail_at, read_error;
static jmp_buf power_loss;

static int blk_raw_io(int op, uint64 sector, int n, void *data)
{
  CHECK(sector < 9);
  if (op == BLK_OP_READ) {
    CHECK(n == 1 && data);
    if (read_error)
      return BLK_RES_DENIED;
    memcpy(data, cache[sector], 512);
    return BLK_RES_OK;
  }
  CHECK(count == (uint)step / 4 && end_offset == count * 8);
  if (step % 2 == 0)
    CHECK(op == BLK_OP_WRITE && sector == 1 + step / 2 && n == 1 && data);
  else
    CHECK(op == BLK_OP_FLUSH && !n);
  if (++step == fail_at)
    return BLK_RES_UNKNOWN;
  if (op == BLK_OP_WRITE)
    memcpy(cache[sector], data, 512);
  else
    memcpy(stable, cache, sizeof(cache));
  return BLK_RES_OK;
}

static void crash_after(const char *event, const struct recfs_prepare *p)
{
  CHECK(!count && !end_offset && p->txn == 1);
  CHECK((step == 2 && !strcmp(event, "[RECFS_CRASH] after-prepare")) ||
        (step == 4 && !strcmp(event, "[RECFS_CRASH] after-commit")));
  longjmp(power_loss, 1);
}

static void clear_index(void)
{
  memset(receipts, 0, sizeof(receipts));
  count = end_offset = capacity = readonly = 0;
}

static void reset(void)
{
  clear_index();
  step = fail_at = read_error = 0;
  capacity = 4;
  struct recfs_super super = { .magic = RECFS_SUPER_MAGIC, .version = RECFS_VERSION,
    .uuid = {1}, .log_start = 1, .log_cap = capacity };
  super.crc = record_checksum(&super);
  memset(stable, 0, sizeof(stable));
  memcpy(stable, &super, 512);
  memcpy(cache, stable, sizeof(cache));
}

static struct recfs_message request(void)
{
  return (struct recfs_message){ .operation = RECFS_APPEND, .key = {7, 3, 11},
    .length = 8, .payload = {0x14,0xbe,0xd6,0x74,0x07,0x3c,0x60,0x1c} };
}

static void basic(void)
{
  reset();
  struct recfs_message m = request();
  struct recfs_prepare p = { .magic = RECFS_PREPARE_MAGIC, .version = RECFS_VERSION,
                             .txn = 1, .key = m.key, .length = m.length };
  memcpy(p.payload, m.payload, 8);
  p.payload_crc = checksum(p.payload, 8);
  p.crc = record_checksum(&p);
  memcpy(cache[1], &p, 512);
  remember(&p);
  CHECK(find_key(&m.key) == 0);
  CHECK(handle(&m) == RECFS_OK && m.txn == 1 && !m.offset && m.payload_crc == p.payload_crc);
  for (int i = 0; i < 3; ++i) {
    m = request();
    m.operation = RECFS_GET;
    if (i == 0) m.key.client++;
    if (i == 1) m.key.session++;
    if (i == 2) m.key.seq += 1ULL << 32;
    CHECK(handle(&m) == RECFS_NOT_FOUND);
  }
  // Equal length and CRC32, unequal bytes.
  uchar collision[] = {0x4a,0x07,0x0c,0x5e,0x4a,0x65,0x51,0x5d};
  m = request();
  memcpy(m.payload, collision, 8);
  CHECK(checksum(m.payload, 8) == p.payload_crc && handle(&m) == RECFS_CONFLICT);
  m.length--;
  CHECK(handle(&m) == RECFS_CONFLICT && !readonly && !step);
  m = request();
  read_error = 1;
  CHECK(handle(&m) == RECFS_IO && readonly && !step);
  read_error = readonly = 0;
  cache[1][100] ^= 1;
  CHECK(handle(&m) == RECFS_IO && readonly && !step);
}

static void cut_power(int point)
{
  reset();
  if (setjmp(power_loss) == 0) {
    struct recfs_message m = request();
    m.fault_point = point;
    append(&m);
    CHECK(0 && "missing crash hook");
  }
  CHECK(step == (point == RECFS_AFTER_PREPARE ? 2 : 4));
}

static void advanced(void)
{
  struct recfs_message m = request();
  for (int i = 1; i <= 4; ++i) {
    reset();
    fail_at = i;
    CHECK(append(&m) == RECFS_IO && step == i && readonly && !count && !end_offset);
    CHECK(append(&m) == RECFS_READ_ONLY && step == i);
  }
  reset();
  CHECK(append(&m) == RECFS_OK && step == 4 && count == 1 && end_offset == 8);
  CHECK(m.txn == 1 && m.offset == 0 && m.payload_crc == checksum(m.payload, 8));
  struct recfs_prepare p;
  struct recfs_commit c;
  memcpy(&p, stable[1], 512);
  memcpy(&c, stable[2], 512);
  CHECK(valid_prepare(&p, 0, 0) && valid_commit(&c, &p) && !memcmp(p.payload, m.payload, 8));
  capacity = count;
  CHECK(append(&m) == RECFS_FULL && step == 4);
  cut_power(RECFS_AFTER_PREPARE);
  cut_power(RECFS_AFTER_COMMIT);
}

static int reboot(void)
{
  clear_index();
  memcpy(cache, stable, sizeof(cache));
  readonly = scan_volume() < 0;
  return !readonly;
}

static void challenge(void)
{
  struct recfs_message m = request();
  reset();
  CHECK(reboot() && !count && !end_offset && capacity == 4);
  cut_power(RECFS_AFTER_PREPARE);
  CHECK(reboot() && !count && !end_offset && capacity == 4);
  step = 0;
  CHECK(handle(&m) == RECFS_OK && m.txn == 1 && count == 1);
  cut_power(RECFS_AFTER_COMMIT);
  CHECK(reboot() && count == 1 && end_offset == 8);
  m = request();
  CHECK(handle(&m) == RECFS_OK && m.txn == 1 && step == 4);
  m.key.seq++;
  CHECK(handle(&m) == RECFS_OK && m.txn == 2 && m.offset == 8);
  CHECK(reboot() && count == 2 && end_offset == 16 && find_key(&m.key) == 1);
  m.operation = RECFS_GET;
  m.txn = 0;
  CHECK(handle(&m) == RECFS_OK && m.txn == 2 && m.offset == 8);
  for (int i = 0; i < 5; ++i) {
    stable[i][42] ^= 1;
    CHECK(!reboot());
    stable[i][42] ^= 1;
  }
  read_error = 1;
  CHECK(!reboot());
  read_error = 0;
  // A valid sector CRC alone does not bind the commit to its prepare.
  struct recfs_commit c;
  memcpy(&c, stable[4], sizeof(c));
  c.prepare_crc ^= 1;
  c.crc = record_checksum(&c);
  memcpy(stable[4], &c, sizeof(c));
  CHECK(!reboot() && count == 1);
  c.prepare_crc ^= 1;
  c.crc = record_checksum(&c);
  memcpy(stable[4], &c, sizeof(c));
  memset(stable[2], 0, 512);
  CHECK(!reboot() && !count);
  reset();
  m = request();
  CHECK(append(&m) == RECFS_OK && append(&m) == RECFS_OK);
  CHECK(!reboot() && count == 1);
}
