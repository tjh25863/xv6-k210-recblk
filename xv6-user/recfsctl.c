#include "xv6-user/user.h"
#include "kernel/include/recfsipc.h"
#include "xv6-user/recfs_output.h"

static int
parse_key_part(const char *s, uint64 *result)
{
  uint64 value = 0;
  for (; *s; s++) {
    if (*s < '0' || *s > '9' || value > (~0UL - (*s - '0')) / 10)
      return -1;
    value = 10 * value + (*s - '0');
  }
  if (!value)
    return -1;
  *result = value;
  return 0;
}

static void
usage(void)
{
  fprintf(2, "usage: recfsctl append CLIENT SESSION SEQ PAYLOAD [after-prepare|after-commit]\n");
  fprintf(2, "       recfsctl get CLIENT SESSION SEQ\n");
  exit(2);
}

int
main(int argc, char **argv)
{
  struct recfs_message message;
  memset(&message, 0, sizeof(message));

  if (argc < 5)
    usage();
  if (strcmp(argv[1], "get") == 0 && argc == 5)
    message.operation = RECFS_GET;
  else if (strcmp(argv[1], "append") == 0 && (argc == 6 || argc == 7)) {
    message.operation = RECFS_APPEND;
    message.length = strlen(argv[5]);
    if (!message.length || message.length > RECFS_PAYLOAD_MAX)
      usage();
    memmove(message.payload, argv[5], message.length);
  } else {
    usage();
  }
  if (parse_key_part(argv[2], &message.key.client) < 0 ||
      parse_key_part(argv[3], &message.key.session) < 0 ||
      parse_key_part(argv[4], &message.key.seq) < 0)
    usage();

  if (argc == 7) {
    if (strcmp(argv[6], "after-prepare") == 0)
      message.fault_point = RECFS_AFTER_PREPARE;
    else if (strcmp(argv[6], "after-commit") == 0)
      message.fault_point = RECFS_AFTER_COMMIT;
    else
      usage();
  }

  int status = recfs_ipc(RECFS_CALL, &message);
  if (status == RECFS_OK)
    status = message.status;
  if (status != RECFS_OK) {
    printf("[RECFS_ERROR] status=%d\n", status);
    exit(1);
  }
  recfs_receipt_event("[RECFS_RECEIPT]", &message);
  exit(0);
}
