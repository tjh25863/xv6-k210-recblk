#!/usr/bin/env bash
# xv6-k210-RecBlk 编译与评测环境一键体检脚本（Linux / WSL2）
# 用法：
#   bash scripts/check-env.sh              # 检查工具链、QEMU、镜像工具与仓库文件
#   bash scripts/check-env.sh --with-tests # 额外运行宿主机 tools/recovery 单元测试
set -euo pipefail

WITH_TESTS=0
if [[ "${1:-}" == "--with-tests" ]]; then
  WITH_TESTS=1
elif [[ -n "${1:-}" ]]; then
  echo "用法: bash scripts/check-env.sh [--with-tests]" >&2
  exit 2
fi

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FAILURES=0

check_cmd() {
  local cmd="$1"
  local label="$2"
  local flag="${3:---version}"
  if command -v "$cmd" >/dev/null 2>&1; then
    local ver
    ver="$("$cmd" "$flag" 2>&1 | awk 'NF {print; exit}' || true)"
    printf "  [OK]   %-28s %s (%s)\n" "$label" "$cmd" "$ver"
  else
    printf "  [MISS] %-28s 未找到命令: %s\n" "$label" "$cmd"
    FAILURES=$((FAILURES + 1))
  fi
}

check_file() {
  local rel="$1"
  if [[ -f "${REPO_ROOT}/${rel}" ]]; then
    printf "  [OK]   存在关键文件: %s\n" "$rel"
  else
    printf "  [MISS] 缺少关键文件: %s\n" "$rel"
    FAILURES=$((FAILURES + 1))
  fi
}

echo "=== 1. 系统平台检查 ==="
printf "  OS: %s (%s)\n" "$(uname -s)" "$(uname -r)"
if grep -qi microsoft /proc/version 2>/dev/null; then
  echo "  环境: Windows WSL2"
else
  echo "  环境: 原生 Linux / 容器"
fi

echo ""
echo "=== 2. 交叉编译与仿真工具检查 ==="
check_cmd "riscv64-linux-gnu-gcc"     "RISC-V C 编译器"
check_cmd "riscv64-linux-gnu-ld"      "RISC-V 链接器"
check_cmd "riscv64-linux-gnu-objcopy" "RISC-V Objcopy"
check_cmd "riscv64-linux-gnu-objdump" "RISC-V Objdump"
check_cmd "qemu-system-riscv64"       "QEMU RISC-V 仿真器"
check_cmd "make"                      "GNU Make"
check_cmd "perl"                      "Perl (usys.pl)"
check_cmd "python3"                   "Python 3 (验收脚本)"
check_cmd "mkfs.fat"                  "FAT32 格式化工具" "--help"
check_cmd "mcopy"                     "mtools 镜像写入"
check_cmd "git"                       "Git 版本控制"

echo ""
echo "=== 3. Python 版本检查（要求 >= 3.11，支持 hashlib.file_digest） ==="
if command -v python3 >/dev/null 2>&1; then
  if python3 -c "import sys; raise SystemExit(0 if sys.version_info >= (3, 11) else 1)"; then
    printf "  [OK]   Python 版本满足要求: %s\n" "$(python3 --version)"
  else
    printf "  [WARN] 当前版本 %s < 3.11，run.py 中的 hashlib.file_digest 需要 Python 3.11+\n" "$(python3 --version)"
    FAILURES=$((FAILURES + 1))
  fi
fi

echo ""
echo "=== 4. 关键工程与固件文件检查 ==="
check_file "Makefile"
check_file "linker/qemu.ld"
check_file "bootloader/SBI/sbi-qemu"
check_file "tools/recovery/run.py"
check_file "tools/recovery/fault_nbd.py"
check_file "tools/recovery/imagecheck.py"

if [[ "$WITH_TESTS" -eq 1 && "$FAILURES" -eq 0 ]]; then
  echo ""
  echo "=== 5. 运行宿主机工具单元测试 ==="
  (cd "$REPO_ROOT" && python3 -m unittest discover -s tools/recovery -p 'test_*.py' -v)
fi

echo ""
if [[ "$FAILURES" -eq 0 ]]; then
  echo "[PASS] 环境检查全部通过！可运行以下命令开始构建与验收："
  echo "  make -j build fs LAB=1 CPUS=2 RAM_MB=16"
  echo "  python3 tools/recovery/run.py --case F00 --case F02 --case F05 --cpus 2 --skip-usertests"
  exit 0
else
  echo "[FAIL] 发现 ${FAILURES} 项环境缺失。Ubuntu/Debian/WSL2 可执行: bash scripts/setup-env.sh" >&2
  exit 1
fi
