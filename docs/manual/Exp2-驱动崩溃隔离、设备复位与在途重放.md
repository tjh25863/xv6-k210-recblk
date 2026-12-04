# 实验二　驱动崩溃隔离、设备复位与在途重放

文档许可：[CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/)  
对应课程章节：《操作系统原理》进程隔离、页表管理与多核 TLB 同步、并发状态机与锁序、故障恢复与容错

---

## 1. 实验目标与前置条件

### 1.1 实验目标

1. 理解用户态块驱动发生崩溃、挂起、伪造完成消息或底层 I/O 悬停超时时的完整故障处理流程，掌握内核块代理的**八态热恢复状态机**。
2. 深刻理解在多核（SMP）与异步 DMA 环境下，为何必须严格遵循**“冻结队列 → 撤销用户页表 → 全核 TLB 击落确认 → 硬件 MMIO 写 0 并读回确认复位 → 释放旧代 DMA 页”**的三道门控次序，以及复位失败时如何永久隔离退役页（Fail-Closed）。
3. 掌握稳定逻辑请求号 `request_id`、单调代际 `epoch` 与递增尝试号 `attempt` 如何协同防御旧代际/重复完成消息污染，并实现队首在途请求的透明有序重放。
4. 在题目分支 `student-exp2` 中补全双核 TLB 同步确认缺口，通过 `F01`/`F02`/`F03`/`F06`/`F07`/`F08` 全量故障恢复与 30 轮压测验收，并完成 `manual` / `discard` / `replay` 三策略对照实验（**Ctrl-2**）。

### 1.2 环境与前置要求

- 建议先完成[实验一](Exp1-用户态VirtIO块驱动与中断转发.md)，并在 Linux / WSL2 下具备双核 QEMU（`CPUS=2`）运行环境。
- 题目分支：`student-exp2`（根目录下附带 `STUDENT.md`）；完整参考答案：`main`。

---

## 2. 实验原理与背景知识

### 2.1 三类危险崩溃点与在途不确定性

当一笔写请求正在执行时，用户态驱动可能在三个截然不同的瞬间退出或失联：

1. **取走请求后、敲门铃前崩溃（F01 `recv`）**：驱动已通过 `drv_recv()` 领走请求，但尚未向硬件提交 DMA。
2. **宿主机后端已收到请求并处于在途悬停时超时（F02 真实 NBD `hold`）**：请求已离开客体，硬件 DMA 引擎正握有旧代 3 页物理内存的访问权，此时**最危险**——若仓促回收旧页，延迟到达的 DMA 会覆写新分配的内核数据结构。
3. **硬件已完成 DMA、回报 `drv_complete()` 前崩溃（F03 `cpl`）**：磁盘扇区可能已被写入，但内核块代理未收到可信完成回执。

### 2.2 八态热恢复状态机与三道安全门控

```mermaid
flowchart TD
  READY["DEV_READY / DEV_REPLAYING"] -->|"崩溃 / 超时 / 异常"| FREEZE["1. DEV_FREEZING<br/>冻结队首请求 · 唤醒 drvinit"]
  FREEZE --> REVOKE["2. DEV_REVOKING<br/>杀旧驱动 · uvmunmap 撤销4页 · 3页DMA入 retired"]
  REVOKE --> TLB{"3. SMP 全核 TLB 击落确认<br/>blk_tlb_shootdown()"}
  TLB -->|"超时"| UNAVAIL["DEV_UNAVAILABLE<br/>3页转 quarantine 永久隔离<br/>排空队列返回错误 · FAT32只读"]
  TLB -->|"全部在线核确认 sfence.vma"| RESET{"4. DEV_RESETTING<br/>MMIO VMM_STATUS 写0并读回0"}
  RESET -->|"超时 / 超重试预算"| UNAVAIL
  RESET -->|"硬件确认归零"| FREE["安全 kfree 退役3页 DMA<br/>freed += 3 · epoch++"]
  FREE --> START["5. DEV_STARTING<br/>分配新3页池 · drv_spawn 新 virtblkd · 两阶段握手"]
  START -->|"有冻结前未决队首"| REPLAY["6. DEV_REPLAYING<br/>以原 req_id, epoch+1, attempt+1 优先重放"]
  REPLAY --> READY
  START -->|"无未决请求"| READY
```

