# 实验三　基于持久回执的精确一次存储服务

- **实验性质**：设计、综合
- **建议学时**：6～8 学时
- **任务数**：3 项（基础 / 进阶 / 挑战）
- **实验难度**：★★★★★

## 一、实验目的

- 通过一次提交后回复丢失的追加操作，厘清块层请求重放与应用层请求重试的语义差异。
- 实现基于 `OpKey` 的幂等去重、两阶段持久化刷盘与冷启动恢复扫描，保证日志精确一次生效。
- 对比服务端进程重启与整机冷启动两种场景，并借助独立离线镜像解析器校验生效记录与原回执。

## 二、预备知识

#### 追加已经落盘，为什么还会多出一条记录

假设空日志卷收到一笔追加请求，载荷为 9 字节 `recblk-42`。服务端将其写入偏移 `0` 并完成提交刷盘，但在向客户端发送回执之前崩溃退出。客户端只观察到回复丢失；若重试时服务端无法识别这是同一逻辑请求而直接追加到尾部，相同的 9 字节就会再次被写入偏移 `9`，造成重复提交。

![一次追加的两阶段持久化流程与两处崩溃边界](figures/3-flow.svg)

**图 3-1　一次追加的两阶段持久化流程与两处崩溃边界**

#### 用请求键与持久回执实现精确一次语义

- **请求键（`OpKey`）**：由 `(client, session, seq)` 三个非零 64 位整数组成。新逻辑操作递增 `seq`，失败重试沿用原 `OpKey` 与原载荷；自动化测试会在首次发起前把二者持久化写入 `client-request.json`。
- **持久回执**：服务端依据盘面已提交记录还原 `(offset, length, txn, payload_crc)`。收到重复键时，若载荷完全一致则返回原回执，若同键异文则拒绝并返回冲突错误。
- **语义边界**：本实验区分安全性（已提交逻辑操作至多生效一次）与活性（服务恢复后客户端能取回结果），在底层设备遵守 `FLUSH` 语义、服务端串行处理且客户端保留原请求键的前提下，通过两阶段落盘与离线盘面校验保障安全性。

#### 课前推演

在图 3-1 的两次刷盘后分别标出崩溃点：F04 停在写入 `Commit` 之前，F05 停在第二次刷盘后、登记回执与回复之前。设初始为空卷，分别推演客户端收到的错误码、服务重启扫描恢复的记录数，以及客户端用原 `OpKey` 重试后返回的事务号与偏移。

## 三、实验内容

### 3.1 实验准备与初次运行

仅有 `main` 分支时，先按[题目目录](../../labs/README.md)创建实验三工作区，再从下方的 `cd ../work-exp3` 开始执行。

1. 在 Linux 或 WSL2 仓库根目录中，从实验三题目分支检出独立工作目录（已有工作目录时直接进入继续编辑）：

```bash
git worktree add -b lab3-work ../work-exp3 origin/student-exp3
cd ../work-exp3
git grep -n -F 'TODO(EXP3-L' -- xv6-user/recfsd.c
python3 tools/labs/check.py 3 --level 1
```

2. 初次运行会在 `find_key` 处失败，对照 `tools/labs/exp3.c` 中 `basic()` 的断言定位缺口。

![一级自测，未找到已提交的请求](figures/3-initial.png)

**图 3-2　一级自测初始失败输出**

3. 宿主自测默认使用系统 C 编译器（可用 `--cc gcc` 指定），`--level N` 累计验证第 1 至第 N 级。三级通过后，用 `bash scripts/check-env.sh --with-tests` 检查 QEMU 环境。

### 3.2 分级实现与自测

#### 3.2.1 基础任务：查找原请求并复用回执

打开 `xv6-user/recfsd.c`，定位两处 L1 任务标记。内存表 `receipts` 仅缓存回执摘要，原始数据存放在磁盘 `Prepare` 扇区中；`tools/labs/exp3.c` 的 `basic()` 预先注入了一条已提交记录，使本级可在实现新写入之前独立测试：

1. 在 `find_key` 中仅扫描下标 `< count` 的已提交槽位，通过 `same_key` 完整比较三个 64 位分量；命中返回槽号，未命中返回 `-1`（将 `seq` 加上 $2^{32}$ 可验证 64 位截断漏洞）。
2. 在 `handle` 中保留未命中分支及关闭去重（`RECBLK_RECFS_NO_DEDUP`）对照组路径。命中 `GET` 时用 `fill_receipt` 填回原回执；命中 `APPEND` 时先校验长度与 `payload_crc`，再从 `prepare_sector(slot)` 读回原 `Prepare` 扇区。
3. 调用 `valid_prepare` 校验读回扇区，并与内存索引中的键、偏移及 `prepare_crc` 核对一致；若读盘失败或扇区校验不通过，将卷置为只读并返回 `RECFS_IO`。若长度、CRC 或载荷内容不同，返回 `RECFS_CONFLICT` 且保持卷可写。
4. 通过逐字节 `memcmp` 确认有效载荷完全一致后复用原回执，不执行二次追加。可用下方 Python 代码在宿主机复算测试集中的两组 8 字节载荷（二者 IEEE CRC32 同为 `0xe4f67edd`），重跑一级自测并说明省略 `memcmp` 会导致哪条断言失败：

