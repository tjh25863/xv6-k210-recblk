#include "kernel/include/virtio_split.h"
#include "xv6-user/user.h"

int
main(int dev)
{
  struct blk_driver_config config;
  if (drv_ready(0, &config) < 0)
    exit(1);

  struct vmm_queue queue = {
    .base = VMM_USER_BASE,
    .desc = (void *)VMM_USER_DESC,
    .avail = (void *)(VMM_USER_DESC + VMM_AVAIL_OFF),
    .used = (void *)VMM_USER_USED,
    .header = (void *)(VMM_USER_DESC + VMM_HDR_OFF),
    .result = (void *)(VMM_USER_DESC + VMM_RESULT_OFF),
    .desc_pa = config.desc_pa,
    .used_pa = config.used_pa,
    .data_pa = config.data_pa,
  };
  if (vmm_start(&queue) < 0)
    exit(2);
  config.capacity = vmm_capacity(queue.base);
  config.features = VMM_F_FLUSH;
  if (drv_ready(1, &config) < 0)
    exit(3);

  struct blk_req_msg request;
  while (drv_recv(&request) == 0) {
    if (request.dev_id != (uint)dev || request.epoch != config.epoch ||
        vmm_read(queue.base, VMM_STATUS) & VMM_NEEDS_RESET)
      exit(4);
    uint bytes = request.nr_sectors * BLK_SECTOR_SIZE;
    int result = VMM_IO_ERROR;
#ifdef REC_BLK_FAULTS
    if (request.reserved == BLK_FAULT_RECV)
      exit(101);
    if (request.reserved == BLK_FAULT_TIMEOUT) {
      while (drv_wait_irq() >= 0) { }
      exit(102);
    }
    if (request.reserved != BLK_FAULT_READ_ERROR)
#endif
    {
      vmm_submit(&queue, request.op, request.lba, bytes);
#ifdef REC_BLK_FAULTS
      if (request.reserved == BLK_FAULT_RESET_TIMEOUT) {
        while (drv_wait_irq() >= 0) { }
        exit(103);
      }
#endif
      while ((result = vmm_poll(&queue, request.op, bytes)) == VMM_PENDING) {
        if (drv_wait_irq() < 0)
          exit(5);
      }
      if (result == VMM_MALFORMED)
        exit(6);
    }

    struct blk_cpl_msg complete = {
      .dev_id = request.dev_id,
      .request_id = request.request_id,
      .epoch = request.epoch,
      .attempt = request.attempt,
      .status = result == VMM_IO_OK ? BLK_RES_OK :
                request.op == BLK_OP_READ ? BLK_RES_DENIED : BLK_RES_UNKNOWN,
      .completed_bytes = result == VMM_IO_OK ? bytes : 0,
    };
#ifdef REC_BLK_FAULTS
    if (request.reserved == BLK_FAULT_CPL)
      exit(104);
    if (request.reserved == BLK_FAULT_STALE) {
      struct blk_cpl_msg stale = complete;
      stale.epoch--;
      if (drv_complete(&stale) == 0)
        exit(105);
    }
#endif
    if (drv_complete(&complete) < 0)
      exit(7);
#ifdef REC_BLK_FAULTS
    if (request.reserved == BLK_FAULT_STALE && drv_complete(&complete) == 0)
      exit(106);
#endif
  }
  exit(0);
}