**为什么撤销 CPU 页表后仍必须同时等待“全核 TLB 确认”和“硬件复位确认”？**
- **缺 TLB 击落**：在双核系统中，旧驱动线程可能刚在另一颗核上运行过，该核 TLB 中仍缓存着旧的 VA → PA 映射；在远核执行 `sfence.vma` 前，旧映射仍可能被利用。
- **缺硬件复位确认**：VirtIO DMA 引擎直接按**物理地址**（`desc_pa`/`used_pa`/`data_pa`）读写主存，根本不经过 CPU 页表与 TLB。只有向 `VMM_STATUS` 写 `0` 并读回 `0` 确认硬件彻底停止 DMA 队列后，旧代 3 页物理内存才真正脱离硬件可达集合，允许归还 `kalloc` 空闲链表。
- **复位超时保护（F07）**：若硬件在预算时间内拒不确认复位，内核绝不冒险释放这 3 页，而是将其永久记入 `quarantined_pages` 并置设备为 `DEV_UNAVAILABLE`，向等待者返回 `BLK_RES_UNKNOWN` 使 FAT32 切入只读，同时无关进程（如心跳进程）继续正常运行。

### 2.3 旧版 RustSBI 的 MSoft 陷阱与双通道 TLB 同步

本工程保留了上游提供的原始 `sbi-qemu` 固件。该固件在某核首次处理完 M-mode 软件中断（MSoft）后会清除 MSoft 中断使能，导致后续仅发 `sbi_send_ipi()` 无法唤醒该核。  
为此，`kernel/tlb.c` 实现了 **IPI + 时钟陷阱轮询双通道确认**：
- 全局原子计数器 `tlb_generation` 在每次同步时递增；
- 发起核收集所有其他在线核掩码 `pending`，广播 SBI IPI，并轮询各核的 `acknowledged[h]`（acquire 语义加载）；
- 任何在线核无论通过软件中断入口 `blk_tlb_interrupt()` 还是常规时钟中断入口 `blk_tlb_poll()`，只要发现本地代次小于 `tlb_generation`，便立刻执行 `sfence.vma` 并原子发布 `acknowledged[hart] = gen`（release 语义存储）；
- 超时截止时间到达仍有未确认核时返回 `-1`，触发设备降级并保留隔离页。

### 2.4 代际/尝试号防污染与宿主机真实在途拦截

- **完成消息强匹配（F06）**：`sys_drv_complete()` 必须同时验证：当前调用进程等于 `dev->driver`、设备处于 `READY/REPLAYING`、`cpl.request_id == active->id`、`cpl.epoch == dev->epoch`、`cpl.attempt == active->attempt`、且读操作 `completed_bytes == active->nr_sectors * 512`。任何旧代际或重复回执都会被拒收（递增 `rejected`，输出 `GUEST_REJECT_CPL`），不会误唤醒阻塞中的业务进程。
- **宿主机 NBD 精准门控（F02）**：宿主机 `run.py` 离线解析 FAT32 簇链找到 `/RECBLK.DAT` 数据扇区的物理 LBA，由 `fault_nbd.py` 在写底层镜像前精确截停该 `NBD_CMD_WRITE`（记录 `HOST_INFLIGHT`），等到客体依次完成冻结、撤销、SMP TLB 确认并进入 `GUEST_ENTER_RESET` 后再释放 NBD（`HOST_RELEASE`），从而在**完全真实的硬件在途写窗口**内验证自动恢复与有序重放。

---

## 3. 代码结构与实现指导

### 3.1 涉及核心文件导读

| 文件路径 | 角色与阅读重点 |
| --- | --- |
| `kernel/tlb.c` · `kernel/include/tlb.h` | **实验二核心修复文件**：多核在线注册（`blk_tlb_online`）、软件/时钟双通道确认（`blk_tlb_interrupt`/`blk_tlb_poll`）与同步等待循环（`blk_tlb_shootdown`） |
| `kernel/blkdev.c` | 重点阅读状态机主路径：`blk_freeze_locked`、`sys_drv_recover`（撤销→TLB→复位→释放/隔离）、`sys_drv_spawn`（分配新 3 页池与递增 `epoch`）、`sys_drv_complete`（代际/尝试匹配过滤）、`blk_tick`（看门狗超时检测） |
| `xv6-user/drvinit.c` | 精简监督进程：阻塞于 `drv_wait_evt()`，收到设备故障事件后先调用 `drv_recover(dev)`，返回 0 再调用 `drv_spawn(dev)` 热拉起新代驱动 |
| `xv6-user/drvtop.c` | 观测与故障武装 CLI，展示 `state/epoch/pid/req/attempt/queued/retired/quarantine/freed/rejected/recoveries/recovery_us` |
| `tools/recovery/fault_nbd.py` | 宿主机 NBD 服务端与 `FaultGate` 门控实现，支撑 F02/F07/F09 的真实宿主机侧故障注入 |

### 3.2 题目分支 `student-exp2` 实现指引

