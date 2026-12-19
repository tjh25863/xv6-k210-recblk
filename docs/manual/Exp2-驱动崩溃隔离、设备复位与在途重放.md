# 实验二　驱动崩溃隔离、设备复位与在途重放

- **实验性质**：验证、设计、综合
- **建议学时**：6～8 学时
- **任务数**：3 项（基础 / 进阶 / 挑战）
- **实验难度**：★★★★★

## 一、实验目的

- 区分驱动领取请求、设备执行 DMA 与内核收到完成回执三个时间点，分析不同阶段崩溃的故障影响。
- 实现完成消息校验、跨核 TLB 代次确认与在途请求重建，明确旧代 DMA 页安全回收的前置条件。
- 借助双核融合事件流与 30 轮连续恢复压测，验证有序重放、请求身份不变量与系统资源零泄漏。

## 二、预备知识

#### 写到一半的请求归谁所有

一次块写操作中，内核代理保留稳定逻辑请求号与原始写入副本，用户态驱动仅领取当前代次的一次执行尝试。若驱动在中途退出或挂起，内核仍完整掌握目标扇区与写入内容，但无法仅凭进程退出状态确认设备写到了哪一步；由于覆盖写满足幂等性，在撤销旧驱动并复位设备后，由新代驱动按原顺序重放同一写入即可恢复预期磁盘内容。

![存在在途请求时的正常热恢复状态路径](figures/2-flow.svg)

**图 2-1　存在在途请求时的正常热恢复状态路径**

#### 回收旧 DMA 页前必须阻断两类残留访问

- **处理器侧访问**：撤销旧驱动页表映射后，其他处理器核的 TLB 中仍可能缓存旧映射，必须等所有在线核执行 `sfence.vma` 并回写本轮确认代次。
- **设备侧访问**：硬件设备可能仍在读取旧描述符环或向旧数据页执行 DMA，即使所有 CPU 核均已清空旧映射，仍须等待内核向 MMIO 写 `0` 并读回 `0` 确认设备复位后，才允许回收旧 DMA 页。

完整的八个设备状态定义见 `kernel/include/blockipc.h`。图 2-1 展示了正常恢复主干路径；若跨核同步或设备复位超时，内核会将旧 DMA 页转入永久隔离集合并切入 `UNAVAILABLE`，避免复用危险内存。

#### 课前推演

结合实验一的读写时序，标出三个故障注入点：F01（驱动领取请求后、发门铃前退出）、F02（宿主机 NBD 截停真实在途写直至超时）、F03（硬件完成 DMA 后、上报 `drv_complete` 前退出）。逐项分析“设备是否可能已落盘”“内核能否确认结果”“旧 DMA 页当前归属”，并标出首次发送与重放时的 `request_id`、`epoch` 与 `attempt`。

## 三、实验内容

### 3.1 实验准备与初次运行

仅有 `main` 分支时，先按[题目目录](../../labs/README.md)创建实验二工作区，再从下方的 `cd ../work-exp2` 开始执行。

1. 在 Linux 或 WSL2 仓库根目录中，从实验二题目分支检出独立工作目录（已有工作目录时直接进入继续编辑）：

```bash
git worktree add -b lab2-work ../work-exp2 origin/student-exp2
cd ../work-exp2
git grep -n -F 'TODO(EXP2-L' -- kernel/include/blk_recovery.h
python3 tools/labs/check.py 2 --level 1
```

2. 初次运行会在 `valid_completion` 处失败，对照 `tools/labs/exp2.c` 中 `basic()` 的断言定位缺口。

![一级自测，合法回执被拒收](figures/2-initial.png)

**图 2-2　一级自测初始失败输出**

3. 宿主自测默认使用系统 C 编译器（可用 `--cc gcc` 指定），`--level N` 累计验证第 1 至第 N 级。三级通过后，用 `bash scripts/check-env.sh --with-tests` 检查 QEMU 环境。

### 3.2 分级实现与自测

#### 3.2.1 基础任务：过滤过期与伪造回执

在 `kernel/blkdev.c` 中查看 `sys_drv_complete` 对 `valid_completion` 的两处调用（分别用于启动探测读与普通队列请求；调用前已完成进程身份校验并持有设备锁）。补全 `kernel/include/blk_recovery.h` 中的 `valid_completion`，合法返回 `1`，其余情况返回 `0`：

1. 逐项比对 `dev_id`、`epoch`、64 位 `request_id` 与 `attempt`。注意保留请求号的完整 64 位宽度——例如 `basic()` 构造的请求号低 32 位恰好为 `9`，若回执仅传入 `9` 必须拒收：

```c
struct blk_req_msg req = {
  .dev_id = 1, .request_id = 0x100000009ULL, .epoch = 5,
  .attempt = 2, .op = op, .nr_sectors = op == BLK_OP_FLUSH ? 0 : 2
};
```

