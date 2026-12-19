// 块驱动状态观测与故障注入命令行工具（drvtop）。
// 支持三种用法：
//   drvtop                —— 输出当前各块设备状态快照与系统资源统计
//   drvtop watch          —— 清屏循环刷新监控面板
//   drvtop fault DEV MODE —— 为指定设备武装一次受控故障注入（需编译开启 REC_BLK_FAULTS）
#include "kernel/include/blockipc.h"
#include "kernel/include/sysinfo.h"
#include "xv6-user/user.h"

// 与 kernel/include/blockipc.h 中 enum blk_state 一一对应的状态名称表。
static const char *states[] = {
  "INIT", "READY", "FREEZING", "REVOKING", "RESETTING", "STARTING", "REPLAYING",
  "UNAVAILABLE",
};

// 与 enum blk_fault_mode 一一对应的故障模式名称表，下标即传给 blk_fault 的模式号。
static const char *faults[] = {
  "none", "recv", "cpl", "stale", "timeout", "reset-timeout", "kill", "read-error",
  "manual", "discard", "replay",
};

// 抓取并打印所有块设备的内核快照（状态、epoch、队列、页生命周期、恢复统计）及系统进程/空闲页计数。
static int
snapshot(void)
{
  for (int dev = 0; dev < BLK_DEVICES; dev++) {
    struct blk_snapshot s;
    if (blk_stat(dev, &s) < 0 || s.state >= NELEM(states))
      return -1;
    // QEMU virt 平台时钟频率为 10 MHz，recovery_time / 10 换算为微秒（us）。
    printf("DEV%d state=%s epoch=%d pid=%d req=%p attempt=%d queued=%d "
           "retired=%d quarantine=%d freed=%d rejected=%d recoveries=%d recovery_us=%d\n",
           dev, states[s.state], s.epoch, s.driver_pid, s.request_id, s.attempt, s.queued,
           s.retired_pages, s.quarantined_pages, s.freed_pages, s.rejected,
           s.recoveries, (uint)(s.recovery_time / 10));
  }
  struct sysinfo info;
  if (sysinfo(&info) == 0)
    printf("RESOURCES processes=%d free_pages=%d\n", (uint)info.nproc,
           (uint)(info.freemem / 4096));
  return 0;
}

int
main(int argc, char **argv)
{
  // 无参数：输出单次快照。
  if (argc == 1)
    exit(snapshot() < 0);

  // watch 模式：每 2 个时钟滴答清屏（ANSI ESC[H ESC[J）刷新一次状态。
  if (argc == 2 && strcmp(argv[1], "watch") == 0) {
    for (;;) {
      printf("\033[H\033[J");
      if (snapshot() < 0 || sleep(2) < 0)
        exit(1);
    }
  }

  // fault 模式：校验设备号（0 或 1）与模式名后调用 blk_fault 武装故障。
  if (argc == 4 && strcmp(argv[1], "fault") == 0 &&
      (!strcmp(argv[2], "0") || !strcmp(argv[2], "1"))) {
    for (int mode = 0; mode < NELEM(faults); mode++) {
      if (strcmp(argv[3], faults[mode]) != 0)
        continue;
      int dev = argv[2][0] - '0';
      if (blk_fault(dev, mode) < 0) {
        fprintf(2, "drvtop: fault command rejected\n");
        exit(1);
      }
      printf("FAULT_ARMED dev=%d mode=%s\n", dev, faults[mode]);
      exit(0);
    }
  }
  fprintf(2, "usage: drvtop [watch | fault DEV MODE]\n");
  exit(1);
}