```python
import zlib
print(hex(zlib.crc32(bytes.fromhex("14 be d6 74 07 3c 60 1c"))))
print(hex(zlib.crc32(bytes.fromhex("4a 07 0c 5e 4a 65 51 5d"))))
```

#### 边界区分：介质读错与客户端内容冲突

在 `basic()` 中对照 `read_error = 1`、翻转 `cache[1][100]`（位于载荷之外但在 508 字节扇区 CRC 保护范围内）以及同键异文三个用例，分别记录返回码、`readonly` 标志与写盘次数，说明为何前两者须降级只读而后者只拒绝当前请求。

#### 3.2.2 进阶任务：按顺序写入 Prepare 与 Commit

三种 512 字节盘面结构定义在 `xv6-user/recfs_disk.h`。辅助盘 `dev1` 的 0 号扇区为卷超块，记录卷 UUID、日志起始扇区和容量；槽号 `s`（从 0 开始，对应事务号 `s + 1`）的 `Prepare` 位于扇区 `1 + 2 * s`，`Commit` 位于紧邻扇区 `2 + 2 * s`。

| 扇区 | 结构类型 | 事务号 | 逻辑偏移 | 关键字段 |
| :---: | --- | :---: | :---: | --- |
| 0 | Super | — | — | UUID、日志起点、容量 |
| 1 | Prepare 0 | 1 | 0 | 9 字节载荷、`payload_crc` 与扇区 CRC |
| 2 | Commit 0 | 1 | 0 | `prepare_crc`（绑定扇区 1 校验值） |
| 3 | Prepare 1 | 2 | 9 | 下一笔新请求载荷与校验值 |
| 4 | Commit 1 | 2 | 9 | `prepare_crc`（绑定扇区 3 校验值） |

**表 3-1　前两笔追加的扇区布局与逻辑偏移示例**

1. 在 `append` 中保留已有的只读/卷满检查及 `Prepare` 组装代码，区分下面两行校验值各自的保护范围（有效载荷 1..452 B 与整扇区前 508 B）：

```c
prepare.payload_crc = checksum(prepare.payload, prepare.length);
prepare.crc = record_checksum(&prepare);
```

2. 调用 `blk_raw_io` 写出 `Prepare` 扇区并执行 `flush(1, prepare.txn)`。若当前注入故障点为 `RECFS_AFTER_PREPARE`，在写 `Commit` 前调用 `crash_after("[RECFS_CRASH] after-prepare", &prepare)`。
3. 清零 `commit` 结构体，填入 Commit 魔数、版本号及与 `Prepare` 一致的事务号、请求键、偏移和长度，将 `prepare_crc` 绑定到 `prepare.crc` 后计算整扇区 CRC，写入下一扇区并执行 `flush(2, prepare.txn)`。
4. 在 `RECFS_AFTER_COMMIT` 处调用 `crash_after("[RECFS_CRASH] after-commit", &prepare)`；确认无故障后才调用 `remember` 更新内存索引（使 `count` 加 1）并通过 `fill_receipt` 填回新槽回执。运行二级自测：

```bash
python3 tools/labs/check.py 3 --level 2
```

#### 故障路径分析：I/O 失败与崩溃顺序

追踪 `advanced()` 中 `fail_at` 取 1 至 4 四处 I/O 失败（两次写盘与两次刷盘）：任一步失败均应立即中止后续操作、置卷只读并返回 `RECFS_IO`。分别记录 `count`、`end_offset` 与 `readonly`，并区分“内存索引未推进”与“磁盘未发生写入”。

对照 `cut_power` 与 `crash_after` 中的断言，说明第二次刷盘已成功时为何 `count` 仍为 `0`，以及调换 `remember` 与第二个崩溃钩子会最先触发哪项校验失败：

```c
CHECK(!count && !end_offset && p->txn == 1);
```

#### 3.2.3 挑战任务：冷启动重建与断链检测

服务端退出后内存索引全部丢失。为检验恢复仅依赖已持久化数据，宿主测试将易失写缓存 `cache` 与持久介质 `stable` 分离——普通写仅修改 `cache`，成功刷盘才同步到 `stable`：

```c
clear_index();
memcpy(cache, stable, sizeof(cache));
readonly = scan_volume() < 0;
return !readonly;
```

