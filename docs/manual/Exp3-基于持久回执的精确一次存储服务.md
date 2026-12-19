# 实验三　基于持久回执的精确一次存储服务

**实验性质：** 设计、综合<br>
**建议学时：** 6～8 学时<br>
**任务数：** 　3 个<br>
**实验难度：** ★★★★★

## 一、　实验目的

- 用一次回复丢失的追加操作，区分块请求重放和应用请求重试。
- 实现请求去重、两阶段刷盘和启动扫描，恢复已提交的连续日志。
- 比较服务重启和整机冷启动，用独立的镜像检查程序验证记录数与回执。

## 二、　预备知识

#### 追加成功，为什么还会多出一条记录

设空卷收到一笔追加请求，载荷为 `recblk-42`，共 9 字节。服务将它写在偏移 0 处，刚把提交记录刷到盘上便退出。客户端只知道没有收到回复。如果重试时直接在尾部追加，同样的 9 字节就会再次出现在偏移 9 处。

```mermaid
flowchart LR
 A["写 Prepare"] -->|提交| B["首次刷盘"]
 B -->|F04 位置| C["写 Commit"]
 C -->|提交| D["再次刷盘"]
 D -->|F05 位置| E["登记回执"]
 E -->|回复| F["客户端"]
```

**图 3-1　一次追加的持久化顺序与两个故障位置**

#### 用请求键识别一次逻辑操作

- **请求键。** `OpKey = (client, session, seq)`，三个分量均为非零 64 位数。新操作用新序号，重试沿用原键和原载荷。自动测试在发出请求前把二者保存到 `client-request.json` 并刷盘。
- **持久回执。** 服务根据盘上提交记录还原 offset、length、txn 和 payload_crc。键与载荷都相同时返回原值，同键异文则拒绝。每个会话串行处理一笔待确认操作。

#### 保证成立的条件

本实验依赖设备兑现刷盘语义、服务串行处理请求、客户端保留原键与载荷。先确认一次提交只产生一条记录，再讨论服务不可用期间客户端能否及时得到回复。这两个问题需要分别验证。

#### 课前推演

在图 3-1 的两次刷盘后各画一条竖线。F04 停在写 Commit 前，F05 停在登记回执前。假设两次故障分别发生在空卷上，预测客户端能收到什么，服务重启时发现几条已提交记录，重试后的事务号和偏移各是多少。

<!-- page -->

## 三、　实验内容

### 3.1　实验准备与初次运行

1. 在 Linux 或 WSL2 的仓库根目录打开终端。首次练习时，从本实验的学生分支建立独立工作目录。已有该目录的同学直接进入，保留自己的修改。

```bash
git worktree add -b lab3-work ../work-exp3 origin/student-exp3
cd ../work-exp3
git grep -n -F 'TODO(EXP3-L' -- xv6-user/recfsd.c
python3 tools/labs/check.py 3 --level 1
```

2. 学生版有占位代码，初测应显示 FAIL。打开 `tools/labs/exp3.c` 的 `basic()`，核对下面的失败断言。修改代码后行号可能变化。若直接通过，先用 `git branch --show-current` 核对分支。缺少 cc 时可在自测命令末尾加 `--cc gcc`。
```text
tools/labs/exp3.c:82 [basic] find_key(&m.key) == 0
```

3. 自测在宿主机编译实际函数，`--level 2` 会连测前两级。完成三级后再启动 QEMU。课程环境建议使用 Ubuntu 24.04，运行 `bash scripts/check-env.sh --with-tests` 检查交叉编译器、镜像工具和模拟器，缺项参照 `scripts/setup-env.sh` 安装。

### 3.2　分级实现与自测

#### 3.2.1　基础任务　查找原请求并复用回执

打开 `xv6-user/recfsd.c`，定位两处 L1 标记。`receipts` 只存摘要，完整数据在盘上。`tools/labs/exp3.c` 的 `basic()` 预先放入一条记录，故本级可以在实现新写入前独立验证。

