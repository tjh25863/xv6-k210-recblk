#ifndef RECBLK_LAB_HOST_H
#define RECBLK_LAB_HOST_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

// Host ABI shim: xv6 uses LP64, while Windows unsigned long is only 32 bits.
#define RECBLK_HOST_TEST
#define __TYPES_H
typedef unsigned int uint;
typedef unsigned char uchar;
typedef uint8_t uint8;
typedef uint16_t uint16;
typedef uint32_t uint32;
typedef uint64_t uint64;

#define CHECK(expr) do { \
  if (!(expr)) { \
    fprintf(stderr, "%s:%d [%s] %s\n", __FILE__, __LINE__, __func__, #expr); \
    exit(1); \
  } \
} while (0)

static void basic(void);
static void advanced(void);
static void challenge(void);

int main(int argc, char **argv)
{
  if (argc != 2)
    return 2;
  switch (atoi(argv[1])) {
    case 1: basic(); break;
    case 2: advanced(); break;
    case 3: challenge(); break;
    default: return 2;
  }
  return 0;
}
#endif
