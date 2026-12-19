# 实验一　用户态 VirtIO 块驱动与中断转发

- **实验性质**：验证、设计
- **建议学时**：6 学时
- **任务数**：3 项（基础 / 进阶 / 挑战）
- **实验难度**：★★★★☆

## 一、实验目的

- 跟踪一次完整的块读取请求，理清内核代理、用户态驱动与硬件设备各自访问的内存区域与职责边界。
- 实现 VirtIO-MMIO v2 设备特性协商、描述符链构造、请求发布与完成项校验，掌握关键内存屏障顺序。
- 对照正常冷启动读回与读错恢复日志，理解中断通知、请求完成和数据持久化三者之间的区别。

## 二、预备知识

#### 谁在执行一次读盘

应用进程发出读请求且目标块未命中块缓存时，内核代理将请求转发给用户态驱动进程 `virtblkd`。驱动按协议填写 VirtIO 描述符与可用环后通知设备，块设备通过直接内存访问（DMA）将数据写入共享数据页并更新完成环。在内核收到驱动上报的完成消息并校验通过之前，应用进程持续睡眠等待。

![缓存未命中时，读请求的提交与返回路径](figures/1-flow.svg)

**图 1-1　缓存未命中时，读请求的提交与返回路径**

#### 中断到达时，谁来检查数据

外部中断控制器 PLIC 将设备中断交给内核处理。沿 `kernel/trap.c` 中的 `plic_claim` 跟踪至 `kernel/blkdev.c` 的 `blk_irq`，可以看到内核先向设备确认中断，再唤醒对应驱动进程；驱动被唤醒后仍需读取完成环，核对链头、字节数和状态字。图 1-1 的返回路径（完成环 → 用户驱动 → 内核代理 → 应用进程）对应数据校验过程，中断本身只承担唤醒通知职责：

- **先完成，后等待**：若驱动首次轮询即观察到新完成项，可直接解析返回，省去一次睡眠。
- **先等待，后完成**：若尚未完成，驱动调用 `drv_wait_irq()` 进入睡眠，唤醒后再回到轮询循环重新检查设备结果。

#### 课前推演

画出 `bread → blk_io → drv_recv → vmm_submit → vmm_poll → drv_complete` 的时序图，分别标出 CPU 填写描述符、设备 DMA 写数据以及应用进程恢复运行的时刻。假设设备仅写回了状态字，驱动如何判断读回的数据是否完整？

## 三、实验内容

### 3.1 实验准备与初次运行

仅有 `main` 分支时，先按[题目目录](../../labs/README.md)创建实验一工作区，再从下方的 `cd ../work-exp1` 开始执行。

1. 在 Linux 或 WSL2 仓库根目录中，从实验一题目分支检出独立工作目录（已有工作目录时直接进入继续编辑）：

```bash
git worktree add -b lab1-work ../work-exp1 origin/student-exp1
cd ../work-exp1
git grep -n -F 'TODO(EXP1-L' -- kernel/include/virtio_split.h
python3 tools/labs/check.py 1 --level 1
```

2. 初次运行会在 `vmm_start` 处失败，对照 `tools/labs/exp1.c` 中 `basic()` 的断言定位缺口。

![一级自测，设备协商未通过](figures/1-initial.png)

**图 1-2　一级自测初始失败输出**

3. 宿主自测默认调用系统 C 编译器（可通过 `--cc gcc` 指定），`--level N` 累计测试第 1 至第 N 级。三级全部通过后，使用 `bash scripts/check-env.sh --with-tests` 核验 QEMU 与镜像工具链环境。

### 3.2 分级实现与自测

#### 3.2.1 基础任务：协商特性并启用 0 号队列

在 `kernel/include/virtio_split.h` 中打开 `vmm_start`。调用前 `drv_ready` 第一阶段已填充三页 DMA 物理地址，寄存器偏移定义在 `kernel/include/virtio_modern.h`。先校验设备身份，再按规范推进状态位：

```c
uint64 mmio = q->base;
uint32 magic = vmm_read(mmio, VMM_MAGIC);
```

