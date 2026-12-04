# 完成 TLB 撤销确认

文档采用 CC BY-SA 4.0。

在 kernel/tlb.c 查找本实验 TODO。当前骨架编译后，验收有意失败。

旧代 CPU 映射撤销后，代理等待远核确认直至超时，保留退役 DMA 页。

修复后从 Linux 或 WSL 运行：

```bash
python3 tools/recovery/run.py --build --case F01 --cpus 2 --skip-usertests
```

完整步骤、预测问题、证据要求与迁移题见 docs/manual。
