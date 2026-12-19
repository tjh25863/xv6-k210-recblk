#ifndef __BUF_H
#define __BUF_H

#define BSIZE 512

#include "sleeplock.h"

struct buf {
  int valid;
  int disk;		// does disk "own" buf? 
  uint dev;
  uint sectorno;	// sector number 
  struct sleeplock lock;
  uint refcnt;
  struct buf *prev;
  struct buf *next;
  uchar data[BSIZE];
};

void            binit(void);
struct buf*     bread(uint, uint); // 读扇区失败返回 NULL 且不发布无效缓存
void            brelse(struct buf*);
int             bwrite(struct buf*); // 写扇区返回错误码，失败时清除 valid 位

uint            bcache_busy(void); // 查询当前被引用（refcnt > 0）的活跃缓冲块数

#endif
