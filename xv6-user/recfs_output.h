#ifndef RECFS_OUTPUT_H
#define RECFS_OUTPUT_H

// xv6 printf issues one write per character. Send receipt events in one write.
static char *
recfs_text(char *p, const char *text)
{
  while (*text)
    *p++ = *text++;
  return p;
}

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
