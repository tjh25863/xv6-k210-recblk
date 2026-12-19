# 题目版试做与复原验证记录

本文记录三套题目分支的初始失败现象、复原验证方式以及前期双核集成过程中的典型问题排查记录，用于检验题目骨架的可复现性与指导书排查线索的有效性。

## 题目分支验证概览

三套题目分支分别对应三级宿主自测（`tools/labs/check.py`）与双核 QEMU 系统验收（`tools/recovery/run.py`）：

| 题目分支 | 挖空文件 | 初始自测与系统现象 | 复原后验证 | 关键排查线索 |
| --- | --- | --- | --- | --- |
| `student-exp1` | `kernel/include/virtio_split.h` | 宿主 L1 在 `vmm_start` 处失败；直接启动 QEMU 时两设备特性协商失败并耗尽重试预算，FAT32 拒绝挂载。 [归档记录](evidence/teaching/09ab04f719dc/run.json) | 补全三级实现后，Exp1 三级宿主自测、F00 回归与 F09 读错/坏 BPB 用例全部通过。 | 核对 `FEATURES_OK` 读回、高低特性字选择、`avail.idx` 屏障顺序及 `used->idx` 回绕校验。 |
| `student-exp2` | `kernel/include/blk_recovery.h` | 宿主 L1 在 `valid_completion` 处失败；直接启动 QEMU 时设备启动探测回执被拒收。若仅缺失跨核 TLB 代次确认，双核 F01 会进入 `UNAVAILABLE` 并永久隔离 3 页 DMA。 [归档记录](evidence/teaching/81f43e220c77/run.json) | 补全三级实现后，Exp2 三级宿主自测、F01–F03、F06–F07 与 F08 30 轮双核恢复全部通过。 | 核对 64 位 `request_id` 全宽比较、`GUEST_TLB_MASK`/`GUEST_TLB_ACK` 双核掩码与重放写副本来源。 |
| `student-exp3` | `xv6-user/recfsd.c` | 宿主 L1 在 `find_key` 处失败；直接启动 QEMU 时恢复扫描失败并转只读。若仅缺失去重逻辑，F05 重启同键重试会生成新回执。 [归档记录](evidence/teaching/84cfa1375084/run.json) | 补全三级实现后，Exp3 三级宿主自测、F04/F05 冷启动重试与 `imagecheck.py` 离线校验全部通过。 | 核对 `OpKey` 全量比对、CRC32 碰撞下的逐字节 `memcmp`、双 `FLUSH` 屏障与断链扫描。 |

## 系统集成中的典型排查记录

- **先单核验证、再双核排错**：旧版 RustSBI 在处理一次 M-mode 软件中断后会屏蔽后续 MSoft，单独依赖 SBI IPI 易导致远核 TLB 确认超时；通过结合定时器轮询确认并在日志中区分 `ipi` 与 `timer` 掩码，使双核确认稳定收敛。
- **串口并发日志串行化**：双核并发打印曾导致 JSON 事件行交错截断；通过统一内核输出锁与用户态整行缓冲写出，保证宿主机按捕获顺序解析完整 `[EVT]` 记录。
- **FAT32 冷启动目录名解码**：冷启动重读失败曾暴露长/短目录项大小写标记与终止符处理细节，修正后冷读校验稳定一致。
- **上游 `validatetest` 页边界适配**：重链接后用户程序路径 `echo` 恰好位于页边界，原测例将其误判为非法指针；改为使用进程逻辑地址空间之外的无效地址进行断言后，完整 `usertests` 稳定通过。 [双核验收清单](evidence/acceptance/92a25fb6280d/run.json)
