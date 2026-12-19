# 实验一　用户态 VirtIO 块驱动与中断转发

**实验性质：** 验证、设计<br>
**建议学时：** 6 学时<br>
**任务数：** 　3 个<br>
**实验难度：** ★★★★☆

## 一、　实验目的

- 跟踪一次读盘，说明内核、用户态驱动和设备各自操作哪一段内存。
- 完成设备协商、描述符链构造和完成项解析，掌握请求的发布顺序。
- 对照正常读回与读错日志，解释中断、请求完成和数据持久化的区别。

## 二、　预备知识

#### 谁在执行一次读盘

应用发出一次读请求后，如果目标块还没有进入缓存，内核需要向设备取数。内核把请求交给用户进程 `virtblkd`，驱动填写队列，设备通过直接内存访问（DMA）把数据写到内存。此时应用仍在等待。直到内核收到并核对完成消息，读者才能使用这批数据。

```mermaid
flowchart LR
 A["应用进程"] -->|读块| B["内核代理"]
 B -->|取请求| C["用户驱动"]
 C -->|通知| D["块设备"]
 D -->|写回| E["完成环"]
 E -->|检查| F["用户驱动"]
 F -->|交回执| G["内核代理"]
 G -->|唤醒| H["应用进程"]
```

**图 1-1　缓存未命中时，读请求的提交与返回路径**

#### 中断到达时，谁来检查数据

外部中断控制器 PLIC 将设备中断交给内核。从 `kernel/trap.c` 的 `plic_claim` 调用跟踪中断分发，再到 `kernel/blkdev.c` 查看 `blk_irq`。内核确认中断并通知驱动。驱动被唤醒后仍要读完成环，核对链头、长度和状态。图 1-1 下半段表示数据的检查路径，中断只负责通知。

- **先完成，后等待。** 若第一次轮询就看见新完成项，驱动可以直接处理，省去一次睡眠。
- **先等待，后完成。** 驱动调用 `drv_wait_irq()` 等待通知。唤醒后回到循环，再检查设备是否真的写回了本次结果。

#### 课前推演

画出 `bread → blk_io → drv_recv → vmm_submit → vmm_poll → drv_complete` 的时序图。分别标出 CPU 写描述符、设备写数据和应用恢复运行的时刻。假设设备只写了状态字，怎样判断读到的数据是否完整？

<!-- page -->

## 三、　实验内容

### 3.1　实验准备与初次运行

1. 在 Linux 或 WSL2 的仓库根目录打开终端。首次练习时，从本实验的学生分支建立独立工作目录。已有该目录的同学直接进入，保留自己的修改。

```bash
git worktree add -b lab1-work ../work-exp1 origin/student-exp1
cd ../work-exp1
git grep -n -F 'TODO(EXP1-L' -- kernel/include/virtio_split.h
python3 tools/labs/check.py 1 --level 1
```

2. 学生版有占位代码，初测应显示 FAIL。打开 `tools/labs/exp1.c` 的 `basic()`，核对下面的失败断言。修改代码后行号可能变化。若直接通过，先用 `git branch --show-current` 核对分支。缺少 cc 时可在自测命令末尾加 `--cc gcc`。
```text
tools/labs/exp1.c:93 [basic] vmm_start(&q) == 0
```

3. 自测在宿主机编译实际函数，`--level 2` 会连测前两级。完成三级后再启动 QEMU。课程环境建议使用 Ubuntu 24.04，运行 `bash scripts/check-env.sh --with-tests` 检查交叉编译器、镜像工具和模拟器，缺项参照 `scripts/setup-env.sh` 安装。

### 3.2　分级实现与自测

#### 3.2.1　基础任务　协商特性并启用 0 号队列

在 `kernel/include/virtio_split.h` 打开 `vmm_start`。`drv_ready` 的第一阶段已提供物理地址，`virtio_modern.h` 定义寄存器偏移。先用下面的读法检查设备身份，再补全后续操作。

```c
uint64 mmio = q->base;
uint32 magic = vmm_read(mmio, VMM_MAGIC);
```

