# 实验三　基于持久回执的精确一次存储服务

文档采用 [CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/)。

## 实验目标

在 QEMU 客体中从用户态追加一段数据，分别制造提交前崩溃和提交后回复丢失。使用相同请求键重试，再独立读取原始镜像，解释服务端的追加次数、客户端观察到的回执，以及两次刷盘各自保证的顺序。

建议先完成实验二。需要在 Linux 或 WSL 中准备 RISC-V 交叉工具链、QEMU、Python 3、GNU Make、dosfstools 和 mtools。RecFS 卷位于第二块 VirtIO 磁盘，首盘的 FAT32 提供 Shell 和 recfsctl。

## 第一步　预测

请求键 k 由三个非零的 64 位整数构成，分别表示客户端、会话代号与请求序号。重试须保留 k 和原有效载荷。每个会话串行推进一笔未确认请求，客户端退出后仍需记住这两个值。自动实验在提交前将它们写入宿主的 client-request.json 并刷盘。

画出下面的写入与回复顺序，在每两个动作间插入故障点，先推导结果再运行。

~~~text
收到 (k, payload)
  → 写 Prepare 扇区 → FLUSH #1 成功
  → 写 Commit 扇区  → FLUSH #2 成功
  → 保存内存回执 → 回复偏移、长度、事务号与 CRC32
~~~

| 中断点 | 冷启动时可能读到的内容 | 同键重试应发生的事 |
| --- | --- | --- |
| F04，FLUSH #1 成功、Commit 尚未发出 | CRC 可校验的 Prepare，Commit 扇区全零 | 回收未提交尾槽，再执行一次追加 |
| Commit 已发出、FLUSH #2 尚未确认 | 完整且匹配的 Commit 可能已经持久化，也可能尚无 Commit | 有有效提交则取回原回执，无 Commit 则执行追加 |
| F05，FLUSH #2 成功、回复尚未发出 | 完整且匹配的 Prepare/Commit | 取回原回执，磁盘保留一份逻辑效果 |

Commit 扇区出现非零而校验失败的数据时，服务切换至只读并告警。若末尾记录的 Commit 扇区被全部清零，单凭当前镜像无法将这类损坏与正常未提交尾槽区分。FLUSH #2 的成功响应是客户端可依赖的持久确认边界。其结果未知时，客户端应用原键查询或重试。

## 第二步　复现

在工程根目录运行自动验收。参数 --build 构建含故障注入的 LAB=1 版本。F04 和 F05 使用每次运行私有的镜像副本。请保持用于实验的基准 RecFS 镜像为空卷。

~~~bash
python3 tools/recovery/run.py --build --case F04 --cpus 1 --output recovery-runs/exp3
python3 tools/recovery/run.py --build --case F05 --cpus 1 --cold-boot --output recovery-runs/exp3
python3 tools/recovery/run.py --build --case F05 --cpus 1 --without-dedup --output recovery-runs/exp3-control
~~~

F04 先离线检查已准备、尚未提交的尾槽，随后在冷启动后使用原键重试。F05 先等待 recfsd 进程重启并核对回执，再冷启动整个客体后复查。最后一条命令以 RECFS_DEDUP=0 重新构建并运行对照。对照镜像会包含同一键的两条有效记录，第二条记录的偏移延后了第一条的长度。

手工观察时，先准备一个单独的空卷镜像，并使用相同参数构建内核与 FAT32 镜像。

~~~bash
python3 tools/recovery/imagecheck.py --init recfs-exp3.img
make -j build fs platform=qemu CPUS=1 RAM_MB=16 LAB=1 RECFS_IMAGE=recfs-exp3.img
make run platform=qemu CPUS=1 RAM_MB=16 LAB=1 RECFS_IMAGE=recfs-exp3.img
~~~

看到 [RECFS_READY] 后，在 xv6 Shell 中逐条执行。故障注入命令应在本次追加尚未发生时使用。看到服务重启后的 [RECFS_READY] 再重试。