1. 在 `find_key` 中只查下标小于 count 的记录。用 `same_key` 比较三个完整分量，命中返回槽号，未命中返回 -1。将 seq 加上 2 的 32 次方，观察若只比较低位会发生什么。
2. 在 `handle` 中保留未命中与关闭去重的原有分支。命中 GET 时用 `fill_receipt` 返回原回执。命中 APPEND 时先比长度与载荷 CRC，再从 `prepare_sector(slot)` 读回原扇区。
3. 用 `valid_prepare` 检查原记录，并与索引中的键、偏移和 prepare_crc 核对。若读盘或校验失败，置 readonly 并返回 `RECFS_IO`。若用户送来的内容不同，返回 `RECFS_CONFLICT`，保持卷可写。
4. 逐字节比较有效载荷，完全相同时复用旧回执，禁止重复追加。用下面的 Python 代码 在宿主机复算测试中的 CRC32，重跑一级自测。两次打印均得到 `0xe4f67edd`，请说明去掉 `memcmp` 后哪一条断言会失败。

```python
import zlib
print(hex(zlib.crc32(bytes.fromhex("14 be d6 74 07 3c 60 1c"))))
print(hex(zlib.crc32(bytes.fromhex("4a 07 0c 5e 4a 65 51 5d"))))
```

#### 读错误和内容冲突的区别

在 `basic()` 中找到 `read_error = 1`，再观察翻转 `cache[1][100]` 的用例。该位置已超出 8 字节载荷，却仍在扇区 CRC 的保护范围内。请为这两个用例和同键异文各记下返回码、readonly 和写盘次数。

<!-- page -->

#### 3.2.2　进阶任务　按顺序写入 Prepare 和 Commit

在 `xv6-user/recfs_disk.h` 中找到三种盘面结构。dev1 的扇区大小为 512 字节。扇区 0 存放超块，记录卷标识、日志起点和容量。从槽号 s 推导 Prepare 所在扇区 `1 + 2*s`，紧随它的扇区存放 Commit。槽号从 0 开始，事务号从 1 开始。

| 扇区 | 内容 | 事务号 | 逻辑偏移 | 关键字段 |
| --- | --- | --- | --- | --- |
| 0 | Super | — | — | UUID、起点、容量 |
| 1 | Prepare 0 | 1 | 0 | 9 字节载荷与摘要 |
| 2 | Commit 0 | 1 | 0 | 绑定扇区 1 的 CRC |
| 3 | Prepare 1 | 2 | 9 | 下一笔新请求 |
| 4 | Commit 1 | 2 | 9 | 绑定扇区 3 的 CRC |

**图 3-2　前两笔追加的扇区位置与逻辑偏移示例**

1. 找到 `append` 中已有的 Prepare 组装代码。payload_crc 覆盖 1 至 452 字节有效数据，扇区 CRC 覆盖前 508 字节。只读或卷满时保留已有的提前返回。以下两行计算的校验值用途各是什么？

```c
prepare.payload_crc = checksum(prepare.payload, prepare.length);
prepare.crc = record_checksum(&prepare);
```

2. 调用 `blk_raw_io` 写一个 Prepare 扇区，成功后调用 `flush(1, prepare.txn)`。若故障点是 `RECFS_AFTER_PREPARE`，在写 Commit 前调用 `crash_after`，事件名为 `[RECFS_CRASH] after-prepare`，第二个参数传入 Prepare 地址。
3. 清零 Commit 并填写自己的魔数、版本和与 Prepare 一致的事务号、键、偏移与长度。将 prepare_crc 绑定到 Prepare 的整扇区校验值，再计算 Commit 自身的 CRC。写下一扇区并调用 `flush(2, prepare.txn)`。
4. 在 `RECFS_AFTER_COMMIT` 处保留第二个故障钩子，事件名为 `[RECFS_CRASH] after-commit`。通过后才用 `remember` 登记并用 `fill_receipt` 填回新槽的回执。注意登记会使 count 加一。

```bash
python3 tools/labs/check.py 3 --level 2
```

#### 逐步注入 I/O 失败

在 `advanced()` 中追踪 fail_at 取 1 至 4 的路径。任一步失败都应停止后续 I/O，置只读并返回 RECFS_IO。记录 count、end_offset、readonly 与再次追加的结果。区分“内存索引未推进”和“磁盘一定没有写入”。

从测试的 `cut_power` 追到 `crash_after`。下列断言在两个崩溃点均成立。为什么第二次刷盘已经成功，count 却仍然为 0？如果调换 `remember` 和第二个故障钩子，哪个字段会最先暴露问题？

```c
CHECK(!count && !end_offset && p->txn == 1);
```