1. 要求魔数为 `0x74726976`，版本和设备类型均为 2，初始状态为 0。失败返回 -1。用按位或逐次保留已有状态位，写入 ACKNOWLEDGE，再加入 DRIVER。
2. 分别将 `VMM_DEV_SEL` 设为 0 和 1，读取两个 32 位特性字。低字必须有 FLUSH 且无 RO，高字必须有 VERSION_1。通过 `VMM_DRV_SEL` 和 `VMM_DRV_FEAT` 分组写回所需的两位。加入 FEATURES_OK 后重新读取状态，设备可拒绝本次协商。
3. 选择队列 0，检查尚未激活、容量至少为 8，三页物理地址均按 4096 字节对齐。清零 avail 的 flags、idx 和本地 seen。设置队列长度，用 `vmm_addr` 写入 desc、avail、used 的完整地址，avail 位于描述符页内偏移 128 处。
4. 执行 `vmm_fence()`，激活队列，最后加入 DRIVER_OK 并返回 0。重跑上面的一级自测，记录成功路径的状态值 0、1、3、11、15。当 `refuse` 为 1 时，协商停在哪一步？只读盘呢？解释为何不能提前写入 15。

#### 从第一次失败追到寄存器

`basic()` 的第一条断言期望正常设备启动成功。若这一步通过而 `selected[1]` 不符，请在模拟的 `vmm_write` 中依次记录 off 和 value，检查写高字前切换的是设备特性选择器还是驱动特性选择器。选择器取值都是 0 或 1，作用对象不同。

<!-- page -->

#### 3.2.2　进阶任务　构造并发布一条请求

先在 `tools/labs/exp1.c` 的 `reset()` 中找到队列 q。CPU 通过 `q->desc` 修改内存，设备从描述符的 addr 字段获取物理地址。模拟器把三页放在 4 GiB 以上，恰好可以发现截断高 32 位的错误。请先算出请求头和状态字的位置。

```c
.desc_pa = 0x100002000ULL, .used_pa = 0x200009000ULL,
.data_pa = 0x300005000ULL
```

| 描述符 | 设备访问的地址 | 字节数 | 设备的动作 | 下一项 |
| --- | --- | --- | --- | --- |
| desc[0] | desc_pa + 256 | 16 | 读请求头 | 读写 1，刷盘 2 |
| desc[1] | data_pa | 1024 | 读盘时写内存 | 2 |
| desc[2] | desc_pa + 272 | 1 | 写完成状态 | 结束 |

**图 1-2　读取两个扇区时的描述符链及刷盘分支**

1. 打开 `vmm_submit`。将 READ、WRITE、FLUSH 分别映射到 `VMM_T_IN`、`VMM_T_OUT`、`VMM_T_FLUSH`。清零 reserved，读写保留完整的 64 位 LBA，刷盘的 sector 置零。把结果字节预填为 `0xff`，以便识别设备未写回。
2. 参考图 1-2，用头文件中的偏移宏填写地址。还有后继的项带 NEXT 标志。设备向内存写入时才设置 `VMM_DESC_WRITE`。刷盘跳过数据项，直接从 0 指向 2。末项不再链接。
3. 取出旧的 avail 索引，在旧索引模 8 的槽中填入链头编号。执行一次屏障后推进 16 位索引，再执行一次屏障，最后向 `VMM_NOTIFY` 写队列号 0。队列有 8 个槽，本实验同时只允许一条请求在途。
4. 运行下列命令。观察 `advanced()` 里记录的 `fence_idx`，写下两次屏障分别看到的索引。第一次应仍为旧值，第二次应已更新。

```bash
python3 tools/labs/check.py 1 --level 2
```

#### 在模拟设备里观察屏障

在 `tools/labs/exp1.c` 的 `vmm_fence` 中找到下面的采样语句。在它之前临时插入一条打印语句，记录屏障编号和当前索引。屏障编号从 0 开始，核对后撤掉打印，保留原采样。

```c
fprintf(stderr, "fence=%d idx=%u\n", fences, (unsigned)avail.idx);
fence_idx[fences++] = avail.idx;
```

#### 用回绕检测发布顺序

当 `avail.idx = 65535` 时，链头应放在槽 7，发布后 idx 变为 0。若先执行自增再计算槽位，设备会从哪个槽取到旧编号？在测试副本中把初值换成 8，说明为什么写入 ring 的值仍为 0。画出读盘和刷盘两条链，标出第一道屏障前必须写好的字段。记录读盘与写盘时数据项 flags 的差异，并用设备的视角说明原因。

