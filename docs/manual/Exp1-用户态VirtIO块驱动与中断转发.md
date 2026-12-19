# 实验一　用户态 VirtIO 块驱动与中断转发

文档许可：[CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/)

对应课程章节：《操作系统原理》I/O 子系统、MMIO 与 DMA、外部中断控制（PLIC）、进程地址空间与最小权限隔离

---

## 1. 实验目标与前置条件

### 1.1 实验目标

1. 理解将块设备驱动从单内核迁出至独立用户态进程的系统架构，掌握内核只读启动包如何打破“挂载根文件系统依赖块驱动、加载块驱动又依赖根文件系统”的引导循环。
2. 掌握 **VirtIO 1.3 现代 MMIO（Version=2）** 的初始化状态机、特性位协商（`VMM_F_VERSION1`、`VMM_F_FLUSH`、`FEATURES_OK` 读回校验）以及 **Split Virtqueue 三段描述符链** 的构造与内存屏障保序要求。
3. 理解内核 PLIC 外部中断确认与用户态 `drv_wait_irq()` 唤醒链路，以及主盘 I/O 错误如何沿 `disk_read/disk_write → bcache → FAT32` 向上安全传播。
4. 独立实现VirtIO 队列与完成项的三级任务，完成系统验收和 Ctrl-1 对照分析。

### 1.2 环境与前置要求

- 运行环境：Linux 或 WSL2（参考 [开发环境搭建与工程构建指南](../03-开发环境搭建与工程构建指南.md)，可先执行 `bash scripts/check-env.sh` 校验工具链）。
- 题目分支：`student-exp1`（根目录下附带简明入口 `STUDENT.md`）；完整参考答案：`main`。

---

## 2. 实验原理与背景知识

### 2.1 为什么把块设备驱动移出内核态？

在原版 `xv6-k210` 及经典 `xv6-riscv` 中，磁盘驱动直接编译进内核态并拥有全物理内存访问权限；驱动中一旦出现指针越界、死循环或协议状态错乱，整台内核立即崩溃。

微内核/混合内核思路将驱动下沉到独立用户进程 `virtblkd`：内核保留极简的**可信块代理**（`kernel/blkdev.c`），仅向当前活跃的 `virtblkd` 映射**4 个专属物理页**（1 页 MMIO 寄存器 + 3 页本代际 DMA 队列/数据页），且驱动无法看到内核内存或另一块磁盘的寄存器。

### 2.2 端到端 I/O 与中断转发路径

从普通用户进程读写 FAT32 文件到硬件落盘返回，完整经过以下控制流与数据流：

```mermaid
sequenceDiagram
  autonumber
  participant App as 应用进程 (blkverify)
  participant FS as FAT32 / bcache
  participant Proxy as 内核块代理 (blkdev.c)
  participant Drv as 用户态驱动 (virtblkd)
  participant Dev as QEMU VirtIO-MMIO v2
  participant PLIC as 内核 PLIC 陷阱处理

  App->>FS: read() / write() / blk_flush()
  FS->>Proxy: disk_read / disk_write / blk_io()
  Note over Proxy: 写操作将业务数据拷入本代际 data_pa
  Proxy->>Drv: drv_recv(&req) 交付 48B 请求消息
  Drv->>Dev: vmm_submit() 写 3 段描述符 + fence + 推进 avail->idx + 写 VMM_NOTIFY
  Drv->>Proxy: drv_wait_irq() 休眠等待中断
  Dev-->>PLIC: 写入 used 环并拉高外部中断线
  PLIC->>Dev: 读 VMM_IRQ_STATUS 并写 VMM_IRQ_ACK 清除中断
  PLIC->>Proxy: blk_irq(dev) 唤醒阻塞中的 virtblkd
  Drv->>Drv: vmm_poll() 校验 used->idx / id / len / result==0
  Drv->>Proxy: drv_complete(&cpl) 回报 32B 完成消息
  Note over Proxy: 核验 epoch/attempt/长度；读操作将 data_pa 拷回上层缓冲
  Proxy-->>FS: 返回 BLK_RES_OK / BLK_RES_DENIED / BLK_RES_UNKNOWN
  FS-->>App: 系统调用返回
```

### 2.3 VirtIO-MMIO v2 初始化状态机与特性协商原理

VirtIO 1.3 规范第 3.1.1 节强制要求现代模式（`VMM_VERSION == 2`）按严格次序初始化设备（此前必须由内核将 `VMM_STATUS` 写 `0` 并读回 `0` 确认复位）：

