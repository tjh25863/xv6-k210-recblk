# xv6-k210-RecBlk

2026 华东区域赛操作系统原理方向（2）实验工程。基于华科 `xv6-k210`，实现可恢复的用户态 VirtIO 块驱动、有序请求重放，以及跨服务重启和客体冷启动的 RecFS 持久回执。本文档采用 CC BY-SA 4.0。

## 启动和验收

在 Linux 或 WSL2 中运行。已使用 Ubuntu 24.04、RISC-V GCC 13 和 QEMU 8.2.2 验证。详细步骤与常见问题排查见 [开发环境搭建与工程构建指南](docs/03-开发环境搭建与工程构建指南.md)。

```bash
# 一键安装依赖并执行环境体检（Ubuntu / Debian / WSL2）
bash scripts/setup-env.sh
bash scripts/check-env.sh --with-tests

# 构建含故障注入的实验版镜像并运行全量双核验收
make -j build fs LAB=1 CPUS=2 RAM_MB=16
python3 tools/recovery/run.py --all --cpus 2 --repeat 30 --cold-boot
```

验收使用每轮独立磁盘副本，记录 QEMU 串口、NBD 事件、内核与镜像哈希，并在 `recovery-runs/` 写入 `run.json`。`--skip-usertests` 使 F00 只运行本工程的 FAT32 定向验收。单独检查继承的用户测试套件时，执行 `python3 tools/recovery/run.py --case F00 --cpus 2 --timeout 180`。

干净检出后的双核 F00–F09 与完整 `usertests` 均已通过。F08 连续完成 30 次热重启，三个资源计数回到热身状态。 [双核验收清单](docs/evidence/acceptance/92a25fb6280d/run.json)

手工演示使用 `make run LAB=1 CPUS=2 RAM_MB=16`。Shell 命令 `drvtop` 查看快照，`drvtop watch` 刷新状态，`blkverify seed` 创建验证文件，`blkverify write 42` 覆写并刷盘。真实在途故障由 `run.py --case F02` 的宿主 NBD 门控触发。`LAB=0` 是默认的常规构建，故障注入和教学对照在 `LAB=1` 使用。

## 提交结构

| 分支或文件 | 用途 |
| --- | --- |
| `main` | 参考答案工程（43 个核心/增量源码文件均含完整中文注释） |
| `student-exp1` · `student-exp2` · `student-exp3` | 三套独立可构建题目版（各含 `STUDENT.md` 与精准 TODO 骨架） |
| `baseline` · `v0.0-baseline` | 赛事参照基线及可核对的上游原始提交 |
| [一键环境脚本](scripts/setup-env.sh) · [环境体检脚本](scripts/check-env.sh) · [构建指南](docs/03-开发环境搭建与工程构建指南.md) | 辅助建立与校验编译/验证环境、构建参数矩阵与调试排错 |
| [设计与评测报告](docs/00-设计总报告与评测白皮书.md) | 系统架构、权限隔离、八态恢复机、持久回执、实测数据及创新点对比 |
| [参照版本与增量](docs/01-参照版本与增量贡献说明.md) | 代码来源、授权及逐目录增量统计 |
| [AI 工具使用说明](docs/02-AI辅助工具使用说明与交互记录.md) | AI 参与范围、关键交互和人工复核项 |
| [系统接口与数据格式手册](docs/04-系统接口与数据格式参考手册.md) | 15 个新增系统调用 ABI、VirtIO 寄存器、RecFS 512B 盘面格式与事件字典 |
| [教学总览与大纲](docs/manual/00-实验课程总览与教学大纲.md) · [实验一](docs/manual/Exp1-用户态VirtIO块驱动与中断转发.md) · [实验二](docs/manual/Exp2-驱动崩溃隔离、设备复位与在途重放.md) · [实验三](docs/manual/Exp3-基于持久回执的精确一次存储服务.md) | 课程知识图谱、学时规划与三套四步法实验指导书 |
| [评测证据](docs/evidence/README.md) · [题目版试做反馈](docs/trial-feedback.md) | F00–F09 串口、宿主事件、三组对照 CSV/SVG 与题目版试做复原记录 |
| [答辩 PPTX](docs/defense/RecBlk-答辩展示.pptx) · [演示脚本](docs/defense/五分钟演示脚本.md) · [追问 50 题](docs/defense/答辩追问50题.md) · [实测事件回放](docs/defense/RecBlk-实测事件回放.mp4) | 五分钟演示、追问备答及实测回放 |

原项目说明保存在 [上游 README](README_cn.md)，代码沿用 [仓库许可](LICENSE) 及各文件原授权声明。