<!-- page -->

#### 3.2.3　挑战任务　冷启动重建与断链检测

进程退出后，内存回执表消失。为了验证恢复只依赖持久数据，宿主测试将设备写缓存 cache 和稳定介质 stable 分开。写操作只修改 cache，成功刷盘才复制到 stable。阅读 `tools/labs/exp3.c` 中的模拟重启过程。

```c
clear_index();
memcpy(cache, stable, sizeof(cache));
readonly = scan_volume() < 0;
return !readonly;
```

1. 阅读 `scan_volume` 已有的超块检查。魔数、版本、日志起点、非零 UUID、容量和 CRC 任一不合法都要返回 -1。容量上限为 1024 槽。接着在 L3 标记处补写扫描循环。
2. 顺序遍历所有槽，先读 Commit。若整个扇区全零，置 tail 并继续扫描。即使该槽有有效 Prepare，也不要登记。若 tail 置位后又遇到非零 Commit，说明已提交记录不连续，应当拒绝该卷。
3. 对非空且连续的提交读取对应 Prepare。用 `valid_prepare` 核查槽号、累计偏移、长度、键和校验值，用 `valid_commit` 检查两个扇区是否属于同一事务。开启去重时，再用 `find_key` 排除重复键。
4. 每个合法槽仅调用一次 `remember`。读失败或校验错误立即返回 -1，由入口设置只读。遍历结束返回 0。完成自测后运行独立镜像单元测试。

```bash
python3 tools/labs/check.py 3 --level 3
python3 -m unittest discover -s tools/recovery -p test_imagecheck.py -v
```

| 槽 0 | 槽 1 | 槽 2 | 扫描结论 |
| --- | --- | --- | --- |
| 已提交 | 仅 Prepare | 全空 | 恢复一条，复用槽 1 |
| 已提交 | 全空 | 已提交 | 提交断链，转只读 |
| 已提交 | 绑定错误 | 全空 | 校验失败，转只读 |
| 已提交 | 同键提交 | 全空 | 开启去重时转只读 |

**图 3-3　四组独立盘面及其扫描结果**

#### 首个空槽之后还要看什么

模拟实验建立两条记录后，测试会清零扇区 2 并重新启动。请在纸上圈出会被读取的 Commit 扇区。若代码在首个全零扇区直接返回，下面第二行断言会失败。

```c
memset(stable[2], 0, 512);
CHECK(!reboot() && !count);
```

#### 设计一个能通过单扇区校验的错误

在测试副本中修改第二条 Commit 的 offset，重新计算本扇区 CRC，保留原 Prepare。重启应在第二槽拒绝。若能启动，检查是否遗漏跨扇区绑定。若将最后一个 Commit 全部清零，仅靠当前镜像能否区分介质损坏和正常的未提交尾槽？

<!-- page -->

### 3.3　系统验收与结果分析

#### 在空卷上制造一次回复丢失

1. 在宿主机运行下列命令，用临时目录里的独立实验卷保护基准卷。记录新镜像的路径，初始化只做一次。

```bash
img=$(mktemp -d)/recfs-exp3.img
echo "$img"
python3 tools/recovery/imagecheck.py --init "$img"
make -j build fs platform=qemu CPUS=1 RAM_MB=16 LAB=1 RECFS_IMAGE="$img"
make run platform=qemu CPUS=1 RAM_MB=16 LAB=1 RECFS_IMAGE="$img"
```

2. 在 xv6 中等到 `[RECFS_READY] count=0 readonly=0`，输入第一条命令。看到 after-commit 和服务重新就绪后再顺次输入其余三条。若初始 count 非零，先核对镜像名。

```text
recfsctl append 7 1 1 recblk-42 after-commit
recfsctl append 7 1 1 recblk-42
recfsctl get 7 1 1
recfsctl append 7 1 1 changed-record
```

