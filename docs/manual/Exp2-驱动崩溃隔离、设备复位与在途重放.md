# 实验二　驱动崩溃隔离、设备复位与在途重放

**实验性质：** 验证、设计、综合<br>
**建议学时：** 6～8 学时<br>
**任务数：** 　3 个<br>
**实验难度：** ★★★★★

## 一、　实验目的

- 区分驱动取件、设备执行和内核收到回执三个时刻，判断故障影响。
- 编写完成消息校验和跨核确认代码，解释旧 DMA 页何时可以回收。
- 重建在途写请求，利用双核日志检验重放顺序、请求身份和资源使用。

## 二、　预备知识

#### 写到一半的请求归谁所有

一次写盘中，内核保存请求和原始数据，驱动只领取当前尝试。驱动退出时，内核仍知道目标扇区和要写的字节，却可能不知道设备执行到了哪一步。若在同一位置按相同顺序再写入完全相同的数据，可以恢复这笔块写预期的最终内容。

```mermaid
flowchart LR
 I["INIT"] -->|启动| A["READY"]
 A -->|故障| B["FREEZING"]
 B -->|撤映射| C["REVOKING"]
 C -->|同步完毕| D["RESETTING"]
 D -->|复位确认| E["STARTING"]
 E -->|有旧请求| F["REPLAYING"]
 F -->|完成| G["READY"]
```

**图 2-1　有一笔在途请求时的正常恢复路径**

#### 两种仍可能存在的访问

- **处理器访问。** 清除页表项后，其他处理器核的地址转换缓存（TLB）中仍可能保留旧映射。各在线核要执行 `sfence.vma`，再确认本轮同步。
- **设备访问。** 设备可能仍保存描述符中的物理地址。即使所有核已清空旧映射，仍须等到设备复位得到确认，旧页才可以交回分配器。

在 `kernel/include/blockipc.h` 找到状态定义。图中简化了从 INIT 到首次就绪的启动过程，UNAVAILABLE 表示设备不能继续安全服务。图 2-1 只画成功路径。若同步或复位超时，内核保留危险页面，将设备隔离。

#### 课前推演

从实验一的时序图中选出三处故障点。F01 在取请求后、通知前退出，F02 由宿主截停在途写，F03 在设备完成后、交回执前退出。分别填写“设备是否可能已写”“内核能否确认”“旧页由谁保管”，标出首次发送和重放的请求号、代次与尝试号。

<!-- page -->

## 三、　实验内容

### 3.1　实验准备与初次运行

1. 在 Linux 或 WSL2 的仓库根目录打开终端。首次练习时，从本实验的学生分支建立独立工作目录。已有该目录的同学直接进入，保留自己的修改。

```bash
git worktree add -b lab2-work ../work-exp2 origin/student-exp2
cd ../work-exp2
git grep -n -F 'TODO(EXP2-L' -- kernel/include/blk_recovery.h
python3 tools/labs/check.py 2 --level 1
```

2. 学生版有占位代码，初测应显示 FAIL。打开 `tools/labs/exp2.c` 的 `basic()`，核对下面的失败断言。修改代码后行号可能变化。若直接通过，先用 `git branch --show-current` 核对分支。缺少 cc 时可在自测命令末尾加 `--cc gcc`。
```text
tools/labs/exp2.c:11 [basic] valid_completion(&good, &req)
```

3. 自测在宿主机编译实际函数，`--level 2` 会连测前两级。完成三级后再启动 QEMU。课程环境建议使用 Ubuntu 24.04，运行 `bash scripts/check-env.sh --with-tests` 检查交叉编译器、镜像工具和模拟器，缺项参照 `scripts/setup-env.sh` 安装。

### 3.2　分级实现与自测

#### 3.2.1　基础任务　过滤过期与伪造回执

在 `kernel/blkdev.c` 找到 `sys_drv_complete` 的两处 `valid_completion` 调用。调用者已检查驱动身份并持有锁。现在补全 `kernel/include/blk_recovery.h` 中的纯校验函数，合法返回 1，其他情况返回 0。

1. 逐项比较 dev_id、epoch、request_id 和 attempt。保留请求号的完整宽度。下面是 `basic()` 中请求的节选，低 32 位恰好是 9。若把回执中的请求号改成 9，测试应该拒收。

