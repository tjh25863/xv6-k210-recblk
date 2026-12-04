#include "kernel/include/blockipc.h"
#include "xv6-user/user.h"

int
main(void)
{
  for (int dev = 0; dev < BLK_DEVICES; dev++)
    drv_spawn(dev);

  for (;;) {
    int dev = drv_wait_evt();
    if (dev == BLK_EVENT_RECFS) {
      drv_spawn(dev);
    } else if (dev >= 0 && dev < BLK_DEVICES && drv_recover(dev) == 0) {
      drv_spawn(dev);
    }
  }
}
