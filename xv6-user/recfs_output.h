// RecFS 结构化事件日志的原子输出辅助头文件（供 recfsd 与 recfsctl 共用）。
// 将整行回执/崩溃事件先拼接到局部栈缓冲区，再通过单次 write() 输出，防止并发打印交错。
#ifndef RECFS_OUTPUT_H
#define RECFS_OUTPUT_H

// xv6 printf issues one write per character. Send receipt events in one write.
// 将以 NUL 结尾的字符串拷贝到目标游标 p 并返回新的写入尾指针（不写入 NUL）。
static char *
recfs_text(char *p, const char *text)
{
  while (*text)
    *p++ = *text++;
  return p;
}

// 将无符号 64 位整数格式化为十进制 ASCII 写入 p 并返回尾指针。
static char *
recfs_decimal(char *p, uint64 value)
{
  char reversed[20];
  int count = 0;

  do {
    reversed[count++] = '0' + value % 10;
    value /= 10;
  } while (value);
  while (count)
    *p++ = reversed[--count];
  return p;
}

// 按统一格式 "<event> off=<offset> len=<length> txn=<txn> crc=<8位十六进制>\n" 一次性输出到 stdout。
static void
recfs_receipt_event(const char *event, const struct recfs_message *message)
{
  static const char digits[] = "0123456789abcdef";
  char line[192];
  char *end = recfs_text(line, event);
  end = recfs_decimal(recfs_text(end, " off="), message->offset);
  end = recfs_decimal(recfs_text(end, " len="), message->length);
  end = recfs_decimal(recfs_text(end, " txn="), message->txn);
  end = recfs_text(end, " crc=");
  for (int shift = 28; shift >= 0; shift -= 4)
    *end++ = digits[(message->payload_crc >> shift) & 15];
  *end++ = '\n';
  write(1, line, end - line);
}

#endif