1. **设备身份核验**：确认 `VMM_MAGIC == 0x74726976`（`"virt"`）、`VMM_VERSION == 2`、`VMM_DEVICE == 2`（块设备）且 `VMM_STATUS == 0`。
2. **置位 `ACKNOWLEDGE (1)` 与 `DRIVER (2)`**：向设备宣告系统已识别并加载对应驱动。
3. **特性位高低 32 位协商**：
   - 写 `VMM_DEV_SEL = 0` 读取低 32 位设备特性 `low`：必须支持 `VMM_F_FLUSH (1 << 9)`（保证后续持久化屏障生效），且不能置位 `VMM_F_RO (1 << 5)`（本实验拒绝只读盘）。
   - 写 `VMM_DEV_SEL = 1` 读取高 32 位设备特性 `high`：必须支持 `VMM_F_VERSION1 (1)`（即规范中的第 32 位 `VIRTIO_F_VERSION_1`，强制启用现代小端定长格式与显式物理地址）。
   - 通过 `VMM_DRV_SEL = 0/1` 与 `VMM_DRV_FEAT` 向设备回写驱动最终选定的特性子集。
4. **写并读回 `FEATURES_OK (8)`**：驱动置位 `VMM_FEATURES_OK` 后，**必须立刻再次读回 `VMM_STATUS` 检查该位是否仍然保持为 1**。若设备无法接受驱动所选的特性组合，设备会主动清零 `FEATURES_OK`，此时驱动必须放弃初始化并返回错误，绝不可盲目激活队列。
5. **配置队列 0 与置位 `DRIVER_OK (4)`**：选择 `VMM_QUEUE_SEL = 0`，校验 `VMM_QUEUE_READY == 0` 且 `VMM_QUEUE_MAX >= 8`，检查 `desc_pa`/`used_pa`/`data_pa` 均 4 KiB 对齐，分别写入 `VMM_DESC_*`、`VMM_AVAIL_*`、`VMM_USED_*` 的 64 位物理地址，执行全向内存屏障 `fence iorw, iorw` 后写 `VMM_QUEUE_READY = 1` 与 `VMM_DRIVER_OK`。

### 2.4 Split Virtqueue 三段描述符链与内存屏障

本实验单页 `desc_pa` 内紧凑布局了描述符表（`+0`）、Available 环（`+128`）、块请求头（`+256`）和 1 字节结果字（`+272`）。每次块请求使用 3 个（FLUSH 为 2 个）链接描述符：

| 描述符 | 物理地址 | 长度 | 标志位 | 方向与作用 |
| :---: | --- | :---: | --- | --- |
| `desc[0]` | `desc_pa + 256` | 16 B | `NEXT` | **设备只读**：`struct vmm_header`（`type`、`sector`） |
| `desc[1]` | `data_pa`（FLUSH 跳过） | `nr_sectors * 512` | `NEXT`（读操作另加 `WRITE`） | **数据缓冲**：读操作由设备写内存，写操作由设备读内存 |
| `desc[2]` | `desc_pa + 272` | 1 B | `WRITE` | **设备可写**：1 字节完成状态字（提交前预填 `0xff`，成功时设备写 `0`） |

**双屏障规则**：在 RISC-V 弱内存序模型下，提交请求前必须在写完描述符内容与 `avail->ring[]` 后执行 `fence iorw, iorw` 再更新 `avail->idx`，随后再执行一次 `fence iorw, iorw` 才写 `VMM_NOTIFY` 门铃；轮询 `used->idx` 变化后也必须执行 `fence iorw, iorw` 才能读取 `used->ring[]` 与 DMA 数据，防止乱序读取旧内存。

---

## 3. 代码结构与实现指导

### 3.1 涉及核心文件导读

| 文件路径 | 角色与阅读重点 |
| --- | --- |
| `kernel/include/virtio_modern.h` | VirtIO-MMIO v2 全部寄存器偏移、特性位、用户态 4 页虚拟地址常量与 `vmm_read/vmm_write/vmm_addr/vmm_fence` 辅助函数 |
| `kernel/include/virtio_split.h` | **实验一核心修复文件**：内核参考驱动与用户态驱动共用的 `vmm_start()`、`vmm_submit()`、`vmm_poll()` 内联库 |
| `xv6-user/virtblkd.c` | 用户态驱动主程序：`drv_ready(0)` 取 DMA 物理地址 → `vmm_start()` → `drv_ready(1)` 报容量与特性 → `drv_recv`/`vmm_submit`/`drv_wait_irq`/`vmm_poll`/`drv_complete` 服务循环 |
| `kernel/bootbundle.S` | 利用 `.incbin` 将 `drvinit`/`virtblkd`/`recfsd` 内嵌进内核只读启动包 |
| `kernel/blkdev.c` | 重点阅读 `sys_drv_spawn`（4 页映射）、`sys_drv_ready`（两阶段握手与 0 号扇区探测）、`blk_irq`（PLIC 转发唤醒） |
| `kernel/disk.c` · `kernel/bio.c` · `kernel/fat32.c` | 观察 `disk_read`/`disk_write` 返回错误码如何经 `bread()` 释放缓存并安全上报至 FAT32 与 `blkverify` |
| `kernel/virtio_modern.c` | 与用户态驱动共用 `virtio_split.h` 的内核态现代 VirtIO 对照驱动（`BLOCK_MODE=modern`） |

