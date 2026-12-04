# RecBlk 宿主机实验证据

文档许可为 [CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/)。

## 双核故障矩阵

干净检出 `9bb015e71c79805a99908b1dde132f6a168018f7`，在双核、16 MiB、种子 42 的 QEMU 上通过 F00–F09。F00 覆盖固定偏移读写、FLUSH、冷启动读回和从底座继承的完整 `usertests`。其中 `validatetest` 改用进程逻辑地址范围之外的保证无效指针，避免测试将 ELF 中恰好位于页边界的合法路径误判为非法指针。测试串口记录 `test validatetest: OK` 和 `ALL TESTS PASSED`。 [双核验收清单](acceptance/92a25fb6280d/run.json) · [F00 串口](acceptance/92a25fb6280d/F00/serial-02.log)

- F02 的宿主 NBD 拦截、客体撤销和设备复位、相同逻辑请求号的第二次尝试均可在同一个 JSONL 中检索。 [F02 事件](acceptance/92a25fb6280d/F02/events.jsonl)
- F05 包含服务重启和客体冷启动两次重试，以及独立镜像解析输出的回执和记录数。 [F05 事件](acceptance/92a25fb6280d/F05/events.jsonl)
- F07 记录进入不可用后的 DMA 隔离及仍可推进的客体心跳。 [F07 事件](acceptance/92a25fb6280d/F07/events.jsonl) · [F07 串口](acceptance/92a25fb6280d/F07/serial-01.log)
- F08 连续完成 30 轮双核恢复，主盘代际从 1 到 31，释放 90 页。热身后和末尾的进程数为 7、空闲页为 2840、忙块缓存为 0。 [F08 串口](acceptance/92a25fb6280d/F08/serial-01.log)
- F09 用目标 LBA 的单次 NBD 读失败验证用户态错误、重试与资源归还，再从损坏的 FAT32 扇区启动并检查诊断控制台。 [F09 事件](acceptance/92a25fb6280d/F09/events.jsonl)

另外在单核 8 MiB 环境通过 F00 定向验收和 F02，在默认 `LAB=0` 构建通过双核 F00 定向验收。题目版的预期失败与复原过程见试做记录。 [8 MiB 清单](acceptance/9d432d0cee29/run.json) · [常规构建清单](acceptance/0b12385dd481/run.json) · [试做记录](../trial-feedback.md)

## 三组对照

三个对照均使用 QEMU 8.2.2、VirtIO-MMIO v2、1 vCPU、16 MiB RAM、`cache=none`、种子 42 和相同的 FAT32、原始卷输入镜像。各运行的 `run.json` 记录 QEMU 版本、运行配置、当时的 Git HEAD、工作区状态和内核 SHA-256。`events.jsonl` 记录 FAT32 与原始卷 SHA-256，以及由同一个宿主单调时钟记录的客体串口和 NBD 事件捕获顺序。

| 对照 | 实验与独立判据 | 数据 |
| --- | --- | --- |
| Ctrl-1 | 各驱动、各访问布局分别测量 128 次写入、FLUSH、读回，报告 P50/P95/P99。吞吐按整个测试命令的耗时和逻辑写入字节数计算。QEMU CPU 时间取 Linux 进程统计，覆盖同一命令窗口。 | [CSV](comparisons/Ctrl-1.csv) · [SVG](comparisons/Ctrl-1.svg) |
| Ctrl-2 | 三个恢复策略各用一次相同 LBA 的 512 B 写入。冻结到 READY 用串口事件捕获时间计算。人工策略由宿主脚本在提示后发送一次 Ctrl-R，重放策略透明完成原请求。 | [CSV](comparisons/Ctrl-2.csv) · [SVG](comparisons/Ctrl-2.svg) |
| Ctrl-3 | 在两次后端 FLUSH 成功后中断应答，冷启动再用相同 `OpKey` 重试。启用持久回执时离线解析出一份已提交记录，关闭去重时解析出两份。 | [CSV](comparisons/Ctrl-3.csv) · [SVG](comparisons/Ctrl-3.svg) |

Ctrl-1 的结果取自一次配对采样，Ctrl-2 与 Ctrl-3 每个策略各有一次配对观测。延迟和吞吐反映本次 WSL/QEMU 环境，包括宿主调度、NBD 后端和串口的开销。

## 运行索引

| 对照 | 模式 | 运行清单 |
| --- | --- | --- |
| Ctrl-1 | 用户态 VirtIO | [7b3eba978cb5](runs/7b3eba978cb5/run.json) |
| Ctrl-1 | 内核态现代 VirtIO | [c16b865781d6](runs/c16b865781d6/run.json) |
| Ctrl-2 | 自动重启与重放 | [0a4adaa7fc9b](runs/0a4adaa7fc9b/run.json) |
| Ctrl-2 | 自动重启并放弃在途请求 | [58bb549bafb8](runs/58bb549bafb8/run.json) |
| Ctrl-2 | 人工触发重启 | [5f69ecaf9e18](runs/5f69ecaf9e18/run.json) |
| Ctrl-3 | 持久回执与去重 | [9faf3dfc93c9](runs/9faf3dfc93c9/run.json) |
| Ctrl-3 | 关闭持久回执去重 | [f924dfc8ab40](runs/f924dfc8ab40/run.json) |

从已归档的 JSONL 重新生成图表和配对检查。

```sh
python3 tools/recovery/bench_plot.py --all --evidence docs/evidence/runs --output /tmp/recblk-comparisons
```