2. 当回执状态为 `BLK_RES_OK` 时，`completed_bytes` 必须严格等于 `nr_sectors * 512`（两扇区写为 `1024`，刷盘为 `0`；此处仅计有效数据字节，不含设备状态字节）。
3. 失败回执的 `completed_bytes` 必须为 `0`；读失败仅接受 `BLK_RES_DENIED`，写与刷盘失败仅接受 `BLK_RES_UNKNOWN`，以便上层准确区分确定读错与结果未知写错。
4. 保留对启动探测读（`request_id == 0`）的支持；并在 `basic()` 中分别测试仅修改 `epoch = 4` 与仅修改 `attempt = 1` 的拒收断言，重跑一级自测，解释只核对 `request_id` 会误收哪两类旧消息。

#### 路径追踪：合法错误回执与非法字节数

当两扇区读请求失败且驱动上报 `BLK_RES_DENIED`、`completed_bytes = 0` 时，`valid_completion` 返回 `1`，调用方进入 `finish_head` 但不会拷贝 DMA 数据；若将 `completed_bytes` 改为 `1`，沿 `sys_drv_complete` 追踪 `rejected` 计数器在何处递增。

#### 3.2.2 进阶任务：发布并回收跨核确认

在 `kernel/tlb.c` 中阅读 `blk_tlb_shootdown` 与 `acknowledge`。发起核撤销旧驱动页表并执行本地 `sfence.vma` 后，通过核间中断（IPI）与定时器轮询双通道通知其他在线核刷新 TLB。远核确认需要明确两个信息：哪一个核完成了刷新，以及它响应的是哪一代次。

1. 打开 `tools/labs/exp2.c` 的 `advanced()`，将数组下标 0 至 3 对应核 0 至核 3（掩码最低位为核 0），先手动推演表 2-1 中每一步剩余的等待位图：

```c
uint64 requests[] = { 3, 4, 5, 6 };
uint64 gen = 0x100000002ULL;
unsigned long pending = tlb_publish(13, 2, gen, requests, 4);
uint64 acks[] = { 2, gen, gen, gen + 1 };
```

2. 实现 `tlb_publish`：使用 `1UL` 构造位掩码，从在线核位图 `online` 中剔除本核 `self`，仅遍历 `< ncpu` 的远核槽位，以 `__atomic_store_n(..., __ATOMIC_RELEASE)` 写入 64 位 `generation` 并返回远核等待掩码；本核与离线核对应槽位保持不变。
3. 实现 `tlb_pending`：仅扫描当前 `pending` 中置位的核，以 `__atomic_load_n(..., __ATOMIC_ACQUIRE)` 读取其确认代次，仅当 64 位代次精确相等时清除对应位，超时与重试循环由调用方负责。

| 阶段 | 核 0 | 核 1 | 核 2 | 核 3 | `pending`（二进制） |
| --- | :---: | :---: | :---: | :---: | :---: |
| 发布后 | 等待 | 离线 | 本核 | 等待 | `1001` |
| 首次扫描 | `2` | 忽略 | 忽略 | `gen + 1` | `1001` |
| 核 3 确认 | `2` | 忽略 | 忽略 | `gen` | `0001` |
| 核 0 确认 | `gen` | 忽略 | 忽略 | 已清除 | `0000` |

**表 2-1　在线掩码 `1101`、发起核为 2 时的跨核确认推进过程**

4. 运行二级自测。若首次扫描即清除了核 0，排查代次是否被截断为 32 位；若已确认的核重新进入等待，检查是否错误重置了 `pending`：

```bash
python3 tools/labs/check.py 2 --level 2
```

#### 内存序分析：刷新与写回确认的先后关系

对照 `kernel/tlb.c` 中远核确认路径的关键两行与表 2-1，若将写回 `acknowledged[hart]` 提前到 `sfence_vma()` 之前，发起核可能观察到哪一组导致过早回收 DMA 页的矛盾状态？

```c
sfence_vma();
/* ... */
__atomic_store_n(&acknowledged[hart], generation, __ATOMIC_RELEASE);
```

#### 阶段思考

单核运行时 `tlb_publish` 应返回什么掩码？此时本核为何仍须执行 `sfence.vma`？若多核场景下远核在超时前一直未确认，直接清空 `pending` 并复用旧数据页会造成什么后果？

#### 3.2.3 挑战任务：重建在途请求

`blk_dispatch` 在持有设备锁时调用。本实验限制单设备同时至多 1 笔请求在途，后续读写与刷盘请求在代理队列中顺序等待。旧驱动崩溃后，内核保存的写副本 `saved` 仍有效，新驱动则绑定了新一代独立 DMA 数据页 `dma`。

