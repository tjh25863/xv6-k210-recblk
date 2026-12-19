// recfsipc.h —— RecFS 持久回执服务与客户端之间的内核邮箱 IPC 协议定义
#ifndef RECFS_IPC_H
#define RECFS_IPC_H

#include "kernel/include/types.h"

// 单条追加记录允许的最大负载字节数（使整条 Prepare 记录适配单个 512B 扇区）
#define RECFS_PAYLOAD_MAX 452

// sys_recfs_ipc 系统调用动作码
enum recfs_action {
  RECFS_CALL = 1,   // 客户端发起同步 RPC 调用
  RECFS_RECEIVE,    // 服务端（需 CAP_RAW_VOL）阻塞接收挂起请求
  RECFS_REPLY,      // 服务端按 cookie 回传执行结果与回执
  RECFS_REGISTER,   // 服务端启动完成后向内核邮箱注册自身
};

// RecFS 逻辑业务操作类型
enum recfs_operation {
  RECFS_APPEND = 1, // 携带 OpKey 的持久追加写操作
  RECFS_GET,        // 仅按 OpKey 查询历史已提交回执
};

// 实验构建（LAB=1）支持的 RecFS 提交边界故障注入点
enum recfs_fault_point {
  RECFS_NO_FAULT = 0,   // 正常执行无故障
  RECFS_AFTER_PREPARE,  // F04：Prepare 刷盘后、Commit 发送前退出
  RECFS_AFTER_COMMIT,   // F05：Commit 第二次刷盘后、回复客户端前退出
};

// RecFS 邮箱与存储语义状态码
enum recfs_status {
  RECFS_OK = 0,         // 操作或查询成功
  RECFS_INVALID = -1,   // 参数非法、拷贝失败或无权操作
  RECFS_OFFLINE = -2,   // 服务端尚未注册或已下线
  RECFS_REPLY_LOST = -3,// 服务端在处理期间退出或客户端被杀，结果未知需重试
  RECFS_CONFLICT = -4,  // 相同 OpKey 但负载内容不一致，拒绝覆写
  RECFS_FULL = -5,      // 顺序日志或回执表空间已满
  RECFS_READ_ONLY = -6, // 检测到日志完整性异常，卷已切入只读保护
  RECFS_NOT_FOUND = -7, // GET 查询未命中已提交回执
  RECFS_IO = -8,        // 底层原始块卷 I/O 失败
};

// RIFL 风格客户端持久请求唯一键（三元组均非零）
struct recfs_key {
  uint64 client;  // 持久化客户端标识
  uint64 session; // 会话代际号
  uint64 seq;     // 会话内单调请求序号
};

// 客户端与 RecFS 服务端双向传递的 RPC 消息载荷
struct recfs_message {
  struct recfs_key key;              // 持久去重请求键
  uint32 operation;                  // 业务操作（RECFS_APPEND / RECFS_GET）
  uint32 fault_point;                // 实验故障注入点（仅 LAB=1 允许非零）
  uint32 length;                     // 有效负载字节长度
  uint8 payload[RECFS_PAYLOAD_MAX];  // 追加写入的原始字节负载
  uint64 cookie;                     // 内核分配的单调调用令牌，防串答旧回复
  uint64 offset;                     // 返回的逻辑文件起始偏移（回执字段）
  uint64 txn;                        // 返回的提交事务号（回执字段）
  uint32 payload_crc;                // 返回的负载 CRC32 校验值（回执字段）
  int status;                        // 返回的处理状态码（enum recfs_status）
};

struct proc;
// 初始化 RecFS 内核邮箱自旋锁
void recfs_ipc_init(void);
// 进程退出钩子：服务端异常退出时唤醒等待中的客户端并置状态为 LOST
void recfs_ipc_exit(struct proc *);
// RecFS 邮箱统一系统调用入口
uint64 sys_recfs_ipc(void);

#endif
