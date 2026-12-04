# 实验二　驱动崩溃隔离、设备复位与在途重放

文档许可 CC BY-SA 4.0。对应进程隔离、页表、多核 TLB 同步和并发状态机章节。

## 预测

分别画出驱动崩溃前的三个位置，即取走请求后、宿主接到请求后、设备完成后。为每个位置写出逻辑请求号、代际、尝试号、DMA 页归属及调用方能否立即得知结果。解释为什么 CPU 撤销后仍要等待设备复位。

## 复现

从 `student-exp2` 查找 TLB 确认延伸题，记录故障版发生降级时 `retired`、`quarantine`、`freed` 的关系。观察答案版的真实 NBD 在途重放：

```bash
make LAB=1 CPUS=2 build fs
python3 tools/recovery/run.py --case F02 --case F06 --case F07 --cpus 2
python3 tools/recovery/run.py --case F08 --cpus 2 --repeat 30
```

从 F02 日志提取 `HOST_INFLIGHT → GUEST_REVOKE → GUEST_ENTER_RESET → HOST_RELEASE → GUEST_RESET_CONFIRMED → GUEST_DMA_FREE → GUEST_REPLAY`。在原请求与重放之间比较 `req_id`、`epoch`、`attempt`，再通过固定偏移读回检查最终内容。

## 修复

在 `kernel/tlb.c` 补全同步确认，发布代次、等待所有在线核确认并设置超时。对照 `sys_drv_recover` 验证退役页仅在 TLB 和复位确认后释放。阅读 `sys_drv_complete` 的匹配检查，解释拒绝的完成消息为何无法唤醒客户端。保持 F07 的 DMA 页隔离行为。

## 迁移

用相同 LBA、同一 Host Hold 和相同工作负载比较 `--strategy manual`、`discard`、`replay`。报告人工输入次数、在途请求结算结果和恢复窗口。解释将队列深度提高到 2 后，要怎样保留写入与 FLUSH 的顺序约束。

提交复位时间线、锁序图、F01/F02/F03/F06/F07 日志和 F08 资源快照。成绩依据因果断言、退役边界说明、30 轮数据读回与稳态计数。
