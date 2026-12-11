#!/usr/bin/env bash
# opt/check_pins.sh —— 在 scripts/fetch.sh 之前运行：已存在的源码目录必须正好在 fetch.sh 锁定的提交上。
#
# fetch.sh 发现目录已有 git 仓库就直接跳过，不核对版本。编译机的 src/、ref_8550/ 跨 run 保留，上游一旦
# 改了某个锁定版本，这里会一直用旧源码、不报错。版本不符的目录在这里删掉，由 fetch.sh 按锁定版本重新拉取。
# src/common 不在此处理（workflow 上一段已按锁定 SHA 重置，且整棵树约 2 GB）；KernelSU 由 fetch.sh 自己核对。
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
	# src/soc：fetch.sh 在锁定提交上再提交一次参考移植的 6.18 集成（"Apply reference 6.18 SoC integration"），
	# HEAD 永远不是锁定提交；它的父提交才是。不认这一层会每次 full 都删掉 src/soc 重拉、SoC 模块从头编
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