```c
struct blk_req_msg req = {
  .dev_id = 1, .request_id = 0x100000009ULL, .epoch = 5,
  .attempt = 2, .op = op, .nr_sectors = op == BLK_OP_FLUSH ? 0 : 2
};
```

2. 回执为 `BLK_RES_OK` 时，completed_bytes 必须等于扇区数乘 512。两扇区写为 1024，刷盘为 0。注意这里是交给上层的字节数，不能把实验一中的设备状态字算进去。
3. 失败回执的字节数必须为 0。读失败只接受 `BLK_RES_DENIED`，写和刷盘失败只接受 `BLK_RES_UNKNOWN`。识别合法的错误回执后，上层才有机会处理失败。
4. 在 `basic()` 内分别只改 epoch 为 4、只改 attempt 为 1，各执行一次断言。保留对启动探测读的支持，探测请求号可以为 0。重跑一级自测，解释只按请求号匹配会误收哪两条消息。

#### 错误回执也会通过检查吗

假设读取两个扇区失败，驱动填入 DENIED 和 0 字节。此时本函数返回 1，调用方会走到 `finish_head`，但不会从 DMA 拷贝数据。请把 status 保持不变，只将字节数设为 1，沿调用方追踪 rejected 计数何时增加。

<!-- page -->

#### 3.2.2　进阶任务　发布并回收跨核确认

在 `kernel/tlb.c` 找到 `blk_tlb_shootdown` 和 `acknowledge`。本核修改页表后执行本地刷新，同时要求其他在线核刷新。核间中断（IPI）和定时器均能触发远核检查。一次确认必须能回答两个问题，哪个核完成了刷新，刷新的是哪一轮？

1. 打开 `tools/labs/exp2.c` 的 `advanced()`。把下列数组从左到右标为核 0 至核 3，掩码的最右一位代表核 0。先不运行，算出每次调用后仍在等待的核。

```c
uint64 requests[] = { 3, 4, 5, 6 };
uint64 gen = 0x100000002ULL;
unsigned long pending = tlb_publish(13, 2, gen, requests, 4);
uint64 acks[] = { 2, gen, gen, gen + 1 };
```

2. 补全 `tlb_publish`。从 online 中清除 self 对应的位，使用 `1UL` 构造位掩码。只遍历小于 ncpu 的核，向目标槽用 `__atomic_store_n` 和 `__ATOMIC_RELEASE` 发布 generation。返回本轮远核掩码，保持本核及离线核的槽不变。
3. 补全 `tlb_pending`。仅访问仍在等待的槽，使用 `__atomic_load_n` 和 `__ATOMIC_ACQUIRE` 读取确认值。完整代次相等时清除相应位，其余位保持原样。函数只扫描一轮，等待和超时处理由调用方负责。

| 时刻 | 核 0 | 核 1 | 核 2 | 核 3 | pending |
| --- | --- | --- | --- | --- | --- |
| 发布后 | 等待 | 离线 | 本核 | 等待 | 1001 |
| 第一次读 | 2 | 忽略 | 忽略 | gen + 1 | 1001 |
| 核 3 确认 | 2 | 忽略 | 忽略 | gen | 0001 |
| 核 0 确认 | gen | 忽略 | 忽略 | 已清除 | 0000 |

**图 2-2　在线掩码 1101、本核为 2 时的确认过程**

4. 运行二级自测。如果第一次扫描就清除了核 0，检查代次是否被截成 32 位。若已确认的核再次进入等待，检查是否每轮都从 online 重新构造了 pending。

```bash
python3 tools/labs/check.py 2 --level 2
```

#### 在远核定位确认时刻

从 `acknowledge` 中摘取刷新和写回确认的两行，结合图 2-2 阅读。设核 3 的旧地址转换仍有效，如果把第二行提前，发起核可能观察到哪一组相互矛盾的状态？

```c
sfence_vma();
/* ... */
__atomic_store_n(&acknowledged[hart], generation, __ATOMIC_RELEASE);
```

#### 思考与练习

单核运行时返回的远核掩码应是多少？为什么本核仍要刷新？假设核 3 在超时前一直未应答，描述直接清空 pending 并复用旧数据页可能造成的后果。

<!-- page -->

#### 3.2.3　挑战任务　重建在途请求

`blk_dispatch` 在设备锁内运行。实验限制队列中同时只有一笔在途请求，后续写与刷盘必须等待队首。旧驱动离开后，内核保存的写副本 saved 仍可用，新驱动绑定的 dma 是另一块内存。

