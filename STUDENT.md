# 实验3 · 持久回执与崩溃恢复

在 `student-exp3` 的 `xv6-user/recfsd.c` 中依次实现三级任务。搜索 `TODO(EXP3-L`，同一级可能有多处。保留函数签名和已有调用端。先用宿主 C 编译器检查各级，完成三级后再运行 QEMU。

需要 Python 3 和宿主 GCC 或 Clang，可用 `--cc gcc` 指定编译器。`--level N` 会检查第 1 至 N 级。初始失败符合预期，先看输出的函数名、断言和行号。宿主测试用模拟设备调用实际 C 实现。跨核可见性、设备时序与冷启动还需在 Linux 或 WSL2 运行系统验收。

#### L1 基础 · 按完整键复用回执

实现 `find_key` 和 `handle`。只查已提交索引，比较 client、session、seq 全部 64 位，未命中返回 -1。命中 GET 时填回原回执。重复 APPEND 应比长度和 CRC，再读原 Prepare，验证记录与索引的绑定并逐字节核对。载荷不同返回 CONFLICT，盘面损坏或读取失败置只读并返回 IO。保留未命中分支和关闭去重的对照路径。

`python3 tools/labs/check.py 3 --level 1`

说明为何测试中的两组 8 字节载荷虽然 CRC32 相同，仍须拒绝第二次追加。

#### L2 进阶 · 两道刷盘屏障

实现 `append`。从已构造的 Prepare 开始，写入并调用 flush(1, txn)。构造清零的 Commit 并绑定事务元数据、Prepare CRC 及本扇区 CRC，写入下一扇区并调用 flush(2, txn)。每次刷盘成功后检查对应故障点，调用 crash_after，事件名分别为 `[RECFS_CRASH] after-prepare` 和 `[RECFS_CRASH] after-commit`。第二次刷盘成功且无崩溃才登记索引和回执。任一写或刷盘失败返回 RECFS_IO，转为只读。

`python3 tools/labs/check.py 3 --level 2`

列出四处 I/O 失败时的 count、end_offset、readonly 和客户端可观察结果。

#### L3 挑战 · 冷启动重建与断链拒绝

实现 `scan_volume`。超块校验后遍历全部日志槽。全零 Commit 表示未提交尾部，允许孤立 Prepare，但仍需排查后续非零 Commit。验证连续偏移、事务、两扇区 CRC 与键绑定，去重开启时拒绝重复键。每个有效槽只登记一次，成功返回 0，遇读错、断链或损坏返回 -1 交由入口降级只读。

`python3 tools/labs/check.py 3 --level 3`

增加一条校验或断链反例，比较 F04、F05 冷启动重试的事务号和最终记录数。

## 系统验收

```bash
python3 tools/recovery/run.py --build --case F04 --case F05 --cpus 1 --cold-boot
```

提交修改后的源文件、每级测试结果、上述分析和系统验收记录。具体评分及对照实验见[实验指导书](docs/manual/Exp3-基于持久回执的精确一次存储服务.md)。

文档许可为 CC BY-SA 4.0。