<!-- page -->

#### 3.2.3　挑战任务　解析异常完成项

打开 `xv6-user/virtblkd.c`。下面的等待循环把“还没有完成”和“已经完成但设备报告错误”分开处理。若把两者都当作等待，设备报告错误后，进程可能再也等不到下一次中断。

```c
while ((result = vmm_poll(&queue, request.op, bytes)) == VMM_PENDING) {
  if (drv_wait_irq() < 0)
    exit(5);
}
```

1. 在 `vmm_poll` 中对 `used->idx` 取一次快照。若与 `q->seen` 相等，立即返回 `VMM_PENDING`，不要读取旧槽。否则先执行读屏障，再用旧 seen 模 8 定位完成项。
2. 检查新索引是否恰好前进一步。C 的整数提升会把两个小整数相加的结果提升为 int，应把加一后的值转换为 uint16 再比较。若设备跳过一项或链头 id 不为 0，返回 `VMM_MALFORMED`，保留旧游标。
3. 接受结构正确的完成项后推进 seen。结果字节 1 或 2 表示设备报错，返回 `VMM_IO_ERROR`。其他非零值属异常。状态为 0 时再核对设备写入的字节数，长度正确才返回 `VMM_IO_OK`。

| 操作 | 旧 seen | 新 idx | id | len | 状态 | 判断 |
| --- | --- | --- | --- | --- | --- | --- |
| READ | 9 | 9 | — | — | — | 继续等待 |
| READ | 9 | 10 | 0 | 1025 | 0 | 成功 |
| READ | 9 | 10 | 0 | 1024 | 0 | 长度异常 |
| WRITE | 65535 | 0 | 0 | 1 | 0 | 回绕成功 |
| FLUSH | 9 | 10 | 0 | 1 | 1 | 设备报错 |
| READ | 9 | 11 | 0 | 1025 | 0 | 索引异常 |

**图 1-3　完成环的六组独立输入（读写长度为 1024 字节）**

4. 运行三级自测。将图中第三行改为正确长度、错误链头，补一条 `CHECK` 验证拒收，并记录返回前后的 seen。若编译报错，先检查占位返回语句是否仍在新逻辑前面。

```bash
python3 tools/labs/check.py 1 --level 3
```

#### 中断恰好发生在睡眠之前

查看 `kernel/blkdev.c` 中的 `blk_irq`。如果硬件在轮询返回 PENDING 之后、驱动进入等待之前发出中断，单独调用 wakeup 可能找不到等待者。对照以下两行，再到 `sys_drv_wait_irq` 中找出谁读取并清除这个标志。

```c
d->irq |= irq;
wakeup(&d->irq);
```

画出中断早到与晚到两条路径，分别标注检查标志和睡眠时持有的锁。说明软件记录的中断位能否替代对完成项长度的核验。

#### 思考与练习

写出读盘、写盘和刷盘各自向内存写了哪些字节。若写盘返回成功，随后掉电，读回的数据是否一定为新值？结合两次 CPU 内存屏障和一次设备 FLUSH 各自约束的对象作答。

<!-- page -->

### 3.3　系统验收与结果分析

#### 在 xv6 中跟踪一次写入

1. 在宿主机仓库根目录编译并启动实验内核。使用独立练习目录，`make fs` 会生成实验磁盘。看到 xv6 提示符后才输入第二组命令。

```bash
make -j build fs platform=qemu LAB=1 CPUS=1 RAM_MB=16
make run platform=qemu LAB=1 CPUS=1 RAM_MB=16
```

```text
drvtop
blkverify seed
blkverify write 42
blkverify check 42
drvtop
```

2. 抄下 DEV0 和 DEV1 的 state、epoch、queued、quarantine 和 rejected。正常空闲时两台设备都处于 READY，初代为 1，后三项为 0。依次找出 SEED、WRITE 和 CHECK 的 OK 行。用 Ctrl+A 再按 x 退出 QEMU。
3. 同一次启动的读可能命中缓存。改用 F00 冷启动核对持久结果，接着运行 F09。在输出目录按 run_id 找到 `run.json`，进入各用例目录，按启动编号阅读 `serial-*.log`，再与 `events.jsonl` 对照。

