#!/usr/bin/env bash
# xv6-k210-RecBlk 编译与自动化验收环境一键安装脚本（支持 Ubuntu / Debian / WSL2）
# 用法：
#   bash scripts/setup-env.sh            # 安装所需依赖包并执行环境体检
#   bash scripts/setup-env.sh --dry-run  # 仅打印将执行的命令，不实际修改系统
set -euo pipefail

DRY_RUN=0
if [[ "${1:-}" == "--dry-run" ]]; then
  DRY_RUN=1
elif [[ -n "${1:-}" ]]; then
  echo "用法: bash scripts/setup-env.sh [--dry-run]" >&2
  exit 2
fi

if [[ "$(uname -s)" != "Linux" ]]; then
  echo "[错误] 本工程需在 Linux 或 Windows WSL2 (Ubuntu/Debian) 中构建和运行。" >&2
  exit 1
fi

if ! command -v apt-get >/dev/null 2>&1; then
  echo "[错误] 未检测到 apt-get。请手动安装以下软件包：" >&2
  echo "  make gcc-riscv64-linux-gnu binutils-riscv64-linux-gnu qemu-system-misc dosfstools mtools python3 perl git" >&2
  exit 1
fi

PACKAGES=(
  build-essential
  make
  git
  perl
  python3
  gcc-riscv64-linux-gnu
  binutils-riscv64-linux-gnu
  qemu-system-misc
  dosfstools
  mtools
)

SUDO=""
if [[ "$(id -u)" -ne 0 ]]; then
  if command -v sudo >/dev/null 2>&1; then
    SUDO="sudo"
  else
    echo "[错误] 当前非 root 用户且系统缺少 sudo，请切换至 root 后重试。" >&2
    exit 1
  fi
fi

echo "=== xv6-k210-RecBlk 依赖安装 ==="
echo "待确认安装的软件包: ${PACKAGES[*]}"

if [[ "$DRY_RUN" -eq 1 ]]; then
  echo "[DRY-RUN] ${SUDO} apt-get update"
  echo "[DRY-RUN] ${SUDO} apt-get install -y ${PACKAGES[*]}"
  exit 0
fi

${SUDO} apt-get update
${SUDO} apt-get install -y "${PACKAGES[@]}"

echo ""
echo "=== 安装完成，开始执行环境体检 ==="
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
bash "${SCRIPT_DIR}/check-env.sh"