1. 校验魔数为 `0x74726976`、版本号与设备类型均为 `2`、初始状态为 `0`，任一项不符即返回 `-1`；随后通过按位或保留已有状态位，依次写入 `ACKNOWLEDGE` 和 `DRIVER`。
2. 将 `VMM_DEV_SEL` 分别设为 `0` 和 `1` 读取设备特性高低 32 位，确认低字包含 `FLUSH` 且不含 `RO`、高字包含 `VERSION_1`；再通过 `VMM_DRV_SEL` 与 `VMM_DRV_FEAT` 分组回写所需特性位。置位 `FEATURES_OK` 后须重新读回状态寄存器，确认设备接受了本次协商。
3. 选择 0 号队列，确认队列尚未激活、最大深度不少于 `8`，且三页 DMA 物理地址均按 4096 字节对齐。清零 `avail` 的 `flags`、`idx` 以及本地游标 `seen`，设置队列长度后用 `vmm_addr` 写入 `desc`、`avail`、`used` 三个 64 位物理地址（其中 `avail` 位于描述符页内偏移 `128` 处）。
4. 执行 `vmm_fence()` 后激活队列，最后写入 `DRIVER_OK` 并返回 `0`。重跑一级自测，记录正常启动路径上的状态值序列（`0 → 1 → 3 → 11 → 15`），并分析 `refuse = 1` 与只读盘两种场景分别停在哪一步，以及为何不能一次性直接写入 `15`。

#### 排查提示：核对特性选择器

若 `basic()` 的首条正常启动断言通过但 `selected[1]` 不符，检查写高 32 位特性前切换的是 `VMM_DRV_SEL` 还是误用了 `VMM_DEV_SEL`——两者取值均为 `0`/`1`，但分别对应驱动特性与设备特性寄存器。

#### 3.2.2 进阶任务：构造并发布一条请求

查看 `tools/labs/exp1.c` 中的 `reset()`。CPU 通过虚拟指针 `q->desc` 填写内存，设备则读取描述符的 64 位物理地址 `addr`。模拟设备特意将三页地址置于 4 GiB 以上，用于暴露高 32 位截断错误：

```c
.desc_pa = 0x100002000ULL, .used_pa = 0x200009000ULL,
.data_pa = 0x300005000ULL
```

| 描述符 | 设备访问的物理地址 | 字节数 | 设备动作 | 下一项 |
| --- | --- | :---: | --- | --- |
| `desc[0]` | `desc_pa + 256` | 16 | 读取请求头 | 读写指向 1，刷盘指向 2 |
| `desc[1]` | `data_pa` | 1024 | 读盘时写内存 / 写盘时读内存 | 2 |
| `desc[2]` | `desc_pa + 272` | 1 | 写入完成状态字节 | 结束 |

**表 1-1　读取两个扇区时的描述符链布局及刷盘分支**

1. 打开 `vmm_submit`，将 `READ`、`WRITE`、`FLUSH` 分别映射到 `VMM_T_IN`、`VMM_T_OUT`、`VMM_T_FLUSH`。清零 `reserved`，读写操作保留完整 64 位 LBA，刷盘操作将 `sector` 置零；同时把状态字节预置为 `0xff`，用于识别设备未写回的情况。
2. 对照表 1-1 并使用头文件中的偏移宏填写各描述符地址。带后继项的描述符须置 `NEXT` 标志，仅当设备需要向内存写入数据时才置 `VMM_DESC_WRITE`；刷盘请求跳过数据描述符，直接由 `desc[0]` 链至 `desc[2]`，末项不再带后继标志。
3. 读取当前 `avail->idx`，在 `idx % 8` 槽位填入链头 `0`，执行第一道内存屏障后再递增 16 位 `avail->idx`，执行第二道内存屏障后向 `VMM_NOTIFY` 写入队列号 `0`（本实验队列有 8 个槽，单次最多允许 1 条请求在途）。
4. 运行二级自测，对照 `advanced()` 中的 `fence_idx` 采样结果，确认第一道屏障时索引仍为旧值、第二道屏障时已推进为新值：

```bash
python3 tools/labs/check.py 1 --level 2
```

#### 观察点：两道屏障与 16 位索引回绕

`tools/labs/exp1.c` 中的 `vmm_fence` 通过 `fence_idx[fences++] = avail.idx` 采样每次屏障时的索引值。若两道屏障顺序颠倒或遗漏，设备可能在描述符尚未可见时即读取新索引，或在通知发出前看不到已更新的 `avail->idx`。

考虑 `avail->idx = 65535` 时的回绕边界：链头应放入槽 `7`，发布后 `idx` 回绕为 `0`。请分析若先自增再取模，设备会从哪个槽读到旧编号；画出读盘与刷盘两条链并标明第一道屏障前必须写完的字段，同时从设备视角说明读盘与写盘时数据描述符 `flags` 的差异。

#### 3.2.3 挑战任务：解析异常完成项

在 `xv6-user/virtblkd.c` 中，等待循环严格区分“请求尚未完成（`VMM_PENDING`）”与“请求已完成但设备报错”两种状态，防止驱动在设备返回错误后无限等待下一次中断：

```c
while ((result = vmm_poll(&queue, request.op, bytes)) == VMM_PENDING) {
  if (drv_wait_irq() < 0)
    exit(5);
}
```

