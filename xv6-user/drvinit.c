// 用户态驱动与服务监督进程（drvinit）。
// 启动时负责拉起全部块设备驱动实例（virtblkd），随后进入事件循环，
// 响应内核上报的驱动故障事件（先执行撤销/复位恢复，再拉起新 epoch 驱动）
// 以及 RecFS 服务异常退出事件（自动重启 recfsd）。
#include "kernel/include/blockipc.h"
#include "xv6-user/user.h"

int
main(void)
{
  // 启动阶段依次为每个块设备（dev0: FAT32 盘，dev1: RecFS 盘）拉起驱动进程。
  for (int dev = 0; dev < BLK_DEVICES; dev++)
    drv_spawn(dev);

  // 持久监督循环：阻塞等待内核下发的恢复或服务重启事件。
  for (;;) {
    int dev = drv_wait_evt();
    if (dev == BLK_EVENT_RECFS) {
      // RecFS 守护进程退出，直接重新拉起新实例并按盘面日志自动恢复状态。
      drv_spawn(dev);
    } else if (dev >= 0 && dev < BLK_DEVICES && drv_recover(dev) == 0) {
      // 块设备驱动异常：先由 drv_recover 完成 FREEZING->REVOKING->RESETTING，
      // 确认硬件安全静默与旧映射撤销后，再拉起新 epoch 的驱动实例。
      drv_spawn(dev);
    }
  }
}