### 3.2 分级实现与自测

在 `student-exp1` 的 `kernel/include/virtio_split.h` 中依次实现三级任务。搜索 `TODO(EXP1-L`，同一级可能有多处。保留函数签名和已有调用端。先用宿主 C 编译器检查各级，完成三级后再运行 QEMU。

宿主测试默认调用 `cc`，可用 `--cc gcc` 或 `--cc clang` 指定。`--level N` 累计检查前 N 级。测试用模拟设备和实际 C 函数检查行为，无法替代真实中断、跨核内存顺序及持久化的系统验证。

#### L1 基础 · 设备协商与初始化

实现 `vmm_start`。核验魔数、现代版本、块设备类型和复位态。按顺序写 ACKNOWLEDGE 和 DRIVER。区分设备特性高低字，只接受支持 FLUSH、VERSION_1 的可写盘，只回写所需位，读回 FEATURES_OK。检查队列 0 可用、容量足够且三个页地址对齐，再初始化游标并发布三个 64 位物理地址。屏障后启用队列，最后置 DRIVER_OK。成功返回 0，失败返回 -1。

`python3 tools/labs/check.py 1 --level 1`

对比拒绝特性和只读盘的寄存器访问顺序，说明两种路径在哪一步停止。

#### L2 进阶 · 构造并发布请求

实现 `vmm_submit`。从操作码、LBA 和长度生成请求头，清零保留字段，预置状态 0xff。构造头、可选数据、状态描述符。区分设备读写方向，FLUSH 不带数据且扇区为零。把链头写入 avail 槽位，用两道屏障分别约束索引发布与门铃通知。

`python3 tools/labs/check.py 1 --level 2`

画出 READ 和 FLUSH 两条链，指出首个屏障前哪些字段必须可见。

#### L3 挑战 · 解析异常完成项

实现 `vmm_poll`。队列深度为 1。无新项返回 PENDING。先观察 used 索引，再经读屏障读取条目，校验步长、链头和实际写入字节数。正确处理 65535 → 0，设备错误 1、2 与未知状态分别映射为 IO_ERROR 和 MALFORMED。完成项只能消费一次。

`python3 tools/labs/check.py 1 --level 3`

增加一个畸形完成项用例，并给出合法读请求与畸形项的状态、长度和游标变化。

---

## 4. 四步法实验流程

### 第一步　预测（Predict）

动手修改代码前，在实验报告中完成以下推导：
1. 绘制 `bread → blk_io → drv_recv → split queue → IRQ → drv_complete` 的完整时序图，明确标注：
   - 每次用户态与内核态的切换边界；
   - 描述符表、Available 环、Used 环各自的生产者与消费者；
   - `desc[0..2].addr` 存放的是虚拟地址还是物理地址，以及为什么。
2. 解释为什么向 `VMM_STATUS` 写入 `VMM_FEATURES_OK` 之后**必须再读回核验**，而不能直接进入队列配置阶段。
3. 预测：如果 `vmm_start()` 持续返回 `-1`，内核在启动主盘 `dev0` 时会发生 kernel panic 还是进入何种降级状态？旧代分配的 3 页 DMA 是否会被泄漏？

### 第二步　复现（Reproduce）

运行 `python3 tools/labs/check.py 1`。初始三级均应失败。先记录每级的首个失败断言，对照源码解释原因。初始骨架若直接在 QEMU 启动，预期现象为初始化拒绝激活设备。每实现一级，运行第 3.2 节对应命令，核对已完成各级继续通过。

### 第三步　实现与系统验收（Fix）

三级自测通过后，在 Linux 或 WSL2 运行以下命令。

```bash
# 1. 自动验收：F00（基线写入、刷盘与冷启动读回）与 F09（读 EIO 传播与坏 BPB 拒挂）
python3 tools/recovery/run.py --build --case F00 --case F09 --cpus 1 --skip-usertests

# 2. 如需顺带回归继承的完整 xv6 usertests（约 1–2 分钟）
python3 tools/recovery/run.py --build --case F00 --cpus 2 --timeout 180
```

#### 手工交互测试与预期输出

