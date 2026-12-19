/*
 * bootbundle.S —— 内核只读启动包镜像嵌入文件
 *
 * 将独立编译的用户态核心服务 ELF（drvinit 监护程序、virtblkd 块驱动、
 * recfsd 持久回执存储服务）直接链接到内核只读段 .rodata.bootbundle，
 * 使系统在 FAT32 挂载之前即可脱离磁盘启动并热重启用户态存储服务。
 */
.section .rodata.bootbundle,"a",@progbits

/* 为指定服务生成 8 字节对齐的起止符号，供内核按字节范围加载 ELF */
.macro bundle name
.balign 8
.globl \name\()_elf, \name\()_elf_end
\name\()_elf:
.incbin "xv6-user/_\name"
\name\()_elf_end:
.endm

/* 按启动包索引依次嵌入三个常驻/可重启用户态服务 */
bundle drvinit
bundle virtblkd
bundle recfsd