1. 阅读 `scan_volume` 中已有的超块校验逻辑（校验魔数、版本、日志起点、非零 UUID、容量上限 1024 与 CRC），随后在 L3 标记处补全日志扫描循环。
2. 顺序遍历全部日志槽，先读 `Commit` 扇区。若整扇区全零，置位 `tail` 并继续向后扫描（即使该槽存在合法 `Prepare` 也不登记）；若 `tail` 置位后再次遇到非零 `Commit`，说明提交日志出现断链，直接返回 `-1` 拒绝该卷。
3. 对连续的非空 `Commit` 读取对应 `Prepare` 扇区，依次通过 `valid_prepare` 与 `valid_commit` 核验槽号、连续偏移、长度、请求键、双扇区 CRC 以及 `prepare_crc` 绑定关系；去重开启时再调用 `find_key` 排除重复键。
4. 每个合法槽仅调用一次 `remember`，遇读错或校验失败立即返回 `-1` 交由入口切入只读，扫描正常结束返回 `0`。完成后运行三级自测与独立镜像单测：

```bash
python3 tools/labs/check.py 3 --level 3
python3 -m unittest discover -s tools/recovery -p test_imagecheck.py -v
```

| 槽 0 | 槽 1 | 槽 2 | 恢复扫描结论 |
| --- | --- | --- | --- |
| 已提交 | 仅 Prepare | 全空 | 恢复 1 条，下次复用槽 1 |
| 已提交 | 全空 | 已提交 | 提交断链，卷转只读 |
| 已提交 | 绑定错误 | 全空 | 校验失败，卷转只读 |
| 已提交 | 同键提交 | 全空 | 去重开启时转只读 |

**表 3-2　四类典型盘面状态的冷启动扫描结果**

#### 断链扫描与跨扇区绑定

测试写入两条记录后清零扇区 2（槽 0 的 `Commit`）并触发模拟重启：

```c
memset(stable[2], 0, 512);
CHECK(!reboot() && !count);
```

追踪扫描循环遇到首个全零 `Commit` 后继续向后检查的访问序列，解释提前 `break` 为何会漏检断链。另外，在测试副本中尝试修改第二条 `Commit` 的 `offset` 并重算其单扇区 CRC（保持原 `Prepare` 不变），验证跨扇区绑定能拦截该篡改；思考若将最后一条有效 `Commit` 整扇区清零，仅凭现有盘面能否区分介质损坏与正常未提交尾槽？

### 3.3 系统验收与结果分析

#### 手工制造提交后回复丢失并离线校验

1. 在宿主机初始化一块独立空实验卷，编译并启动 QEMU（后续离线校验需复用同一镜像路径 `$img`）：

```bash
img=$(mktemp -d)/recfs-exp3.img
echo "$img"
python3 tools/recovery/imagecheck.py --init "$img"
make -j build fs platform=qemu CPUS=1 RAM_MB=16 LAB=1 RECFS_IMAGE="$img"
make run platform=qemu CPUS=1 RAM_MB=16 LAB=1 RECFS_IMAGE="$img"
```

2. 等待 xv6 打印 `[RECFS_READY] count=0 readonly=0` 后执行第一条带崩溃注入的追加命令；待监护进程重启 `recfsd` 并再次打印 `RECFS_READY` 后，依次执行重试、查询与同键异文命令：

```text
recfsctl append 7 1 1 recblk-42 after-commit
recfsctl append 7 1 1 recblk-42
recfsctl get 7 1 1
recfsctl append 7 1 1 changed-record
```

![第二次刷盘后服务退出，客户端收到错误码 -3](figures/3-commit.png)

**图 3-3　第二次刷盘后服务端退出，客户端收到错误码 -3**

确认两次 `FLUSH` 完成后服务退出，且重启扫描输出的 `count` 已推进为 `1`。

![重试和查询返回同一回执，同键更换载荷后报错](figures/3-retry.png)

**图 3-4　同键重试与查询返回一致回执，同键异文返回冲突**

核对两次 `[RECFS_RECEIPT]` 的 `off=0`、`len=9`、`txn=1` 与 `crc` 完全一致，且更换载荷为 `changed-record` 后返回冲突码 `-4`。

3. 按 `Ctrl+A` 后按 `x` 退出 QEMU，在宿主机运行独立镜像校验器核对底层盘面：

```bash
python3 tools/recovery/imagecheck.py "$img" --expect-count 1 \
  --expect-key 7:1:1 --expect-payload recblk-42
```

![imagecheck 输出中的记录数、请求键与回执字段](figures/3-image.png)

**图 3-5　`imagecheck.py` 离线校验关键字段摘录**

确认卷中仅生效 1 条记录、无重复键，且离线解码的偏移、长度、事务号与校验值与图 3-4 中的客户端回执完全吻合。

#### 比较 F04 与 F05 的冷启动重试行为

