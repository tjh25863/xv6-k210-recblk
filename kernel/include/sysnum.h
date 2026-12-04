#ifndef __SYSNUM_H
#define __SYSNUM_H

// System call numbers
#define SYS_fork         1
#define SYS_exit         2
#define SYS_wait         3
#define SYS_pipe         4
#define SYS_read         5
#define SYS_kill         6
#define SYS_exec         7
#define SYS_fstat        8
#define SYS_chdir        9
#define SYS_dup         10
#define SYS_getpid      11
#define SYS_sbrk        12
#define SYS_sleep       13
#define SYS_uptime      14
#define SYS_open        15
#define SYS_write       16
#define SYS_remove      17
#define SYS_trace       18
#define SYS_sysinfo     19
#define SYS_mkdir       20
#define SYS_close       21
#define SYS_test_proc   22
#define SYS_dev         23
#define SYS_readdir     24
#define SYS_getcwd      25
#define SYS_rename      26

#define SYS_drv_spawn         27
#define SYS_drv_wait_evt      28
#define SYS_drv_recover       29
#define SYS_drv_ready         30
#define SYS_drv_recv          31
#define SYS_drv_wait_irq      32
#define SYS_drv_complete      33
#define SYS_blk_stat          34
#define SYS_blk_raw_io        35
#define SYS_recfs_ipc         36
#define SYS_blk_flush         37
#define SYS_blk_resources     38
#define SYS_blk_fault         39
#define SYS_blk_seek          40

#define SYS_blk_time          41

#endif