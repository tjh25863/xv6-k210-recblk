# 实验三　基于持久回执的精确一次存储服务

文档采用 [CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/)。  
对应课程章节：《操作系统原理》持久化存储、日志与两阶段提交、写屏障（FLUSH）、崩溃一致性与幂等去重

---

## 1. 实验目标与前置条件

### 1.1 实验目标

1. 理解为什么即使底层块设备具备热恢复与透明重放能力（实验二），上层存储服务在“提交落盘之后、回复客户端之前”崩溃时仍会导致重试重复执行（At-Least-Once 语义缺陷）。
2. 掌握基于持久化请求键 `OpKey = (client, session, seq)` 的**两阶段落盘协议（Prepare + FLUSH #1 → Commit + FLUSH #2）**、CRC32 交叉绑定与启动扫描恢复不变量。
3. 在 QEMU 客体中亲手制造提交前崩溃（F04）和提交后回复丢失（F05），分别在服务热重启与客体整机冷启动后用相同请求键重试，并通过完全独立的宿主机磁盘解析器（`imagecheck.py`）离线校验原始镜像。
4. 在题目分支 `student-exp3` 中修复持久 `OpKey` 查找缺口，完成 F04/F05 自动化验收与关闭去重教学对照组（**Ctrl-3**）。

### 1.2 环境与前置要求

- 建议先完成[实验二](Exp2-驱动崩溃隔离、设备复位与在途重放.md)。需要在 Linux 或 WSL2 中具备 RISC-V 交叉工具链、QEMU、Python 3.11+、GNU Make、`dosfstools` 和 `mtools`（参考 [开发环境搭建与工程构建指南](../03-开发环境搭建与工程构建指南.md)）。
- 双盘布局：RecFS 卷位于第二块 VirtIO 磁盘（`dev1`，`recfs.img`），首盘（`dev0`，`fs.img`）的 FAT32 提供 Shell 和客户端命令行 `recfsctl`。
- 题目分支：`student-exp3`（附带 `STUDENT.md`）；完整参考答案：`main`。

---

## 2. 实验原理与背景知识

### 2.1 从“至少一次”到“精确一次”：持久回执（RIFL）思想

在普通客户端-服务端存储调用中，若客户端发出 `append(payload)` 后收到连接断开或 `RECFS_REPLY_LOST`，客户端无法区分两种截然不同的历史：
- 服务端在写盘完成前崩溃（数据尚未生效，应当重新追加）；
- 服务端在写盘落盘后、发送回复前崩溃（数据已生效，若直接重新追加会产生两条重复记录）。

RecFS 借鉴 RIFL（Reusable Infrastructure for Linearizability）思想，将“追加数据”与“记录结果回执”统一持久化在同一事务槽位中：
- 每个请求携带全局唯一三元组 `OpKey = (client, session, seq)`（三个非零 `uint64`），客户端在未收到确认前持久保留 `(OpKey, payload)`（自动实验落盘于宿主机 `client-request.json`）；
- 服务端一旦将某 `OpKey` 提交落盘，后续无论经历服务重启还是整机冷启动，再次收到相同 `OpKey` 时先查表复原原回执 `(offset, length, txn, payload_crc)`，实现**精确一次（Exactly-Once）**语义。

### 2.2 512 字节盘面二进制格式与双 FLUSH 屏障

RecFS 卷采用小端序固定 512 字节扇区布局（完整字段偏移表见 [系统接口与数据格式参考手册](../04-系统接口与数据格式参考手册.md) 第 4 节）：

| 物理 LBA | 结构体 | 核心字段与校验关系 |
| --- | --- | --- |
| `0` | `struct recfs_super` | `magic="RECF"`, `version=1`, 非全零 `uuid[16]`, `log_start=1`, `log_cap (1..1024)`, 末尾 4B `crc` |
| `1 + 2*slot` | `struct recfs_prepare` | `magic="PREP"`, `txn=slot+1`, `key(OpKey)`, `offset`, `length(1..452)`, `payload_crc`, `payload[452]`, 末尾 4B `crc` |
| `2 + 2*slot` | `struct recfs_commit` | `magic="COMM"`, 镜像 `txn/key/offset/length`, **`prepare_crc`（绑定对应 Prepare 末尾 `crc`）**, 末尾 4B `crc` |

```mermaid
sequenceDiagram
  autonumber
  participant C as 客户端 (recfsctl)
  participant S as 服务端 (recfsd)
  participant D as 辅助盘 dev1 (NBD + fsync)

  C->>S: APPEND (OpKey, payload)
  S->>D: 写 Prepare 扇区 (1 + 2*slot)
  S->>D: FLUSH #1 (确保 Prepare 真正到达持久介质)
  Note over S: 若在 F04 (after-prepare) 崩溃：Commit 全零，重启忽略未提交尾槽
  S->>D: 写 Commit 扇区 (2 + 2*slot，携带 prepare_crc)
  S->>D: FLUSH #2 (唯一持久化确认边界)
  Note over S: 若在 F05 (after-commit) 崩溃：重启扫描重建索引，同键重试返回原回执
  S->>S: remember() 更新内存索引
  S-->>C: [RECFS_RECEIPT] off / len / txn / crc
```