1. 在 `vmm_poll` 中先对 `used->idx` 采样一次。若其等于 `q->seen`，立即返回 `VMM_PENDING` 且不读取旧槽；否则先执行读屏障，再以 `q->seen % 8` 定位新完成项。
2. 校验新索引是否恰好推进了 1 步。由于 C 语言整数提升会将 `uint16` 加法提升为 `int`，比较前须将 `(uint16)(q->seen + 1)` 显式截断回 16 位以正确处理 `65535 → 0` 回绕。若步长异常或链头 `id != 0`，返回 `VMM_MALFORMED` 并保持 `q->seen` 不变。
3. 确认结构合法后推进 `q->seen`。若结果字节为 `1` 或 `2`，返回 `VMM_IO_ERROR`；其他非零值视为协议异常（`VMM_MALFORMED`）。仅当结果字节为 `0` 且设备写入字节数与操作类型严格匹配时，返回 `VMM_IO_OK`。

| 操作 | 旧 `seen` | 新 `idx` | `id` | `len` | 状态字 | 判定结果 |
| --- | :---: | :---: | :---: | :---: | :---: | --- |
| READ | 9 | 9 | — | — | — | 继续等待（`PENDING`） |
| READ | 9 | 10 | 0 | 1025 | 0 | 成功（1024 B 数据 + 1 B 状态字） |
| READ | 9 | 10 | 0 | 1024 | 0 | 长度异常（`MALFORMED`） |
| WRITE | 65535 | 0 | 0 | 1 | 0 | 回绕成功 |
| FLUSH | 9 | 10 | 0 | 1 | 1 | 设备报错（`IO_ERROR`） |
| READ | 9 | 11 | 0 | 1025 | 0 | 索引步长异常（`MALFORMED`） |

**表 1-2　完成环的六组典型输入与预期判定（读写请求长度为 1024 字节）**

4. 运行三级自测，并在 `tools/labs/exp1.c` 中参照表 1-2 第三行补充一条“长度正确但链头 `id != 0`”的 `CHECK` 负例，记录返回前后的 `seen` 变化：

```bash
python3 tools/labs/check.py 1 --level 3
```

#### 并发分析：中断早于睡眠到达

查看 `kernel/blkdev.c` 中的 `blk_irq` 与 `sys_drv_wait_irq`。若硬件中断恰好在 `vmm_poll` 返回 `PENDING` 之后、驱动调用 `sleep` 之前到达，单纯调用 `wakeup` 会丢失唤醒信号；内核通过记录待处理中断标志 `d->irq` 并在加锁后检查来避免丢中断：

```c
d->irq |= irq;
wakeup(&d->irq);
```

请画出中断早到与晚到两条路径，标注加锁区间和标志清除位置，并说明软件中断位为何不能替代对完成项字节长度的核验。

#### 阶段思考

列出读盘、写盘和刷盘三种操作各自会由设备写入哪些内存字节。若一次写盘返回成功随后掉电，数据是否一定已持久化？结合 CPU 内存屏障与设备 `FLUSH` 各自约束的对象作答。

### 3.3 系统验收与结果分析

#### 在 xv6 中跟踪一次写入

1. 在练习目录编译实验版内核与磁盘镜像并启动 QEMU；出现 `init: starting sh` 和提示符 `-> / $` 后输入交互命令：

```bash
make -j build fs platform=qemu LAB=1 CPUS=1 RAM_MB=16
make run platform=qemu LAB=1 CPUS=1 RAM_MB=16
```

2. 在 xv6 控制台依次执行下列命令，对照写入前后的设备快照：

```text
drvtop
blkverify seed
blkverify write 42
blkverify check 42
drvtop
```

![首次执行 drvtop 时的两台块设备](figures/1-drvtop.png)

**图 1-3　首次执行 `drvtop` 时的双盘状态快照**

确认 `DEV0` 与 `DEV1` 均处于 `READY`、驱动代次 `epoch=1`，且 `queued`、`quarantine`、`rejected` 均为 `0`。

![创建验证文件，写入并读回 42](figures/1-verify.png)

**图 1-4　创建验证文件、写入并读回 42**

3. 核对 `SEED`、`WRITE`、`CHECK` 均返回 `OK`。同一次开机内的读回可能命中块缓存，要确认写入已真正落盘，需要在冷启动后重新读取。按 `Ctrl+A` 后按 `x` 退出 QEMU。

#### 核对用户驱动的四页固定映射

在 `kernel/blkdev.c` 中查找 `VMM_USER_BASE`，对照 `xv6-user/virtblkd.c` 将四个连续用户虚拟页（MMIO、描述符、完成环、数据页）与内核分配的物理地址逐一配对。若提交请求后驱动长期阻塞，优先排查 `avail` 页内偏移与 64 位地址高字。

#### 冷启动读回与读错恢复验收