1. 首先校验允许发送的状态组合：`DEV_READY` 仅接受 `attempt == 0` 的首次发送；`DEV_REPLAYING` 仅接受已有尝试、尚未耗尽 `MAX_ATTEMPTS` 且 `req->epoch < dev_epoch` 的跨代重放；其他状态一律返回 `-1`。

| 设备状态 | 设备代次 | 输入 `epoch` | 输入 `attempt` | 返回后结果 |
| --- | :---: | :---: | :---: | --- |
| `READY` | 7 | 0 | 0 | `epoch=7, attempt=1` |
| `REPLAYING` | 9 | 7 | 1 | `epoch=9, attempt=2` |
| `REPLAYING` | 9 | 9 | 2 | 拒绝（同代） |
| `REPLAYING` | 10 | 9 | 2 | `epoch=10, attempt=3` |
| `REPLAYING` | 11 | 10 | 3 | 拒绝（预算耗尽） |

**表 2-2　同一逻辑请求在不同状态与代次下的发送判定条件**

2. 校验操作类型与长度：`BLK_OP_FLUSH` 要求扇区数为 `0`（允许数据指针为空）；`BLK_OP_READ` 与 `BLK_OP_WRITE` 要求扇区数在 `1..BLK_MAX_SECTORS` 范围内；拒绝未知操作码；写请求还须确认 `saved` 与 `dma` 均非空。
3. 所有前置检查通过后，写请求仅将有效扇区字节从 `saved` 拷贝至 `dma`（读请求不拷贝）；最后更新 `req->epoch`、将 `req->attempt` 加 1 并返回 `0`，保持 `request_id`、`dev_id`、`lba`、`op` 与 `nr_sectors` 不变。任何拒绝路径都必须保证 `req` 与 `dma` 原封不动。
4. 查看 `tools/labs/exp2.c` 中 `challenge()` 的重放用例——首次发送后测试会清零 `dma` 再触发重放，确保代码每次重放都从 `saved` 重新恢复数据，并核对有效区 `[0, 1024)` 与区外字节 `dma[1024]` 不受越界污染：

```c
CHECK(blk_dispatch(DEV_REPLAYING, 9, &req, dma, saved) == 0);
CHECK(req.epoch == 9 && req.attempt == 2 && req.request_id == 42 && req.lba == 88);
CHECK(!memcmp(dma, saved, 1024) && !dma[1024]);
```

```bash
python3 tools/labs/check.py 2 --level 3
```

#### 补充负例：越界请求不得留下副作用

在测试副本中将 4096 字节 `dma` 填充为 `0xa5` 并保留快照，构造一笔 9 扇区写请求调用 `blk_dispatch`，调用后逐字节核对 `req` 与全部 4096 字节 `dma` 均未变化，说明为何仅检查返回值不足以发现部分写脏问题。

### 3.3 系统验收与结果分析

#### 跟踪双核系统中的在途写重放

1. 在宿主机运行下列两组双核自动化用例，分别覆盖单点故障矩阵（F01–F03、F06、F07）和双写入者 30 轮连续恢复压测（F08）：

```bash
python3 tools/recovery/run.py --build --case F01 --case F02 --case F03 \
  --case F06 --case F07 --cpus 2 --output recovery-runs/exp2
python3 tools/recovery/run.py --case F08 --cpus 2 --repeat 30 \
  --output recovery-runs/exp2
```

2. 打开 `F02/events.jsonl` 并按 `capture_seq` 排序，对照宿主机 `HOST_INFLIGHT`（长度字段 `length`）与客体 `GUEST_FREEZE`（长度字段 `bytes`）核实同一笔写入的完整因果链：

![F02 事件节选，设备 0 上的一笔 512 字节写入](figures/2-replay.png)

**图 2-3　F02 融合事件节选（设备 0 上的 512 字节在途写）**

观察图 2-3 的严格时序：第 18 项 `GUEST_RESET_CONFIRMED` 确认复位之后，第 19 项才执行 `GUEST_DMA_FREE` 释放旧 DMA 页；第 20 项驱动换代至 `epoch=2`，第 21 项以同一逻辑请求号与 `attempt=2` 重放并最终完成。

![F02 串口记录中的跨核刷新确认](figures/2-ack.png)

**图 2-4　F02 串口日志中的双核 TLB 确认记录**

3. 在 `serial-01.log` 中定位图 2-4 对应的 `GUEST_TLB_ACK`（`mask=3` 覆盖核 0 与核 1），并向下对照驱动重启前的 `WRITE` 与重放后的 `CHECK` 数值：

![F02 重放完成后，应用读回原写入值](figures/2-check.png)

**图 2-5　F02 重放完成后的读回校验输出**

按同样方法检查 F01 与 F03（归档样本见[F02 归档事件](../evidence/acceptance/92a25fb6280d/F02/events.jsonl)，不同运行的具体 `req_id` 与 `lba` 随磁盘分配变化，重点核验事件顺序一致）。