4. 运行 F04（`after-prepare`）与 F05（`after-commit`）冷启动自动化测试，并从对应目录的 `events.jsonl` 统计故障前设备 1 上成功的 `HOST_NBD_FLUSH` 次数：

```bash
python3 tools/recovery/run.py --build --case F04 --case F05 \
  --cpus 1 --cold-boot --output recovery-runs/ctrl3
```

![F04 冷启动时没有已提交记录，重试执行两次刷盘](figures/3-prepare.png)

**图 3-6　F04 冷启动恢复（0 条已提交），重试后执行完整双刷盘**

F04 在首次刷盘后崩溃，重启前的 `HOST_IMAGECHECK` 显示卷中仅有 1 个未提交尾槽（`count=0`），冷启动重试复用槽 0 从偏移 `0` 完成追加。

![F05 冷启动时已有一条记录，重试直接取得原回执](figures/3-dedup.png)

**图 3-7　F05 冷启动恢复（1 条已提交），重试直接返回原回执**

F05 在第二次刷盘后崩溃，冷启动扫描即恢复 `count=1`，重试与返回回执之间不产生新的刷盘操作（可对照[F05 归档事件](../evidence/acceptance/92a25fb6280d/F05/events.jsonl)核验两条用例重试后均仅生效 1 条记录）。

### 3.4 对照实验：关闭去重后的重复提交现象

复用上一节已生成的 `recovery-runs/ctrl3`（需先完成 3.3 的 F05 自动化运行），在相同初始镜像与参数下仅以 `RECFS_DEDUP=0` 重新编译内核运行对照组，再汇总生成 Ctrl-3 报告：

```bash
make build platform=qemu CPUS=1 LAB=1 RECFS_DEDUP=0
python3 tools/recovery/run.py --case F05 --cpus 1 \
  --without-dedup --output recovery-runs/ctrl3
python3 tools/recovery/bench_plot.py --group Ctrl-3 \
  --evidence recovery-runs/ctrl3 --output recovery-runs/ctrl3-report
```

![关闭去重后，冷启动重试产生了第 2 笔事务](figures/3-duplicate.png)

**图 3-8　关闭去重后，冷启动重试产生第 2 笔重复事务**

对比图 3-7 与图 3-8：关闭去重后冷启动重试再次触发了两次刷盘，将相同载荷写入偏移 `9` 并分配了事务号 `2`。

| 组别 | 冷启动重试返回偏移 | 事务号 | 离线生效记录数 | 重复键数 |
| --- | :---: | :---: | :---: | :---: |
| `persistent`（启用持久回执） | 0 | 1 | 1 | 0 |
| `disabled`（关闭去重对照） | 9 | 2 | 2 | 1 |

**表 3-3　空卷追加 9 字节后丢失回复的冷启动重试对照**

1. 打开 `Ctrl-3.csv` 与 `coverage.json`，核对 `matched_control` 为 `true`，用 `committed_records`、`duplicate_key_count` 与 `recovered_original_receipt` 复核表 3-3，并说明为何仅比对载荷 CRC 不足以判断是否发生重复追加。
2. 分别记录 `cold_retry_ms`（冷启动重试耗时）与 `commit_backend_flush_ms`（首次提交双刷盘后端耗时），分析持久回执的持久化代价与一致性收益。完成后记得重新以默认配置构建恢复去重开关。

## 四、思考与练习

1. 若 `Commit` 扇区已发出但第二次 `FLUSH` 尚未返回即掉电，冷启动恢复扫描可能观察到“完整配对”“全零 `Commit`”“非零但校验失败”三种盘面。分别说明服务端处理策略及客户端下一步应如何操作。
2. 若将追加操作改为账户余额扣减，画出余额变更、请求键与持久回执所在的事务提交边界。客户端回复丢失后从何处取回原 `OpKey`？若客户端仅在内存中保存请求键，客户端自身崩溃重启会引入什么风险？
3. 日志槽位数量有限。若要循环回收旧回执槽，如何证明客户端不会再重放已回收的请求键？请设计基于会话代号与过期水位的检查机制，防止长期离线客户端重新上线后触发二次扣款。

## 五、实验报告与评分

提交 `xv6-user/recfsd.c` 修改、三级宿主自测输出、F04/F05 时序图与崩溃推演、运行清单、融合事件摘录与 `imagecheck.py` 校验报告，以及 Ctrl-3 的 CSV/SVG 图表和实测分析。

- **分级实现（60 分）**：基础、进阶、挑战各 20 分（每级宿主自测 12 分，原理分析或新增负例 8 分）。
- **系统验收（24 分）**：逐项给出运行结果、关键日志摘录及对应运行目录。
- **对照与迁移（16 分）**：解读去重开关差异，分析持久化开销并完成思考题迁移设计。