4. 在宿主机运行 `F00` 与 `F09` 自动化用例，根据输出的 `run_id` 打开对应 `run.json` 与串口日志（`serial-01.log`、`serial-02.log`）：

```bash
python3 tools/recovery/run.py --build --case F00 --case F09 \
  --cpus 1 --skip-usertests --output recovery-runs/exp1
```

![F00 首次启动写入与第二次启动读回的串口节选](figures/1-cold.png)

**图 1-5　F00 首次启动写入与冷启动读回的串口节选**

自动验收的写入数值由脚本生成，核对时以本轮 `serial-01.log` 中的 `WRITE` 输出与冷启动后 `serial-02.log` 的 `CHECK` 输出一致为准。

5. 打开 F09 的 `serial-02.log`，定位宿主机 NBD 注入一次性读错误的目标扇区，观察首次 `check` 返回错误后再次读取的结果：

![F09 首次读盘失败，原命令重试成功](figures/1-retry.png)

**图 1-6　F09 首次读盘失败后重试成功**

核对两次 `BLKVERIFY_RESOURCES` 快照中的进程数、空闲页与忙缓存数保持一致，并结合 `kernel/bio.c` 说明读错后释放缓存锁且保持 `valid=0` 的必要性。

![F09 第三次启动时引导扇区损坏，FAT32 停止挂载](figures/1-mount.png)

**图 1-7　F09 引导扇区损坏时 FAT32 拒绝挂载**

6. 在 `serial-03.log` 中定位 `FAT32_MOUNT_FAILED`，结合 `events.jsonl`（可对照[F09 归档事件](../evidence/acceptance/92a25fb6280d/F09/events.jsonl)）说明系统为何进入只读诊断控制台而非直接崩溃。最后运行完整双核回归以验证继承的 `usertests`：

```bash
python3 tools/recovery/run.py --build --case F00 --cpus 2 --timeout 180
```

### 3.4 对照实验：驱动位置对读写开销的影响

用户态驱动与内核态对照驱动共用同一套 `virtio_split.h` 传输实现。保持 CPU 数、种子、样本数与输入磁盘镜像不变，仅切换 `BLOCK_MODE`（`user` 与 `modern`）重建内核并生成 Ctrl-1 对照报告：

```bash
for mode in user kernel; do
  block=user
  if [ "$mode" = kernel ]; then block=modern; fi
  make build platform=qemu CPUS=1 LAB=1 BLOCK_MODE="$block" || break
  python3 tools/recovery/run.py --case F00 --cpus 1 \
    --skip-usertests --bench-samples 128 --variant "$mode" \
    --output recovery-runs/ctrl1
done
python3 tools/recovery/bench_plot.py --group Ctrl-1 \
  --evidence recovery-runs/ctrl1 --output recovery-runs/ctrl1-report
```

1. 打开 `Ctrl-1.csv` 并检查 `coverage.json` 中 `matched_control` 为 `true`，按相同访问布局（`sequential` / `random`）成对记录 `p50_us`、`p95_us`、`p99_us`、`wall_throughput_Bps` 和 `qemu_cpu_seconds`。
2. 以内核组为基准计算用户态驱动的延迟与 CPU 开销相对变化，结合 `drv_recv`、`drv_wait_irq` 和 `drv_complete` 的交互路径分析隔离开销的主要来源，并讨论为何在含真实宿主 `fsync` 的同步写路径下中位数延迟差异较小。

## 四、思考与练习

1. 若用户态驱动陷入死循环，内核是否仍能调度其他进程？如果设备此时仍持有 DMA 物理地址，直接终止驱动进程后能否立刻将旧 DMA 页归还空闲链表？请给出一条可能引发内存破坏的执行时序。
2. 假设底层 VirtIO 设备不支持 `FLUSH` 特性，当前驱动协商会在哪一步停止？如果实验只保留单次开机内的“写后读”测试，会漏掉哪一类持久化缺陷？
3. 若将单设备并发在途队列深度扩展到 2，链头是否还能固定为 `0`？请画出两笔请求先后提交、逆序完成时的描述符环状态，并标明每个缓冲区最早可安全复用的时刻。

## 五、实验报告与评分

提交 `kernel/include/virtio_split.h` 修改、三级宿主自测输出、读写时序图、手工 `drvtop` 快照、F00/F09 运行清单与串口摘录，以及 Ctrl-1 的 CSV/SVG 图表和实测分析。

- **分级实现（60 分）**：基础、进阶、挑战各 20 分（每级宿主自测 12 分，原理分析或新增负例 8 分）。
- **系统验收（24 分）**：逐项给出运行结果、关键日志摘录及对应运行目录。
- **对照与迁移（16 分）**：解读组间开销差异，分析测量边界并完成思考题迁移设计。
