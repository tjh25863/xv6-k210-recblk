# 实验1 · VirtIO 队列与完成项

在 `student-exp1` 的 `kernel/include/virtio_split.h` 中依次实现三级任务。搜索 `TODO(EXP1-L`，同一级可能有多处。保留函数签名和已有调用端。先用宿主 C 编译器检查各级，完成三级后再运行 QEMU。

需要 Python 3 和宿主 GCC 或 Clang，可用 `--cc gcc` 指定编译器。`--level N` 会检查第 1 至 N 级。初始失败符合预期，先看输出的函数名、断言和行号。宿主测试用模拟设备调用实际 C 实现。跨核可见性、设备时序与冷启动还需在 Linux 或 WSL2 运行系统验收。

#### L1 基础 · 设备协商与初始化

实现 `vmm_start`。核验魔数、现代版本、块设备类型和复位态。按顺序写 ACKNOWLEDGE 和 DRIVER。区分设备特性高低字，只接受支持 FLUSH、VERSION_1 的可写盘，只回写所需位，读回 FEATURES_OK。检查队列 0 可用、容量足够且三个页地址对齐，再初始化游标并发布三个 64 位物理地址。屏障后启用队列，最后置 DRIVER_OK。成功返回 0，失败返回 -1。

`python3 tools/labs/check.py 1 --level 1`

对比拒绝特性和只读盘的寄存器访问顺序，说明两种路径在哪一步停止。

#### L2 进阶 · 构造并发布请求

实现 `vmm_submit`。从操作码、LBA 和长度生成请求头，清零保留字段，预置状态 0xff。构造头、可选数据、状态描述符。区分设备读写方向，FLUSH 不带数据且扇区为零。把链头写入 avail 槽位，用两道屏障分别约束索引发布与门铃通知。

`python3 tools/labs/check.py 1 --level 2`

画出 READ 和 FLUSH 两条链，指出首个屏障前哪些字段必须可见。

#### L3 挑战 · 解析异常完成项

实现 `vmm_poll`。队列深度为 1。无新项返回 PENDING。先观察 used 索引，再经读屏障读取条目，校验步长、链头和实际写入字节数。正确处理 65535 → 0，设备错误 1、2 与未知状态分别映射为 IO_ERROR 和 MALFORMED。完成项只能消费一次。

`python3 tools/labs/check.py 1 --level 3`

增加一个畸形完成项用例，并给出合法读请求与畸形项的状态、长度和游标变化。

## 系统验收

```bash
python3 tools/recovery/run.py --build --case F00 --case F09 --cpus 1 --skip-usertests
```

提交修改后的源文件、每级测试结果、上述分析和系统验收记录。具体评分及对照实验见[实验指导书](docs/manual/Exp1-用户态VirtIO块驱动与中断转发.md)。

文档许可为 CC BY-SA 4.0。