1. 先列出允许发送的组合。READY 只允许 attempt 为 0 的首次发送。REPLAYING 只允许已有尝试、尚未用完 `MAX_ATTEMPTS` 且请求旧代小于设备新代的情况。其他状态直接返回 -1。

| 设备状态 | 设备代次 | 输入 epoch | 输入 attempt | 返回后结果 |
| --- | --- | --- | --- | --- |
| READY | 7 | 0 | 0 | 7，1 |
| REPLAYING | 9 | 7 | 1 | 9，2 |
| REPLAYING | 9 | 9 | 2 | 拒绝同代 |
| REPLAYING | 10 | 9 | 2 | 10，3 |
| REPLAYING | 11 | 10 | 3 | 预算耗尽 |

**图 2-3　同一请求的发送条件（数据参数均合法）**

2. 检查操作与长度。FLUSH 的扇区数必须为 0，允许数据指针为空。READ 和 WRITE 的长度为 1 至 `BLK_MAX_SECTORS` 个扇区。禁止未知操作。对写请求再检查 saved 和 dma 两个指针。
3. 所有检查通过后，写请求只复制有效字节。读请求让设备填写新页。更新 epoch、增加一次 attempt 并返回 0。保持 request_id、dev_id、LBA、操作和扇区数不变。拒绝路径必须让整个请求和 DMA 原封不动。
4. 阅读 `challenge()` 的前两次调用。第一次成功后测试会清空 dma，再模拟重放。若只在首次发送时复制数据，第二次比较会失败。

```c
CHECK(blk_dispatch(DEV_REPLAYING, 9, &req, dma, saved) == 0);
CHECK(req.epoch == 9 && req.attempt == 2 && req.request_id == 42 && req.lba == 88);
CHECK(!memcmp(dma, saved, 1024) && !dma[1024]);
```

```bash
python3 tools/labs/check.py 2 --level 3
```

#### 只改变写副本的来源

在 `challenge()` 中检查 saved 的生成式。对下标 0、1、1023 分别计算 `(11 + 13 * i)` 转为无符号字节后的值，核对两次发送的相应位置。下标 1024 在有效区外，即使新 DMA 页全长为 4096 字节，也不应被这次复制改变。

若首次发送正确而重放全为零，检查复制源是否误用了刚分配的新页。若重放返回 -1，先核对传入的 state 与两次 epoch，再核对增加 attempt 的时刻。

#### 增加一条反例

把 dma 填成 `0xa5` 并保存副本，构造一笔 9 扇区的写请求。调用前复制 req，调用后比较整个请求和所有 4096 字节。解释为什么只检查首字节或返回值，可能漏掉越界请求被部分执行的问题。

<!-- page -->

### 3.3　系统验收与结果分析

1. 三级自测通过后，在双核 QEMU 上运行五个故障用例，再对双写入者进行 30 轮恢复测试。两次运行分别查看输出目录中对应 run_id 的 `run.json`。

```bash
python3 tools/recovery/run.py --build --case F01 --case F02 --case F03 \
  --case F06 --case F07 --cpus 2 --output recovery-runs/exp2
python3 tools/recovery/run.py --case F08 --cpus 2 --repeat 30 \
  --output recovery-runs/exp2
```

