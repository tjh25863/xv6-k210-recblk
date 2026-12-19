# xv6-k210-RecBlk

**2026 华东区域赛 · 操作系统原理赛道 · 方向（2）模块实验设计**

一次磁盘写入尚未完成，驱动进程就退出了，谁来接管请求？如果数据已经提交，客户端却没收到回复，重试会追加几次？三项实验沿同一条块 I/O 路径，依次实现用户态 VirtIO 驱动、跨核撤销与有序重放、RecFS 持久回执。

## 题目、答案与实验指导书

**题目工程**可从三个 `student-exp*` 分支独立检出。仅克隆 `main` 时，也可用[题目目录](labs/README.md)中的起始源码创建独立实验工作区。**参考答案工程**位于 `main` 根目录，表中列出各题需要修改的文件及对应实现。

| 实验 | 题目分支与起始源码 | 参考答案 | 指导书 | 系统验收 |
| --- | --- | --- | --- | --- |
| 一 · 用户态块驱动与中断 | [student-exp1](labs/exp1/virtio_split.h) | [virtio_split.h](kernel/include/virtio_split.h) | [实验一](docs/manual/Exp1-用户态VirtIO块驱动与中断转发.md) | F00、F09 |
| 二 · 驱动热重启与重放 | [student-exp2](labs/exp2/blk_recovery.h) | [blk_recovery.h](kernel/include/blk_recovery.h) | [实验二](docs/manual/Exp2-驱动崩溃隔离、设备复位与在途重放.md) | F01–F03、F06–F08 |
| 三 · 持久回执与崩溃恢复 | [student-exp3](labs/exp3/recfsd.c) | [recfsd.c](xv6-user/recfsd.c) | [实验三](docs/manual/Exp3-基于持久回执的精确一次存储服务.md) | F04、F05 |

[课程大纲与评分标准](docs/manual/00-实验课程总览与教学大纲.md) · [合订版实验指导书（PDF）](docs/RecBlk-实验指导书.pdf) · [题目试做记录](docs/trial-feedback.md)

各题共用[内核](kernel/)、[用户程序](xv6-user/)、[启动固件](bootloader/)、[链接脚本](linker/)、[Makefile](Makefile) 和[环境脚本](scripts/)。[分级自测](tools/labs/)检查每项实验的三级任务，[系统验收](tools/recovery/)在 QEMU 中验证故障恢复与磁盘数据。

## 启动和验收

在 Linux 或 WSL2 中运行。已使用 Ubuntu 24.04、RISC-V GCC 13 和 QEMU 8.2.2 验证。详细步骤与常见问题排查见 [开发环境搭建与工程构建指南](docs/03-开发环境搭建与工程构建指南.md)。

```bash
# 1. 环境准备与体检（Ubuntu / Debian / WSL2）
bash scripts/setup-env.sh
bash scripts/check-env.sh --with-tests

# 2. 运行三套实验共九项宿主分级自测
python3 tools/labs/check.py

# 3. 构建含故障注入的实验版镜像并运行全量双核验收
make -j build fs LAB=1 CPUS=2 RAM_MB=16
python3 tools/recovery/run.py --all --cpus 2 --repeat 30 --cold-boot
```

验收使用每轮独立磁盘副本，记录 QEMU 串口、NBD 事件、内核与镜像哈希，并在 `recovery-runs/` 写入 `run.json`。`--skip-usertests` 使 F00 只运行本工程的 FAT32 定向验收。单独检查继承的用户测试套件时，执行 `python3 tools/recovery/run.py --case F00 --cpus 2 --timeout 180`。

归档版本 `9bb015e` 通过双核 F00–F09 与完整 `usertests`。F08 连续完成 30 次热重启后，进程数、空闲页数和忙缓存数回到热身状态。每次复验的提交号、构建信息与结果见对应的 `run.json`。 [双核验收清单](docs/evidence/acceptance/92a25fb6280d/run.json)

手工演示使用 `make run LAB=1 CPUS=2 RAM_MB=16`。Shell 命令 `drvtop` 查看快照，`drvtop watch` 刷新状态，`blkverify seed` 创建验证文件，`blkverify write 42` 覆写并刷盘。真实在途故障由 `run.py --case F02` 的宿主 NBD 门控触发。`LAB=0` 是默认的常规构建，故障注入和教学对照在 `LAB=1` 使用。

## 设计、评测与开发记录

| 材料 | 用途 |
| --- | --- |
| [环境安装脚本](scripts/setup-env.sh) · [环境体检脚本](scripts/check-env.sh) · [构建指南](docs/03-开发环境搭建与工程构建指南.md) | 编译与验证环境搭建、参数矩阵、题目分支切换与 GDB 调试说明 |
| 设计总报告与评测白皮书 · [PDF](docs/00-设计总报告与评测白皮书.pdf) · [Markdown](docs/00-设计总报告与评测白皮书.md) | 系统架构、权限隔离、八态恢复机、持久回执、实测对照与对比分析 |
| [参照版本与增量](docs/01-参照版本与增量贡献说明.md) | 代码来源、许可边界与逐目录增量统计 |
| [AI 工具使用说明](docs/02-AI辅助工具使用说明与交互记录.md) | AI 辅助工具使用范围、关键技术验证与代码复核清单 |
| [系统接口与数据格式手册](docs/04-系统接口与数据格式参考手册.md) | 15 个新增系统调用 ABI、VirtIO 寄存器、RecFS 512B 盘面格式与事件字典 |
| [评测证据](docs/evidence/README.md) | F00–F09 串口与 NBD 事件、三组对照 CSV/SVG |

## 参照版本与许可

工程基于华中科技大学 HUST-OS 移植的 [xv6-k210（9f1c1bc）](https://github.com/HUST-OS/xv6-k210/tree/9f1c1bc57957ae0a59f4501ae9b6257d2648af11)。`baseline` 保存导入时的文件树，`v0.0-baseline` 指向上游原始提交。原版 [中文说明](https://github.com/HUST-OS/xv6-k210/blob/9f1c1bc57957ae0a59f4501ae9b6257d2648af11/README_cn.md)、开发报告和配图可在该基线查阅。

代码沿用[仓库 MIT 许可](LICENSE)及各文件原有授权声明，保留 [xv6 内核许可](kernel/xv6-riscv-license)、[用户程序许可](xv6-user/xv6-riscv-license)和[原作者致谢](README)。本队编写的技术文档、实验指导书与配图采用 [CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/)。
