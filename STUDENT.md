# 实验2 · 跨核撤销与请求重放

在 `student-exp2` 的 `kernel/include/blk_recovery.h` 中依次实现三级任务。搜索 `TODO(EXP2-L`，同一级可能有多处。保留函数签名和已有调用端。先用宿主 C 编译器检查各级，完成三级后再运行 QEMU。

需要 Python 3 和宿主 GCC 或 Clang，可用 `--cc gcc` 指定编译器。`--level N` 会检查第 1 至 N 级。初始失败符合预期，先看输出的函数名、断言和行号。宿主测试用模拟设备调用实际 C 实现。跨核可见性、设备时序与冷启动还需在 Linux 或 WSL2 运行系统验收。

#### L1 基础 · 过滤过期与伪造回执

实现 `valid_completion`。对照请求核验设备、代次、完整 64 位逻辑号和尝试号。成功字节数须精确，失败字节数为零。读失败只接受 DENIED，写或刷盘失败只接受 UNKNOWN。返回 1 表示接受，0 表示拒绝。保留请求号为零的启动探测。

`python3 tools/labs/check.py 2 --level 1`

构造同代旧尝试和旧代同尝试两条回执，说明为什么仅比较请求号不够。

#### L2 进阶 · 发布与回收跨核确认

实现 `tlb_publish` 和 `tlb_pending`。从在线掩码剔除本核，仅向目标核的请求槽以 release 写入 64 位代次并返回远核掩码。以 acquire 检查待确认核，仅移除精确匹配本代次的位。单核不等待，离线核不写入。保留 tlb.c 中的本核刷新、IPI、定时器兜底和超时。

`python3 tools/labs/check.py 2 --level 2`

追踪在线掩码 1101、本核 2 的一轮确认，解释为什么超时不能直接清空 pending。

#### L3 挑战 · 重建在途请求

实现 `blk_dispatch`。只接受 READY 下的首次发送或 REPLAYING 下有剩余次数、代次严格递增的重试。读写长度为 1 至 BLK_MAX_SECTORS，FLUSH 为零。写请求需检查源、目标指针，并从内核保存页恢复准确字节数。读和刷盘不复制。保留逻辑号、设备和 LBA，绑定新代次，尝试号只增加一次。成功返回 0，拒绝时返回 -1 且请求与 DMA 保持原状。

`python3 tools/labs/check.py 2 --level 3`

补一条越界或预算耗尽的负例，核对 F02 的旧写副本、逻辑号、代次和尝试号。

## 系统验收

```bash
python3 tools/recovery/run.py --build --case F01 --case F02 --case F03 --case F06 --case F07 --case F08 --cpus 2 --repeat 30
```

提交修改后的源文件、每级测试结果、上述分析和系统验收记录。具体评分及对照实验见[实验指导书](docs/manual/Exp2-驱动崩溃隔离、设备复位与在途重放.md)。

文档许可为 CC BY-SA 4.0。