**为何必须用两道 `FLUSH` 而非只刷一次？**  
现代磁盘/虚拟块设备允许对缓存中的未刷盘写请求重排。若省略 `FLUSH #1` 直接连续写 `Prepare` 和 `Commit`，后端可能先把 `Commit` 落盘而把 `Prepare` 留在易失缓存中；此时断电重启将出现 `Commit` 存在而 `Prepare` 损坏/为空的半提交状态。`FLUSH #1` 保证 `Commit` 出现时对应的 `Prepare` 必然完整持久；`FLUSH #2` 保证服务端发出回执前提交点必然抗断电。

**为何去重命中后还要重读盘面逐字节比对？**  
CRC32 仅有 32 位，不同载荷存在理论碰撞概率。因此 `recfsd.c` 命中同 `OpKey` 后，先用 `length` 和 `payload_crc` 快速拒绝明显不同的载荷，再调用 `blk_raw_io` 读回盘面对应 `Prepare` 扇区并做完整 `memcmp(prepare.payload, message->payload, message->length)`：完全一致返回原回执，任意字节不同返回 `RECFS_CONFLICT (-4)`。

---

## 3. 代码结构与实现指导

### 3.1 涉及核心文件导读

| 文件路径 | 角色与阅读重点 |
| --- | --- |
| `kernel/include/recfsipc.h` · `kernel/recfsipc.c` | 内核同步单槽邮箱：`RECFS_REGISTER` / `RECFS_RECEIVE` / `RECFS_REPLY` / `RECFS_CALL`、`cookie` 防串答，以及 `recfs_ipc_exit()` 异常唤醒返回 `RECFS_REPLY_LOST` |
| `xv6-user/recfs_disk.h` | `recfs_super` / `recfs_prepare` / `recfs_commit` 盘面定义与 `_Static_assert(..., 512)` 静态断言 |
| `xv6-user/recfs_output.h` | 单次 `write()` 原子输出 `[RECFS_RECEIPT]` / `[RECFS_CRASH]` 辅助函数，防止多核打印交错 |
| `xv6-user/recfsd.c` | **实验三核心文件**：`scan_volume()` 启动恢复、`append()` 两阶段提交、`find_key()` 与 `handle()` 幂等去重及冲突检查 |
| `xv6-user/recfsctl.c` | 客户端 CLI：解析 `append`/`get`、`OpKey` 与故障点参数，调用 `recfs_ipc(RECFS_CALL, &msg)` |
| `tools/recovery/imagecheck.py` | 宿主机独立离线验证器（真值预言机），不依赖客体内存状态直接解码并校验 `recfs.img` |

### 3.2 题目分支 `student-exp3` 与完整实现要点

在 `student-exp3` 分支打开 `xv6-user/recfsd.c`，定位到 `find_key()` 中的 `TODO(EXP3)`：
- **精准修复缺口（`TODO(EXP3)`）**：骨架中 `find_key()` 忽略 `key` 参数直接返回 `-1`，导致 `handle()` 永远无法命中历史已提交记录，每次重试都会落入 `append()` 造成重复追加。请遍历内存索引 `receipts[0 .. count-1]`，利用 `same_key(key, &receipts[slot].key)` 比较完整三元组 `(client, session, seq)`，命中返回 `slot`，未命中返回 `-1`。
- **完整核对三项核心协议逻辑**（结合源码与注释逐项走读确认）：
  1. **恢复扫描（`scan_volume`）**：校验卷超块与每个提交扇区。已提交记录的事务号、请求键、逻辑偏移、长度及 `prepare_crc` 必须互相匹配，同时检查载荷 CRC 和两个扇区的记录 CRC。仅把完整记录加入内存索引。遇到全零 `Commit` 后置 `tail = 1`，若其后再次出现非零 `Commit` 属于断链，触发 `readonly = 1`。
  2. **提交顺序（`append`）**：组装 `Prepare` 与 CRC，写 `Prepare` 并等待 `flush(1)` 成功；再写绑定 `prepare.crc` 的 `Commit` 并等待 `flush(2)`，最后才调用 `remember()` 并回复客户端。任一原始卷写入或刷盘失败均立即置 `readonly = 1` 并返回 `RECFS_IO`。
  3. **去重与冲突（`handle`）**：`find_key()` 命中后，对 `RECFS_APPEND` 先比较长度与 `payload_crc`，再重读原 `Prepare` 扇区校验完整性并逐字节 `memcmp` 载荷；一致则复用原事务号与偏移返回原回执，不同则返回 `RECFS_CONFLICT (-4)`。

