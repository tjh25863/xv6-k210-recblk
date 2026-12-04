# 实现持久 OpKey 查找

文档采用 CC BY-SA 4.0。

在 xv6-user/recfsd.c 查找本实验 TODO。当前骨架编译后，验收有意失败。

服务会把回复丢失后的同键重试当成新追加，回执偏移改变。

修复后从 Linux 或 WSL 运行：

```bash
python3 tools/recovery/run.py --build --case F05 --cpus 1 --skip-usertests
```

完整步骤、预测问题、证据要求与迁移题见 docs/manual。