在 `student-exp2` 分支打开 `kernel/tlb.c`，定位到 `blk_tlb_shootdown()` 中的 `TODO(EXP2)`：

1. **理解初始变量**：函数进入循环前已将 `generation` 原子加 1，本核已完成本地 `sfence.vma` 并标记自己已确认；`pending` 位掩码中记录了所有尚未确认本次 `generation` 的其他在线核（每个核占一位 `1UL << h`）。
2. **补全远核确认回收循环**：在 `while (pending)` 中遍历 `h = 0 .. NCPU - 1`，使用 `__atomic_load_n(&acknowledged[h], __ATOMIC_ACQUIRE)` 读取远核已确认的代次；若 `(pending & (1UL << h))` 且读到的代次等于 `generation`，则清除 `pending` 中对应的位 `pending &= ~(1UL << h)`。
3. **保留超时与日志路径**：循环内已保留 `r_sip() & 2` 自处理与 `r_time() >= deadline` 超时退出逻辑；确保不要破坏超时后的 `error = 1` 分支，以保持 F07/超时场景下自动隔离退役页的安全不变量。

> **常见坑点提示**：
> - 必须使用 `__ATOMIC_ACQUIRE`（与确认侧的 `__ATOMIC_RELEASE` 配对）保证内存可见性，避免编译器将 `acknowledged[h]` 缓存到寄存器造成死循环。
> - 锁序纪律：`blk_tlb_shootdown()` 必须在**未持有 `dev->lock` 自旋锁**的情况下调用，否则在多核下容易与时钟/外部中断锁路径互等。

---

## 4. 四步法实验流程

### 第一步　预测（Predict）

动手改代码前，在实验报告中绘制一张对比表，分别覆盖三个故障点（**F01 取走请求后崩溃**、**F02 宿主截停在途写超时**、**F03 硬件完成后回报前崩溃**）：
1. 写明每个故障点前后 `req_id`、`epoch`、`attempt` 的变化规律、旧代 3 页 DMA 的归属状态，以及上层业务进程能否立刻得知结果。
2. 解释为什么单核上即使缺 `TODO(EXP2)` 也能通过部分测试，而双核（`CPUS=2`）一定会触发超时并进入 `UNAVAILABLE`。
3. 画出内核中 `bcache` 睡眠锁、`blk_device.lock` 自旋锁与 `blk_tlb_shootdown()` 之间的锁序关系图。

### 第二步　复现（Reproduce）

在题目分支 `student-exp2` 中执行双核 F01，观察缺少远核 TLB 确认时系统如何按 Fail-Closed 保护 DMA 内存：

```bash
python3 tools/recovery/run.py --build --case F01 --cpus 2 --skip-usertests
```

检查生成的 `events.jsonl` 与串口日志，确认：
- 发生了 `GUEST_FREEZE` 与 `GUEST_REVOKE(pages=3)`；
- 因为远核确认位未清除，等待直至超时触发 `GUEST_ENTER_UNAVAILABLE`，且期间**没有**出现 `GUEST_DMA_FREE`，`quarantined_pages` 保留这 3 页不被释放。

### 第三步　修复（Fix）

在 `kernel/tlb.c` 完成 `TODO(EXP2)` 修复后，运行完整的实验二双核故障矩阵与 30 轮并发稳定性压测：

```bash
# 1. 核心故障恢复、过时回执拒收与不可恢复隔离验收（F01/F02/F03/F06/F07）
python3 tools/recovery/run.py --build --case F01 --case F02 --case F03 \
  --case F06 --case F07 --cpus 2

# 2. 双核并发双写入者 + 30 轮连续热重启零泄漏压测（F08）
python3 tools/recovery/run.py --case F08 --cpus 2 --repeat 30
```

#### 关键因果事件链核查方法

从 F02 生成的 `events.jsonl` 中提取完整因果链并核对时间戳/捕获序号单调递增：

```bash
grep -E 'HOST_INFLIGHT|GUEST_FREEZE|GUEST_REVOKE|GUEST_TLB_MASK|GUEST_TLB_ACK|GUEST_ENTER_RESET|HOST_RELEASE|GUEST_RESET_CONFIRMED|GUEST_DMA_FREE|GUEST_REPLAY|GUEST_COMPLETE|GUEST_READY' \
  recovery-runs/<run_id>/F02/events.jsonl
```

