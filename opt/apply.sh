#!/usr/bin/env bash
# 构建期注入（幂等；CI 结束还原 scripts/ tools/）
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"
DAILY_MODE=${DAILY_MODE:-true}
info() { echo "[opt] $*"; }
info "ROOT=$ROOT DAILY_MODE=$DAILY_MODE"

in_repo() {
    local f
    for f in $(git apply --numstat "$1" 2>/dev/null | cut -f3); do
        [ -e "$f" ] || return 1
    done
    return 0
}
shopt -s nullglob
for p in opt/patches/*.patch; do
    if git apply --reverse --check "$p" >/dev/null 2>&1; then
        info "补丁已在源码树中，跳过: $(basename "$p")"
    elif git apply --check "$p" >/dev/null 2>&1; then
        git apply "$p"
        info "已应用补丁: $(basename "$p")"
    elif ! in_repo "$p"; then
        info "补丁目标是内核树（src/common），由 tools/prep_common.sh 施加，跳过: $(basename "$p")"
    else
        echo "::error::补丁冲突: $(basename "$p") 既不能反向应用（非已合入），也不能正向应用（上下文不匹配）" >&2
        git apply --check -v "$p" 2>&1 | tail -n 10 >&2 || true
        exit 1
    fi
done
shopt -u nullglob

python3 "$ROOT/opt/apply_inject.py" "$ROOT" "$DAILY_MODE"

info "注入完成；上游文件改动如下（CI 会在 always() 步骤还原）："
git diff --stat -- scripts/ tools/ || true
