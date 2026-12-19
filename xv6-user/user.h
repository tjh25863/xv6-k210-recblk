#include "kernel/include/types.h"
#include "kernel/include/stat.h"
#include "kernel/include/fcntl.h"

struct stat;
struct rtcdate;
struct sysinfo;

// system calls
int fork(void);
int exit(int) __attribute__((noreturn));
int wait(int*);
int pipe(int*);
int write(int fd, const void *buf, int len);
int read(int fd, void *buf, int len);
int close(int fd);
int kill(int pid);
int exec(char*, char**);
int open(const char *filename, int mode);
int fstat(int fd, struct stat*);
int mkdir(const char *dirname);
int chdir(const char *dirname);
int dup(int fd);
int getpid(void);
char* sbrk(int size);
int sleep(int ticks);
int uptime(void);
int test_proc(int);
int dev(int, short, short);
int readdir(int fd, struct stat*);
int getcwd(char *buf);
int remove(char *filename);
int trace(int mask);
int sysinfo(struct sysinfo *);
int rename(char *old, char *new);

// RecBlk 可恢复块驱动、RecFS 持久回执服务及评测辅助系统调用声明。
struct blk_driver_config;
struct blk_req_msg;
struct blk_cpl_msg;
struct blk_snapshot;
struct blk_resources;
int drv_spawn(int dev);                             // 监督进程拉起块驱动或 recfsd
int drv_wait_evt(void);                             // 监督进程等待故障/重启事件
int drv_recover(int dev);                           // 监督进程触发设备冻结/撤销/复位恢复
int drv_ready(int phase, struct blk_driver_config *); // 驱动两阶段启动握手（0 取配置 / 1 报就绪）
int drv_recv(struct blk_req_msg *);                 // 驱动阻塞接收一条块 I/O 请求
int drv_wait_irq(void);                             // 驱动阻塞等待设备中断唤醒
int drv_complete(struct blk_cpl_msg *);             // 驱动上报带 epoch/attempt 校验的完成回执
int blk_stat(int dev, struct blk_snapshot *);       // 获取设备状态机与页生命周期快照
int blk_raw_io(int op, uint64 lba, int nsectors, void *buf); // recfsd 对 dev1 执行原始扇区读写/刷盘
int recfs_ipc(int action, void *message);           // RecFS 同步 RPC 通道（注册/收包/回复/调用）
int blk_flush(void);                                // 将 dev0 脏缓存块与设备写缓存同步落盘
int blk_resources(struct blk_resources *);          // 查询进程、空闲页及在途缓冲区计数
int blk_fault(int dev, int mode);                   // 武装一次受控故障注入（仅测试版本有效）
int blk_seek(int fd, uint32 offset);                // 调整普通文件的读写偏移量
uint64 blk_time(void);                              // 读取硬件时间基准计数器（10 MHz）

// ulib.c
int stat(const char*, struct stat*);
char* strcpy(char*, const char*);
char* strcat(char*, const char*);
void *memmove(void*, const void*, int);
char* strchr(const char*, char c);
int strcmp(const char*, const char*);
void fprintf(int, const char*, ...);
void printf(const char*, ...);
char* gets(char*, int max);
uint strlen(const char*);
void* memset(void*, int, uint);
void* malloc(uint);
void free(void*);
int atoi(const char*);
int memcmp(const void *, const void *, uint);
void *memcpy(void *, const void *, uint);
