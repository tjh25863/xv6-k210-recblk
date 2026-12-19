"""Compile the actual lab functions against deterministic host devices."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
TITLES = {
    1: ("设备协商和队列初始化", "描述符与发布顺序", "完成项校验和回绕"),
    2: ("完成消息过滤", "跨核代次确认", "首次发送与有序重放"),
    3: ("回执复用与冲突", "两阶段提交", "冷启动扫描与断链检测"),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("experiment", type=int, choices=TITLES, nargs="?")
    parser.add_argument("--level", type=int, choices=range(1, 4), default=3,
                        help="run all levels up to this one")
    parser.add_argument("--cc", default=os.environ.get("HOSTCC", "cc"))
    args = parser.parse_args()
    failed = False
    with tempfile.TemporaryDirectory(prefix="recblk-") as temp:
        for exp in ([args.experiment] if args.experiment else TITLES):
            binary = Path(temp) / f"exp{exp}.exe"
            cmd = [args.cc, "-std=gnu11", "-O2", "-Wall", "-Werror", "-I.",
                   f"tools/labs/exp{exp}.c", "-o", str(binary)]
            try:
                subprocess.run(cmd, cwd=ROOT, check=True, timeout=60)
            except FileNotFoundError:
                parser.error(f"找不到宿主 C 编译器 {args.cc}，请用 --cc 指定 gcc 或 clang")
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
                print(f"Exp{exp} 编译失败")
                failed = True
                continue
            for level, title in enumerate(TITLES[exp][:args.level], 1):
                print(f"Exp{exp} L{level} {title}", flush=True)
                try:
                    ok = subprocess.run([binary, str(level)], cwd=temp, timeout=5).returncode == 0
                except subprocess.TimeoutExpired:
                    print("超时，请检查循环退出条件")
                    ok = False
                print("PASS" if ok else "FAIL", flush=True)
                failed |= not ok
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
