# 题目版试做与复原验证记录

文档采用 CC BY-SA 4.0。本文记录三套题目版分支在 QEMU 自动化环境下的独立复现、定位与复原验证结果，用于检验题目骨架的失败现象可复现性与排查引导有效性。

| 题目版 | 初始现象 | 复原后检查 | 排查起点 |
| --- | --- | --- | --- |
| `student-exp1` | 特性协商缺口使两设备启动重试达到预算，FAT32 进入挂载失败诊断。已确认复位的 DMA 页释放。 [独立运行](evidence/teaching/09ab04f719dc/run.json) | 将协商答案应用到独立副本后，单核 F00 定向回归和 F09 通过。 | `FEATURES_OK`、`VMM_F_VERSION1`、`VMM_F_FLUSH` 与设备状态读回。 |
| `student-exp2` | 双核未完成 TLB 代次确认时，F01 进入 `UNAVAILABLE`，3 页 DMA 保持隔离。 [独立运行](evidence/teaching/81f43e220c77/run.json) | 恢复同步确认后，双核 F01 通过。 | 宿主日志应同时看到 `GUEST_TLB_MASK` 与 `GUEST_TLB_ACK`，仅见撤销不足以回收。 |
| `student-exp3` | F05 服务重启后的同键追加得到新回执，自动脚本报 `service restart changed the committed receipt`。 [独立运行](evidence/teaching/84cfa1375084/run.json) | 参考答案的 F05 验证服务重启和客体冷启动后都返回原回执，离线镜像仅一条。 | 先确认 `find_key` 比较完整 OpKey，再比较负载与核对镜像。 |

## 集成时遇到的问题

- 先以单核确立驱动和宿主门控路径，再加入双核。旧 RustSBI 的 MSoft 兼容性问题会表现为 TLB 确认超时，核对 `mask`、`ipi`、`timer` 和隔离页数。
- 串口并发写入曾破坏 JSON 行。通过共享内核输出锁和用户态缓冲写入把日志写成完整记录，再以捕获顺序断言因果。
- 冷读失败可以来自目录名解码。大小写标记与长文件名终止符都应按 FAT32 格式检查，并在冷启动重新读取。
- 上游 `validatetest` 曾把重新链接后位于页边界的有效路径 `echo` 当成坏指针。现用进程末端及边界外地址作断言，完整用户测试通过。 [干净环境验收](evidence/acceptance/92a25fb6280d/run.json)
