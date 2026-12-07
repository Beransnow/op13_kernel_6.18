#!/usr/bin/env bash
# opt/apply.sh —— Phase 0.5 构建期注入（幂等）
# 上游 scripts/ tools/ 必须与 upstream/main 零差异：CI 的 if: always() 步骤会 git checkout -- scripts/ tools/ 还原。
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"
DAILY_MODE=${DAILY_MODE:-true}
info() { echo "[opt] $*"; }
info "ROOT=$ROOT DAILY_MODE=$DAILY_MODE"

# ---- 1) 纯修复补丁注入（上游已合入/已应用则自动跳过）----
shopt -s nullglob
for p in opt/patches/*.patch; do
    if git apply --reverse --check "$p" >/dev/null 2>&1; then
        info "补丁已在源码树中，跳过: $(basename "$p")"
    elif git apply --check "$p" >/dev/null 2>&1; then
        git apply "$p"
        info "已应用补丁: $(basename "$p")"
    else
        echo "::error::补丁冲突: $(basename "$p") 既不能反向应用（非已合入），也不能正向应用（上下文不匹配）" >&2
        git apply --check -v "$p" 2>&1 | tail -n 10 >&2 || true
        exit 1
    fi
done
shopt -u nullglob

# ---- 2~4) env.sh / tools/config_gki.sh / scripts/build_bootimg.sh 构建期注入 ----
python3 "$ROOT/opt/apply_inject.py" "$ROOT" "$DAILY_MODE"

info "注入完成；上游文件改动如下（CI 会在 always() 步骤还原）："
git diff --stat -- scripts/ tools/ || true
