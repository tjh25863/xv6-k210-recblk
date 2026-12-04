#include "kernel/include/blockipc.h"
#include "kernel/include/sysinfo.h"
#include "xv6-user/user.h"

static const char *states[] = {
  "INIT", "READY", "FREEZING", "REVOKING", "RESETTING", "STARTING", "REPLAYING",
  "UNAVAILABLE",
};

static const char *faults[] = {
  "none", "recv", "cpl", "stale", "timeout", "reset-timeout", "kill", "read-error",
  "manual", "discard", "replay",
};

static int
snapshot(void)
{
  for (int dev = 0; dev < BLK_DEVICES; dev++) {
    struct blk_snapshot s;
    if (blk_stat(dev, &s) < 0 || s.state >= NELEM(states))
      return -1;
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
  if (argc == 1)
    exit(snapshot() < 0);

  if (argc == 2 && strcmp(argv[1], "watch") == 0) {
    for (;;) {
      printf("\033[H\033[J");
      if (snapshot() < 0 || sleep(2) < 0)
        exit(1);
    }
  }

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