---

## 4. 四步法实验流程

### 第一步　预测（Predict）

请求键 `k` 由三个非零的 64 位整数构成，分别表示客户端、会话代号与请求序号。重试须保留 `k` 和原有效载荷。每个会话串行推进一笔未确认请求，客户端退出后仍需记住这两个值。自动实验在提交前将它们写入宿主的 `client-request.json` 并刷盘。

画出下面的写入与回复顺序，在每两个动作间插入故障点，先推导结果再运行：

```text
收到 (k, payload)
  → 写 Prepare 扇区 → FLUSH #1 成功
  → 写 Commit 扇区  → FLUSH #2 成功
  → 保存内存回执 → 回复偏移、长度、事务号与 CRC32
```

| 中断点 | 冷启动时可能读到的内容 | 同键重试应发生的事 |
| --- | --- | --- |
| **F04**：`FLUSH #1` 成功、`Commit` 尚未发出 | CRC 可校验的 `Prepare`，`Commit` 扇区全零 | 回收未提交尾槽，再执行一次追加 |
| `Commit` 已发出、`FLUSH #2` 尚未确认 | 完整且匹配的 `Commit` 可能已经持久化，也可能尚无 `Commit` | 有有效提交则取回原回执，无 `Commit` 则执行追加 |
| **F05**：`FLUSH #2` 成功、回复尚未发出 | 完整且匹配的 `Prepare` / `Commit` | 取回原回执，磁盘保留一份逻辑效果 |

Commit 扇区出现非零而校验失败的数据时，服务切换至只读并告警。若末尾记录的 Commit 扇区被全部清零，单凭当前镜像无法将这类损坏与正常未提交尾槽区分。`FLUSH #2` 的成功响应是客户端可依赖的持久确认边界；其结果未知时，客户端应用原键查询或重试。

### 第二步　复现（Reproduce）

先在题目分支 `student-exp3` 运行 F05，观察缺少 `OpKey` 去重查表时同键重试引发的回执偏移漂移与报错：

```bash
python3 tools/recovery/run.py --build --case F05 --cpus 1 --skip-usertests
```

预期报错 `service restart changed the committed receipt`（参考实测记录：[trial-feedback.md](../trial-feedback.md)）。

再在修复后（或对照 `main` 分支）运行完整自动验收与无去重对照组（`--build` 会自动构建 `LAB=1` 版本；F04 与 F05 均使用独立镜像副本，请保持基准 `recfs.img` 为空卷）：

```bash
python3 tools/recovery/run.py --build --case F04 --cpus 1 --output recovery-runs/exp3
python3 tools/recovery/run.py --build --case F05 --cpus 1 --cold-boot --output recovery-runs/exp3
python3 tools/recovery/run.py --build --case F05 --cpus 1 --without-dedup --output recovery-runs/exp3-control
```

F04 先离线检查已准备、尚未提交的尾槽，随后在冷启动后使用原键重试。F05 先等待 `recfsd` 进程重启并核对回执，再冷启动整个客体后复查。最后一条命令以 `RECFS_DEDUP=0` 重新构建并运行对照：对照镜像会包含同一键的两条有效记录，第二条记录的偏移延后了第一条的长度。

#### 手工交互观察与离线预言机核对

手工观察时，先准备一个单独的空卷镜像，并使用相同参数构建内核与 FAT32 镜像：

```bash
python3 tools/recovery/imagecheck.py --init recfs-exp3.img
make -j build fs platform=qemu CPUS=1 RAM_MB=16 LAB=1 RECFS_IMAGE=recfs-exp3.img
make run platform=qemu CPUS=1 RAM_MB=16 LAB=1 RECFS_IMAGE=recfs-exp3.img
```

看到 `[RECFS_READY]` 后，在 xv6 Shell 中逐条执行（故障注入参数应在本次追加尚未发生时使用，看到服务重启后的 `[RECFS_READY]` 再重试）：

```text
recfsctl append 7 1 1 root-record after-commit
recfsctl append 7 1 1 root-record
recfsctl get 7 1 1
recfsctl append 7 1 1 changed-record
```

依次记下 `[RECFS_CRASH] after-commit`、两次 `[RECFS_RECEIPT]` 和 `[RECFS_ERROR] status=-4`：前三条事件的 `off`、`len`、`txn`、`crc` 应完全相等。换用新镜像，把 `after-commit` 换成 `after-prepare` 即可手工复现 F04。在 `LAB=1` 下，`[RECFS_FLUSH]` 标明完成的阶段和客体计时器 tick 差；细粒度落盘耗时应以宿主机 NBD 事件流中的 `HOST_NBD_FLUSH` 为准。

