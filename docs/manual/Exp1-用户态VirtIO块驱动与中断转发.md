# 实验一　用户态 VirtIO 块驱动与中断转发

文档许可：[CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/)  
对应课程章节：《操作系统原理》I/O 子系统、MMIO 与 DMA、外部中断控制（PLIC）、进程地址空间与最小权限隔离

---

## 1. 实验目标与前置条件

### 1.1 实验目标

1. 理解将块设备驱动从单内核迁出至独立用户态进程的系统架构，掌握内核只读启动包如何打破“挂载根文件系统依赖块驱动、加载块驱动又依赖根文件系统”的引导循环。
2. 掌握 **VirtIO 1.3 现代 MMIO（Version=2）** 的初始化状态机、特性位协商（`VMM_F_VERSION1`、`VMM_F_FLUSH`、`FEATURES_OK` 读回校验）以及 **Split Virtqueue 三段描述符链** 的构造与内存屏障保序要求。
3. 理解内核 PLIC 外部中断确认与用户态 `drv_wait_irq()` 唤醒链路，以及主盘 I/O 错误如何沿 `disk_read/disk_write → bcache → FAT32` 向上安全传播。
4. 在题目分支 `student-exp1` 中完成现代 VirtIO 特性协商缺口修复，通过定向基线验收（`F00`）与读错/坏盘安全验收（`F09`），并完成用户态驱动与同协议内核态现代驱动的隔离开销对照（**Ctrl-1**）。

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

### 3.2 题目分支 `student-exp1` 实现指引

在 `student-exp1` 分支打开 `kernel/include/virtio_split.h`，在 `vmm_start()` 中可定位到 `TODO(EXP1)` 注释块：

1. **检查设备提供的高低 32 位特性字**：上游代码已读出 `low`（选字 0）与 `high`（选字 1）并校验 `VMM_F_FLUSH`、`!VMM_F_RO`、`VMM_F_VERSION1`。
2. **填写驱动确认的特性字**：骨架中 `driver_low` 与 `driver_high` 被有意置 `0`，导致 `!driver_low || !driver_high` 触发启动失败。请按最小必需特性原则分别选定驱动启用的低 32 位与高 32 位特性位（不应盲目照抄设备全部未支持的未知特性位）。
3. **验证后续握手与队列激活**：确认 `VMM_DRV_SEL`、`VMM_DRV_FEAT`、写入并读回 `VMM_FEATURES_OK`、写 64 位物理地址、`vmm_fence()` 及 `VMM_DRIVER_OK` 的先后顺序完全符合 VirtIO 1.3 规范。

> **常见坑点提示**：
> - `VMM_F_VERSION1` 定义为高 32 位字中的 `1U`（即整体第 32 位），必须写入 `VMM_DRV_SEL = 1`，切勿误写入低 32 位选择字 `0`！
> - DMA 描述符中的 `addr` 字段必须填写内核通过 `drv_ready(0, &config)` 返回的**物理地址**（`desc_pa`/`used_pa`/`data_pa`），而 CPU 读写描述符结构本身必须使用用户态虚拟地址（`VMM_USER_DESC` 等），两者不可混淆。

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

在题目分支 `student-exp1` 中构建并观察“缺少特性协商”时的预期降级现象：

```bash
# 在 student-exp1 分支运行单核基线验收（预期失败，但系统不 panic）
python3 tools/recovery/run.py --build --case F00 --cpus 1 --skip-usertests
```

检查生成的 `recovery-runs/<run_id>/F00/serial-01.log`，记录两块盘启动重试达到预算后如何进入 `UNAVAILABLE`、已确认复位的 DMA 页是否正常回收，以及根卷如何安全停留在诊断控制台（对照参考记录：[trial-feedback.md](../trial-feedback.md)）。

### 第三步　修复（Fix）

在 `kernel/include/virtio_split.h` 完成 `TODO(EXP1)` 修复后，依次运行自动化验收与手工交互观测：

```bash
# 1. 自动验收：F00（基线写入、刷盘与冷启动读回）与 F09（读 EIO 传播与坏 BPB 拒挂）
python3 tools/recovery/run.py --build --case F00 --case F09 --cpus 1 --skip-usertests

# 2. 如需顺带回归继承的完整 xv6 usertests（约 1–2 分钟）
python3 tools/recovery/run.py --case F00 --cpus 2 --timeout 180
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
| **预测与原理推导** | 20 | 时序图准确标注用户/内核切换、环生产者与物理地址；准确说明 `FEATURES_OK` 读回原因 |
| **F00 基线与冷读验收** | 30 | 修复 `TODO(EXP1)` 后两盘稳定 `READY`，固定偏移写+刷盘+冷启动读回全部通过 |
| **F09 错误传播与诊断保护** | 25 | 一次性读 EIO 正确报错且无缓存/页资源泄漏，后续重读通过；坏 BPB 安全进入诊断控制台 |
| **Ctrl-1 对照与迁移分析** | 25 | 完成同配置内核态/用户态 128 样本配对采集（`matched_control: true`），合理解释延迟与 CPU 开销构成 |

---

## 6. 与现有实验相比的完善性与创新点

- **从 legacy 升级至现代 VirtIO 1.3 协议并移出内核态**：区别于传统 xv6 课程直接在内核中硬编码 legacy VirtIO 的做法，本实验要求学生掌握现代 v2 特性位高低字协商、显式 64 位物理地址与三段描述符链，同时通过内核启动包和 4 页最小映射真正完成驱动隔离。
- **补齐读错传播与坏盘安全停机验证（F09）**：原版 xv6 假设磁盘永不出错，而本实验通过宿主机 NBD 对指定数据 LBA 注入单次 `EIO` 与损坏 BPB，直观验证块缓存解锁释放与文件系统防静默损坏边界。
- **内置同传输协议内核态对照组（Ctrl-1）**：内核驱动 `virtio_modern.c` 与用户态驱动 `virtblkd.c` 共享同一 `virtio_split.h` 队列实现，剥离协议差异，使学生能用受控数据定量评估微内核驱动隔离的真实性能代价。
