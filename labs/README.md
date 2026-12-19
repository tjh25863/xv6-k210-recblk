# 三套题目工程

每套实验包含基础、进阶、挑战三级任务。题目版与参考答案共用内核、用户程序、构建脚本和测试工具。每次实验只替换表中的一个文件，其他模块使用已实现的版本。

| 实验与指导书 | 题目源码 | 工作区内的编辑位置 | 题目来源 |
| --- | --- | --- | --- |
| [一 · 设备协商、队列和完成项](../docs/manual/Exp1-用户态VirtIO块驱动与中断转发.md) | [virtio_split.h](exp1/virtio_split.h) | `kernel/include/virtio_split.h` | `student-exp1` · `37f586a` |
| [二 · 回执过滤、跨核撤销和重放](../docs/manual/Exp2-驱动崩溃隔离、设备复位与在途重放.md) | [blk_recovery.h](exp2/blk_recovery.h) | `kernel/include/blk_recovery.h` | `student-exp2` · `d96e954` |
| [三 · 回执复用、双刷盘和恢复扫描](../docs/manual/Exp3-基于持久回执的精确一次存储服务.md) | [recfsd.c](exp3/recfsd.c) | `xv6-user/recfsd.c` | `student-exp3` · `06d81ee` |

## 从主分支开始

在 Linux 或 WSL2 中完成[环境准备](../docs/03-开发环境搭建与工程构建指南.md)。在 `main` 仓库根目录选择一组命令执行。每组先创建工作区，创建成功后才复制题目源码。已有工作区时直接进入该目录继续实验。

```bash
# 实验一
git worktree add -b lab1-work ../work-exp1 HEAD &&
  cp labs/exp1/virtio_split.h ../work-exp1/kernel/include/

# 实验二
git worktree add -b lab2-work ../work-exp2 HEAD &&
  cp labs/exp2/blk_recovery.h ../work-exp2/kernel/include/

# 实验三
git worktree add -b lab3-work ../work-exp3 HEAD &&
  cp labs/exp3/recfsd.c ../work-exp3/xv6-user/
```

也可以按各指导书第 3.1 节从 `origin/student-expN` 直接检出完整题目工程，分支根目录的 `STUDENT.md` 说明了三级任务。使用源码压缩包时，先复制一份完整工程，再按表中路径将题目源码放入副本。QEMU 自动验收会读取 Git 提交号和工作区状态，请在 Git 检出目录中运行。

## 自测与验收

以实验二为例，进入工作区，先定位任务，再执行第一级自测。

```bash
cd ../work-exp2
grep -n -F 'TODO(EXP2-L' kernel/include/blk_recovery.h
python3 tools/labs/check.py 2 --level 1
```

初始版本预期在 `valid_completion` 处失败。依次完成三级任务，用 `--level 2` 和 `--level 3` 累计检查。随后按指导书第 3.3 节运行系统验收。教师可在 `main` 根目录执行 `python3 tools/labs/check.py` 核对全部九项参考答案。

[返回工程首页](../README.md) · [课程与评分标准](../docs/manual/00-实验课程总览与教学大纲.md) · [CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/)
