#include "user.h"
#include "kernel/include/blk_resources.h"

#define SECTOR 512
#define SEED_PATH "/RECBLK.DAT"

static unsigned char actual[SECTOR];
static unsigned char expected[SECTOR];

static void
fail(char *stage)
{
  printf("BLKVERIFY_ERROR stage=%s\n", stage);
  exit(1);
}

static int
number(const char *arg)
{
  int value = 0;
  if (!*arg)
    fail("argument");
  for (; *arg; ++arg) {
    int digit = *arg - '0';
    if (digit < 0 || digit > 9 || value > (2147483647 - digit) / 10)
      fail("argument");
    value = value * 10 + digit;
  }
  return value;
}

static void
pattern(int value)
{
  uint32 state = 0x9e3779b9U ^ (uint32)value;
  for (uint i = 0; i < sizeof(expected); ++i) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    expected[i] = state & 255;
  }
}

static int
open_checked(const char *path, int mode)
{
  int fd = open(path, mode);
  if (fd < 0)
    fail("open");
  return fd;
}

static void
seed(const char *path)
{
  int fd = open_checked(path, O_CREATE | O_TRUNC | O_WRONLY);
  for (int i = 0; i < 4; ++i) {
    pattern(i == 1 ? 0 : 9000 + i);
    if (write(fd, expected, sizeof(expected)) != sizeof(expected))
      fail("seed-write");
  }
  if (close(fd) < 0 || blk_flush() < 0)
    fail("seed-flush");
}

static void
check(const char *path, int value)
{
  int fd = open_checked(path, O_RDONLY);
  pattern(value);
  if (blk_seek(fd, SECTOR) < 0)
    fail("seek");
  if (read(fd, actual, sizeof(actual)) != sizeof(actual))
    fail("read");
  if (memcmp(actual, expected, sizeof(expected)) != 0)
    fail("compare");
  close(fd);
}

static void
overwrite(const char *path, int value)
{
  int fd = open_checked(path, O_WRONLY);
  pattern(value);
  if (blk_seek(fd, SECTOR) < 0)
    fail("seek");
  if (write(fd, expected, sizeof(expected)) != sizeof(expected))
    fail("write");
  if (close(fd) < 0 || blk_flush() < 0)
    fail("flush");
  check(path, value);
}

static void
bench(const char *layout, int count)
{
  enum { SECTORS = 128 };
  int random = !strcmp(layout, "random");
  if ((!random && strcmp(layout, "sequential")) || count < 1 || count > 10000)
    fail("bench-argument");

  int fd = open_checked("/BENCH.DAT", O_CREATE | O_TRUNC | O_RDWR);
  for (int i = 0; i < SECTORS; ++i) {
    pattern(i);
    if (write(fd, expected, sizeof(expected)) != sizeof(expected))
      fail("bench-preallocate");
  }
  if (close(fd) < 0 || blk_flush() < 0)
    fail("bench-preallocate-flush");
  fd = open_checked("/BENCH.DAT", O_RDWR);
  uint32 state = 42;
  for (int i = 0; i < count; ++i) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    uint32 sector = (random ? state : (uint32)i) % SECTORS;
    pattern(10000 + i);
    uint64 start = blk_time();
    if (blk_seek(fd, sector * SECTOR) < 0 ||
        write(fd, expected, sizeof(expected)) != sizeof(expected) ||
        blk_flush() < 0 || blk_seek(fd, sector * SECTOR) < 0 ||
        read(fd, actual, sizeof(actual)) != sizeof(actual))
      fail("bench-io");
    uint elapsed_us = (blk_time() - start) / 10; // virt's 10 MHz timebase
    if (memcmp(actual, expected, sizeof(expected)))
      fail("bench-compare");
    printf("BLKVERIFY_SAMPLE index=%d sector=%d elapsed_us=%d\n", i, sector, elapsed_us);
  }
  close(fd);
  printf("BLKVERIFY_BENCH layout=%s count=%d OK\n", layout, count);
}

int
main(int argc, char **argv)
{
  if (argc == 2 && !strcmp(argv[1], "seed")) {
    seed(SEED_PATH);
    check(SEED_PATH, 0);
    printf("BLKVERIFY_SEED OK\n");
  } else if (argc == 3 && !strcmp(argv[1], "write")) {
    int value = number(argv[2]);
    overwrite(SEED_PATH, value);
    printf("BLKVERIFY_WRITE value=%d OK\n", value);
  } else if (argc == 3 && !strcmp(argv[1], "check")) {
    int value = number(argv[2]);
    check(SEED_PATH, value);
    printf("BLKVERIFY_CHECK value=%d OK\n", value);
  } else if (argc == 3 && !strcmp(argv[1], "heartbeat")) {
    int times = number(argv[2]);
    for (int i = 1; i <= times; ++i) {
      printf("HEARTBEAT n=%d\n", i);
      sleep(10);
    }
  } else if (argc == 4 && !strcmp(argv[1], "stress")) {
    int times = number(argv[3]);
    seed(argv[2]);
    for (int i = 1; i <= times; ++i) {
      overwrite(argv[2], i);
      sleep(1);
    }
    printf("BLKVERIFY_STRESS file=%s OK\n", argv[2]);
  } else if (argc == 4 && !strcmp(argv[1], "bench")) {
    bench(argv[2], number(argv[3]));
  } else if (argc == 2 && !strcmp(argv[1], "resources")) {
    struct blk_resources snapshot;
    if (blk_resources(&snapshot) < 0)
      fail("resources");
    printf("BLKVERIFY_RESOURCES procs=%d pages_free=%d buffers_busy=%d\n",
           snapshot.procs, snapshot.pages_free, snapshot.buffers_busy);
  } else {
    fail("usage");
  }
  exit(0);
}