#### 拒收伪造回执、复位超时降级与 30 轮压测清点

4. 对比 F06 注入前后的 `drvtop` 快照，确认伪造的旧代与重复回执被内核直接拒收：

![F06 拒收旧代回执和重复回执后的设备状态](figures/2-reject.png)

**图 2-6　F06 拒收旧代与重复回执后的设备状态**

如图 2-6 所示，`DEV0` 的 `rejected` 由 0 增至 2，而 `epoch=1`、`recoveries=0` 保持不变，结合 `valid_completion` 说明非法回执为何不会触发设备复位。

5. 在 F07 串口日志中查找 `GUEST_ENTER_UNAVAILABLE`，观察复位未确认时的内存隔离与系统存活表现：

![F07 隔离 3 页 DMA 内存，FAT32 转为只读](figures/2-stall.png)

**图 2-7　F07 复位超时后永久隔离 3 页 DMA 且 FAT32 转只读**

写入返回错误且 FAT32 切入只读后，后台心跳仍由 23 推进至 24，表明无关用户任务未受单设备不可用影响。

6. 在 F08 串口日志中比对热身结束与第 30 轮恢复后的 `BLKVERIFY_RESOURCES` 快照，并核对双写入者 `worka`、`workb` 的读回结果：

![F08 两个写入者结束后的资源与设备快照](figures/2-stress.png)

**图 2-8　F08 连续 30 轮双核恢复后的资源与设备快照**

确认 `DEV0` 推进至 `epoch=31`、累计释放 90 页（每轮 3 页）、`retired=0`、`quarantine=0`，且首末快照的进程数、空闲页与忙缓存数完全回到稳态。

### 3.4 对照实验：三种恢复策略的恢复窗口与透明度对比

在相同的 NBD 在途写故障下分别切换三种恢复策略：`replay`（自动重启并重放在途写）、`discard`（自动重启但放弃在途写）与 `manual`（等待人工触发 `Ctrl-R` 恢复）：

```bash
make build platform=qemu CPUS=1 LAB=1
for mode in replay discard manual; do
  python3 tools/recovery/run.py --case F02 --cpus 1 \
    --strategy "$mode" --output recovery-runs/ctrl2
done
python3 tools/recovery/bench_plot.py --group Ctrl-2 \
  --evidence recovery-runs/ctrl2 --output recovery-runs/ctrl2-report
```

1. 打开 `Ctrl-2.csv` 并核对 `coverage.json` 的 `matched_control` 为 `true` 以及三组的目标 `lba` 和 `bytes` 一致，结合 `Ctrl-2.svg` 记录 `recovery_ms`、`transparent_completion` 与 `manual_interventions`。
2. 在对应 `events.jsonl` 中取 `GUEST_FREEZE` 与下一代 `GUEST_READY` 的 `capture_ns` 差值换算为毫秒以复核 `recovery_ms`（注意客体与宿主机各自的 `ts` 来自不同计时源，须统一使用宿主机采集时间戳 `capture_ns` 计算）。
3. 核对 `discard` 与 `manual` 组中均出现 `GUEST_DROP` 且原写请求未被重放，而 `replay` 组透明完成原写入且最终读回一致。

## 四、思考与练习

1. 在 `kernel/blkdev.c` 中标出调用 `blk_tlb_shootdown` 前后释放与重新获取设备锁的位置，画出块缓存睡眠锁、设备自旋锁与跨核等待之间的依赖关系；若持自旋锁等待远核确认且远核同时申请该锁，两核将如何形成死锁？
2. 若将单设备并发队列深度扩展为 2，写请求 A、B 先后覆盖同一扇区，随后提交 `FLUSH`。假设 B 已完成而 A 的回执丢失，直接重放 A 会导致磁盘最终保留哪一笔的数据？请设计请求序列与写屏障约束规则。
3. 假设底层块驱动恢复后，上层应用因超时未收到确认而把原追加操作再次提交。即使块层每次写入都准确执行，日志文件中仍可能出现几条记录？为避免重复生效，应用请求应额外携带哪些持久化信息？

## 五、实验报告与评分

提交 `kernel/include/blk_recovery.h` 修改、三级宿主自测输出、三处故障推演表、锁序关系图、F01–F03 与 F06–F08 运行清单、F02 因果事件摘录、F08 首末资源快照，以及 Ctrl-2 的 CSV/SVG 图表与分析。

- **分级实现（60 分）**：基础、进阶、挑战各 20 分（每级宿主自测 12 分，原理分析或新增负例 8 分）。
- **系统验收（24 分）**：逐项给出运行结果、关键日志摘录及对应运行目录。
- **对照与迁移（16 分）**：解读三组策略差异，分析机制边界并完成思考题迁移设计。