3. 对照 [归档样例 92a25fb6280d](https://github.com/tjh25863/xv6-k210-recblk/tree/6d1a05fd34152589c3b8530b4f880e5214559034/docs/evidence/acceptance/92a25fb6280d/F05) 中 F05 的关键行。崩溃事件里的字段用于定位故障，首次调用没有收到成功回执。重试和查询的四个字段应相同，最后一次用相同的键更换载荷应返回冲突。

```text
[RECFS_CRASH] after-commit off=0 len=9 txn=1 crc=acb83481
[RECFS_ERROR] status=-3
[RECFS_READY] count=1 readonly=0
[RECFS_RECEIPT] off=0 len=9 txn=1 crc=acb83481
[RECFS_ERROR] status=-4
```

4. 用 Ctrl+A 再按 x 退出 QEMU。回到原宿主终端，离线检查实际镜像。随后对空的基准卷运行自动测试，比较两次启动间的记录。保留两个用例目录中的 `client-request.json`、`events.jsonl` 和串口日志。

```bash
python3 tools/recovery/imagecheck.py "$img" --expect-count 1 \
  --expect-key 7:1:1 --expect-payload recblk-42
python3 tools/recovery/run.py --build --case F04 --case F05 \
  --cpus 1 --cold-boot --output recovery-runs/ctrl3
```

5. 按 run_id 打开 `run.json`。查看故障前 dev1 的成功 `HOST_NBD_FLUSH` 次数，F04 为 1，F05 为 2。比较 `HOST_IMAGECHECK` 报告，F04 重试前应为零条并有孤立 Prepare，F05 应已有一条，两者重试后均只有一条。

#### 排查重试偏移异常

若空卷测试返回偏移 9，先检查两次请求的 client、session、seq 是否完全相同，再检查是否误用了关闭去重的构建。若 count 为 0 且 readonly 为 1，查看首次校验失败的槽号，保留出错镜像用于复查。

<!-- page -->

### 3.4　对照实验　关闭去重后会发生什么

沿用上一节的 F05 数据，保持同一初始镜像、CPU 数和种子，关闭去重后再执行一次。对照组仍然写两份扇区并执行两次刷盘。若只跑过交互命令，应先补做上一节的自动测试。

```bash
make build platform=qemu CPUS=1 LAB=1 RECFS_DEDUP=0
python3 tools/recovery/run.py --case F05 --cpus 1 \
  --without-dedup --output recovery-runs/ctrl3
python3 tools/recovery/bench_plot.py --group Ctrl-3 \
  --evidence recovery-runs/ctrl3 --output recovery-runs/ctrl3-report
```

| 组别 | 冷启动重试偏移 | 事务号 | 记录数 | 重复键数 |
| --- | --- | --- | --- | --- |
| persistent | 0 | 1 | 1 | 0 |
| disabled | 9 | 2 | 2 | 1 |

**图 3-4　空卷追加 9 字节后丢失回复的预期对照**

1. 打开 `Ctrl-3.csv`，检查 coverage.json 的 matched_control 为 true，用 committed_records、duplicate_key_count 和 recovered_original_receipt 复核图 3-4。对照原始镜像检查记录，说明为什么只比较载荷 CRC 不能判断是否发生重复追加。
2. 分开记录 cold_retry_ms 与 commit_backend_flush_ms。前者测量冷启动后重试的耗时，后者统计原追加操作的后端刷盘耗时。若两组记录数均为 2，先检查初始卷与编译选项。恢复正常实验时重新执行上一节带 `--build` 的自动命令。

## 四、　思考与练习

1. Commit 已发出，第二次 FLUSH 尚未确认便掉电。分别讨论恢复时看到完整配对、全零 Commit、非零但校验失败三种情况，给出客户端下一步可执行的操作。
2. 把追加改成扣减余额。画出余额变更、请求键和回执所在的持久事务边界。客户端在回复丢失后从何处取回原键？若只在内存保存请求键，客户端自身重启会带来什么风险？
3. 日志只有有限个槽。若要回收旧回执，如何证明客户端不会再重试该键？设计一个会话代号和过期水位的检查方法，说明长期离线的客户端重新上线时怎样避免二次扣款。

## 五、　实验报告与评分

提交 `xv6-user/recfsd.c` 的修改及三级自测记录，附F04、F05 的时序图、运行清单、事件日志及离线镜像校验报告。对照部分附 Ctrl-3 的 CSV、SVG 和分析，标明运行条件、预测与实测不符之处。

- **分级实现 60 分。** 基础、进阶、挑战各 20 分，每级自测 12 分，分析或新增反例 8 分。
- **系统验收 24 分。** 逐项给出运行结果、原始证据及其位置。
- **对照与迁移 16 分。** 解读组间差异，说明限制并完成迁移设计。

文档许可　[CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/)