2. 打开 `F02/events.jsonl`，按 capture_seq 排列。先用 dev_id、LBA 和字节数把宿主截停的写与客体冻结的请求相连，再用 req_id 跟踪同一笔写。图中是 [归档样例 92a25fb6280d](https://github.com/tjh25863/xv6-k210-recblk/tree/6d1a05fd34152589c3b8530b4f880e5214559034/docs/evidence/acceptance/92a25fb6280d/F02) 的节选，省略事件前缀，空白身份字段用短横线表示。

| 序号 | 来源 | 事件 | 请求号 | 代次 | 尝试 |
| --- | --- | --- | --- | --- | --- |
| 11 | 宿主 | INFLIGHT | — | — | — |
| 12 | 客体 | FREEZE | 108 | 1 | 1 |
| 13 | 客体 | REVOKE | 108 | 1 | 1 |
| 14～15 | 客体 | TLB_MASK / TLB_ACK | — / 108 | — / 1 | — / 1 |
| 16 | 客体 | ENTER_RESET | 108 | 1 | 1 |
| 17 | 宿主 | RELEASE | — | — | — |
| 18 | 客体 | RESET_CONFIRMED | 108 | 1 | 1 |
| 19 | 客体 | DMA_FREE | 108 | 1 | 1 |
| 20 | 客体 | STARTING | 108 | 2 | 1 |
| 21 | 客体 | REPLAY | 108 | 2 | 2 |
| 22 | 客体 | COMPLETE | 108 | 2 | 2 |
| 23 | 客体 | READY | 0 | 2 | 0 |

**图 2-4　双核 F02 的一次恢复轨迹（LBA 4456，512 字节）**

3. 核对 mask 为 3 时包含本核和远核。找出复位得到确认与释放旧页的先后次序。按同样方法检查 F01、F03 的重放和读回。F06 应拒收旧代与重复回执，示例中 rejected 从 0 变成 2，epoch 未改变。
4. 在 F07 查找 `GUEST_ENTER_UNAVAILABLE`，核对三页隔离、`FAT32_READ_ONLY status=-2` 和写失败，确认心跳仍在继续。该用例用 stall 模拟复位未确认。F08 从初代 1 开始，30 次成功后应看到 epoch 为 31、freed 为 90、retired 和 quarantine 为 0。比较热身后与结束时的进程数、空闲页和忙缓存数。

#### 定位不符合预期的结果

若图中的第 21 项消失，先查 STARTING 后是否有探测读失败，再查队首请求的 attempt。若 freed 少于预期，先核对 recoveries 和 quarantine，区分恢复次数不足、页面隔离和真实泄漏。

<!-- page -->

### 3.4　对照实验　恢复服务是否等于完成原请求

对同一在途写分别启用三种策略。replay 尝试完成原请求，discard 放弃它后恢复设备，manual 还要等待恢复指令。手动策略的指令由测试程序发出。请预测三组应用能否看到写入成功。

```bash
make build platform=qemu CPUS=1 LAB=1
for mode in replay discard manual; do
  python3 tools/recovery/run.py --case F02 --cpus 1 \
    --strategy "$mode" --output recovery-runs/ctrl2
done
python3 tools/recovery/bench_plot.py --group Ctrl-2 \
  --evidence recovery-runs/ctrl2 --output recovery-runs/ctrl2-report
```

1. 打开 `Ctrl-2.csv`，检查 coverage.json 的 matched_control 为 true，并核对三组的 lba 和 bytes 一致。对照 `Ctrl-2.svg` 记录 recovery_ms、transparent_completion 和 manual_interventions。先判断原请求是否完成，再比较恢复时长。
2. 在同一份事件文件中取 FREEZE 和该设备下一代 READY 的 capture_ns，两者之差除以 1000000 得到毫秒。用它复核表中的 recovery_ms。宿主与客体各自的 ts 来自不同计时源，不能直接相减。
3. discard 和 manual 组应出现 `GUEST_DROP`，原请求不应被重放。若出现异常，先检查 run_id 与策略是否对应，再确认观察的是同一请求号。重放组还需核实完成事件和最终读回值。

## 四、　思考与练习

1. 在 `kernel/blkdev.c` 标出调用 `blk_tlb_shootdown` 前后的 release 和 acquire。画出缓存块睡眠锁、设备自旋锁以及跨核等待之间的关系。若等待时一直持有设备锁，远核又需要此锁，两个核各自会在等什么？
2. 将队列深度改为 2。请求 A、B 先后覆盖同一扇区，随后发出 FLUSH。若 B 已完成，A 的回执丢失，直接重放 A 会读回哪个值？设计请求序号和屏障规则，说明何时允许报告刷盘成功。
3. 设备恢复后，应用将原来的追加操作重新执行一次。即使每次块写都正确，文件中可能出现几条记录？写出你希望应用随请求保存的信息。

## 五、　实验报告与评分

提交 `kernel/include/blk_recovery.h` 的修改及三级自测记录，附三处故障推演表、锁序图、F01 至 F03 和 F06 至 F08 的运行清单、F02 事件节选及 F08 首末资源快照。对照部分附 Ctrl-2 的 CSV、SVG 和分析，标明运行条件、预测与实测不符之处。

- **分级实现 60 分。** 基础、进阶、挑战各 20 分，每级自测 12 分，分析或新增反例 8 分。
- **系统验收 24 分。** 逐项给出运行结果、原始证据及其位置。
- **对照与迁移 16 分。** 解读组间差异，说明限制并完成迁移设计。

文档许可　[CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/)