预期严格满足以下不变量：
- `HOST_INFLIGHT` 早于 `GUEST_FREEZE`，且二者指向完全相同的 `lba` 与 `bytes`；
- `GUEST_TLB_MASK` 中 `mask=3`（覆盖双核 0 与核 1），且先于 `GUEST_TLB_ACK` 和 `GUEST_ENTER_RESET`；
- `GUEST_DMA_FREE(pages=3)` 严格晚于 `GUEST_RESET_CONFIRMED`；
- `GUEST_REPLAY` 保持与 `GUEST_FREEZE` 相同的 `req_id`/`op`/`lba`/`bytes`，且 `epoch = old_epoch + 1`、`attempt = 2`；
- `GUEST_COMPLETE` 对该 `req_id` 精确出现 1 次，最终读回校验 `BLKVERIFY_CHECK ... OK`；
- F08 连续 30 轮后，`DEV0` 到达 `epoch=31`、`recoveries=30`、`freed=90`、`retired=0`、`quarantine=0`，且 `BLKVERIFY_RESOURCES` 在热身前后三项计数完全相等（零进程、物理页、块缓存泄漏）。

### 第四步　迁移与受控对照（Transfer & Ctrl-2）

1. **执行 Ctrl-2 三种恢复策略配对对照（同 LBA、同 Host Hold 写请求）**：

```bash
# 自动重启 + 有序重放（默认策略）
python3 tools/recovery/run.py --build --case F02 --cpus 1 --strategy replay --output recovery-runs/ctrl2

# 自动重启 + 放弃在途请求（返回错误给上层）
python3 tools/recovery/run.py --case F02 --cpus 1 --strategy discard --output recovery-runs/ctrl2

# 等待运维人工按 Ctrl-R 触发恢复并放弃在途请求
python3 tools/recovery/run.py --case F02 --cpus 1 --strategy manual --output recovery-runs/ctrl2

# 生成 Ctrl-2.csv 与 Ctrl-2.svg 对照图表
python3 tools/recovery/bench_plot.py --group Ctrl-2 \
  --evidence recovery-runs/ctrl2 --output recovery-runs/ctrl2-report
```

对比三组的 `recovery_ms`、`transparent_completion` 与 `manual_interventions`（参考归档实测：`replay` 21.592 ms 透明完成 0 人工介入；`discard` 21.599 ms 上层失败；`manual` 24.022 ms 需人工介入且上层失败）。

2. **进阶架构迁移思考**：
   - 若未来将 VirtIO 队列深度从 1 扩展到 2（允许 2 个并发在途请求），应当如何防止“旧写请求重放与新写请求 / `FLUSH` 屏障乱序”？需要引入哪些队列序号或屏障栅栏约束？

---

## 5. 评分细则与提交清单

提交材料应包含：修改后的 `kernel/tlb.c`、三崩溃点推导表与锁序图、F01/F02/F03/F06/F07/F08 验收清单与 F02 因果链节选、F08 首末资源快照，以及 Ctrl-2 对照分析与多队列扩展设计。

| 评分项 | 分值 | 验收标准 |
| --- | :---: | --- |
| **F01/F02/F03 自动恢复与因果链** | 30 | 双核下完整通过，F02 因果链严格满足 `REVOKE → TLB_ACK → RESET_CONFIRMED → DMA_FREE → REPLAY` |
| **F06 过时拒收与 F07 隔离降级** | 25 | F06 两次触发 `GUEST_REJECT_CPL` 且代际不变；F07 进入 `UNAVAILABLE` 保留 3 页隔离且心跳持续存活 |
| **F08 双核 30 轮零泄漏压测** | 25 | 30 轮并发恢复数据逐轮一致，热身前后 `procs`/`pages_free`/`buffers_busy`/`retired`/`quarantine` 零漂移 |
| **原理分析与 Ctrl-2 迁移报告** | 20 | 清晰阐述 SMP TLB + 复位双门控必要性、锁序图、Ctrl-2 量化对照及队列深度 > 1 扩展方案 |

---

## 6. 与现有实验相比的完善性与创新点

- **把多核 TLB 击落与硬件 DMA 生命周期真正结合到实战容错**：传统虚存实验多停留在单核页表映射或进程 `fork` 的 COW，本实验首次在 xv6 上把 `uvmunmap` → SMP 全核 `sfence.vma` 确认 → 硬件复位读回确认 → 页池释放/永久隔离完整串接，并用 F07 明确演示“无法确认时宁可隔离 3 页也不冒 Use-After-Free 风险”的工程底线。
- **零改 QEMU 实现确定性在途 NBD 截停验证**：通过纯 Python 标准库 NBD 后端精准截停指定 LBA 的真实在途写，克服了传统客体模拟故障难以复现真实硬件在途竞态的痛点。
- **三策略受控对照（Ctrl-2）与 30 轮多核泄漏计量（F08）**：将恢复窗口（ms）、在途透明性与长期资源稳态（页/进程/缓存/隔离页）全部量化，形成可复现的系统工程证据链。
