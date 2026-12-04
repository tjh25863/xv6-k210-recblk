// 用户态可恢复 VirtIO 现代版（v2）块设备驱动守护进程（virtblkd）。
// 每个块设备由 drvinit 派生独立进程运行本程序，内核仅向其映射该设备专属的
// MMIO 页与 DMA 队列页；驱动进程崩溃或超时后，内核撤销映射、复位设备并由
// drvinit 按新 epoch 重新拉起，无需重启内核。
#include "kernel/include/virtio_split.h"
#include "xv6-user/user.h"

// 驱动进程入口：参数 dev 由内核 sys_drv_spawn 通过寄存器 a0 传入（设备号 0/1）。
int
main(int dev)
{
  // 阶段 0 握手：向内核确认当前进程为目标设备的 STARTING 态合法驱动，
  // 并取回本轮 epoch 以及由内核分配好的 DMA 描述符环/已用环/数据缓冲物理地址。
  struct blk_driver_config config;
  if (drv_ready(0, &config) < 0)
    exit(1);

  // 将固定用户态虚拟地址窗口与内核返回的 DMA 物理地址组装为本地 VirtIO 队列句柄。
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
  // 执行 VirtIO MMIO v2 初始化序列（复位、特性协商、配置队列地址并置 DRIVER_OK）。
  if (vmm_start(&queue) < 0)
    exit(2);
  // 阶段 1 握手：回报设备容量与 FLUSH 能力，通知内核将设备切换为 READY/REPLAYING。
  config.capacity = vmm_capacity(queue.base);
  config.features = VMM_F_FLUSH;
  if (drv_ready(1, &config) < 0)
    exit(3);

  // 主服务循环：阻塞接收内核下发的块请求，提交 VirtIO DMA 并回传完成回执。
  struct blk_req_msg request;
  while (drv_recv(&request) == 0) {
    // 防御性一致性检查：若设备号/epoch 不匹配或设备置位 NEEDS_RESET，主动退出触发恢复。
    if (request.dev_id != (uint)dev || request.epoch != config.epoch ||
        vmm_read(queue.base, VMM_STATUS) & VMM_NEEDS_RESET)
      exit(4);
    uint bytes = request.nr_sectors * BLK_SECTOR_SIZE;
    int result = VMM_IO_ERROR;
#ifdef REC_BLK_FAULTS
    // 评测/测试故障注入钩子：request.reserved 携带内核一次性武装的故障模式。
    if (request.reserved == BLK_FAULT_RECV)
      // 故障点：刚收到请求、尚未向硬件提交 DMA 即崩溃。
      exit(101);
    if (request.reserved == BLK_FAULT_TIMEOUT) {
      // 故障点：不提交硬件请求而永久挂起，等待内核看门狗超时并撤销进程。
      while (drv_wait_irq() >= 0) { }
      exit(102);
    }
    // READ_ERROR 模式下跳过硬件提交，令 result 保持 VMM_IO_ERROR 以测试错误回传路径。
    if (request.reserved != BLK_FAULT_READ_ERROR)
#endif
    {
      // 向 VirtIO 分裂队列写入请求头/数据/状态描述符并敲响 QueueNotify 门铃。
      vmm_submit(&queue, request.op, request.lba, bytes);
#ifdef REC_BLK_FAULTS
      if (request.reserved == BLK_FAULT_RESET_TIMEOUT) {
        // 故障点：已向硬件提交 DMA 但不再轮询完成，验证带在途 DMA 的超时复位与隔离。
        while (drv_wait_irq() >= 0) { }
        exit(103);
      }
#endif
      // 等待硬件完成：若队列尚无新 used 项，则通过 drv_wait_irq 休眠等待 PLIC 中断唤醒。
      while ((result = vmm_poll(&queue, request.op, bytes)) == VMM_PENDING) {
        if (drv_wait_irq() < 0)
          exit(5);
      }
      // 硬件返回的 used 项格式异常（越界或长度不符），主动退出触发隔离与恢复。
      if (result == VMM_MALFORMED)
        exit(6);
    }

    // 构造完成消息：读失败返回 BLK_RES_DENIED（明确拒绝），写/刷盘失败返回
    // BLK_RES_UNKNOWN（不确定结果，按 fail-closed 原则交由上层恢复或重放语义处理）。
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
      // 故障点：硬件已完成 I/O 但在上报 drv_complete 前崩溃。
      exit(104);
    if (request.reserved == BLK_FAULT_STALE) {
      // 故障点自检：先伪造旧 epoch 回执，内核必须拒绝（若被接受则以 105 报错）。
      struct blk_cpl_msg stale = complete;
      stale.epoch--;
      if (drv_complete(&stale) == 0)
        exit(105);
    }
#endif
    if (drv_complete(&complete) < 0)
      exit(7);
#ifdef REC_BLK_FAULTS
    // 故障点自检：正常完成后立即重放重复回执，内核必须拒绝（若被接受则以 106 报错）。
    if (request.reserved == BLK_FAULT_STALE && drv_complete(&complete) == 0)
      exit(106);
#endif
  }
  exit(0);
}
