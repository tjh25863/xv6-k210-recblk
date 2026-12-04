#ifndef __DISK_H
#define __DISK_H

#include "buf.h"

void disk_init(void);
int disk_read(struct buf *b);
int disk_write(struct buf *b);
int disk_flush(void);
void disk_intr(void);

#endif
