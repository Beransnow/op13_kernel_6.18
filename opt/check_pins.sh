#!/usr/bin/env bash
# 核对已有源码目录与 scripts/fetch.sh 锁定 SHA，不符则删除重拉（src/common 由 workflow 单独处理）
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"
python3 -I - scripts/fetch.sh <<'PY' | while IFS='|' read -r path rev; do
import re, sys
t = open(sys.argv[1], encoding="utf-8").read()
pins = re.findall(r'^\s*"([^"|]+)\|[^"|]+\|([0-9a-f]{40})(?:\|[^"]*)?"', t, re.M)
pins += re.findall(r'^fetch_sparse (\S+) \S+ \\\n\s*([0-9a-f]{40})', t, re.M)
if len(pins) < 7:
    sys.exit("check_pins: only %d pins parsed from scripts/fetch.sh" % len(pins))
for path, rev in pins:
    print("%s|%s" % (path, rev))
PY
	[ "$path" = src/common ] && continue
	[ -d "$path/.git" ] || { echo "check_pins: $path: absent (fetch.sh fetches it)"; continue; }
	cur=$(git -C "$path" rev-parse -q --verify HEAD 2>/dev/null || true)
	# src/soc 顶层为 6.18 集成提交，基线在 HEAD~1
	if [ "$cur" != "$rev" ] && [ "$path" = src/soc ] \
		&& [ "$(git -C "$path" log -1 --format=%s 2>/dev/null)" = "Apply reference 6.18 SoC integration" ]; then
		cur=$(git -C "$path" rev-parse -q --verify 'HEAD~1' 2>/dev/null || true)
	fi
	if [ "$cur" = "$rev" ]; then
		echo "check_pins: $path: ${rev:0:12} ok"
	else
		echo "::warning::check_pins: $path 在 ${cur:0:12}，锁定版本是 ${rev:0:12}：删除，由 fetch.sh 重新拉取"
		rm -rf "$path"
	fi
done
# nomount 需完整历史计算版本号
if [ "$(git -C src/nomount rev-parse --is-shallow-repository 2>/dev/null || true)" = true ]; then
	echo "::warning::check_pins: src/nomount 是浅克隆（版本号会算成 1）：删除，由 fetch.sh 带完整历史重新拉取"
	rm -rf src/nomount
fi
# ref_8550 变更时联带重拉 src/soc 重新集成
if [ ! -d ref_8550/.git ] && [ -d src/soc/.git ]; then
	echo "::warning::check_pins: ref_8550 要重新拉取：src/soc 一起删除，由 fetch.sh 按新的参考移植重新集成"
	rm -rf src/soc
fi
