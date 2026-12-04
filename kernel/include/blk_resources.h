#ifndef RECBLK_RESOURCES_H
#define RECBLK_RESOURCES_H

#include "types.h"

struct blk_resources {
  uint32 procs;
  uint32 pages_free;
  uint32 buffers_busy;
};

#endif
