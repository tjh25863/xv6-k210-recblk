#include "host.h"
#include "kernel/include/blk_recovery.h"

static void basic(void)
{
  for (uint op = BLK_OP_READ; op <= BLK_OP_FLUSH; ++op) {
    struct blk_req_msg req = { .dev_id = 1, .request_id = 0x100000009ULL, .epoch = 5,
      .attempt = 2, .op = op, .nr_sectors = op == BLK_OP_FLUSH ? 0 : 2 };
    struct blk_cpl_msg good = { .dev_id = 1, .request_id = req.request_id, .epoch = 5,
      .attempt = 2, .status = BLK_RES_OK, .completed_bytes = req.nr_sectors * 512 };
    CHECK(valid_completion(&good, &req));
    for (int i = 0; i < 7; ++i) {
      struct blk_cpl_msg bad = good;
      switch (i) {
        case 0: bad.dev_id--; break;
        case 1: bad.request_id = 9; break;
        case 2: bad.epoch--; break;
        case 3: bad.attempt--; break;
        case 4: bad.completed_bytes++; break;
        case 5: bad.status = BLK_RES_UNAVAIL; break;
        case 6: bad.status = op == BLK_OP_READ ? BLK_RES_UNKNOWN : BLK_RES_DENIED; break;
      }
      CHECK(!valid_completion(&bad, &req));
    }
    good.status = op == BLK_OP_READ ? BLK_RES_DENIED : BLK_RES_UNKNOWN;
    good.completed_bytes = 0;
    CHECK(valid_completion(&good, &req));
    good.completed_bytes = 1;
    CHECK(!valid_completion(&good, &req));
  }
  struct blk_req_msg probe = { .attempt = 1, .epoch = 7, .op = BLK_OP_READ, .nr_sectors = 1 };
  struct blk_cpl_msg reply = { .attempt = 1, .epoch = 7, .completed_bytes = 512 };
  CHECK(valid_completion(&reply, &probe));
}

static void advanced(void)
{
  uint64 requests[] = { 3, 4, 5, 6 };
  uint64 gen = 0x100000002ULL;
  CHECK(tlb_publish(1, 0, gen, requests, 1) == 0 && requests[0] == 3);
  unsigned long pending = tlb_publish(13, 2, gen, requests, 4);
  CHECK(pending == 9 && requests[0] == gen && requests[3] == gen);
  CHECK(requests[1] == 4 && requests[2] == 5);
  uint64 acks[] = { 2, gen, gen, gen + 1 };
  CHECK(tlb_pending(pending, gen, acks, 4) == 9);
  acks[3] = gen;
  pending = tlb_pending(pending, gen, acks, 4);
  CHECK(pending == 1);
  acks[3] = 0;
  acks[0] = gen;
  CHECK(tlb_pending(pending, gen, acks, 4) == 0);
  CHECK(tlb_pending(0, gen, acks, 4) == 0);
}

static void challenge(void)
{
  uchar saved[4096], dma[4096];
  for (uint i = 0; i < sizeof(saved); i++)
    saved[i] = (uchar)(11 + 13 * i);
  struct blk_req_msg req = { .request_id = 42, .op = BLK_OP_WRITE, .lba = 88,
                             .nr_sectors = 2, .dev_id = 1 };
  memset(dma, 0, sizeof(dma));
  CHECK(blk_dispatch(DEV_READY, 7, &req, dma, saved) == 0);
  CHECK(req.epoch == 7 && req.attempt == 1 && !memcmp(dma, saved, 1024) && !dma[1024]);
  memset(dma, 0, sizeof(dma));
  CHECK(blk_dispatch(DEV_REPLAYING, 9, &req, dma, saved) == 0);
  CHECK(req.epoch == 9 && req.attempt == 2 && req.request_id == 42 && req.lba == 88);
  CHECK(req.dev_id == 1 && req.op == BLK_OP_WRITE && req.nr_sectors == 2);
  CHECK(!memcmp(dma, saved, 1024) && !dma[1024]);
  for (int i = 0; i < 11; ++i) {
    struct blk_req_msg bad = req;
    uint state = DEV_REPLAYING;
    switch (i) {
      case 0: bad.attempt = 0; break;
      case 1: bad.attempt = MAX_ATTEMPTS; break;
      case 2: bad.epoch = 10; break;
      case 3: state = DEV_FREEZING; break;
      case 4: state = DEV_READY; break;
      case 5: bad.nr_sectors = BLK_MAX_SECTORS + 1; break;
      case 6: bad.op = BLK_OP_FLUSH; break;
      case 7: bad.op = 99; break;
      case 8: bad.nr_sectors = 0; break;
      case 9: state = DEV_UNAVAILABLE; break;
      case 10: bad.epoch = 11; break;
    }
    struct blk_req_msg before = bad;
    memset(dma, 0, sizeof(dma));
    CHECK(blk_dispatch(state, 10, &bad, dma, saved) == -1);
    CHECK(!memcmp(&before, &bad, sizeof(bad)) && !dma[0]);
  }
  CHECK(blk_dispatch(DEV_REPLAYING, 10, &req, dma, NULL) == -1);
  req.op = BLK_OP_READ;
  CHECK(blk_dispatch(DEV_REPLAYING, 10, &req, dma, saved) == 0);
  CHECK(!dma[0] && req.attempt == MAX_ATTEMPTS);
  req = (struct blk_req_msg){ .op = BLK_OP_FLUSH, .attempt = 1, .epoch = 1 };
  CHECK(blk_dispatch(DEV_REPLAYING, 2, &req, NULL, NULL) == 0);
  CHECK(req.op == BLK_OP_FLUSH && req.attempt == 2 && req.epoch == 2);
}