~~~text
recfsctl append 7 1 1 root-record after-commit
recfsctl append 7 1 1 root-record
recfsctl get 7 1 1
recfsctl append 7 1 1 changed-record
~~~

依次记下 [RECFS_CRASH] after-commit、两次 [RECFS_RECEIPT] 和 [RECFS_ERROR] status=-4。前三条事件的 off、len、txn、crc 应相等。换用新镜像，把 after-commit 换成 after-prepare 即可复现 F04。在 LAB=1 下，[RECFS_FLUSH] 标明完成的阶段和客体计时器 tick 差。客体 tick 的分辨率有限，细粒度对照应使用宿主 NBD 的计时记录。

关闭 QEMU 后，独立核对镜像上的记录。判断依据包括已提交记录的数量、请求键、有效载荷与整个逻辑追加流的 SHA-256。

~~~bash
python3 tools/recovery/imagecheck.py recfs-exp3.img \
  --expect-count 1 --expect-key 7:1:1 --expect-payload root-record
~~~

严格模式遇到相同键的两条生效记录会返回失败。对照组须显式使用 --allow-duplicate-keys --expect-count 2 并检查 duplicate_keys、两份负载和两个偏移。复现实验后，重新运行带 --build 的常规 F05 可恢复默认的去重构建。

## 第三步　修复

在题目版的 xv6-user/recfsd.c 中完成以下三个部分。xv6-user/recfs_disk.h 中的结构和常量定义了磁盘格式。

1. **恢复扫描。** 校验卷头和每个提交扇区。已提交记录的事务号、请求键、逻辑偏移、长度及 Prepare CRC 必须互相匹配，同时检查数据 CRC 和两个扇区的记录 CRC。只把完整记录加入内存索引。遇到零 Commit 后，后续出现非零 Commit 属于断链并触发只读。
2. **提交顺序。** 计算 Prepare CRC，写 Prepare 并等待 FLUSH #1 成功。写入单独的 Commit 扇区并等待 FLUSH #2，再将回执加入内存索引并回复客户端。在任一原始卷写入或刷盘失败时冻结新追加。
3. **去重与冲突。** 已存在相同键时，先比较长度与 CRC32，再读取原 Prepare 比较 payload 字节，避免 CRC 碰撞导致误判。相同有效载荷复用原事务号和偏移。不同有效载荷返回 RECFS_CONFLICT，状态码为 -4。

每条记录使用两个 512 字节扇区，整型字段按小端序写入。Prepare 与 Commit 的末 4 字节均为前 508 字节的 CRC32。有效载荷长度为 1–452 字节。格式化时设置日志槽数，日志写满后追加返回 RECFS_FULL。宿主解析器用 Python 独立解码固定偏移并计算校验。

验收提交应包含两条自动用例及对照实验的结果、事件日志与镜像校验报告，另附一张自制的 F04、F05 时序图。评分建议如下。

| 得分 | 验收条件 |
| --- | --- |
| 30 | F04 离线确认有合法 Prepare、无已提交记录，恢复后同键一次生效 |
| 30 | F05 进程重启和冷启动后两次取得原回执，独立镜像解析确认只有一条 |
| 20 | 同键不同 payload 被拒，去重关闭时同一键出现两次，严格解析器识别重复 |
| 20 | 时序图与数据一致，解释提交未确认窗口、CRC 冲突和只读边界 |

## 第四步　迁移

将追加请求替换为扣减余额或提交订单。说明在哪个持久事务中存放业务变化和回执，回复丢失时用哪个键查回原结果。若打算用有限容量日志循环复用，还需设计请求键回收条件。回答旧客户端在回执被回收后重试时如何避免产生第二次业务效果。

独立运行 python3 -m unittest discover -s tools/recovery -p test_imagecheck.py -v 可检查宿主解析器对合法尾槽、重复键、断链和损坏 Commit 的判定。该测试使用构造镜像，F04、F05 正式验收需要实际启动 QEMU。