<details>
<summary>原版英文 README</summary>

# XV6-RISCV On K210
Run xv6-riscv on k210 board  
[English](./README.md) | [中文](./README_cn.md)   

```
 (`-')           (`-')                   <-.(`-')                            
 (OO )_.->      _(OO )                    __( OO)                            
 (_| \_)--.,--.(_/,-.\  ,--.    (`-')    '-'. ,--.  .----.   .--.   .----.   
 \  `.'  / \   \ / (_/ /  .'    ( OO).-> |  .'   / \_,-.  | /_  |  /  ..  \  
  \    .')  \   /   / .  / -.  (,------. |      /)    .' .'  |  | |  /  \  . 
  .'    \  _ \     /_)'  .-. \  `------' |  .   '   .'  /_   |  | '  \  /  ' 
 /  .'.  \ \-'\   /   \  `-' /           |  |\   \ |      |  |  |  \  `'  /  
`--'   '--'    `-'     `----'            `--' '--' `------'  `--'   `---''   
```

![run-k210](./img/xv6-k210_run.gif)  

## Dependencies
+ `k210 board` or `qemu-system-riscv64`
+ RISC-V Toolchain: [riscv-gnu-toolchain](https://github.com/riscv/riscv-gnu-toolchain.git)

## Installation
```bash
git clone https://github.com/HUST-OS/xv6-k210
```

## Run on k210 board
First you need to connect your k210 board to your PC.  
And check the `USB serial port` (In my situation it will be `ttyUSB0`):  
```bash
ls /dev/ | grep USB
```
Build the kernel and user program:

```bash
cd xv6-k210
make build
```
Instead of the original file system, xv6-k210 runs with FAT32. You might need an SD card with FAT32 format.  
Your SD card should NOT keep a partition table. To start `shell` and other user programs, you need to copy them into your SD card.  
First, connect and mount your SD card (SD card reader required).
```bash
ls /dev/ # To check your SD device
mount <your SD device name> <mount point>
make sdcard dst="SD card mount point"
umount <mount point>
```
Then, insert the SD card to your k210 board and run:
```bash
make run
```
Sometimes you should change the `USB serial port`:  
```bash
make run k210-serialport=`Your-USB-port`(default by ttyUSB0)
```
Ps: Most of the k210-port in Linux is ttyUSB0, if you use Windows or Mac OS, this doc 
may help you: [maixpy-doc](https://maixpy.sipeed.com/zh/get_started/env_install_driver.html#)  

## Run on qemu-system-riscv64
First, make sure `qemu-system-riscv64` is installed on your system.  
Second, make a disk image file with FAT32 file system.
```bash
make fs
```
It will generate a disk image file `fs.img`, and compile some user programs like `shell` then copy them into the `fs.img`.  
As long as the `fs.img` exists, you don't need to do this every time before running, unless you want to update it.

Finally, start running.
```bash
make run platform=qemu
```

Ps: Press Ctrl + A then X to quit qemu.

## About shell

The shell commands are user programs, too. Those program should be put in a "/bin" directory in your SD card or the `fs.img`.  
Now we support a few useful commands, such as `cd`, `ls`, `cat` and so on.

In addition, `shell` supports some shortcut keys as below:

- Ctrl-H -- backspace  
- Ctrl-U -- kill a line  
- Ctrl-D -- end of file (EOF)  
- Ctrl-P -- print process list  

## Add my programs on xv6-k210
1. Make a new C source file in `xv6-user/` like `myprog.c`, and put your codes;
2. You can include `user.h` to use the functions declared in it, such as `open`, `gets` and `printf`;
3. Add a line "`$U/_myprog\`" in `Makefile` as below:
    ```Makefile
    UPROGS=\
        $U/_init\
        $U/_sh\
        $U/_cat\
        ...
        $U/_myprog\      # Don't ignore the leading '_'
    ```
4. Then make:
    ```bash
    make userprogs
    ```
    Now you might see `_myprog` in `xv6-user/` if no error detected. Finally you need to copy it into your SD (see [here](#run-on-k210-board))
     or FS image (see [here](#run-on-qemu-system-riscv64)).

## Progress
- [x] Multicore boot
- [x] Bare-metal printf
- [x] Memory alloc
- [x] Page Table
- [x] Timer interrupt
- [x] S mode extern interrupt
- [x] Receive uarths message
- [x] SD card driver
- [x] Process management
- [x] File system
- [x] User program
- [X] Steady keyboard input(k210)

## TODO
Fix the bugs of U-mode exception on k210.

</details>
