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

struct blk_driver_config;
struct blk_req_msg;
struct blk_cpl_msg;
struct blk_snapshot;
struct blk_resources;
int drv_spawn(int dev);
int drv_wait_evt(void);
int drv_recover(int dev);
int drv_ready(int phase, struct blk_driver_config *);
int drv_recv(struct blk_req_msg *);
int drv_wait_irq(void);
int drv_complete(struct blk_cpl_msg *);
int blk_stat(int dev, struct blk_snapshot *);
int blk_raw_io(int op, uint64 lba, int nsectors, void *buf);
int recfs_ipc(int action, void *message);
int blk_flush(void);
int blk_resources(struct blk_resources *);
int blk_fault(int dev, int mode);
int blk_seek(int fd, uint32 offset);
uint64 blk_time(void);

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
