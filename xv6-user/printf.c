#include "kernel/include/types.h"
#include "kernel/include/stat.h"
#include "xv6-user/user.h"

#include <stdarg.h>

static char digits[] = "0123456789ABCDEF";

// 栈上格式化输出缓冲区：批量拼接后再调用 write()，避免原版逐字符系统调用在多核并发时日志交错。
struct print_buffer {
  int fd;
  int length;
  char bytes[256];
};

// 将缓冲区中已累积的字节全部写入目标文件描述符（处理部分写并清空计数）。
static void
flush(struct print_buffer *out)
{
  for (int i = 0; i < out->length;) {
    int n = write(out->fd, out->bytes + i, out->length - i);
    if (n <= 0)
      break;
    i += n;
  }
  out->length = 0;
}

// 追加单个字符到缓冲区，满 256 字节时自动刷出。
static void
putc(struct print_buffer *out, char c)
{
  out->bytes[out->length++] = c;
  if (out->length == sizeof(out->bytes))
    flush(out);
}

// 以无符号 64 位整数配合独立负号标志格式化，支持 %l 且规避 INT_MIN 取反溢出。
static void
printint(struct print_buffer *out, uint64 x, int base, int neg)
{
  char buf[24];
  int i = 0;

  do{
    buf[i++] = digits[x % base];
  }while((x /= base) != 0);
  if(neg)
    buf[i++] = '-';

  while(--i >= 0)
    putc(out, buf[i]);
}

static void
printptr(struct print_buffer *out, uint64 x) {
  int i;
  putc(out, '0');
  putc(out, 'x');
  for (i = 0; i < (sizeof(uint64) * 2); i++, x <<= 4)
    putc(out, digits[x >> (sizeof(uint64) * 8 - 4)]);
}

// Print to the given fd. Only understands %d, %x, %p, %s.
void
vprintf(int fd, const char *fmt, va_list ap)
{
  char *s;
  int c, i, state;
  struct print_buffer out = {.fd = fd};

  state = 0;
  for(i = 0; fmt[i]; i++){
    c = fmt[i] & 0xff;
    if(state == 0){
      if(c == '%'){
        state = '%';
      } else {
        putc(&out, c);
      }
    } else if(state == '%'){
      if(c == 'd'){
        int n = va_arg(ap, int);
        printint(&out, n < 0 ? 0U - (uint)n : (uint)n, 10, n < 0);
      } else if(c == 'l') {
        printint(&out, va_arg(ap, uint64), 10, 0);
      } else if(c == 'x') {
        printint(&out, (uint)va_arg(ap, int), 16, 0);
      } else if(c == 'p') {
        printptr(&out, va_arg(ap, uint64));
      } else if(c == 's'){
        s = va_arg(ap, char*);
        if(s == 0)
          s = "(null)";
        while(*s != 0){
          putc(&out, *s);
          s++;
        }
      } else if(c == 'c'){
        putc(&out, va_arg(ap, int));
      } else if(c == '%'){
        putc(&out, c);
      } else {
        // Unknown % sequence.  Print it to draw attention.
        putc(&out, '%');
        putc(&out, c);
      }
      state = 0;
    }
  }
  flush(&out);
}

void
fprintf(int fd, const char *fmt, ...)
{
  va_list ap;

  va_start(ap, fmt);
  vprintf(fd, fmt, ap);
  va_end(ap);
}

void
printf(const char *fmt, ...)
{
  va_list ap;

  va_start(ap, fmt);
  vprintf(1, fmt, ap);
  va_end(ap);
}
