// RecFS 持久回执服务客户端命令行工具（recfsctl）。
// 通过 recfs_ipc(RECFS_CALL) 向用户态守护进程 recfsd 发起同步 RPC，支持：
//   recfsctl append CLIENT SESSION SEQ PAYLOAD [after-prepare|after-commit] —— 幂等追加并获取回执
//   recfsctl get CLIENT SESSION SEQ                                         —— 按 OpKey 查询已提交回执
#include "xv6-user/user.h"
#include "kernel/include/recfsipc.h"
#include "xv6-user/recfs_output.h"

// 解析 OpKey 单个正整数字段（非零且检查 uint64 乘法/加法溢出）。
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

// 打印命令行用法并以退出码 2 结束。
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

  // 解析子命令与载荷长度（append 要求 1..RECFS_PAYLOAD_MAX 字节）。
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
  // 解析三元组幂等操作键 OpKey = (client, session, seq)。
  if (parse_key_part(argv[2], &message.key.client) < 0 ||
      parse_key_part(argv[3], &message.key.session) < 0 ||
      parse_key_part(argv[4], &message.key.seq) < 0)
    usage();

  // 可选的第 7 参数指定服务端崩溃故障注入点，用于验证两阶段提交的崩溃恢复语义。
  if (argc == 7) {
    if (strcmp(argv[6], "after-prepare") == 0)
      message.fault_point = RECFS_AFTER_PREPARE;
    else if (strcmp(argv[6], "after-commit") == 0)
      message.fault_point = RECFS_AFTER_COMMIT;
    else
      usage();
  }

  // 经由内核同步转发 RPC 至 recfsd，同时检查通道级错误与业务级错误。
  int status = recfs_ipc(RECFS_CALL, &message);
  if (status == RECFS_OK)
    status = message.status;
  if (status != RECFS_OK) {
    printf("[RECFS_ERROR] status=%d\n", status);
    exit(1);
  }
  // 成功时输出标准持久回执行 [RECFS_RECEIPT] off=... len=... txn=... crc=...。
  recfs_receipt_event("[RECFS_RECEIPT]", &message);
  exit(0);
}