关闭 QEMU（`Ctrl-A` 后按 `X`）后，独立核对镜像上的记录：

```bash
python3 tools/recovery/imagecheck.py recfs-exp3.img \
  --expect-count 1 --expect-key 7:1:1 --expect-payload root-record
```

严格模式遇到相同键的两条生效记录会返回失败。对照组须显式使用 `--allow-duplicate-keys --expect-count 2` 并检查 `duplicate_keys`、两份载荷和两个偏移。复现实验后，重新运行带 `--build` 的常规 F05 可恢复默认的去重构建。

### 第三步　修复与对照组汇总（Fix & Ctrl-3）

在 `xv6-user/recfsd.c` 完成 `TODO(EXP3)` 修复后，确认 F04、F05 与离线解析器回归测试全部通过，并导出 Ctrl-3 受控对照表与 SVG 图：

```bash
# 1. 运行离线镜像预言机 5 项单元测试（构造镜像测试未提交尾槽、重复键、断链与撕裂 Commit）
python3 -m unittest discover -s tools/recovery -p test_imagecheck.py -v

# 2. 导出 Ctrl-3 持久回执 vs 关闭去重对照 CSV / SVG（需先完成上面两次 F05 采集）
python3 tools/recovery/bench_plot.py --group Ctrl-3 \
  --evidence recovery-runs --output recovery-runs/ctrl3-report
```

> **常见排错提示**：
> - 若手测时复用非空 `recfs.img`，重启后 `count` 不为 0 可能导致预期偏移变化；每次手工复现前务必使用 `imagecheck.py --init` 新建空镜像。
> - 运行过 `--without-dedup` 后 `Makefile` 会缓存 `RECFS_DEDUP=0` 的构建产物，后续恢复常规实验务必加 `--build` 或手动以 `RECFS_DEDUP=1` 重编。

### 第四步　迁移（Transfer）

将追加请求替换为**扣减余额**或**提交订单**等业务事务，回答以下架构设计问题：
1. 应当在哪个持久事务中同时存放业务状态变更与结果回执？回复丢失时用哪个键查回原结果？
2. 若打算在有限容量日志上做循环复用（GC 回收旧回执），需要满足什么前提才能安全回收某条 `OpKey` 回执？
3. 如果一个长时间失联的旧客户端在回执已被回收后才重发原请求，系统应如何借助会话代号/过期水位线避免产生第二次业务扣款？

---

## 5. 评分细则与提交清单

验收提交应包含：修改后的 `xv6-user/recfsd.c`、F04/F05 及 Ctrl-3 对照运行清单（`run.json`）、事件日志与 `imagecheck.py` 校验报告，另附一张自制的 F04/F05 时序图与迁移分析。

| 评分项 | 分值 | 验收条件 |
| --- | :---: | --- |
| **F04 提交前崩溃恢复** | 30 | NBD 实测 1 次 `FLUSH`，离线确认 1 个合法未提交 `Prepare`、0 条已提交记录，冷启动重试后同键一次生效 |
| **F05 提交后回复丢失与冷启动** | 30 | NBD 实测 2 次 `FLUSH`，服务重启与客体冷启动后两次取得完全一致的原回执，独立镜像解析确认仅 1 条 |
| **冲突拒绝与 Ctrl-3 无去重对照** | 20 | 同键异载荷返回 `status=-4`；关闭去重时同一键出现两次且严格解析器识别并拒绝重复 |
| **时序分析与迁移设计** | 20 | 时序图与实测事件一致，清晰解释提交未确认窗口、CRC32 碰撞逐字节校验、只读降级边界及循环日志回收方案 |

---

## 6. 与现有实验相比的完善性与创新点

- **打通块层恢复到应用层精确一次的端到端教学闭环**：多数操作系统存储实验止步于块缓存或内核日志写通，本实验以“为什么底层块驱动能重放，上层依然会重复追加”为抓手，把真实分布式/存储系统中的 RIFL 持久回执机制浓缩进约 290 行精简 C 代码，让学生在单机教学内核中亲手落地工业级幂等提交协议。
- **双通道硬核验（宿主机真实 `fsync` 追踪 + 独立 Python 离线预言机）**：验收不仅检查客体串口打印，还直接通过 NBD 统计真实后端 `HOST_NBD_FLUSH` 次数（F04 严格为 1 次、F05 严格为 2 次），并由不信任客体内存状态的 `imagecheck.py` 独立按字节解析镜像与逻辑流 SHA-256，彻底杜绝“假落盘”或“内存糊弄过测”。
- **可切换的无去重反例对照组（Ctrl-3）**：通过 `RECFS_DEDUP=0` 保留完全相同的两阶段刷盘协议、仅关闭查重逻辑，在同镜像同种子下制造出肉眼可见的双记录污染，让学生深刻体会持久回执的不可替代性。
