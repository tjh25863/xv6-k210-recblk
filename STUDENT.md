# 实现现代 VirtIO 特性协商

文档采用 CC BY-SA 4.0。

在 kernel/include/virtio_split.h 查找本实验 TODO。当前骨架编译后，验收有意失败。

缺少协商时设备启动重试达到预算后降级，根卷诊断控制台仍可响应。

修复后从 Linux 或 WSL 运行：

```bash
python3 tools/recovery/run.py --build --case F00 --cpus 1 --skip-usertests
```

完整步骤、预测问题、证据要求与迁移题见 docs/manual。