```bash
python3 tools/recovery/run.py --build --case F00 --case F09 \
  --cpus 1 --skip-usertests --output recovery-runs/exp1
```

#### 追踪用户驱动的四页映射

在 `kernel/blkdev.c` 查找 `VMM_USER_BASE`。四个连续虚拟页依次映射 MMIO、描述符、完成环与数据页。回到 `xv6-user/virtblkd.c`，将虚拟指针和设备能看到的物理地址逐一配对。若提交后一直等待，优先复核 avail 的偏移和地址高字。

#### 读错以后，缓存还可用吗

以下摘自 [归档样例 92a25fb6280d](https://github.com/tjh25863/xv6-k210-recblk/tree/6d1a05fd34152589c3b8530b4f880e5214559034/docs/evidence/acceptance/92a25fb6280d/F09) 中 F09 的 `serial-02.log`。实验脚本自动选取写入值，手工输入的 42 只用于上面的交互练习。

```text
BLKVERIFY_RESOURCES procs=7 pages_free=2837 buffers_busy=0
FAT32_READ_ERROR sector=4456 status=-1
BLKVERIFY_ERROR stage=read
BLKVERIFY_CHECK value=1373158607 OK
BLKVERIFY_RESOURCES procs=7 pages_free=2837 buffers_busy=0
```

4. 第一读遇错，第二读成功。比较资源计数并在 `kernel/bio.c` 查找失败时释放缓存的路径。如果第二读仍失败，检查错误数据是否被标成有效。再读第三次启动的日志，确认损坏引导扇区时出现 `FAT32_MOUNT_FAILED`，系统停止挂载。
5. 可另跑双核回归，保留完整 usertests 输出。读回失败时，先按启动编号确认写入值，再排查完成长度和刷盘链。

```bash
python3 tools/recovery/run.py --build --case F00 --cpus 2 --timeout 180
```

<!-- page -->

### 3.4　对照实验　驱动位置怎样影响读写开销

用户驱动与内核驱动共用 `virtio_split.h`。保持 CPU 数、种子、样本数和磁盘初态一致，分别选择 user 和 kernel。沿用 3.3 的两个基准镜像，只重建内核，避免改动磁盘内容。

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

1. 打开 `Ctrl-1.csv`，检查 coverage.json 的 matched_control 为 true，按相同 layout 配对，记录两边的 p50_us、p95_us、p99_us、wall_throughput_Bps 与 qemu_cpu_seconds。检查 `Ctrl-1.svg` 使用的是哪一列。
2. 计算 P95 相对变化，写明分母。假设内核组为 80 微秒、用户组为 100 微秒，则增幅为 (100 - 80) / 80 = 25%。这是计算示例，报告使用本人的实测数据。
3. 如果中位数接近而高分位差距较大，重复采集并记录宿主负载。结合 `drv_recv`、`drv_wait_irq` 和 `drv_complete` 分析可能的等待位置，仅凭总耗时能否确定某一次上下文切换的成本？

## 四、　思考与练习

1. 若用户驱动陷入死循环，内核还能调度其他进程吗？若设备仍持有 DMA 地址，结束驱动进程后能否立即把这些页分给其他进程？给出一条可能出错的执行顺序。
2. 假设将设备换成不支持 FLUSH 的型号。指出当前协商在哪一步停止，并说明仅保留写后读测试会漏掉哪一类故障。
3. 若允许两笔请求同时在途，能否仍把链头固定为 0？画出两个请求先后提交、逆序完成的环，标注每个缓冲区最早可复用的时刻。

## 五、　实验报告与评分

提交 `kernel/include/virtio_split.h` 的修改及三级自测记录，附读写时序图、手工 `drvtop` 记录、F00 和 F09 的运行清单及串口日志。对照部分附 Ctrl-1 的 CSV、SVG 和分析，标明运行条件、预测与实测不符之处。

- **分级实现 60 分。** 基础、进阶、挑战各 20 分，每级自测 12 分，分析或新增反例 8 分。
- **系统验收 24 分。** 逐项给出运行结果、原始证据及其位置。
- **对照与迁移 16 分。** 解读组间差异，说明限制并完成迁移设计。

文档许可　[CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/)
