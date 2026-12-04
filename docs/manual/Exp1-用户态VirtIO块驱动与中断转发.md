# 实验一　用户态 VirtIO 块驱动与中断转发

文档许可 CC BY-SA 4.0。对应 I/O 子系统、MMIO、DMA 和外部中断章节。

## 预测

绘制 `bread → blk_io → drv_recv → split queue → IRQ → drv_complete` 时序。标注每次从内核切到用户态的时间点，标注描述符、avail/used 环的生产者，以及 DMA 地址的性质。解释为什么状态位 `FEATURES_OK` 必须读回核验。

## 复现

在 `student-exp1` 编译并启动，记录驱动尚未完成特性协商时的启动状态。再对照 `main`，在同一 WSL/QEMU 环境运行：

```bash
make LAB=1 CPUS=1 build fs
python3 tools/recovery/run.py --case F00 --case F09 --cpus 1 --skip-usertests
```

在 Shell 执行 `drvtop`、`blkverify seed`、`blkverify write 42`、`blkverify check 42`。记录两个设备的代号、PID、队列计数和本次核验结果。

## 修复

从 `kernel/include/virtio_split.h` 中标出的协商缺口开始。校验 MMIO magic、transport version 和 device ID，选择 `VMM_F_VERSION1` 与 `VMM_F_FLUSH`，协商后读回 `FEATURES_OK`，然后配置 split queue。对照描述符数据与环索引的发布顺序和 `fence iorw, iorw`。启动探测完成后，重复 F00 和 F09。

## 迁移

解释何处应限定设备映射权限，何处应避免将 DMA 地址传给应用。比较内核现代驱动与用户态驱动的同一 I/O 序列，检查两者的缓存、传输与队列深度是否一致。

提交启动和测试日志、时序图、错误注入时块缓存有效性的解释。验收以 F00 定向回归、F09 以及向上层回传错误且可重试为准。