```bash
make -j build fs LAB=1 CPUS=1 RAM_MB=16
make run LAB=1 CPUS=1 RAM_MB=16
```

进入 xv6 Shell 后依次执行以下命令：

```text
drvtop
blkverify seed
blkverify write 42
blkverify check 42
drvtop
```

预期可观测结果：
- `drvtop` 显示 `DEV0` 与 `DEV1` 均为 `state=READY epoch=1`、`queued=0`、`quarantine=0`、`rejected=0`；
- `blkverify` 依次输出 `BLKVERIFY_SEED OK`、`BLKVERIFY_WRITE value=42 OK`、`BLKVERIFY_CHECK value=42 OK`；
- 在 F09 串口日志中，目标扇区注入一次性读错时输出 `FAT32_READ_ERROR sector=<lba> status=-1` 与 `BLKVERIFY_ERROR stage=read`，紧接着重读同一扇区成功且 `blkverify resources` 的进程/空闲页/忙缓存数保持不变；破坏 BPB 扇区冷启动后输出 `FAT32_MOUNT_FAILED` 并稳定停在诊断控制台。

### 第四步　迁移与受控对照（Transfer & Ctrl-1）

1. **权限与地址边界思考**：
   - 指出内核在何处限定驱动进程的页表映射权限与系统调用白名单，并说明为何绝不应把 `data_pa` 等物理 DMA 地址暴露给普通应用程序。
2. **执行 Ctrl-1 受控性能对照（用户态驱动 vs 同协议内核态现代驱动）**：
   保持完全相同的 `CPUS=1`、`RAM_MB=16`、`seed=42`、队列深度 1、`cache=none` 与初始镜像，分别采集 128 次顺序与随机 `write + FLUSH + read` 样本并汇总图表：

```bash
# 1. 采集用户态现代 VirtIO 驱动样本
python3 tools/recovery/run.py --build --case F00 --cpus 1 --skip-usertests \
  --bench-samples 128 --variant user --output recovery-runs/ctrl1

# 2. 采集同协议内核态现代 VirtIO 驱动样本
python3 tools/recovery/run.py --build --case F00 --cpus 1 --skip-usertests \
  --bench-samples 128 --variant kernel --output recovery-runs/ctrl1

# 3. 自动配对校验并生成 Ctrl-1.csv 与 Ctrl-1.svg
python3 tools/recovery/bench_plot.py --group Ctrl-1 \
  --evidence recovery-runs/ctrl1 --output recovery-runs/ctrl1-report
```

结合输出对比两者的 P50/P95/P99 延迟、墙钟吞吐量与 QEMU CPU 秒数，分析在同步落盘场景下驱动隔离的真实开销落在何处。

---

## 5. 评分细则与提交清单

提交材料应包含：修改后的 `virtio_split.h`、预测时序图、F00/F09 自动验收日志（`run.json` 与串口日志）、手工 `drvtop` 记录以及 Ctrl-1 对照分析报告。

| 评分项 | 分值 | 验收标准 |
| --- | :---: | --- |
| L1 设备协商与初始化 | 20 | `vmm_start` 通过对应自测（12 分），完成本级分析或新增反例（8 分） |
| L2 构造并发布请求 | 20 | `vmm_submit` 通过对应自测（12 分），完成本级分析或新增反例（8 分） |
| L3 解析异常完成项 | 20 | `vmm_poll` 通过对应自测（12 分），完成本级分析或新增反例（8 分） |
| 系统验收 | 24 | F00 冷启动读回和 F09 读错与坏盘保护，提交运行清单及原始证据 |
| 对照与迁移 | 16 | 完成 Ctrl-1，解释实测结果、限制与迁移方案 |

---

## 6. 与现有实验相比的完善性与创新点

- **从 legacy 升级至现代 VirtIO 1.3 协议并移出内核态**：区别于传统 xv6 课程直接在内核中硬编码 legacy VirtIO 的做法，本实验要求学生掌握现代 v2 特性位高低字协商、显式 64 位物理地址与三段描述符链，同时通过内核启动包和 4 页最小映射真正完成驱动隔离。
- **补齐读错传播与坏盘安全停机验证（F09）**：原版 xv6 假设磁盘永不出错，而本实验通过宿主机 NBD 对指定数据 LBA 注入单次 `EIO` 与损坏 BPB，直观验证块缓存解锁释放与文件系统防静默损坏边界。
- **内置同传输协议内核态对照组（Ctrl-1）**：内核驱动 `virtio_modern.c` 与用户态驱动 `virtblkd.c` 共享同一 `virtio_split.h` 队列实现，剥离协议差异，使学生能用受控数据定量评估微内核驱动隔离的真实性能代价。
